/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.  
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_SERVER_SOCKET_H
#define ROCKETNET_SDK_ROCKETNET_SERVER_SOCKET_H

#include "rocketnet_time.h"
#include "rocketnet_address.h"
#include "rocketnet_constants.h"
#include "rocketnet_wire.h"
#include "rocketnet_packet_batch.h"
#include "rocketnet_send_queue.h"
#include "rocketnet_network_threads.h"

#include <stdio.h>

struct rocketnet_server_socket_t;

#if defined( __cplusplus )
#include <atomic>
#include <errno.h>

// Claims the next staging slot of an XDP send buffer: the per-queue claim
// every per-queue send shares (rocketnet_send_queue_claim). A claim at or
// past limit is refused and counted in refused. Returns the slot index or -1.
inline int rocketnet_xdp_send_claim( std::atomic<uint64_t> & num_packets, int limit, std::atomic<uint64_t> & refused )
{
    return rocketnet_send_queue_claim( num_packets, limit, refused );
}

// The id of an XDP packet start: unique per queue for the life of the server
// and naming its queue, ( turn * slots + slot ) * queues + queue, where turn
// counts the queue's published producer buffers and slot is the claim's slot
// in the current one. finish and abort recover the queue as id % queues. A
// fill computes it from its own queue's state, so no counter is shared
// across queues on the fill path.
inline uint64_t rocketnet_xdp_send_packet_id( uint64_t turn, int slot, int slots, int queues, int queue )
{
    return rocketnet_send_queue_packet_id( turn * (uint64_t) slots + (uint64_t) slot, queues, queue );
}

// How many times main tries a queue's handoff lock before it puts that
// queue's publish or drain off to its next call. The xdp thread holds the
// lock only to move buffer indices, and takes it to claim only when a buffer
// is ready, so a few tries find it free; main never waits on a worker.
#define ROCKETNET_XDP_HANDOFF_TRIES 64

// Tries a handoff lock up to tries times; true when try_lock succeeded.
template <typename TryLock> inline bool rocketnet_xdp_handoff_lock( TryLock try_lock, int tries )
{
    for ( int i = 0; i < tries; i++ )
    {
        if ( try_lock() )
        {
            return true;
        }
    }
    return false;
}

// An AF_XDP TX wakeup (sendto on the socket fd) fails hard when no retry can
// clear it: the interface is down (ENETDOWN), the device is gone (ENXIO), or
// the descriptor is no longer valid (EBADF). A queue whose last wakeup failed
// so cannot drain its TX ring, so the server stop must not wait for it.
inline bool rocketnet_xdp_send_wakeup_hard_error( int error )
{
    return error == ENETDOWN || error == ENXIO || error == EBADF;
}

// The stop drain's answer for one XDP queue: released once its producer
// buffer is empty and its handoff and worker hold no work (handoff_idle: no
// buffer waits, none is claimed, and the TX ring's consumer has taken every
// descriptor the worker put on it), or at once when the worker reported a
// hard wakeup error or a stalled TX ring (rocketnet_xdp_send_stall_pass).
// Waiting on such a queue would keep rocketnet_server_stopped false forever
// (proofs/tla/RNXdpSendDrain.tla SendIdle).
inline bool rocketnet_xdp_send_queue_released( int hard_send_error, bool stalled, bool buffer_empty, bool handoff_idle )
{
    if ( rocketnet_xdp_send_wakeup_hard_error( hard_send_error ) || stalled )
    {
        return true;
    }
    return buffer_empty && handoff_idle;
}

// The worker's watch for a TX ring that has stopped draining with no hard
// errno (a zero-copy queue whose link lost carrier while the interface stays
// up, a copy-mode queue whose device queue stays stopped), run once per pass.
// pending: the worker holds frames the ring's consumer has not taken (its
// batch, a claimed buffer, or descriptors on the ring). During a stop
// (draining) the watch starts timing at the first pass that finds frames
// pending and the consumer where it was, and once bound_seconds have passed
// since then with the consumer still there, stalled is set and the call
// returns true, once per stall, for the worker to count and log what it
// abandons; the consumer moving again, or nothing pending, clears it and
// stops the timing. Outside a stop nothing is timed, and now is not read.
// now is the platform monotonic clock (rocketnet_platform_time), an
// argument so a unit case drives it (proofs/tla/RNXdpSendDrain.tla Pass).
struct rocketnet_xdp_send_stall_t
{
    uint32_t consumer;
    bool timing;
    rocketnet_time_t since;
};

inline bool rocketnet_xdp_send_stall_pass( rocketnet_xdp_send_stall_t & stall, uint32_t consumer, bool pending, bool draining, rocketnet_time_t now, rocketnet_time_t bound_seconds, std::atomic<bool> & stalled )
{
    if ( !pending || consumer != stall.consumer )
    {
        stall.consumer = consumer;
        stall.timing = false;
        if ( stalled.load( std::memory_order_relaxed ) )
        {
            stalled.store( false, std::memory_order_relaxed );
        }
        return false;
    }
    if ( !draining )
    {
        return false;
    }
    if ( !stall.timing )
    {
        stall.timing = true;
        stall.since = now;
        return false;
    }
    if ( now - stall.since < bound_seconds || stalled.load( std::memory_order_relaxed ) )
    {
        return false;
    }
    stalled.store( true, std::memory_order_relaxed );
    return true;
}

// The bound of that watch: a stop gives up on a queue whose TX ring has
// taken no descriptor for one second while it held frames, counted from the
// stop's start or from the ring's last move during the stop, whichever is
// later, so rocketnet_server_stopped turns true about one second after a
// stop on a dead link. A healthy NIC takes descriptors from its 4096-entry
// TX ring at every NAPI poll; the longest healthy pause is an 802.3x PAUSE of
// 65535 quanta, 33.6 ms at 1 Gb/s, or a few interrupt moderation intervals:
// one second is thirty times that pause. A bound in time, not in worker
// passes, whose length varies with the core and the mode (a copy-mode poll
// runs the kernel's transmit path). Not yet checked on a NIC whose carrier is
// dropped during a stop.
#define ROCKETNET_XDP_SEND_STALL_SECONDS ROCKETNET_TIME_SECONDS( 1 )

// The worker's accounting of one TX wakeup that failed with error, into
// failures, which the public SEND_FAILED counter sums (unit: datagrams).
// EBUSY is one datagram lost: in copy mode the kernel answers it when the
// device dropped the frame it had just taken off the TX ring ("SKB completed
// but not sent", xsk_generic_xmit in net/xdp/xsk.c, Linux 5.15 and 6.8), so
// each one counts. A hard error loses nothing by itself, the descriptors stay
// on the ring, and it repeats on every wakeup while it lasts: it counts once,
// when it differs from the one kept in hard_error for the stop drain (a
// wakeup that succeeds clears that). EAGAIN and ENOBUFS are back-pressure:
// the descriptors stay queued for the next wakeup, and they count nothing.
// Any other errno is counted by the worker once per run, when it reports it
// (rocketnet_xdp_send_wakeup_unexpected).
inline void rocketnet_xdp_send_wakeup_failed( int error, std::atomic<uint64_t> & failures, std::atomic<int> & hard_error )
{
    if ( error == EBUSY )
    {
        failures.fetch_add( 1, std::memory_order_relaxed );
        return;
    }
    if ( !rocketnet_xdp_send_wakeup_hard_error( error ) )
    {
        return;
    }
    if ( hard_error.load( std::memory_order_relaxed ) == error )
    {
        return;
    }
    failures.fetch_add( 1, std::memory_order_relaxed );
    hard_error.store( error, std::memory_order_relaxed );
}

// A TX wakeup that succeeded shows the ring can drain: a hard error kept from
// an interface that went down and came back up no longer holds, and the stop
// drain waits for this queue again. The store is skipped while there is none.
inline void rocketnet_xdp_send_wakeup_succeeded( std::atomic<int> & hard_error )
{
    if ( hard_error.load( std::memory_order_relaxed ) != 0 )
    {
        hard_error.store( 0, std::memory_order_relaxed );
    }
}

// A TX wakeup errno that is neither back-pressure (EAGAIN, ENOBUFS), a lost
// datagram (EBUSY) nor hard: EINVAL or EOPNOTSUPP from a driver, say. The
// worker counts it in failures and logs it once per contiguous run.
inline bool rocketnet_xdp_send_wakeup_unexpected( int error )
{
    return error != 0 && error != EAGAIN && error != ENOBUFS && error != EBUSY && !rocketnet_xdp_send_wakeup_hard_error( error );
}

// The worker logs a hard or unexpected wakeup failure once per contiguous run
// of one errno: report when it is either and differs from last_error, and
// remember every attempt's errno (0 for success) so the next run reports
// again.
inline bool rocketnet_xdp_send_wakeup_report( int error, int & last_error )
{
    const bool report = ( rocketnet_xdp_send_wakeup_hard_error( error ) || rocketnet_xdp_send_wakeup_unexpected( error ) ) && error != last_error;
    last_error = error;
    return report;
}

// The frames the kernel dropped on one AF_XDP socket's receive path after the
// XDP program redirected them, from its XDP_STATISTICS answer of bytes bytes
// (struct xdp_statistics in linux/if_xdp.h). rx_dropped counts a frame with no
// fill ring frame to take it, or larger than a umem frame; rx_ring_full, the
// fourth field (bytes 24 to 31), a frame with no room on the RX ring. A kernel
// that answers with only the first three fields (24 bytes, before Linux 5.9)
// counts both in rx_dropped. rx_fill_ring_empty_descs is not a frame count:
// it counts failed fill ring reads, and in copy mode the frame such a read
// failed for counts in rx_dropped too. The answer is the socket's total
// since bind, so each read replaces the last.
inline uint64_t rocketnet_xdp_socket_dropped( uint64_t rx_dropped, uint64_t rx_ring_full, size_t bytes )
{
    return rx_dropped + ( bytes >= 32 ? rx_ring_full : 0 );
}

// The worker reads its socket's XDP_STATISTICS once per this many passes of
// its loop, and on its final pass: a count of passes, so the read adds no
// clock to the loop. A pass is at least one poll call, so this is about a
// read every few milliseconds at most; chosen, not measured.
#define ROCKETNET_XDP_STATISTICS_PASSES 4096
#endif // #if defined( __cplusplus )

#define ROCKETNET_SERVER_SOCKET_STOPPED    0
#define ROCKETNET_SERVER_SOCKET_RUNNING    1
#define ROCKETNET_SERVER_SOCKET_STOPPING   2

// The non-mutating pre-flight (ruled on review): checks the
// machine IS provisioned for the XDP data plane and refuses by name when it
// is not -- each unmet condition logs the knob, the wanted value, and
// scripts/rocketnet-provision, whose header carries the authoritative
// condition list both this check and that script derive from. Read-only by
// contract: it may create and close probe descriptors (an AF_XDP socket
// never bound, a BPF program never attached) but never changes machine
// state. create() runs it first and refuses without it; the transport list
// and the test suite call it directly so a refusal is named without ever
// touching the committing path.

bool rocketnet_server_socket_preflight( const char * public_address_string, int num_queues, int max_clients );

// The commit barrier: a process that must never commit an XDP data plane
// forbids the committing create outright -- the test suite installs this
// once at its start, structurally, so every present and future test is
// safe by default; the pre-flight stays reachable (non-mutating by
// contract) and create refuses before its first act. allow_commit is the
// deliberate opt-out, a ROCKETNET_DEV seam: only the functional cases that
// must commit a real data plane call it, each for its own process.

void rocketnet_server_socket_forbid_commit();

#if ROCKETNET_DEV
void rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

// Development-only, non-mutating pre-flight result control. The functional
// suite uses it to drive the production pin and transport order decisions through
// both pre-flight answers on a host that cannot provision either way; the
// control changes only the answer, never an attachment. Not declared in a
// production build, and absent from its archive.

#if defined( ROCKETNET_DEV ) && ROCKETNET_DEV && defined( ROCKETNET_XDP ) && ROCKETNET_XDP

void rocketnet_server_socket_set_preflight_test_result( int result );   // 0 unavailable, 1 available

void rocketnet_server_socket_clear_preflight_test_result();             // natural

#endif // #if defined( ROCKETNET_DEV ) && ROCKETNET_DEV && defined( ROCKETNET_XDP ) && ROCKETNET_XDP

// the R4 interrupt-line matcher, pure string logic exported for the
// fixture test: does this /proc/interrupts line belong to this interface?
// bounded-token semantics -- '-' allowed before (transport-prefixed names
// like i40e-ens1f0-TxRx-0), never a bare substring ("lo" must not match
// "velocity0").

bool rocketnet_server_socket_interrupt_line_matches_interface( const char * line, const char * interface_name );

// the next IRQ in /proc/interrupts whose line names interface_name: a line
// that starts with its IRQ number and a ':', read whole however long it is.
// false at the end of the file.

bool rocketnet_server_socket_interrupt_next_irq( FILE * interrupts, const char * interface_name, int * irq );

// the same, and the line's queue: k when its name is <interface>-TxRx-<k>
// (rocketnet_xdp_queue_vector), else -1.

bool rocketnet_server_socket_interrupt_next_vector( FILE * interrupts, const char * interface_name, int * irq, int * queue );

// The pre-flight's file-reading conditions, each reading its /proc, /sys and
// /boot files under root ("" in production; a unit case's directory holds a
// fake tree with the same paths), so every arm is driven with no machine
// state. Each logs every unmet condition and returns false when one is
// unmet. interface_name is the device XDP attaches to.
//
// B1: the kernel command line (root/proc/cmdline, root/sys/devices/system/cpu/isolated).
bool rocketnet_server_socket_preflight_boot_line( const char * root );
// R4: the interface's IRQs (root/proc/interrupts,
// root/proc/irq/N/smp_affinity_list, root/sys/devices/system/cpu/isolated).
bool rocketnet_server_socket_preflight_irqs( const char * root, const char * interface_name, int num_queues, int num_os_cpus );
// R8: the real-time throttle (root/proc/sys/kernel/osrelease,
// root/proc/sys/kernel/sched_rt_runtime_us, root/boot/config-<release>).
bool rocketnet_server_socket_preflight_rt_throttle( const char * root );
// R2 on a VLAN: the filter reads the 802.1Q tag in the frame, so the parent
// NIC must not strip it on receive. Judges the parent's ETHTOOL_GFLAGS read:
// read_errno 0 and flags, or the errno the read failed with. An untagged
// server (vlan_id 0) passes; offload on, or a failed read, is unmet.
bool rocketnet_server_socket_preflight_vlan_tag( const char * parent_name, int vlan_id, int read_errno, uint32_t flags );
// After the attach: how many of the interface's queue vectors
// (<interface>-TxRx-<k>, k < num_queues) are not on the cpu xdp thread k pins
// to (root/proc/interrupts, root/proc/irq/N/smp_affinity_list). The first is
// described in first (irq, queue, affinity, wanted cpu). Reads only.
int rocketnet_server_socket_queue_irqs_off_worker( const char * root, const char * interface_name, int num_queues, int num_os_cpus, char * first, size_t first_bytes );

// The filter value configures the kernel prefilter: only packets carrying it
// reach the AF_XDP rings. It is the same value the protocol object checks, at the same epoch.
//
// create is VERIFY AND BIND only: the pre-flight above, then the library's
// own per-socket acts -- building and loading its BPF program, attaching
// it, AF_XDP binds, and raising the process RLIMIT_MEMLOCK to RLIM_INFINITY
// (which neither destroy nor a failed create restores). Machine provisioning
// (xdp-loader clearing, SMT, napi tuning, ethtool -L queue counts, isolcpus
// guidance) lives in scripts/rocketnet-provision, run deliberately by the
// operator; create never mutates host-wide machine configuration.

// Requested XDP component bytes (userspace queues, the parts sized from the
// server's configured max_clients, and UMEM), excluding kernel bookkeeping,
// thread stacks and allocator overhead; no privileged operations.
uint64_t rocketnet_server_socket_memory_required( int num_queues, int max_clients, bool low_bandwidth = false );

// max_clients is the server's configured client count: it sizes the receive
// view, the reply MAC table, the replay marks and the kernel replay map.
struct rocketnet_server_socket_t * rocketnet_server_socket_create( void * context, const char * server_address, const uint8_t * packet_filter, int max_clients, int num_xdp_threads = ROCKETNET_XDP_DEFAULT_THREADS, int num_os_cpus = 1, const char * second_server_address = NULL, int * create_status = NULL, bool low_bandwidth = false );

void rocketnet_server_socket_destroy( struct rocketnet_server_socket_t * server_socket );

// The replay high-water writer: the server socket is the only writer of the
// pinned server_xdp_replay_map. These calls are main thread only. Forget and
// mark append to the socket's pending buffer; a full buffer refuses the entry
// and the next commit adds the refusal to the commit failure count. Commit
// deletes every forget, then updates every mark, then resets the buffer,
// keeping every forget the kernel refused (anything but a missing key) to be
// tried first in the next commit, unless a mark of the same key applied in
// that commit superseded it: the entry is then the newer session's, and the
// stale forget is dropped (proofs/tla/RNXdpReplay.tla, RetryNeverDeletesNewerMark).
// A failed syscall adds to the commit failure
// count and logs one debug line naming the call, never a key. A mark the
// kernel refuses is kept too and applied again in the next commit, unless a
// newer mark of its key replaces it or a queued forget of its key drops it
// (MarkOwedUntilApplied). Until a new session's first mark (a zero) is
// applied, send_packets holds that session's keep-alives, so it is not
// greeted over an older session's entry (HoldGreetingUntilMarked). Forget and
// mark return false when the pending buffer is full, so the walk keeps its
// slot record and asks again.

bool rocketnet_server_socket_replay_forget( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * address );

// The transport accepted receive-view packet view_index for a connection:
// its source MAC becomes the reply MAC for its address (rocketnet_xdp_frame.h,
// the reply-MAC rule). Main thread only, while that view is current.

void rocketnet_server_socket_client_accepted( struct rocketnet_server_socket_t * server_socket, int view_index );

bool rocketnet_server_socket_replay_mark( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * address, uint32_t high_water );

void rocketnet_server_socket_replay_commit( struct rocketnet_server_socket_t * server_socket );

uint64_t rocketnet_server_socket_replay_commit_failures( struct rocketnet_server_socket_t * server_socket );

// the keep-alives send_packets held for a session whose first mark is not yet
// applied (HoldGreetingUntilMarked). Main thread, as the commit failures are.
uint64_t rocketnet_server_socket_replay_greetings_held( struct rocketnet_server_socket_t * server_socket );

// the pins the queues' xdp threads asked for and the system refused, summed
// over the queues: each thread pins once, at start, and counts each refusal
// (the cpu outside the set or not online, or the affinity call refused); a
// refused thread runs on its allowed cpus less core 0. Any thread may read it.
uint64_t rocketnet_server_socket_pin_refusals( struct rocketnet_server_socket_t * server_socket );

void rocketnet_server_socket_stop( struct rocketnet_server_socket_t * server_socket );
bool rocketnet_server_socket_stopped( struct rocketnet_server_socket_t * server_socket );

// The kernel prefilter's counters, summed across CPUs into an array of
// ROCKETNET_SERVER_XDP_NUM_COUNTERS values -- what the XDP program dropped
// and why, and what it redirected, before userspace ever saw a byte.

void rocketnet_server_socket_xdp_counters( struct rocketnet_server_socket_t * server_socket, uint64_t * counters );

// send packets (staged, one copy each way)

uint8_t * rocketnet_server_socket_start_packet( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * to, uint64_t * packet_id );

void rocketnet_server_socket_finish_packet( struct rocketnet_server_socket_t * server_socket, uint64_t packet_id, uint8_t * packet_data, int packet_bytes );

void rocketnet_server_socket_abort_packet( struct rocketnet_server_socket_t * server_socket, uint64_t packet_id, uint8_t * packet_data );

void rocketnet_server_socket_send_packets( struct rocketnet_server_socket_t * server_socket );

// the frames start_packet takes for any destination before the next flush:
// the fewest free slots of any queue's producer buffer, since a destination
// hashes to one queue. Main thread.
int rocketnet_server_socket_send_room( struct rocketnet_server_socket_t * server_socket );

// the per-queue room for the server's send reserve (rocketnet_driver.h
// send_queues, send_queue_of, send_room_queue): main, and fill threads during
// the fill phase; atomics only, no lock, no write
int rocketnet_server_socket_send_queues( struct rocketnet_server_socket_t * server_socket );
int rocketnet_server_socket_send_queue_of( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * to );
int rocketnet_server_socket_send_room_queue( struct rocketnet_server_socket_t * server_socket, int queue );

// true once every queue's producer buffer is empty, its worker has copied and
// recycled every buffer it was handed, and the TX ring's consumer has taken
// every descriptor the worker put on it; a queue whose worker reported a hard
// wakeup error, or a TX ring stalled during the stop, is given up on
// (rocketnet_xdp_send_queue_released). Main thread; a send mutex held by a
// worker reads as not idle.
bool rocketnet_server_socket_send_idle( struct rocketnet_server_socket_t * server_socket );

// the stop has begun: each queue's worker watches its TX ring for a stall
// from now on (rocketnet_xdp_send_stall_pass). Main thread.
void rocketnet_server_socket_begin_shutdown( struct rocketnet_server_socket_t * server_socket );

// receive packets (staged, one copy each way)

void rocketnet_server_socket_receive_packets( struct rocketnet_server_socket_t * server_socket );

// the driver's receive_drop_totals: the datagrams the stop left behind, counted
// once every worker has exited. Main thread.
void rocketnet_server_socket_receive_drop_totals( struct rocketnet_server_socket_t * server_socket, uint64_t * values );

#if ROCKETNET_DEV
// test_xdp's cases: they run the staging entry points without kernel resources
bool rocketnet_server_socket_test_buffer_exchange();
bool rocketnet_server_socket_test_inactive_flow();
bool rocketnet_server_socket_test_replay_marks();
bool rocketnet_server_socket_test_send_failures_without_mutex();
bool rocketnet_server_socket_test_send_idle_hard_error();
// the unit suite's case: dispatch is rocketnet_server_transport_io_receive_frames_dropped,
// replay_dispatch rocketnet_server_transport_io_replay_counts, and xdp the xdp
// operations table, as the transport's counter read uses them
typedef bool rocketnet_server_socket_test_frames_dropped_t( const struct rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                            uint64_t * dropped );
typedef bool rocketnet_server_socket_test_replay_counts_t( const struct rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                           uint64_t * commit_failed, uint64_t * greetings_held );
bool rocketnet_server_socket_test_receive_dropped( rocketnet_server_socket_test_frames_dropped_t * dispatch,
                                                   rocketnet_server_socket_test_replay_counts_t * replay_dispatch,
                                                   const struct rocketnet_server_transport_io_operations_t * xdp );
// the unit suite's case: each refusal of a queue's pin, driven through fake
// affinity calls, is counted once (rocketnet_server_socket_pin_refusals) and
// reaches ROCKETNET_COUNTER_XDP_PIN_REFUSALS through dispatch,
// rocketnet_server_transport_io_transport_counters given xdp the xdp table
typedef bool rocketnet_server_socket_test_transport_counters_t( const struct rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                                uint64_t * values );
bool rocketnet_server_socket_test_pin_refusals( rocketnet_server_socket_test_transport_counters_t * dispatch,
                                                const struct rocketnet_server_transport_io_operations_t * xdp );
bool rocketnet_server_socket_test_reply_mac_refreshed_at_finish();
bool rocketnet_server_socket_test_gateway_refresh();
bool rocketnet_server_socket_test_worker_stack();

// the receive handoff on a one-queue fixture with no kernel resources
// (sdk/rocketnet_receive_handoff.h): the receive delivery check, and the
// steps the trace check's walk takes (tests/tla_trace_receive_handoff_xdp.cpp)
bool rocketnet_server_socket_test_receive_delivery();
bool rocketnet_server_socket_test_stop_counts( const struct rocketnet_server_transport_io_operations_t * xdp );
bool rocketnet_server_socket_test_receive_budget_spent();
bool rocketnet_server_socket_test_receive_budget_exact();
struct rocketnet_server_socket_test_receive_t;
struct rocketnet_server_socket_test_receive_state_t
{
    int worker;
    int main;
    int tail;
    int free;
    uint32_t committed[3];
    uint32_t main_cursor;
    uint32_t main_limit;
    uint32_t tail_cursor;
    uint32_t tail_end;
    uint32_t count[3];  // each buffer's num_packets
    uint32_t first[3];  // the id of each buffer's first datagram, 0 when it holds none
    bool consecutive;   // every buffer's ids run on from its first
    int capacity;       // the per-update budget of a call that cuts none
};
struct rocketnet_server_socket_test_receive_t * rocketnet_server_socket_test_receive_open();
void rocketnet_server_socket_test_receive_close( struct rocketnet_server_socket_test_receive_t * fixture );
bool rocketnet_server_socket_test_receive_bank( struct rocketnet_server_socket_test_receive_t * fixture, uint32_t first, int count );
bool rocketnet_server_socket_test_receive_end_pass( struct rocketnet_server_socket_test_receive_t * fixture );
int rocketnet_server_socket_test_receive_call( struct rocketnet_server_socket_test_receive_t * fixture, int budget, bool busy, uint32_t * first );
void rocketnet_server_socket_test_receive_state( struct rocketnet_server_socket_test_receive_t * fixture,
                                                 struct rocketnet_server_socket_test_receive_state_t * state );
#endif // #if ROCKETNET_DEV

struct rocketnet_server_socket_process_packets_t * rocketnet_server_socket_process_packets( struct rocketnet_server_socket_t * server_socket );

#endif // ROCKETNET_SDK_ROCKETNET_SERVER_SOCKET_H
