#include <new>
/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.  
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_internal.h"

#if ROCKETNET_XDP

// Finish one AF_XDP RX pass after peeking num_packets descriptors and
// consuming num_consumed of them while the staging buffer had room: cancel the
// peeked descriptors not consumed before releasing num_consumed (modelled in
// proofs/tla/RNXdpReceiveRing.tla, Finish).
void rocketnet_xdp_receive_ring_finish( uint32_t num_packets, uint32_t num_consumed,
                                        void ( *cancel )( void * ring, uint32_t count ),
                                        void ( *release )( void * ring, uint32_t count ),
                                        void * ring )
{
    rocketnet_assert( num_consumed <= num_packets );
    if ( num_consumed < num_packets )
    {
        cancel( ring, num_packets - num_consumed );
    }
    release( ring, num_consumed );
}

#include "rocketnet_server_socket.h"
#include "rocketnet_constants.h"
#include "rocketnet_platform.h"
#include "rocketnet_wire.h"
#include "rocketnet_xdp_frame.h"
#include "rocketnet_driver.h"
#include "rocketnet_receive_prefilter.h"
#include "rocketnet_hash.h"

#include <ifaddrs.h>
#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "rocketnet_xdp_compat.h"
#include <sys/resource.h>
#include <stdlib.h>
#include <arpa/inet.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <net/if.h>
#include <linux/if_link.h>
#include <linux/if_ether.h>
#include <linux/if_xdp.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>
#include <linux/ethtool.h>
#include <linux/sockios.h>
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <unistd.h>

#include <rocketnet_server_xdp.h>
#include "rocketnet_pending_frames.h"
#include "rocketnet_xdp_limits.h"
#include "rocketnet_xdp_replay_marks.h"
#include "rocketnet_xdp_replay_sink.h"
#include "rocketnet_memory.h"
#include "rocketnet_xdp_free_list.h"
#include "rocketnet_receive_handoff.h"
#include "rocketnet_read_write.h"
#if ROCKETNET_DEV
#include "rocketnet_receive_delivery_check.h"
#endif // #if ROCKETNET_DEV
#include "rocketnet_xdp_receive_pass.h"
#include "rocketnet_xdp_socket_config.h"
#include "rocketnet_gateway_netlink.h"
#include "rocketnet_replay.h"

#include <memory.h>
#include <stdlib.h>
#include <stdio.h>
#include <atomic>

// the kernel prefilter drops nothing the session replay window would accept
// the trace check's plants (tests/tla_trace_xdp_*.cpp) change the XDP code they
// name, and only the trace check's plant binaries (ROCKETNET_TLA_PLANT) may
// build them: a library build refuses every one
// the xdp-replay trace check's replay window of 2 is the trace targets' alone
// (CMakeLists.txt rocketnet_tla_trace_target): the library build refuses it
#if defined( ROCKETNET_TLA_XDP_REPLAY_WINDOW ) && !defined( ROCKETNET_TLA_PLANT )
#error "ROCKETNET_TLA_XDP_REPLAY_WINDOW is defined outside the trace check's targets"
#endif

#if !defined( ROCKETNET_TLA_PLANT ) && ( defined( ROCKETNET_XDP_RECEIVE_RING_PLANT ) || defined( ROCKETNET_XDP_REPLAY_PLANT ) || defined( ROCKETNET_XDP_REPLAY_MARKS_PLANT ) || defined( ROCKETNET_XDP_REPLY_MACS_PLANT ) || defined( ROCKETNET_XDP_GATEWAY_REFRESH_PLANT ) || defined( ROCKETNET_XDP_RECEIVE_HANDOFF_PLANT ) )
#error "an XDP trace plant is defined outside the trace check's plant binaries"
#endif

// the library's own build defines no trace window; a trace plant binary,
// which compiles this file with the xdp-replay trace check's window of 2
// (ROCKETNET_TLA_XDP_REPLAY_WINDOW, CMakeLists.txt), is not the library
#if !defined( ROCKETNET_TLA_XDP_REPLAY_WINDOW )
static_assert( ROCKETNET_XDP_REPLAY_WINDOW == ROCKETNET_REPLAY_WINDOW_BITS, "the kernel replay window is the userspace replay window" );
#endif // #if !defined( ROCKETNET_TLA_XDP_REPLAY_WINDOW )

// XDP umem frame size must match libxdp expectation
static_assert( ROCKETNET_XDP_FRAME_SIZE == 4096, "ROCKETNET_XDP_FRAME_SIZE must be 4096" );

struct alignas( 64 ) rocketnet_server_socket_send_packet_info_t
{
    rocketnet_address_t to;
    size_t packet_bytes;
    uint8_t destination_mac[ETH_ALEN];  // chosen at start by the reply-MAC rule
    bool mac_learned;                   // destination_mac is the client's learned MAC
};

// IMPORTANT: The 4096 byte padding walls in these structs are load-bearing. Each field
// between walls is touched by a different thread, and without the walls those fields
// would share cache lines and false sharing would destroy multithreaded send and
// receive performance. Nothing goes wrong if you remove them -- it just gets slow.
// Do not remove them.

// Low bandwidth divides every queue depth by four. Keep the 4096-byte
// frame, the full wire ceiling and the BPF program identical. The fill ring
// still holds two complete RX batches, including the kernel's cached batch.
struct rocketnet_xdp_geometry_t
{
    int tx, rx, send_frames, fill_frames;
    constexpr int fill_ring() const { return 2 * fill_frames; }
    constexpr int umem_bytes() const { return ( send_frames + fill_frames ) * ROCKETNET_XDP_FRAME_SIZE; }
};

static constexpr rocketnet_xdp_geometry_t rocketnet_xdp_geometry( bool low_bandwidth )
{
    const int divisor = low_bandwidth ? 4 : 1;
    return { ROCKETNET_XDP_SEND_QUEUE_SIZE / divisor, ROCKETNET_XDP_RECV_QUEUE_SIZE / divisor,
             ROCKETNET_XDP_NUM_FRAMES / 2 / divisor, ROCKETNET_XDP_FILL_FRAMES / divisor };
}

static_assert( rocketnet_xdp_geometry( true ).tx == 4096 && rocketnet_xdp_geometry( true ).rx == 8192 &&
                   rocketnet_xdp_geometry( true ).fill_frames == 8192 && rocketnet_xdp_geometry( true ).send_frames == 16384,
               "low bandwidth keeps power-of-two rings and two receives per transmit" );

uint64_t rocketnet_xdp_ring_bytes( bool low_bandwidth )
{
    const auto geometry = rocketnet_xdp_geometry( low_bandwidth );
    return (uint64_t) ( geometry.rx + geometry.tx ) * sizeof( struct xdp_desc );
}

using rocketnet_xdp_packet_t = uint8_t[ROCKETNET_XDP_FRAME_SIZE];

struct rocketnet_server_socket_send_buffer_t
{
    uint8_t padding_0[4096];

    std::atomic<uint64_t> num_packets{ 0 };

    uint8_t padding_1[4096];

    int packet_start_index;

    uint8_t padding_2[4096];

    rocketnet_server_socket_send_packet_info_t packet_info[ROCKETNET_XDP_SEND_QUEUE_SIZE];

    uint8_t padding_3[4096];

    alignas( 16 ) rocketnet_xdp_packet_t * packet_data;

    uint8_t padding_4[4096 - sizeof( rocketnet_xdp_packet_t * )];
};

struct rocketnet_server_socket_receive_buffer_t
{
    uint8_t padding_0[4096];

    uint8_t padding_1[4096];

    uint32_t num_packets = 0;
    uint8_t eth[ROCKETNET_XDP_RECV_QUEUE_SIZE][ETH_ALEN];
    rocketnet_address_t from[ROCKETNET_XDP_RECV_QUEUE_SIZE];
    size_t packet_bytes[ROCKETNET_XDP_RECV_QUEUE_SIZE];
    rocketnet_xdp_packet_t * packet_data;

    uint8_t padding_2[4096 - sizeof( rocketnet_xdp_packet_t * )];
};

// Preallocated staging ownership. All methods are called with the matching
// handoff mutex held; they exchange indices only, never packet bytes. The
// producer is exclusive, ready buffers wait in FIFO order, and a claimed
// buffer remains owned by its consumer until recycle().
// proofs/tla/RNBankFifoLayout.tla Init (the constructor's loop), Publish (publish), Take (claim) and
// Release (recycle); MCRNBankFifoLayoutLoopFour.cfg checks them at N = 4.
template <int N> struct rocketnet_xdp_buffer_exchange_t
{
    static_assert( N >= 3, "producer, consumer and spare XDP buffers" );
    int producer = 0;
    int free_index[(size_t) N] = {};
    int free_head = 0;
    int free_count = N - 1;
    int ready_index[(size_t) N] = {};
    int ready_head = 0;
    int ready_count = 0;

    rocketnet_xdp_buffer_exchange_t()
    {
        for ( int i = 1; i < N; ++i )
        {
            free_index[i - 1] = i;
        }
    }

    bool publish()
    {
        if ( free_count == 0 )
        {
            return false;
        }
        const int old = producer;
        producer = free_index[free_head];
        free_head = ( free_head + 1 ) % N;
        --free_count;
        ready_index[( ready_head + ready_count ) % N] = old;
        ++ready_count;
        return true;
    }

    int claim()
    {
        if ( ready_count == 0 )
        {
            return -1;
        }
        const int index = ready_index[ready_head];
        ready_head = ( ready_head + 1 ) % N;
        --ready_count;
        return index;
    }

    void recycle( int index )
    {
        rocketnet_assert( index >= 0 && index < N && free_count < N - 1 ); // the producer holds one
        free_index[( free_head + free_count ) % N] = index;
        ++free_count;
    }
};

struct rocketnet_server_xdp_socket_t
{
    uint8_t padding_0[4096];

    int queue;
    int num_os_cpus;
    rocketnet_xdp_geometry_t geometry;

    uint8_t padding_1[4096 - sizeof( rocketnet_xdp_geometry_t )];

    void * buffer;
    struct xsk_umem * umem;
    struct xsk_ring_cons receive_queue;
    struct xsk_ring_prod send_queue;
    struct xsk_ring_cons complete_queue;
    struct xsk_ring_prod fill_queue;
    struct xsk_socket * xsk;
    bool zero_copy;
    uint64_t ring_bytes;                        // the four rings' descriptors, in the direct allocation count while xsk and umem live

    uint8_t padding_2[4096];

    std::atomic<bool> quit{ 0 };
    std::atomic<bool> stopped{ false };

    // pins this queue's xdp thread asked for and the system refused
    // (xdp_thread_pin): written once, by that thread, when it starts; read
    // by the main thread (rocketnet_server_socket_pin_refusals)
    std::atomic<uint64_t> pin_refusals{ 0 };

    // its pin refused and the fallback off core 0 failed too, so the thread
    // runs on a mask that holds core 0 (xdp_thread_pin; like every thread
    // whose pin was refused, it asks for no real-time scheduling,
    // xdp_thread_place): written once, by that thread, when it starts
    std::atomic<bool> left_on_core_zero{ false };

    uint8_t padding_4[4096];

    // frames the receive loop dropped, by reason (rocketnet_xdp_frame_receive);
    // written only by this queue's xdp thread, which publishes their sum in
    // receive_dropped after each receive pass for main to read
    struct rocketnet_xdp_receive_drops_t receive_drops;
    std::atomic<uint64_t> receive_dropped{ 0 };

    // frames the kernel dropped on this queue's socket before the worker saw
    // them (rocketnet_xdp_socket_dropped): its total since bind, which only
    // this queue's xdp thread reads and stores, every
    // ROCKETNET_XDP_STATISTICS_PASSES passes and on its final pass
    std::atomic<uint64_t> kernel_dropped{ 0 };

    // frames the flush did not send because the codec refused to build them
    // (a destination of the family this server does not serve) or the frame
    // is larger than the interface MTU allows; written by
    // this queue's xdp thread outside the handoff lock
    std::atomic<uint64_t> send_refused_build{ 0 };

    // staged packets the flush did not copy because their length is 0 or
    // past ROCKETNET_RECEIVE_CEILING (rocketnet_xdp_send_copy); written by
    // this queue's xdp thread outside the handoff lock
    std::atomic<uint64_t> send_refused_length{ 0 };

    // staged packets the start path refused because the queue was full
    // (rocketnet_xdp_send_claim); written by the
    // fill threads, read by this queue's xdp thread at flush time
    std::atomic<uint64_t> send_refused_overflow{ 0 };

    // the overflow count this queue's xdp thread already warned about; only
    // that thread writes it
    uint64_t send_refused_overflow_warned{ 0 };

    // hard TX wakeup (sendto) failures this queue's worker saw, and the errno
    // of the last one, cleared by the next wakeup that succeeds. While it is
    // set the TX ring cannot drain, so the stop drain gives up on this queue
    // (rocketnet_server_socket_send_idle).
    std::atomic<uint64_t> send_wakeup_failures{ 0 };
    std::atomic<int> send_hard_error{ 0 };

    // the stop drain's view of the worker's TX side: draining is set by
    // begin_shutdown; pending while the worker holds frames the TX ring's
    // consumer has not taken (set under send_mutex when it recycles a
    // buffer, so send_idle never reads an idle handoff with a stale false);
    // stalled once the ring stopped draining during the stop
    // (rocketnet_xdp_send_stall_pass), when the stop drain gives up on it
    std::atomic<bool> send_draining{ false };
    std::atomic<bool> send_pending{ false };
    std::atomic<bool> send_stalled{ false };

    uint8_t padding_5[4096];

    rocketnet_xdp_buffer_exchange_t<ROCKETNET_XDP_NUM_BUFFERS> send_handoff;

    // the receive handoff over receive_buffer (sdk/rocketnet_receive_handoff.h,
    // proofs/tla/RNReceiveHandoff.tla): the roles and committed counts under
    // receive_mutex, main's cursors main's alone; the worker's own index,
    // worker, and its committed count only the worker changes
    struct rocketnet_receive_handoff_t receive_handoff = rocketnet_receive_handoff_initial();

    // send_handoff.ready_count as of the last change, stored under send_mutex
    // by the publish (main) and the claim (this queue's xdp thread). The xdp
    // thread reads it outside the lock and takes send_mutex to claim only
    // when a buffer is ready, so its busy-poll pass does not hold the lock
    // main needs to publish (rocketnet_xdp_handoff_lock)
    std::atomic<int> send_ready{ 0 };

    // a publish main puts off because the lock stayed held through every
    // try (rocketnet_xdp_handoff_lock) leaves the producer staged for the
    // next call, and a receive call that finds the receive lock held reads
    // only what it already holds; nothing counts either

    uint8_t padding_6[4096];

    rocketnet_platform_thread_t * xdp_thread;

    rocketnet_platform_mutex_t send_mutex;
    rocketnet_platform_mutex_t receive_mutex;

    int num_free_send_frames;
    uint64_t send_frames[ROCKETNET_XDP_NUM_FRAMES / 2];
    std::atomic<int> send_flow_index{ -1 };

    // the producer buffers this queue has published: main adds one at each
    // publish, before it stores the new send_flow_index (release). A packet
    // id is ( turn * geometry.tx + slot ) * queues + queue
    // (rocketnet_xdp_send_packet_id), so a fill shares no counter with the
    // fills of other queues. It starts at 1, so no started packet's id is 0,
    // the ack window's empty mark (rocketnet_window_ack.cpp)
    std::atomic<uint64_t> send_turn{ 1 };

    uint8_t server_ethernet_address[ETH_ALEN];
    uint16_t vlan_id;                       // 0 untagged, else the 802.1Q VLAN ID every frame is built with (rocketnet_xdp_frame_build_vlan)
    int link_mtu;                           // the interface MTU read at create, 0 when unknown (rocketnet_xdp_frame_fits_mtu)
    rocketnet_address_t server_address;     // the public address and port (host-order port): its family is the family this socket serves
    int serves_both;                        // 1: ipv4_address and ipv6_address are both live
    rocketnet_address_t ipv4_address;
    rocketnet_address_t ipv6_address;

    struct rocketnet_server_socket_receive_buffer_t receive_buffer[ROCKETNET_XDP_NUM_BUFFERS];

    struct rocketnet_server_socket_send_buffer_t send_buffer[ROCKETNET_XDP_NUM_BUFFERS];

    // the xdp thread's receive frames: those a pass hands back to the fill
    // queue, and those a full fill reservation still holds. Only that thread
    // touches them; they live here, not on its stack, so it fits a 128 KiB
    // thread stack (musl's default)
    uint64_t receive_frames[ROCKETNET_XDP_RECV_QUEUE_SIZE];
    rocketnet_pending_frames_t<ROCKETNET_XDP_RECV_QUEUE_SIZE> pending_return;

    uint8_t padding_7[4096];
};

// One allocation for the queue headers and their staging banks. Keep the
// metadata at its maximum size and carve only the packet storage by depth.
// The plan, preflight, live bind and offline fixtures use this same layout.
static constexpr uint64_t rocketnet_xdp_queue_bytes( bool low_bandwidth )
{
    const auto geometry = rocketnet_xdp_geometry( low_bandwidth );
    return sizeof( rocketnet_server_xdp_socket_t ) +
           (uint64_t) ROCKETNET_XDP_NUM_BUFFERS * (uint64_t) ( geometry.tx + geometry.rx ) * sizeof( rocketnet_xdp_packet_t );
}

static rocketnet_server_xdp_socket_t * rocketnet_xdp_allocate_queues( void * context, int queues, bool low_bandwidth = false )
{
    if ( queues < 1 || queues > ROCKETNET_XDP_MAX_QUEUES || rocketnet_xdp_queue_bytes( low_bandwidth ) > SIZE_MAX / (size_t) queues )
    {
        return NULL;
    }
    auto * sockets = (rocketnet_server_xdp_socket_t *) rocketnet_malloc( context, (size_t) queues * (size_t) rocketnet_xdp_queue_bytes( low_bandwidth ) );
    if ( !sockets )
    {
        return NULL;
    }
    const auto geometry = rocketnet_xdp_geometry( low_bandwidth );
    auto * packets = reinterpret_cast<rocketnet_xdp_packet_t *>( sockets + queues );
    for ( int q = 0; q < queues; ++q )
    {
        auto * socket = new ( &sockets[q] ) rocketnet_server_xdp_socket_t();
        socket->geometry = geometry;
        for ( int i = 0; i < ROCKETNET_XDP_NUM_BUFFERS; ++i )
        {
            socket->send_buffer[i].packet_data = packets;
            packets += geometry.tx;
            socket->receive_buffer[i].packet_data = packets;
            packets += geometry.rx;
        }
    }
    return sockets;
}

struct rocketnet_server_socket_t
{
    void * context;
    int state;
    rocketnet_address_t public_address;

    uint8_t server_ethernet_address[ETH_ALEN];
    uint16_t vlan_id;                       // 0 untagged, else the VLAN ID of the VLAN device that owns the address (rocketnet_server_socket_xdp_device)
    int link_mtu;
    uint8_t gateway_ethernet_address[ETH_ALEN];
    bool gateway_known;

    // the reply-MAC rule (rocketnet_xdp_frame.h): learned from the source MAC
    // of each packet the transport accepts for a connection (client_accepted),
    // written on the main thread while the transport processes a receive
    // view, read by start_packet; fill threads only read it, and they are
    // joined before each receive
    struct rocketnet_xdp_reply_macs_t reply_macs;
    uint8_t ( *process_eth )[ETH_ALEN];     // the source MAC of each process view entry, process_packets.capacity of them

    // the one allocation the client-scaled parts are carved from, sized at
    // create from the server's configured max_clients
    // (rocketnet_server_socket_sized_create): the replay marks and their
    // commit scratch, the reply MAC entries, the process view and process_eth
    void * sized_storage;
    int max_clients;
    int xdp_interface_index;                // the device the program and sockets attach to: interface_index, or a VLAN device's parent (here, in max_clients' padding)
    bool * replay_forget_failed;           // the commit's per-forget and per-mark outcomes, replay_marks->capacity each
    bool * replay_mark_applied;

    // the gateway refresh (rocketnet_xdp_frame.h GATEWAY REFRESH): main
    // thread only, in the receive call. resolve is rtnetlink unless a test
    // replaces it; failing holds, per family, whether the last resolve failed,
    // so a failing resolve warns once rather than every period. address is
    // each family's gateway IP the last route dump found, and known says
    // whether that dump found one (rocketnet_gateway_netlink_refresh)
    struct rocketnet_xdp_gateway_refresh_t gateway_refresh;
    rocketnet_xdp_gateway_resolve_t gateway_resolve;
    void * gateway_resolve_context;
    bool gateway_resolve_failing[2];
    uint8_t gateway_address[2][16];
    bool gateway_address_known[2];
    char interface_name[IF_NAMESIZE];

    int interface_index;                // the interface that owns the address: routes, neighbours, the gateway refresh
                                        // (xdp_interface_index, beside max_clients, is the device the program attaches to)
    struct bpf_object * program_object;  // opened from the embedded server_xdp.o; libxdp does not own it, so destroy closes it after the program
    rocketnet_xdp_program_t * program;
    bool attached_native;
    char pin_root[160];                 // this INSTANCE's own bpffs directory, named by a random token with its identity metadata encoded: created by this create, adopted never
    bool pin_root_created;              // set only when this instance's mkdir succeeded -- destroy removes nothing it did not make
    int num_pinned;                     // the pin paths recorded BY CONSTRUCTION at mkdir (their names are deterministic) -- destroy unlinks exactly these
    char pinned_paths[4][200];
    int config_map_fd = -1;             // -1 until bpf_obj_get returns a descriptor: 0 is a valid one
    int socket_map_fd = -1;
    int stats_map_fd = -1;
    int replay_map_fd = -1;
    struct rocketnet_xdp_replay_marks_t * replay_marks;     // pending forgets and marks, in sized_storage
    uint64_t replay_commit_failures;
    bool replay_zero_mark_refused;                          // a zero mark the buffer refused since the last commit
    bool replay_hold_all_greetings;                         // the last commit had one: hold every keep-alive
    uint64_t replay_greetings_held;                         // keep-alives held for a mark not yet applied

    int num_queues;
    int receive_start_queue; // the next receive_packets call starts at this queue

    // main's: what the workers received that main never took
    // (rocketnet_server_socket_count_stopped), counted once every worker has exited
    bool stop_counted;
    uint64_t receive_dropped_stopped;
    rocketnet_server_xdp_socket_t * socket;

    rocketnet_server_socket_process_packets_t process_packets;

    // the per-cpu stats map read buffer (rocketnet_xdp_stats_cpus_fit), inside
    // the create-time allocation; written only by rocketnet_server_socket_xdp_counters
    struct rocketnet_server_xdp_stats_t stats_values[ROCKETNET_XDP_STATS_MAX_CPUS];
    int stats_num_cpus;                                         // libbpf_num_possible_cpus, read once at create
    uint64_t stats_last[ROCKETNET_SERVER_XDP_NUM_COUNTERS];   // the last good read (rocketnet_xdp_stats_publish)
    bool stats_failing;                                         // the last read failed; logged once per run

    int serves_both;
    rocketnet_address_t ipv4_address;
    rocketnet_address_t ipv6_address;
};

void rocketnet_server_socket_destroy( rocketnet_server_socket_t * server );
static void rocketnet_server_socket_abort_create( rocketnet_server_socket_t * server )
{
    rocketnet_server_socket_stop( server );
    while ( !rocketnet_server_socket_stopped( server ) )
    {
        rocketnet_platform_sleep( ROCKETNET_TIME_MS( 1 ) );
    }
    rocketnet_server_socket_destroy( server );
}

static bool get_interface_mac_address( const char * interface_name, uint8_t * mac_address )
{
    char path[256];
    const int path_length = snprintf( path, sizeof( path ), "/sys/class/net/%s/address", interface_name );
    if ( path_length < 0 || (size_t) path_length >= sizeof( path ) )
    {
        return false;
    }

    FILE * file = fopen( path, "r" );
    if ( !file )
    {
        return false;
    }

    char mac_address_string[64];

    if ( fgets( mac_address_string, sizeof( mac_address_string ), file ) == NULL )
    {
        fclose( file );
        rocketnet_error( "could not parse mac address of network interface %s from %s (xx:xx:xx:xx:xx:xx)", interface_name, path );
        return false;
    }

    fclose( file );

    // the same strict parse the override uses, so a short or empty line refuses

    if ( !rocketnet_xdp_parse_mac_address( mac_address_string, mac_address ) )
    {
        rocketnet_error( "could not parse mac address of network interface %s from %s (xx:xx:xx:xx:xx:xx)", interface_name, path );
        return false;
    }

    static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
    if ( memcmp( mac_address, zero_mac, 6 ) == 0 )
    {
        rocketnet_error( "mac address of network interface %s is all-zero in %s", interface_name, path );
        return false;
    }

    return true;
}

// the interface MTU from sysfs, or 0 when it cannot be read: a frame is
// then sent whatever its size, as before the MTU was read

static int get_interface_mtu( const char * interface_name )
{
    char path[256];
    const int path_length = snprintf( path, sizeof( path ), "/sys/class/net/%s/mtu", interface_name );
    if ( path_length < 0 || (size_t) path_length >= sizeof( path ) )
    {
        return 0;
    }

    FILE * file = fopen( path, "r" );
    if ( !file )
    {
        return 0;
    }

    int mtu = 0;
    if ( fscanf( file, "%d", &mtu ) != 1 || mtu < 0 )
    {
        mtu = 0;
    }

    fclose( file );

    return mtu;
}

// the gateway's link-layer address for one family on this interface, through
// rtnetlink (sdk/rocketnet_gateway_netlink.h): the default route's next hop
// on the interface, then that next hop's neighbour entry. No default route
// on the interface returns true with *found_route false, the one case the
// server starts without a gateway; a gateway with no usable neighbour entry
// carrying a link-layer address refuses, and nothing resolves it. Each
// failure is logged; the periodic refresh resolves through
// rocketnet_server_socket_resolve_gateway instead.

static bool get_gateway_mac_address_netlink( const char * interface_name, int interface_index, int address_type, uint8_t * mac_address, bool * found_route,
                                             uint8_t * gateway_address, bool * gateway_address_known )
{
    *found_route = false;

    const bool ipv6 = address_type == ROCKETNET_ADDRESS_IPV6;
    const int family = ipv6 ? AF_INET6 : AF_INET;
    const char * family_name = ipv6 ? "ipv6" : "ipv4";

    int error = 0;
    const int result = rocketnet_gateway_netlink_discover( family, interface_index, gateway_address, gateway_address_known, mac_address, &error );
    if ( result == ROCKETNET_GATEWAY_NETLINK_DONE )
    {
        if ( !*gateway_address_known )
        {
            return true;
        }

        char gateway_ip_string[INET6_ADDRSTRLEN];
        if ( !inet_ntop( family, gateway_address, gateway_ip_string, sizeof( gateway_ip_string ) ) )
        {
            strcpy( gateway_ip_string, "?" );
        }
        rocketnet_error( "%s gateway discovery: no neighbor entry with a link-layer address for %s on %s: the server does not resolve it. send the gateway one packet (ping -c 1 -I %s %s, which a link-local ipv6 gateway needs) and start again, check it with `ip neigh show %s dev %s`, or set ROCKETNET_GATEWAY_ETHERNET_ADDRESS to its MAC",
                         family_name, gateway_ip_string, interface_name, interface_name, gateway_ip_string, gateway_ip_string, interface_name );
        return false;
    }

    if ( result != ROCKETNET_GATEWAY_NETLINK_FOUND )
    {
        if ( *gateway_address_known )
        {
            char gateway_ip_string[INET6_ADDRSTRLEN];
            if ( !inet_ntop( family, gateway_address, gateway_ip_string, sizeof( gateway_ip_string ) ) )
            {
                strcpy( gateway_ip_string, "?" );
            }
            rocketnet_error( "%s gateway discovery: neighbor query for %s on %s failed: %s (%s)", family_name, gateway_ip_string, interface_name,
                             rocketnet_gateway_netlink_result_name( result ), rocketnet_platform_socket_error_text( error ).text );
        }
        else
        {
            rocketnet_error( "%s gateway discovery: route query on %s failed: %s (%s)", family_name, interface_name,
                             rocketnet_gateway_netlink_result_name( result ), rocketnet_platform_socket_error_text( error ).text );
        }
        return false;
    }

    *found_route = true;

    return true;
}

// false refuses create (a malformed, zero or multicast MAC, or a discovery
// that could not complete). true with *found false: this interface has no
// default route for the server's family, the one case the server starts
// without a gateway. address_type picks the family discovery asks
// rtnetlink about.

static bool get_gateway_mac_address( const char * interface_name, int interface_index, int address_type, uint8_t * mac_address, bool * found,
                                     uint8_t * gateway_address, bool * gateway_address_known )
{
    memset( mac_address, 0, 6 );
    *found = false;
    *gateway_address_known = false;

    // a parameter override under the loud-override law: not a config
    // table field (it overrides a discovered value, not a declared one),
    // but it reads through the platform wrapper, logs what it displaces
    // (the address discovery it preempts), and STRICT-PARSES like every
    // other env value -- a malformed MAC refuses loudly rather than
    // silently becoming 00:00:00:00:00:00 through strtol

    // a value too long for the buffer is set, and refused below as no mac address

    char gateway_ethernet_address_env[64];
    const int gateway_ethernet_address_found = rocketnet_platform_getenv( "ROCKETNET_GATEWAY_ETHERNET_ADDRESS", gateway_ethernet_address_env, sizeof( gateway_ethernet_address_env ) );
    if ( gateway_ethernet_address_found < 0 || ( gateway_ethernet_address_found > 0 && gateway_ethernet_address_env[0] != '\0' ) )
    {
        // the same strict parse the sysfs read uses

        if ( gateway_ethernet_address_found <= 0 || !rocketnet_xdp_parse_mac_address( gateway_ethernet_address_env, mac_address ) )
        {
            rocketnet_error( "could not parse ROCKETNET_GATEWAY_ETHERNET_ADDRESS=\"%s\" as a mac address (xx:xx:xx:xx:xx:xx)", gateway_ethernet_address_env );
            return false;
        }

        rocketnet_info( "server config override ROCKETNET_GATEWAY_ETHERNET_ADDRESS=%s (displaces gateway discovery)", gateway_ethernet_address_env );
    }
    else
    {
        bool found_route = false;
        if ( !get_gateway_mac_address_netlink( interface_name, interface_index, address_type, mac_address, &found_route, gateway_address, gateway_address_known ) )
        {
            return false;
        }
        if ( !found_route )
        {
            return true;
        }
    }

    static const uint8_t zero_mac[6] = { 0, 0, 0, 0, 0, 0 };
    if ( ( mac_address[0] & 1 ) || memcmp( mac_address, zero_mac, 6 ) == 0 )
    {
        rocketnet_error( "gateway mac address %02x:%02x:%02x:%02x:%02x:%02x is zero or multicast",
                         mac_address[0], mac_address[1], mac_address[2], mac_address[3], mac_address[4], mac_address[5] );
        return false;
    }

    *found = true;

    return true;
}

#define INVALID_FRAME UINT64_MAX

// proofs/tla/RNXdpGatewayRefresh.tla Resolve: rtnetlink, quiet, on the main
// update thread: the default route, then its gateway's neighbour entry, every
// period (rocketnet_gateway_netlink_refresh), so a change of the gateway's IP
// address is followed. No default route resolves with *found false. A
// failure warns once per failing streak, and the table keeps the gateway it
// has.

static bool rocketnet_server_socket_resolve_gateway( void * context, int address_type, uint8_t * mac, bool * found )
{
    rocketnet_server_socket_t * server_socket = (rocketnet_server_socket_t *) context;
    const int family_index = ( address_type == ROCKETNET_ADDRESS_IPV6 ) ? 1 : 0;

    int error = 0;
    const int result = rocketnet_gateway_netlink_refresh( family_index ? AF_INET6 : AF_INET, server_socket->interface_index,
                                                          server_socket->gateway_address[family_index], &server_socket->gateway_address_known[family_index],
                                                          mac, &error );
    *found = result == ROCKETNET_GATEWAY_NETLINK_FOUND;
    const bool resolved = *found || ( result == ROCKETNET_GATEWAY_NETLINK_DONE && !server_socket->gateway_address_known[family_index] );
    if ( !resolved && !server_socket->gateway_resolve_failing[family_index] )
    {
        rocketnet_warn( "%s gateway refresh on %s failed: replies keep the gateway mac address they have",
                        family_index ? "ipv6" : "ipv4", server_socket->interface_name );
    }
    server_socket->gateway_resolve_failing[family_index] = !resolved;
    return resolved;
}

// proofs/tla/RNXdpGatewayRefresh.tla Refresh, Resolve and WriteLow: main
// thread, from the receive call (fills joined); now is the platform monotonic
// clock (rocketnet_platform_time), an argument so a unit case drives it. One
// line logged for each gateway MAC that changed.

static void rocketnet_server_socket_refresh_gateway( struct rocketnet_server_socket_t * server_socket, rocketnet_time_t now )
{
    struct rocketnet_xdp_gateway_change_t changes[2];
    const int num_changes = rocketnet_xdp_gateway_refresh( &server_socket->gateway_refresh, &server_socket->reply_macs, now,
                                                           server_socket->gateway_resolve, server_socket->gateway_resolve_context, changes );
    for ( int i = 0; i < num_changes; ++i )
    {
        const struct rocketnet_xdp_gateway_change_t * change = &changes[i];
        const char * family_name = change->address_type == ROCKETNET_ADDRESS_IPV6 ? "ipv6" : "ipv4";
        if ( change->was_known )
        {
            rocketnet_info( "%s gateway ethernet address changed from %02x.%02x.%02x.%02x.%02x.%02x to %02x.%02x.%02x.%02x.%02x.%02x on %s",
                            family_name,
                            change->was[0], change->was[1], change->was[2], change->was[3], change->was[4], change->was[5],
                            change->mac[0], change->mac[1], change->mac[2], change->mac[3], change->mac[4], change->mac[5],
                            server_socket->interface_name );
        }
        else
        {
            rocketnet_info( "%s gateway ethernet address is now %02x.%02x.%02x.%02x.%02x.%02x on %s",
                            family_name,
                            change->mac[0], change->mac[1], change->mac[2], change->mac[3], change->mac[4], change->mac[5],
                            server_socket->interface_name );
        }
    }
}

// the queue's xdp thread publishes its receive drops, every reason summed,
// after each receive pass: rocketnet_server_socket_receive_dropped reads them
static void rocketnet_server_socket_publish_receive_dropped( rocketnet_server_xdp_socket_t * socket )
{
    socket->receive_dropped.store( rocketnet_xdp_receive_drops_total( &socket->receive_drops ), std::memory_order_relaxed );
}

// the queue's xdp thread publishes the frames the kernel dropped on its
// socket, from an XDP_STATISTICS answer of bytes bytes: the socket's total, so
// a later answer replaces this one and nothing is counted twice
static void rocketnet_server_socket_publish_kernel_dropped( rocketnet_server_xdp_socket_t * socket, const struct xdp_statistics * statistics, socklen_t bytes )
{
    socket->kernel_dropped.store( rocketnet_xdp_socket_dropped( statistics->rx_dropped, statistics->rx_ring_full, (size_t) bytes ), std::memory_order_relaxed );
}

static uint64_t alloc_send_frame( rocketnet_server_xdp_socket_t * socket )
{
    uint64_t frame = INVALID_FRAME;

    if ( socket->num_free_send_frames > 0 )
    {
        socket->num_free_send_frames--;
        frame = socket->send_frames[socket->num_free_send_frames];
        socket->send_frames[socket->num_free_send_frames] = INVALID_FRAME;
    }

    return frame;
}

static void free_send_frame( rocketnet_server_xdp_socket_t * socket, uint64_t frame )
{
    const uint64_t region_begin = 0;
    const uint64_t region_end = (uint64_t) socket->geometry.send_frames * ROCKETNET_XDP_FRAME_SIZE;
    if ( !rocketnet_xdp_free_list_push( socket->send_frames, &socket->num_free_send_frames, socket->geometry.send_frames, frame, region_begin, region_end ) )
    {
        rocketnet_error( "xdp send frame dropped: %llu", (unsigned long long) frame );
    }
}

static void rocketnet_server_socket_xdp_thread_function( rocketnet_platform_thread_t *, void * data );
static int rocketnet_server_socket_queue_room( rocketnet_server_xdp_socket_t * socket );

// the public address as the 16 network-order bytes the XDP config carries
// (the rocketnet address stores IPv6 as host-order 16-bit groups)

static void rocketnet_server_socket_ipv6_bytes( const rocketnet_address_t * address, uint8_t * bytes )
{
    for ( int i = 0; i < 8; i++ )
    {
        bytes[i * 2] = (uint8_t) ( address->data.ipv6[i] >> 8 );
        bytes[i * 2 + 1] = (uint8_t) ( address->data.ipv6[i] & 0xFF );
    }
}

// a server's public address is global: a link-local address (IPv4
// 169.254.0.0/16, IPv6 fe80::/10) names no route off the link, so the
// pre-flight and create refuse it by name

static bool rocketnet_server_socket_link_local( const rocketnet_address_t * address )
{
    if ( address->type == ROCKETNET_ADDRESS_IPV4 )
    {
        return address->data.ipv4[0] == 169 && address->data.ipv4[1] == 254;
    }
    return address->type == ROCKETNET_ADDRESS_IPV6 && ( address->data.ipv6[0] & 0xFFC0 ) == 0xFE80;
}

// the network interface carrying the public address, read-only -- shared by
// the pre-flight and create so they cannot disagree about which interface
// the transport would use. IPv4 matches an AF_INET address, IPv6 an AF_INET6
// address, each on an UP interface.

static bool rocketnet_server_socket_find_interface( const rocketnet_address_t * public_address, char * interface_name, size_t interface_name_size, unsigned int * interface_index )
{
    interface_name[0] = '\0';
    *interface_index = 0;

    if ( public_address->type != ROCKETNET_ADDRESS_IPV4 && public_address->type != ROCKETNET_ADDRESS_IPV6 )
    {
        return false;
    }

    uint32_t public_address_ipv4 = 0;
    uint8_t public_address_ipv6[16];
    memset( public_address_ipv6, 0, sizeof( public_address_ipv6 ) );
    if ( public_address->type == ROCKETNET_ADDRESS_IPV4 )
    {
        memcpy( &public_address_ipv4, public_address->data.ipv4, 4 );     // network order, as sin_addr holds it
    }
    else
    {
        rocketnet_server_socket_ipv6_bytes( public_address, public_address_ipv6 );
    }

    struct ifaddrs * addrs;
    if ( getifaddrs( &addrs ) != 0 )
    {
        return false;
    }

    bool found = false;

    for ( struct ifaddrs * iap = addrs; iap != NULL; iap = iap->ifa_next )
    {
        if ( !iap->ifa_addr || !( iap->ifa_flags & IFF_UP ) )
        {
            continue;
        }

        bool match = false;

        if ( public_address->type == ROCKETNET_ADDRESS_IPV4 && iap->ifa_addr->sa_family == AF_INET )
        {
            const struct sockaddr_in * sa = (const struct sockaddr_in *) iap->ifa_addr;
            match = sa->sin_addr.s_addr == public_address_ipv4;
        }
        else if ( public_address->type == ROCKETNET_ADDRESS_IPV6 && iap->ifa_addr->sa_family == AF_INET6 )
        {
            const struct sockaddr_in6 * sa = (const struct sockaddr_in6 *) iap->ifa_addr;
            match = memcmp( sa->sin6_addr.s6_addr, public_address_ipv6, 16 ) == 0;
        }

        if ( match )
        {
            strncpy( interface_name, iap->ifa_name, interface_name_size - 1 );
            interface_name[interface_name_size - 1] = '\0';
            *interface_index = if_nametoindex( iap->ifa_name );
            found = *interface_index != 0;
            break;
        }
    }

    freeifaddrs( addrs );

    return found;
}

// the device the XDP program, the AF_XDP sockets and the pre-flight's queue,
// IRQ and busy-poll checks act on, for the interface that owns the address,
// read from rtnetlink (rocketnet_xdp_link_classify): the interface itself,
// vlan_id 0; or, for one 802.1Q VLAN device on a physical NIC (or veth), the
// NIC, vlan_id the VLAN's ID, while routes, neighbours, the source MAC and
// the MTU stay the VLAN device's. Any other stacking is refused here, by
// name, with what is supported; false refuses the transport. Shared by the
// pre-flight and create so they cannot disagree.

static bool rocketnet_server_socket_xdp_device( const char * interface_name, unsigned int interface_index,
                                                char * xdp_name, size_t xdp_name_size, unsigned int * xdp_index, int * vlan_id )
{
    struct rocketnet_gateway_netlink_link_t device;
    struct rocketnet_gateway_netlink_link_t lower;
    memset( &lower, 0, sizeof( lower ) );
    int error = 0;

    int result = rocketnet_gateway_netlink_link( (int) interface_index, &device, &error );
    if ( result != ROCKETNET_GATEWAY_NETLINK_FOUND )
    {
        rocketnet_warn( "xdp transport refused: could not read the link of %s from rtnetlink: %s (%s) (R2)", interface_name,
                        rocketnet_gateway_netlink_result_name( result ), rocketnet_platform_socket_error_text( error ).text );
        return false;
    }

    bool have_lower = false;
    if ( strcmp( device.kind, "vlan" ) == 0 && device.link_index > 0 && !device.link_netns )
    {
        result = rocketnet_gateway_netlink_link( device.link_index, &lower, &error );
        if ( result != ROCKETNET_GATEWAY_NETLINK_FOUND )
        {
            rocketnet_warn( "xdp transport refused: could not read the link under VLAN device %s from rtnetlink: %s (%s) (R2)", interface_name,
                            rocketnet_gateway_netlink_result_name( result ), rocketnet_platform_socket_error_text( error ).text );
            return false;
        }
        have_lower = true;
    }

    const char * reason = NULL;
    const int form = rocketnet_xdp_link_classify( &device, have_lower ? &lower : NULL, &reason );
    if ( form == ROCKETNET_XDP_LINK_REFUSED )
    {
        rocketnet_warn( "xdp transport refused: the public address is on %s, %s (kind %s%s%s, vlan id %d, protocol 0x%04x). supported: an untagged interface, or one 802.1Q VLAN device on a physical NIC, where the transport attaches to the NIC (R2)",
                        interface_name, reason, device.kind, have_lower ? ", on " : "", have_lower ? lower.name : "", device.vlan_id, device.vlan_protocol );
        return false;
    }

    const char * attach_name = form == ROCKETNET_XDP_LINK_VLAN ? lower.name : interface_name;
    const int written = snprintf( xdp_name, xdp_name_size, "%s", attach_name );
    if ( written <= 0 || (size_t) written >= xdp_name_size )
    {
        rocketnet_warn( "xdp transport refused: the device name %s does not fit %zu bytes (R2)", attach_name, xdp_name_size );
        return false;
    }

    if ( form == ROCKETNET_XDP_LINK_VLAN )
    {
        *xdp_index = (unsigned int) lower.index;
        *vlan_id = device.vlan_id;
        rocketnet_info( "xdp: %s is 802.1Q VLAN %d on %s: the transport attaches to %s and tags every frame it sends", interface_name, device.vlan_id, lower.name, lower.name );
        return true;
    }

    *xdp_index = interface_index;
    *vlan_id = 0;
    return true;
}

// read one small sysfs value; returns false when the file does not exist

static bool rocketnet_server_socket_read_sysfs( const char * path, char * value, size_t value_size )
{
    FILE * file = fopen( path, "r" );
    if ( !file )
    {
        return false;
    }
    value[0] = '\0';
    if ( fgets( value, (int) value_size, file ) )
    {
        char * newline = strchr( value, '\n' );
        if ( newline )
        {
            *newline = '\0';
        }
    }

    fclose( file );

    return true;
}

// THE COMMIT BARRIER: a process that must never commit an XDP data plane
// -- the test suite installs this once, structurally, for every present
// and future test -- forbids the committing create outright. the
// pre-flight stays reachable (it is non-mutating by contract); create
// refuses at the top, before its first act. allow exists for a caller
// that deliberately opts back in; nothing in the suite does.

static std::atomic<bool> rocketnet_server_socket_commit_forbidden_flag( false );

void rocketnet_server_socket_forbid_commit()
{
    rocketnet_server_socket_commit_forbidden_flag.store( true );
}

#if ROCKETNET_DEV
void rocketnet_server_socket_allow_commit()
{
    rocketnet_server_socket_commit_forbidden_flag.store( false );
}
#endif // #if ROCKETNET_DEV

#if defined( ROCKETNET_DEV ) && ROCKETNET_DEV
// The suite's development control: select the pre-flight answer so the
// production pin and transport order decisions can be asserted on a host that is
// neither admitted nor provisioned. It guards only this non-mutating
// predicate; a create that reaches an attach still needs the commit barrier
// lifted, which the suite never does for an available answer.

static std::atomic<int> rocketnet_server_socket_preflight_test_result( -1 );

void rocketnet_server_socket_set_preflight_test_result( int result )
{
    rocketnet_assert( result == 0 || result == 1 );
    rocketnet_server_socket_preflight_test_result.store( result );
}

void rocketnet_server_socket_clear_preflight_test_result()
{
    rocketnet_server_socket_preflight_test_result.store( -1 );
}
#endif // #if defined( ROCKETNET_DEV ) && ROCKETNET_DEV

// cpu list helpers for the boot-tier checks: "1-7,9" style lists as
// /sys/devices/system/cpu/isolated and /proc/irq/N/smp_affinity_list
// print them

static bool rocketnet_server_socket_cpu_in_list( const char * list, int cpu )
{
    const char * cursor = list;
    while ( *cursor )
    {
        int first = -1;
        int last = -1;
        char * end = NULL;
        first = (int) strtol( cursor, &end, 10 );
        if ( end == cursor )
        {
            break;
        }
        cursor = end;
        last = first;

        if ( *cursor == '-' )
        {
            cursor++;
            last = (int) strtol( cursor, &end, 10 );
            if ( end == cursor )
            {
                break;
            }
            cursor = end;
        }

        if ( cpu >= first && cpu <= last )
        {
            return true;
        }
        if ( *cursor == ',' )
        {
            cursor++;
        }
    }

    return false;
}

static int rocketnet_server_socket_count_cpu_list( const char * list )
{
    int count = 0;
    const char * cursor = list;
    while ( *cursor )
    {
        int first = -1;
        int last = -1;
        char * end = NULL;
        first = (int) strtol( cursor, &end, 10 );
        if ( end == cursor )
        {
            break;
        }
        cursor = end;
        last = first;

        if ( *cursor == '-' )
        {
            cursor++;
            last = (int) strtol( cursor, &end, 10 );
            if ( end == cursor )
            {
                break;
            }
            cursor = end;
        }

        if ( last >= first )
        {
            count += last - first + 1;
        }
        if ( *cursor == ',' )
        {
            cursor++;
        }
    }

    return count;
}

// The R4 interrupt-line matcher, one boundary definition implemented
// twice (this function and the script's awk form, held to the same case
// set by the fixture test here and the script's selftest): the interface
// name matches as a bounded token -- preceded by line start, whitespace,
// or '-' (transport-prefixed names like i40e-ens1f0-TxRx-0, the exact
// family B3 tells operators to build) and followed by '-', ':', '@',
// whitespace, or end. pure string logic, exported for the fixture test.
// accepted asymmetries with the script's form, recorded: '\r' rides this
// after-set for fgets robustness but is unreachable through awk (no CRLF
// procfs); the empty interface name refuses here and is unreachable in the
// script (empty arguments refuse at the door).

bool rocketnet_server_socket_interrupt_line_matches_interface( const char * line, const char * interface_name )
{
    rocketnet_assert( line );
    rocketnet_assert( interface_name );

    const size_t name_length = strlen( interface_name );
    if ( name_length == 0 )
    {
        return false;
    }

    const char * match = strstr( line, interface_name );
    while ( match )
    {
        const char before = match == line ? ' ' : match[-1];
        const char after = match[name_length];
        const bool before_ok = before == ' ' || before == '\t' || before == '-';
        const bool after_ok = after == '-' || after == ':' || after == '@' || after == ' ' || after == '\t' || after == '\n' || after == '\r' || after == '\0';
        if ( before_ok && after_ok )
        {
            return true;
        }
        match = strstr( match + 1, interface_name );
    }

    return false;
}

bool rocketnet_server_socket_interrupt_next_irq( FILE * interrupts, const char * interface_name, int * irq )
{
    int queue = -1;
    return rocketnet_server_socket_interrupt_next_vector( interrupts, interface_name, irq, &queue );
}

bool rocketnet_server_socket_interrupt_next_vector( FILE * interrupts, const char * interface_name, int * irq, int * queue )
{
    rocketnet_assert( interrupts );
    rocketnet_assert( interface_name );
    rocketnet_assert( irq );
    rocketnet_assert( queue );

    // a line longer than the buffer is read in parts: its IRQ is taken from
    // the first, and the token a part ends in is carried, from the blank
    // before it, to the front of the next, so the name is matched whole

    char line[4096];
    size_t carry = 0;
    bool line_start = true;
    bool line_irq = false;
    bool named = false;

    while ( fgets( line + carry, (int) ( sizeof( line ) - carry ), interrupts ) )
    {
        const size_t length = carry + strlen( line + carry );
        const bool line_end = ( length > 0 && line[length - 1] == '\n' ) || feof( interrupts );

        if ( line_start )
        {
            char * number_end = NULL;
            const long number = strtol( line, &number_end, 10 );
            line_irq = number_end != line && *number_end == ':' && number >= 0 && number <= INT_MAX;
            if ( line_irq )
            {
                *irq = (int) number;
            }
            named = false;
        }

        size_t judged = length;
        if ( !line_end )
        {
            while ( judged > 0 && line[judged - 1] != ' ' && line[judged - 1] != '\t' )
            {
                judged--;
            }
            judged = judged > 0 ? judged - 1 : 0;
        }

        const char kept = line[judged];
        line[judged] = '\0';
        named = named || rocketnet_server_socket_interrupt_line_matches_interface( line, interface_name );
        line[judged] = kept;

        if ( line_end )
        {
            line_start = true;
            carry = 0;
            if ( line_irq && named )
            {
                // a queue vector's name is the line's last token, so this
                // last part holds it whole

                *queue = rocketnet_xdp_queue_vector( line, interface_name );
                return true;
            }
            continue;
        }

        // a token longer than a name could be is not carried

        line_start = false;
        carry = length - judged <= 256 ? length - judged : 0;
        memmove( line, line + length - carry, carry );
    }

    return false;
}

// a /proc or /sys path under the pre-flight's root ("" in production)

static bool rocketnet_server_socket_root_path( char * path, size_t path_size, const char * root, const char * suffix )
{
    const int written = snprintf( path, path_size, "%s%s", root, suffix );
    return written > 0 && (size_t) written < path_size;
}

// B1: the boot tier's kernel command line -- irqaffinity=<cpu-list> with no
// cpu of the isolated set (irqaffinity=0 for the default num_os_cpus of 1,
// irqaffinity=0-1 for 2; rocketnet_xdp_cmdline_irqaffinity), isolcpus= and
// nohz_full= with values (nosmt's effect is verified by state under R6).
// grub changes, so the script can only verify these too; the errand is a
// reboot, named as one.

bool rocketnet_server_socket_preflight_boot_line( const char * root )
{
    rocketnet_assert( root );

    bool provisioned = true;

    char path[1024];
    char value[4096];
    if ( rocketnet_server_socket_root_path( path, sizeof( path ), root, "/proc/cmdline" ) &&
         rocketnet_server_socket_read_sysfs( path, value, sizeof( value ) ) )
    {
        // an unreadable or empty isolated set judges the list's form only:
        // B2 names the missing set

        char isolated[1024];
        const bool have_isolated = rocketnet_server_socket_root_path( path, sizeof( path ), root, "/sys/devices/system/cpu/isolated" ) &&
                                   rocketnet_server_socket_read_sysfs( path, isolated, sizeof( isolated ) ) && isolated[0] != '\0';

        int isolated_cpu = -1;
        const int irqaffinity = rocketnet_xdp_cmdline_irqaffinity( value, have_isolated ? isolated : NULL, &isolated_cpu );
        if ( irqaffinity == ROCKETNET_XDP_IRQAFFINITY_ABSENT )
        {
            rocketnet_warn( "xdp pre-flight: kernel command line lacks irqaffinity=<cpus> (B1): irqaffinity=0 keeps the machine's interrupts on cpu 0, off the isolated cpus -- grub + reboot, per scripts/rocketnet-provision" );
            provisioned = false;
        }
        else if ( irqaffinity == ROCKETNET_XDP_IRQAFFINITY_MALFORMED )
        {
            rocketnet_warn( "xdp pre-flight: kernel command line's irqaffinity= is not a cpu list (B1): irqaffinity=0 -- grub + reboot, per scripts/rocketnet-provision" );
            provisioned = false;
        }
        else if ( irqaffinity == ROCKETNET_XDP_IRQAFFINITY_ISOLATED )
        {
            rocketnet_warn( "xdp pre-flight: kernel command line's irqaffinity= names cpu %d, which is in the isolated set %s (B1): it would put interrupts on the xdp threads' cpus -- name only cpus outside the isolated set (irqaffinity=0), grub + reboot, per scripts/rocketnet-provision", isolated_cpu, isolated );
            provisioned = false;
        }

        const char * ranged_tokens[2] = { "isolcpus=", "nohz_full=" };

        for ( int i = 0; i < 2; i++ )
        {
            // left-bounded like every other token: "xisolcpus=1-7" is not
            // the parameter. accepted-unreachable divergence, recorded: a
            // command line carrying the same token twice (one valid, one
            // malformed) can grade differently here than in the script --
            // this check takes the first left-bounded occurrence, the
            // script's shell pattern answers for the line as a whole.

            const char * token = strstr( value, ranged_tokens[i] );
            while ( token && token != value && token[-1] != ' ' )
            {
                token = strstr( token + 1, ranged_tokens[i] );
            }

            if ( !token || token[strlen( ranged_tokens[i] )] == '\0' || token[strlen( ranged_tokens[i] )] == ' ' )
            {
                rocketnet_warn( "xdp pre-flight: kernel command line lacks %s<range> (B1): grub + reboot, per scripts/rocketnet-provision", ranged_tokens[i] );
                provisioned = false;
            }
        }
    }
    else
    {
        // unreadable is unmet, exactly as the script's empty read fails
        // every B1 token -- silence must never verify

        rocketnet_warn( "xdp pre-flight: /proc/cmdline is unreadable (B1): cannot verify the boot tier" );
        provisioned = false;
    }

    return provisioned;
}

// the provision command a refusal names: the script reads the server's cpu
// split from the same variable the server does, so it rides in front when
// it is not the default

static void rocketnet_server_socket_provision_command( char * command, size_t command_bytes, const char * interface_name, int num_queues, int num_os_cpus, const char * mode )
{
    char os_cpus[64] = "";
    if ( num_os_cpus > 1 )
    {
        (void) snprintf( os_cpus, sizeof( os_cpus ), "ROCKETNET_SERVER_NUM_OS_CPUS=%d ", num_os_cpus );
    }
    (void) snprintf( command, command_bytes, "sudo %sscripts/rocketnet-provision %s %d%s%s", os_cpus, interface_name, num_queues, mode[0] ? " " : "", mode );
}

// one irq's smp_affinity_list under root

static bool rocketnet_server_socket_read_affinity( const char * root, int irq, char * affinity, size_t affinity_bytes )
{
    char suffix[64];
    char path[1024];
    (void) snprintf( suffix, sizeof( suffix ), "/proc/irq/%d/smp_affinity_list", irq );
    return rocketnet_server_socket_root_path( path, sizeof( path ), root, suffix ) &&
           rocketnet_server_socket_read_sysfs( path, affinity, affinity_bytes );
}

// an affinity that names exactly one cpu ("3", the sysfs newline allowed)

static bool rocketnet_server_socket_single_cpu( const char * affinity, int * cpu )
{
    if ( strchr( affinity, '-' ) || strchr( affinity, ',' ) )
    {
        return false;
    }

    errno = 0;

    char * affinity_end = NULL;
    const long parsed_cpu = strtol( affinity, &affinity_end, 10 );

    while ( *affinity_end == ' ' || *affinity_end == '\t' ||
            *affinity_end == '\r' || *affinity_end == '\n' )
    {
        affinity_end++;
    }

    if ( affinity_end == affinity || *affinity_end != '\0' ||
         errno == ERANGE || parsed_cpu < INT_MIN || parsed_cpu > INT_MAX )
    {
        return false;
    }

    *cpu = (int) parsed_cpu;
    return true;
}

// the interface's IRQs, as many as R4 judges in one read

#define ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS 1024

struct rocketnet_server_socket_vector_t
{
    int irq;
    int queue;
};

// read every IRQ line naming the interface; -1 when the table is unreadable,
// -2 when it names more than max

static int rocketnet_server_socket_read_vectors( const char * root, const char * interface_name, rocketnet_server_socket_vector_t * vectors, int max )
{
    char path[1024];
    FILE * interrupts = rocketnet_server_socket_root_path( path, sizeof( path ), root, "/proc/interrupts" ) ? fopen( path, "r" ) : NULL;
    if ( !interrupts )
    {
        return -1;
    }

    int count = 0;
    int irq = 0;
    int queue = -1;
    while ( rocketnet_server_socket_interrupt_next_vector( interrupts, interface_name, &irq, &queue ) )
    {
        if ( count == max )
        {
            (void) fclose( interrupts );
            return -2;
        }
        vectors[count].irq = irq;
        vectors[count].queue = queue;
        count++;
    }

    (void) fclose( interrupts );
    return count;
}

// R4: the interface's IRQs. When the interface names its queue vectors
// <interface>-TxRx-<k> (ixgbe, i40e, ice), queue k's vector is pinned to
// exactly the cpu xdp thread k pins to, num_os_cpus + k
// (rocketnet_xdp_thread_cpu), and every other vector of the interface (the
// misc vector, XDP's tx-only vectors) is off those worker cpus. An
// interface whose vectors carry no such name keeps the rule by count: each
// vector pinned to exactly one cpu FROM THE ISOLATED SET, no cpu doubled --
// a range or comma is the scheduler default, a non-isolated cpu (0
// included, which irqaffinity=0 parks everything on) is not a pin, and two
// queues on one core is not one-queue-one-core. interfaces with no IRQ
// naming them (VMs, mlx5-class) pass, and say so. the interface name
// matches as a whole token, never a substring ("lo" must not match
// "velocity0"). scripts/rocketnet-provision's R4 is the same rule.

// command_interface is the name the provision hint gives the script: the
// address's interface, which for a VLAN server is the VLAN device (the
// script resolves the parent and checks the VLAN's offload)

static bool rocketnet_server_socket_preflight_irqs_named( const char * root, const char * interface_name, const char * command_interface, int num_queues, int num_os_cpus );

bool rocketnet_server_socket_preflight_irqs( const char * root, const char * interface_name, int num_queues, int num_os_cpus )
{
    return rocketnet_server_socket_preflight_irqs_named( root, interface_name, interface_name, num_queues, num_os_cpus );
}

static bool rocketnet_server_socket_preflight_irqs_named( const char * root, const char * interface_name, const char * command_interface, int num_queues, int num_os_cpus )
{
    rocketnet_assert( root );
    rocketnet_assert( interface_name );
    rocketnet_assert( command_interface );
    rocketnet_assert( num_queues >= 1 );

    bool provisioned = true;

    char path[1024];
    char isolated[1024];

    // an isolated set that is not a cpu list counts as none (B2 names it)
    const bool have_isolated = rocketnet_server_socket_root_path( path, sizeof( path ), root, "/sys/devices/system/cpu/isolated" ) &&
                               rocketnet_server_socket_read_sysfs( path, isolated, sizeof( isolated ) ) && rocketnet_xdp_cpu_list_has( isolated, 0 ) != -1;

    char command[512];
    rocketnet_server_socket_provision_command( command, sizeof( command ), command_interface, num_queues, num_os_cpus, "" );

    rocketnet_server_socket_vector_t vectors[ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS];
    const int num_vectors = rocketnet_server_socket_read_vectors( root, interface_name, vectors, ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS );
    if ( num_vectors == -1 )
    {
        // silence must never verify: an unreadable interrupt table is
        // an unmet condition, not a pass

        rocketnet_warn( "xdp pre-flight: /proc/interrupts is unreadable (R4): cannot verify irq pinning" );
        return false;
    }
    if ( num_vectors == -2 )
    {
        rocketnet_warn( "xdp pre-flight: more than %d /proc/interrupts lines name %s (R4): cannot verify irq pinning", ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS, interface_name );
        return false;
    }

    if ( num_vectors == 0 )
    {
        // HONESTY over a false rationale: some transports' IRQ names
        // never carry the netdev name (mlx5-class), and VMs may
        // have no per-queue vectors at all -- R4 cannot be
        // verified BY NAME here, and saying so is different from
        // claiming there is nothing to pin

        rocketnet_info( "xdp pre-flight: no /proc/interrupts line names %s (R4): either this NIC has no per-queue vectors, or its transport's irq naming does not embed the interface name (mlx5-class) -- irq pinning cannot be verified by name here; pin and verify via the NIC transport's own tooling", interface_name );
        return true;
    }

    bool named_queues = false;
    for ( int i = 0; i < num_vectors; i++ )
    {
        named_queues = named_queues || vectors[i].queue >= 0;
    }

    // the rule by count pins each vector to its own isolated cpu: with no
    // isolated set there is nothing to pin to, as in the script
    if ( !named_queues && !have_isolated )
    {
        rocketnet_warn( "xdp pre-flight: cannot pin %s IRQs (R4): no isolated cpus (B1/B2 first)", interface_name );
        return false;
    }

    const int first_worker = rocketnet_xdp_thread_cpu( num_os_cpus, 0 );

    uint8_t cpu_seen[1024];
    memset( cpu_seen, 0, sizeof( cpu_seen ) );

    for ( int i = 0; i < num_vectors; i++ )
    {
        const int irq = vectors[i].irq;
        const int queue = vectors[i].queue;

        char affinity[256];
        if ( !rocketnet_server_socket_read_affinity( root, irq, affinity, sizeof( affinity ) ) )
        {
            rocketnet_warn( "xdp pre-flight: irq %d affinity is unreadable (R4): cannot verify its pin", irq );
            provisioned = false;
            continue;
        }

        int cpu = -1;

        if ( named_queues && queue >= 0 )
        {
            if ( queue >= num_queues )
            {
                rocketnet_warn( "xdp pre-flight: irq %d is queue %d of %s, past the %d queues the server runs (R4, R7): run %s", irq, queue, interface_name, num_queues, command );
                provisioned = false;
                continue;
            }

            const int worker = rocketnet_xdp_thread_cpu( num_os_cpus, queue );
            if ( !rocketnet_server_socket_single_cpu( affinity, &cpu ) || cpu != worker )
            {
                rocketnet_warn( "xdp pre-flight: irq %d (queue %d of %s) affinity is '%s', want cpu %d, the cpu xdp thread %d pins to (R4): run %s", irq, queue, interface_name, affinity, worker, queue, command );
                provisioned = false;
            }
            continue;
        }

        if ( named_queues )
        {
            // not a queue's vector: anywhere but a worker's cpu

            if ( rocketnet_xdp_cpu_list_has( affinity, 0 ) < 0 )
            {
                rocketnet_warn( "xdp pre-flight: irq %d affinity is unreadable (R4): cannot verify it is off the xdp threads' cpus", irq );
                provisioned = false;
                continue;
            }

            for ( int worker = first_worker; worker < first_worker + num_queues; worker++ )
            {
                if ( rocketnet_xdp_cpu_list_has( affinity, worker ) == 1 )
                {
                    rocketnet_warn( "xdp pre-flight: irq %d of %s is not a queue's and its affinity '%s' takes in cpu %d, an xdp thread's (R4): run %s", irq, interface_name, affinity, worker, command );
                    provisioned = false;
                    break;
                }
            }
            continue;
        }

        // no queue names: the rule by count

        if ( strchr( affinity, '-' ) || strchr( affinity, ',' ) )
        {
            rocketnet_warn( "xdp pre-flight: irq %d affinity is '%s', want a single isolated cpu (R4): run %s", irq, affinity, command );
            provisioned = false;
            continue;
        }

        if ( !rocketnet_server_socket_single_cpu( affinity, &cpu ) )
        {
            rocketnet_warn( "xdp pre-flight: irq %d affinity is unreadable (R4): cannot verify its pin", irq );
            provisioned = false;
            continue;
        }

        if ( have_isolated && !rocketnet_server_socket_cpu_in_list( isolated, cpu ) )
        {
            rocketnet_warn( "xdp pre-flight: irq %d is pinned to cpu %d, which is not in the isolated set %s (R4): run %s", irq, cpu, isolated, command );
            provisioned = false;
        }

        if ( cpu < 0 || cpu >= (int) sizeof( cpu_seen ) )
        {
            // outside the checkable range is unmet, never silently
            // skipped

            rocketnet_warn( "xdp pre-flight: irq %d affinity cpu %d is outside the checkable range (R4)", irq, cpu );
            provisioned = false;
        }
        else
        {
            if ( cpu_seen[cpu] )
            {
                rocketnet_warn( "xdp pre-flight: two of %s's IRQs are pinned to cpu %d (R4): one queue, one core -- run %s", interface_name, cpu, command );
                provisioned = false;
            }

            cpu_seen[cpu] = 1;
        }
    }

    if ( !named_queues && have_isolated && num_vectors > rocketnet_server_socket_count_cpu_list( isolated ) )
    {
        // the same refusal the script gives a round robin that
        // would wrap: more queue irqs than isolated cores IS the
        // doubling

        rocketnet_warn( "xdp pre-flight: %d of %s's IRQs but only %d isolated cpus (R4): one queue, one core -- grow the isolated range or shrink the queue count", num_vectors, interface_name, rocketnet_server_socket_count_cpu_list( isolated ) );
        provisioned = false;
    }

    return provisioned;
}

// R8: the real-time throttle (scripts/rocketnet-provision r8_throttles and
// r8_enforce, the same rule, reading the same files). Each xdp thread spins
// at SCHED_RR without sleeping; a kernel with the real-time throttle (before
// 6.12, or a later one built with CONFIG_RT_GROUP_SCHED) stops it
// sched_rt_period_us - sched_rt_runtime_us in every period: about 50 ms in
// every second at the stock 950000, 0.2 to 1 s at a time on a nohz_full
// cpu, and its queue receives and sends nothing meanwhile. Met when the
// kernel has no throttle or kernel.sched_rt_runtime_us reads -1. A kernel
// of 6.12 or later whose build config (/boot/config-<release>) cannot be
// read cannot be told, and is unmet unless the sysctl is already -1, which
// meets R8 either way.

bool rocketnet_server_socket_preflight_rt_throttle( const char * root )
{
    rocketnet_assert( root );

    static const char * fix = "sysctl -w kernel.sched_rt_runtime_us=-1, and to keep it across reboots: echo 'kernel.sched_rt_runtime_us = -1' > /etc/sysctl.d/90-rocketnet-xdp.conf (or run scripts/rocketnet-provision)";

    char path[1024];
    char release[256];
    if ( !rocketnet_server_socket_root_path( path, sizeof( path ), root, "/proc/sys/kernel/osrelease" ) ||
         !rocketnet_server_socket_read_sysfs( path, release, sizeof( release ) ) || release[0] == '\0' )
    {
        rocketnet_warn( "xdp pre-flight: the kernel release is unreadable (R8): cannot tell whether real-time threads are throttled" );
        return false;
    }

    // 0 throttles, 1 does not, 2 cannot be told

    int throttles = 0;
    if ( rocketnet_xdp_rt_release( release ) == ROCKETNET_XDP_RT_READ_CONFIG )
    {
        char config_suffix[512];
        (void) snprintf( config_suffix, sizeof( config_suffix ), "/boot/config-%s", release );
        FILE * config = rocketnet_server_socket_root_path( path, sizeof( path ), root, config_suffix ) ? fopen( path, "r" ) : NULL;
        if ( !config )
        {
            throttles = 2;
        }
        else
        {
            throttles = 1;
            char line[512];
            while ( fgets( line, (int) sizeof( line ), config ) )
            {
                if ( rocketnet_xdp_rt_config_line( line ) )
                {
                    throttles = 0;
                    break;
                }
            }

            // a config that opens but cannot be read (a directory at that
            // path, an I/O error) is not evidence the option is absent:
            // unknown, as the script's failed cat is

            if ( throttles == 1 && ferror( config ) )
            {
                throttles = 2;
            }
            (void) fclose( config );
        }
    }

    if ( throttles == 1 )
    {
        return true;
    }

    char runtime[64];
    if ( !rocketnet_server_socket_root_path( path, sizeof( path ), root, "/proc/sys/kernel/sched_rt_runtime_us" ) ||
         !rocketnet_server_socket_read_sysfs( path, runtime, sizeof( runtime ) ) )
    {
        rocketnet_warn( "xdp pre-flight: kernel.sched_rt_runtime_us is unreadable (R8): cannot verify the real-time throttle is off" );
        return false;
    }

    if ( strcmp( runtime, "-1" ) == 0 )
    {
        return true;
    }

    if ( throttles == 2 )
    {
        rocketnet_warn( "xdp pre-flight: kernel %s is 6.12 or later and /boot/config-%s is unreadable, so whether it throttles real-time threads (CONFIG_RT_GROUP_SCHED=y) is unknown, and kernel.sched_rt_runtime_us is %s (R8): %s", release, release, runtime, fix );
    }
    else
    {
        rocketnet_warn( "xdp pre-flight: kernel.sched_rt_runtime_us is %s, want -1 (R8): kernel %s stops each spinning xdp thread about 50 ms in every second (0.2 to 1 s at a time on a nohz_full cpu): %s", runtime, release, fix );
    }
    return false;
}

// after the attach: a driver that rebuilds its queue vectors when a program
// attaches (ixgbe) gives the new vectors the default affinity, cpu 0 under
// irqaffinity=0, after the pre-flight passed. The library never changes
// interrupt affinity (standard/TRANSPORT.md t2 rule 5): create reads the
// queue vectors again and warns, naming the repin command.

int rocketnet_server_socket_queue_irqs_off_worker( const char * root, const char * interface_name, int num_queues, int num_os_cpus, char * first, size_t first_bytes )
{
    rocketnet_assert( root );
    rocketnet_assert( interface_name );

    if ( first && first_bytes > 0 )
    {
        first[0] = '\0';
    }

    rocketnet_server_socket_vector_t vectors[ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS];
    const int num_vectors = rocketnet_server_socket_read_vectors( root, interface_name, vectors, ROCKETNET_XDP_PREFLIGHT_MAX_VECTORS );

    int off = 0;
    for ( int i = 0; i < num_vectors; i++ )
    {
        const int queue = vectors[i].queue;
        if ( queue < 0 || queue >= num_queues )
        {
            continue;
        }

        const int worker = rocketnet_xdp_thread_cpu( num_os_cpus, queue );

        char affinity[256];
        int cpu = -1;
        const bool read = rocketnet_server_socket_read_affinity( root, vectors[i].irq, affinity, sizeof( affinity ) );
        if ( read && rocketnet_server_socket_single_cpu( affinity, &cpu ) && cpu == worker )
        {
            continue;
        }

        if ( off == 0 && first && first_bytes > 0 )
        {
            char * newline = read ? strchr( affinity, '\n' ) : NULL;
            if ( newline )
            {
                *newline = '\0';
            }
            (void) snprintf( first, first_bytes, "irq %d, queue %d, on '%s', want cpu %d", vectors[i].irq, queue, read ? affinity : "unreadable", worker );
        }
        off++;
    }

    return off;
}

// THE PRE-FLIGHT: non-mutating, checking the two-tier condition
// list in scripts/rocketnet-provision's header -- the single documented
// source this check, that script and BUILDING.md all derive from. Every
// unmet condition names the knob, the wanted value, and the script;
// nothing here changes machine state (probe descriptors are created and
// closed, never bound, never attached). All conditions that can be
// checked from here are checked, so one run names every errand at once
// rather than one per attempt.

uint64_t rocketnet_xdp_umem_bytes( int queues, bool low_bandwidth )
{
    if ( queues < 1 || queues > ROCKETNET_XDP_MAX_QUEUES )
    {
        return 0;
    }
    uint64_t bytes = 0;
    if ( !rocketnet_memory_add( bytes, (uint64_t) queues,
                                (uint64_t) rocketnet_xdp_geometry( low_bandwidth ).umem_bytes() ) ||
         bytes > SIZE_MAX )
    {
        return 0;
    }
    return bytes;
}

// The carves of the server socket's sized allocation for max_clients.
struct rocketnet_server_socket_sized_layout_t
{
    uint32_t replay_entries;
    int reply_mac_entries, process_capacity;
    uint64_t marks, forgets, mark_keys, mark_values, forget_failed, mark_applied;
    uint64_t reply_macs, process_from, process_packet_bytes, process_packet_data, process_eth;
    uint64_t bytes;
};

static bool rocketnet_server_socket_sized_layout( int max_clients, rocketnet_server_socket_sized_layout_t * layout )
{
    memset( layout, 0, sizeof( *layout ) );
    layout->replay_entries = rocketnet_xdp_replay_entries( max_clients );
    if ( layout->replay_entries == 0 || layout->replay_entries > ROCKETNET_XDP_REPLAY_MAX_ENTRIES )
    {
        return false;
    }
    layout->reply_mac_entries = rocketnet_xdp_reply_mac_entries( max_clients );
    layout->process_capacity = rocketnet_server_xdp_receive_packets_per_update( max_clients );

    const uint64_t replay = layout->replay_entries;
    const uint64_t process = (uint64_t) layout->process_capacity;
    rocketnet_carve_t carve = { 0, false };
    layout->marks = rocketnet_carve( carve, 1, sizeof( rocketnet_xdp_replay_marks_t ) );
    layout->forgets = rocketnet_carve( carve, replay, sizeof( rocketnet_server_xdp_replay_key_t ) );
    layout->mark_keys = rocketnet_carve( carve, replay, sizeof( rocketnet_server_xdp_replay_key_t ) );
    layout->mark_values = rocketnet_carve( carve, replay, sizeof( rocketnet_server_xdp_replay_value_t ) );
    layout->forget_failed = rocketnet_carve( carve, replay, sizeof( bool ) );
    layout->mark_applied = rocketnet_carve( carve, replay, sizeof( bool ) );
    layout->reply_macs = rocketnet_carve( carve, (uint64_t) layout->reply_mac_entries, sizeof( rocketnet_xdp_reply_mac_entry_t ) );
    layout->process_from = rocketnet_carve( carve, process, sizeof( rocketnet_address_t ) );
    layout->process_packet_bytes = rocketnet_carve( carve, process, sizeof( int ) );
    layout->process_packet_data = rocketnet_carve( carve, process, sizeof( uint8_t * ) );
    layout->process_eth = rocketnet_carve( carve, process, ETH_ALEN );
    layout->bytes = carve.bytes;
    return !carve.failed && carve.bytes <= SIZE_MAX;
}

// The sized allocation for max_clients, carved and bound: the replay marks
// empty, the reply MAC table bound with no gateway, the process view empty.
// False, with nothing held, when the layout or the allocation is refused.
static bool rocketnet_server_socket_sized_create( rocketnet_server_socket_t * server_socket, void * context, int max_clients )
{
    rocketnet_server_socket_sized_layout_t layout;
    if ( !rocketnet_server_socket_sized_layout( max_clients, &layout ) )
    {
        return false;
    }

    uint8_t * base = (uint8_t *) rocketnet_malloc( context, (size_t) layout.bytes );
    if ( !base )
    {
        return false;
    }

    server_socket->sized_storage = base;
    server_socket->max_clients = max_clients;

    server_socket->replay_marks = new ( base + layout.marks ) rocketnet_xdp_replay_marks_t;
    rocketnet_xdp_replay_marks_bind( server_socket->replay_marks,
                                     (rocketnet_server_xdp_replay_key_t *) ( base + layout.forgets ),
                                     (rocketnet_server_xdp_replay_key_t *) ( base + layout.mark_keys ),
                                     (rocketnet_server_xdp_replay_value_t *) ( base + layout.mark_values ),
                                     layout.replay_entries );
    server_socket->replay_forget_failed = (bool *) ( base + layout.forget_failed );
    server_socket->replay_mark_applied = (bool *) ( base + layout.mark_applied );

    rocketnet_xdp_reply_macs_bind( &server_socket->reply_macs, (rocketnet_xdp_reply_mac_entry_t *) ( base + layout.reply_macs ), layout.reply_mac_entries );

    rocketnet_server_socket_process_packets_t * view = &server_socket->process_packets;
    view->num_packets = 0;
    view->capacity = layout.process_capacity;
    view->from = (rocketnet_address_t *) ( base + layout.process_from );
    view->packet_bytes = (int *) ( base + layout.process_packet_bytes );
    view->packet_data = (uint8_t **) ( base + layout.process_packet_data );
    server_socket->process_eth = ( uint8_t( * )[ETH_ALEN] )( base + layout.process_eth );

    // ASan builds: the red zones between the carves (sdk/rocketnet_memory.h)
    ROCKETNET_RED_ZONE_CARVE( base, rocketnet_server_socket_sized_layout( max_clients, &layout ) );
    return true;
}

static void rocketnet_server_socket_sized_destroy( rocketnet_server_socket_t * server_socket, void * context )
{
    if ( server_socket->sized_storage )
    {
        rocketnet_free( context, server_socket->sized_storage );
    }
    server_socket->sized_storage = NULL;
    server_socket->replay_marks = NULL;
    server_socket->replay_forget_failed = NULL;
    server_socket->replay_mark_applied = NULL;
    server_socket->reply_macs.entries = NULL;
    server_socket->reply_macs.mask = 0;
    memset( &server_socket->process_packets, 0, sizeof( server_socket->process_packets ) );
    server_socket->process_eth = NULL;
}

static uint64_t rocketnet_server_socket_sized_bytes( int max_clients )
{
    rocketnet_server_socket_sized_layout_t layout;
    return rocketnet_server_socket_sized_layout( max_clients, &layout ) ? layout.bytes : 0;
}

uint64_t rocketnet_server_xdp_allocation_bytes( int queues, int max_clients, bool low_bandwidth )
{
    if ( queues < 1 || queues > ROCKETNET_XDP_MAX_QUEUES )
    {
        return 0;
    }
    const uint64_t sized = rocketnet_server_socket_sized_bytes( max_clients );
    if ( !sized )
    {
        return 0;
    }
    uint64_t bytes = rocketnet_memory_allocations( { sizeof( rocketnet_server_socket_t ),
                                                     sized,
                                                     (uint64_t) queues * rocketnet_xdp_queue_bytes( low_bandwidth ) } );
    if ( !bytes || !rocketnet_memory_add( bytes, (uint64_t) queues, rocketnet_platform_thread_allocation_bytes() ) )
    {
        return 0;
    }
    return bytes <= SIZE_MAX ? bytes : 0;
}

uint64_t rocketnet_server_socket_memory_required( int num_queues, int max_clients, bool low_bandwidth )
{
    if ( num_queues < 1 || num_queues > ROCKETNET_XDP_MAX_QUEUES )
    {
        return 0;
    }
    const uint64_t umem = rocketnet_xdp_umem_bytes( num_queues, low_bandwidth );
    const uint64_t sized = rocketnet_server_socket_sized_bytes( max_clients );
    uint64_t bytes = sizeof( rocketnet_server_socket_t );
    if ( !umem || !sized ||
         !rocketnet_memory_add( bytes, 1, sized ) ||
         !rocketnet_memory_add( bytes, (uint64_t) num_queues, rocketnet_xdp_queue_bytes( low_bandwidth ) ) ||
         !rocketnet_memory_add( bytes, 1, umem ) || bytes > SIZE_MAX )
    {
        return 0;
    }
    return bytes;
}

// R2 on a VLAN: server_xdp takes a frame for the server's VLAN by the 802.1Q
// tag in the frame. A parent NIC with rx-vlan-offload on strips the tag
// before XDP runs, and the program then cannot tell a frame of the server's
// VLAN from one of any other VLAN on that NIC, so the tag must reach it.

bool rocketnet_server_socket_preflight_vlan_tag( const char * parent_name, int vlan_id, int read_errno, uint32_t flags )
{
    rocketnet_assert( parent_name );

    if ( vlan_id == 0 )
    {
        return true;
    }

    if ( read_errno != 0 )
    {
        rocketnet_warn( "xdp pre-flight: could not read the offload flags of %s (%s) (R2): cannot show the VLAN %d tag reaches the filter", parent_name, rocketnet_platform_socket_error_text( read_errno ).text, vlan_id );
        return false;
    }

    if ( flags & ETH_FLAG_RXVLAN )
    {
        rocketnet_warn( "xdp pre-flight: %s strips the 802.1Q tag on receive (rx-vlan-offload on), so the filter cannot tell VLAN %d's frames from other VLANs' (R2): run `ethtool -K %s rxvlan off`, or scripts/rocketnet-provision", parent_name, vlan_id, parent_name );
        return false;
    }

    return true;
}

// the parent's offload flags (ETHTOOL_GFLAGS): 0, or the errno the read failed with

static int rocketnet_server_socket_read_offload_flags( const char * interface_name, uint32_t * flags )
{
    *flags = 0;

    const int probe_fd = socket( AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0 );
    if ( probe_fd < 0 )
    {
        return errno ? errno : EIO;
    }

    struct ethtool_value value;
    memset( &value, 0, sizeof( value ) );
    value.cmd = ETHTOOL_GFLAGS;

    struct ifreq ifr;
    memset( &ifr, 0, sizeof( ifr ) );

    // ifr is zeroed above, so the copied name stays NUL terminated

    memcpy( ifr.ifr_name, interface_name, strnlen( interface_name, sizeof( ifr.ifr_name ) - 1 ) );
    ifr.ifr_data = (char *) &value;

    int result = 0;
    if ( ioctl( probe_fd, SIOCETHTOOL, &ifr ) != 0 )
    {
        result = errno ? errno : EIO;
    }
    else
    {
        *flags = value.data;
    }
    close( probe_fd );

    return result;
}

static bool rocketnet_server_socket_interface_is_veth( const char * interface_name )
{
    // the transport name the kernel reports for the interface (ETHTOOL_GDRVINFO)
    const int probe_fd = socket( AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0 );
    if ( probe_fd < 0 )
    {
        return false;
    }
    struct ethtool_drvinfo info;
    memset( &info, 0, sizeof( info ) );
    info.cmd = ETHTOOL_GDRVINFO;

    struct ifreq ifr;
    memset( &ifr, 0, sizeof( ifr ) );

    // ifr is zeroed above, so the copied name stays NUL terminated

    memcpy( ifr.ifr_name, interface_name, strnlen( interface_name, sizeof( ifr.ifr_name ) - 1 ) );
    ifr.ifr_data = (char *) &info;

    const bool veth = ioctl( probe_fd, SIOCETHTOOL, &ifr ) == 0 && strcmp( info.driver, "veth" ) == 0;
    close( probe_fd );

    return veth;
}

static bool rocketnet_server_socket_preflight_with_cpus( const char * public_address_string, int num_queues, int max_clients, int num_os_cpus, bool low_bandwidth )
{
    rocketnet_assert( public_address_string );
    rocketnet_assert( num_queues >= 1 );

#if defined( ROCKETNET_DEV ) && ROCKETNET_DEV
    const int test_result = rocketnet_server_socket_preflight_test_result.load();
    if ( test_result >= 0 )
    {
        rocketnet_info( "xdp pre-flight: development control selects %s", test_result ? "available" : "unavailable" );
        return test_result != 0;
    }
#endif // #if defined( ROCKETNET_DEV ) && ROCKETNET_DEV

    const uint64_t memory_bytes = rocketnet_server_socket_memory_required( num_queues, max_clients, low_bandwidth );
    const uint64_t memory_budget = (uint64_t) ROCKETNET_XDP_MEMORY_MIB * 1024 * 1024;
    if ( !memory_bytes || memory_bytes > memory_budget )
    {
        rocketnet_warn( "xdp geometry refused: requires %llu bytes, component budget %llu bytes",
                        (unsigned long long) memory_bytes, (unsigned long long) memory_budget );
        return false;
    }

    rocketnet_info( "xdp userspace queues and UMEM require %llu bytes before kernel and thread overhead",
                    (unsigned long long) memory_bytes );

    // R1: root. the data plane requires euid 0 -- the same refusal create
    // itself would give, checked here so the transport order can name it without
    // touching anything.

    if ( geteuid() != 0 )
    {
        rocketnet_warn( "xdp pre-flight: not root (R1 of scripts/rocketnet-provision). the XDP data plane requires euid 0" );
        return false;
    }

    bool provisioned = true;

    // R2: an UP interface carries the public address

    rocketnet_address_t public_address;
    if ( !rocketnet_address_parse( &public_address, public_address_string ) ||
         ( public_address.type != ROCKETNET_ADDRESS_IPV4 && public_address.type != ROCKETNET_ADDRESS_IPV6 ) )
    {
        rocketnet_warn( "xdp pre-flight: public address %s is not a parseable ipv4 or ipv6 address (R2 of scripts/rocketnet-provision)", public_address_string );
        return false;
    }

    if ( rocketnet_server_socket_link_local( &public_address ) )
    {
        rocketnet_warn( "xdp pre-flight: public address %s is link-local (169.254.0.0/16, fe80::/10); a server's public address is global (R2 of scripts/rocketnet-provision)", public_address_string );
        return false;
    }

    char interface_name[1024];
    unsigned int interface_index = 0;
    if ( !rocketnet_server_socket_find_interface( &public_address, interface_name, sizeof( interface_name ), &interface_index ) )
    {
        rocketnet_warn( "xdp pre-flight: no UP interface carries the public address (R2 of scripts/rocketnet-provision)" );
        return false;
    }

    // R2: the device XDP attaches to: the interface itself, or the parent of
    // a VLAN device. Every check below is of that device; every provision
    // hint names the address's interface, so a VLAN server's names the VLAN
    // device (the script resolves the parent and checks the VLAN's offload)

    char provision_interface[1024];
    (void) snprintf( provision_interface, sizeof( provision_interface ), "%s", interface_name );

    {
        char xdp_name[ROCKETNET_GATEWAY_NETLINK_NAME_BYTES];
        unsigned int xdp_index = 0;
        int vlan_id = 0;
        if ( !rocketnet_server_socket_xdp_device( interface_name, interface_index, xdp_name, sizeof( xdp_name ), &xdp_index, &vlan_id ) )
        {
            return false;
        }

        const int written = snprintf( interface_name, sizeof( interface_name ), "%s", xdp_name );
        if ( written <= 0 || written >= (int) sizeof( interface_name ) )
        {
            rocketnet_warn( "xdp pre-flight: the device name %s does not fit %zu bytes (R2)", xdp_name, sizeof( interface_name ) );
            return false;
        }
        interface_index = xdp_index;

        // R2 on a VLAN: the tag reaches the filter (the function above)

        if ( vlan_id != 0 )
        {
            uint32_t offload_flags = 0;
            const int read_errno = rocketnet_server_socket_read_offload_flags( xdp_name, &offload_flags );
            if ( !rocketnet_server_socket_preflight_vlan_tag( xdp_name, vlan_id, read_errno, offload_flags ) )
            {
                provisioned = false;
            }
        }
    }

    // R3: the exclusive xdp slot -- no program of anyone's attached to the
    // interface. read-only query; the library never unloads anyone (the
    // script does the clearing, deliberately).

    {
        // every attach mode is read: a multi-mode attachment reports prog_id 0
        rocketnet_xdp_attached_t attached;
        memset( &attached, 0, sizeof( attached ) );

        const int query_result = rocketnet_xdp_query_attached( (int) interface_index, &attached );
        if ( query_result != 0 )
        {
            // silence must never verify: an unanswerable exclusivity query
            // is an unmet condition, not a pass

            // Both XDP netlink query APIs return a negative error code.

            rocketnet_warn( "xdp pre-flight: could not query %s for an attached XDP program (%s) (R3)", interface_name, rocketnet_platform_socket_error_text( -query_result ).text );
            provisioned = false;
        }
        else if ( rocketnet_xdp_attached_any( &attached ) )
        {
            unsigned int attached_program_id = attached.prog_id;
            const char * attached_mode = "single";

            if ( attached.drv_prog_id != 0 )
            {
                attached_program_id = attached.drv_prog_id;
                attached_mode = "native";
            }
            else if ( attached.skb_prog_id != 0 )
            {
                attached_program_id = attached.skb_prog_id;
                attached_mode = "generic";
            }
            else if ( attached.hw_prog_id != 0 )
            {
                attached_program_id = attached.hw_prog_id;
                attached_mode = "offload";
            }

            rocketnet_warn( "xdp pre-flight: an XDP program (id %u, %s mode) is already attached to %s (R3): run scripts/rocketnet-provision %s %d", attached_program_id, attached_mode, interface_name, provision_interface, num_queues );
            provisioned = false;
        }
    }

    // B1: the kernel command line (the function above)

    if ( !rocketnet_server_socket_preflight_boot_line( "" ) )
    {
        provisioned = false;
    }

    char value[4096];

    // B2: the isolated cpu set exists and is a non-empty cpu list -- isolcpus= taken
    // effect. an absent file is the same errand as an empty one, in both
    // this check and the script. A set that is not a cpu list is unmet
    // and counts as none for R4, in both.

    char isolated[1024];
    bool have_isolated = rocketnet_server_socket_read_sysfs( "/sys/devices/system/cpu/isolated", isolated, sizeof( isolated ) ) && isolated[0] != '\0';
    if ( !have_isolated )
    {
        rocketnet_warn( "xdp pre-flight: no isolated cpus (B2): B1's isolcpus= has not taken effect (grub + reboot, per scripts/rocketnet-provision)" );
        provisioned = false;
    }
    else if ( rocketnet_xdp_cpu_list_has( isolated, 0 ) == -1 )
    {
        rocketnet_warn( "xdp pre-flight: the isolated cpu set '%s' is not a cpu list (B2)", isolated );
        have_isolated = false;
        provisioned = false;
    }

    // R4's scaling clause: one queue wants one isolated core

    if ( have_isolated && rocketnet_server_socket_count_cpu_list( isolated ) < num_queues )
    {
        rocketnet_warn( "xdp pre-flight: only %d isolated cpus for %d queues (R4 scales with B1): one queue wants one isolated core", rocketnet_server_socket_count_cpu_list( isolated ), num_queues );
        provisioned = false;
    }

    // R4's pin targets: the threads pin to num_os_cpus .. num_os_cpus +
    // num_queues - 1, and every one of those cpus must be isolated

    if ( have_isolated )
    {
        int first_missing = -1;
        if ( !rocketnet_xdp_pin_targets_isolated( isolated, num_os_cpus, num_queues, &first_missing ) )
        {
            rocketnet_warn( "xdp pre-flight: pin target cpu %d (num_os_cpus %d + queue) is not in the isolated set %s (R4): one queue, one isolated core -- grow isolcpus= and nohz_full= to take in cpus %d to %d (grub + reboot, B1), or lower num_os_cpus", first_missing, num_os_cpus < 1 ? 1 : num_os_cpus, isolated, rocketnet_xdp_thread_cpu( num_os_cpus, 0 ), rocketnet_xdp_thread_cpu( num_os_cpus, num_queues - 1 ) );
            provisioned = false;
        }
    }

    // R4: the queue IRQs, pinned (the function above)

    if ( !rocketnet_server_socket_preflight_irqs_named( "", interface_name, provision_interface, num_queues, num_os_cpus ) )
    {
        provisioned = false;
    }

    // R8: the real-time throttle (the function above)

    if ( !rocketnet_server_socket_preflight_rt_throttle( "" ) )
    {
        provisioned = false;
    }

    // R6: smt off (absent knob passes; belt-and-braces under B1's nosmt)

    if ( rocketnet_server_socket_read_sysfs( "/sys/devices/system/cpu/smt/control", value, sizeof( value ) ) )
    {
        if ( strcmp( value, "off" ) != 0 && strcmp( value, "forceoff" ) != 0 && strcmp( value, "notsupported" ) != 0 && strcmp( value, "notimplemented" ) != 0 )
        {
            rocketnet_warn( "xdp pre-flight: smt is '%s', want off (R6): run scripts/rocketnet-provision %s %d", value, provision_interface, num_queues );
            provisioned = false;
        }
    }

    // R5: the busy-poll pair (absent knobs pass)

    char path[2048];
    snprintf( path, sizeof( path ), "/sys/class/net/%s/napi_defer_hard_irqs", interface_name );

    if ( rocketnet_server_socket_read_sysfs( path, value, sizeof( value ) ) && strcmp( value, "2" ) != 0 )
    {
        rocketnet_warn( "xdp pre-flight: napi_defer_hard_irqs is %s, want 2 (R5): run scripts/rocketnet-provision %s %d", value, provision_interface, num_queues );
        provisioned = false;
    }

    snprintf( path, sizeof( path ), "/sys/class/net/%s/gro_flush_timeout", interface_name );

    if ( rocketnet_server_socket_read_sysfs( path, value, sizeof( value ) ) && strcmp( value, "200000" ) != 0 )
    {
        rocketnet_warn( "xdp pre-flight: gro_flush_timeout is %s, want 200000 (R5): run scripts/rocketnet-provision %s %d", value, provision_interface, num_queues );
        provisioned = false;
    }

    // R7: the NIC's combined channel count equals the configured queue
    // count (a NIC without channel support passes)

    {
        int probe_fd = socket( AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0 );
        if ( probe_fd < 0 )
        {
            // silence must never verify

            rocketnet_warn( "xdp pre-flight: could not open a probe socket for the channel query (%s) (R7)", rocketnet_platform_socket_error_text( errno ).text );
            provisioned = false;
        }
        else
        {
            struct ethtool_channels channels;
            memset( &channels, 0, sizeof( channels ) );
            channels.cmd = ETHTOOL_GCHANNELS;

            struct ifreq ifr;
            memset( &ifr, 0, sizeof( ifr ) );

            // ifr is zeroed above, so the copied name stays NUL terminated

            memcpy( ifr.ifr_name, interface_name, strnlen( interface_name, sizeof( ifr.ifr_name ) - 1 ) );
            ifr.ifr_data = (char *) &channels;

            const int ethtool_result = ioctl( probe_fd, SIOCETHTOOL, &ifr );
            if ( ethtool_result != 0 && ( errno == EOPNOTSUPP || errno == ENOTSUP ) )
            {
                // the honest pass, stated like its R4 sibling: no channel
                // surface means the count cannot be wrong, and saying so
                // is different from silence

                rocketnet_info( "xdp pre-flight: %s has no channel surface (R7 passes: the transport does not support channel queries)", interface_name );
            }
            else if ( ethtool_result != 0 )
            {
                rocketnet_warn( "xdp pre-flight: the channel query on %s failed (%s) (R7): cannot verify the queue count", interface_name, rocketnet_platform_socket_error_text( errno ).text );
                provisioned = false;
            }
            else if ( channels.combined_count == 0 && (int) channels.rx_count == num_queues && (int) channels.tx_count == num_queues &&
                      rocketnet_server_socket_interface_is_veth( interface_name ) )
            {
                // veth reports separate rx and tx channels and never combined
                // ones, so the queue count is carried in both: the kernel
                // tier's on-link case binds the server on a veth pair

                rocketnet_info( "xdp pre-flight: %s has %u rx and %u tx channels and no combined ones (R7 passes: the queue count is %d)", interface_name, channels.rx_count, channels.tx_count, num_queues );
            }
            else
            {
                if ( (int) channels.combined_count != num_queues )
                {
                    rocketnet_warn( "xdp pre-flight: %s has %u combined queues and the server runs %d XDP threads (num_xdp_threads; R7): provision the NIC with "
                                    "`sudo scripts/rocketnet-provision %s %d`, or set num_xdp_threads (ROCKETNET_SERVER_NUM_XDP_THREADS) to %u",
                                    interface_name, channels.combined_count, num_queues, provision_interface, num_queues, channels.combined_count );
                    provisioned = false;
                }
            }

            close( probe_fd );
        }
    }

    // K1, kernel capability, per the ruling's checklist: an AF_XDP socket
    // created and closed without a bind...

    {
        int xdp_fd = socket( AF_XDP, SOCK_RAW | SOCK_CLOEXEC, 0 );
        if ( xdp_fd < 0 )
        {
            rocketnet_warn( "xdp pre-flight: kernel refused an AF_XDP socket (%s) (K1). this kernel cannot run the XDP data plane", rocketnet_platform_socket_error_text( errno ).text );
            provisioned = false;
        }
        else
        {
            close( xdp_fd );
        }
    }

    // ...and a BPF program loaded and closed without an attach

    {
        struct bpf_insn instructions[2];
        memset( instructions, 0, sizeof( instructions ) );
        instructions[0].code = BPF_ALU64 | BPF_MOV | BPF_K;         // r0 = XDP_PASS
        instructions[0].imm = 2;
        instructions[1].code = BPF_JMP | BPF_EXIT;

        int program_fd = rocketnet_xdp_probe_program( instructions, 2 );
        if ( program_fd < 0 )
        {
            rocketnet_warn( "xdp pre-flight: kernel refused a BPF program load (%s) (K1). this kernel cannot run the XDP data plane", rocketnet_platform_socket_error_text( errno ).text );
            provisioned = false;
        }
        else
        {
            close( program_fd );
        }
    }

    return provisioned;
}

bool rocketnet_server_socket_preflight( const char * public_address_string, int num_queues, int max_clients )
{
    // the public pre-flight answers for the transport's default cpu count
    return rocketnet_server_socket_preflight_with_cpus( public_address_string, num_queues, max_clients, 1, false );
}

rocketnet_server_socket_t * rocketnet_server_socket_create( void * context, const char * public_address_string, const uint8_t * packet_filter, int max_clients, int num_queues, int num_os_cpus, const char * second_server_address, int * create_status, bool low_bandwidth )
{
    rocketnet_assert( num_queues >= 1 );
    rocketnet_assert( public_address_string );
    rocketnet_assert( packet_filter );

    rocketnet_address_t second_address;
    memset( &second_address, 0, sizeof( second_address ) );

    int serves_both = 0;

    // the committing create refuses outright in a process that forbade it
    // (the test suite's structural barrier) -- before its first act, so no
    // path below this line is reachable there

    if ( rocketnet_server_socket_commit_forbidden_flag.load() )
    {
        rocketnet_warn( "xdp create refused: this process forbids committing an XDP data plane" );
        return NULL;
    }

    // the queue and cpu counts and the public address arrive from the
    // transport config table (with loud override logging and deprecated
    // aliases handled there) -- no env is read here, so the address the
    // pre-flight verified is the address this create binds, always

    rocketnet_info( "server public address is %s", public_address_string );

    rocketnet_address_t public_address;
    if ( !rocketnet_address_parse( &public_address, public_address_string ) )
    {
        rocketnet_error( "server could not parse public address" );
        return NULL;
    }

    // One family, or both when second_server_address names the other family
    // on the same port (ServedFamilies). Two interfaces refuse.

    if ( public_address.type != ROCKETNET_ADDRESS_IPV4 && public_address.type != ROCKETNET_ADDRESS_IPV6 )
    {
        rocketnet_error( "server public address is neither ipv4 nor ipv6" );
        return NULL;
    }

    if ( rocketnet_server_socket_link_local( &public_address ) )
    {
        rocketnet_error( "server public address is link-local (169.254.0.0/16, fe80::/10); a server's public address is global" );
        return NULL;
    }

    if ( second_server_address && second_server_address[0] != '\0' )
    {
        if ( !rocketnet_address_parse( &second_address, second_server_address ) )
        {
            rocketnet_error( "server second_public_address does not parse" );
            if ( create_status )
            {
                *create_status = ROCKETNET_STATUS_INVALID_ADDRESS;
            }
            return NULL;
        }

        if ( second_address.type == public_address.type )
        {
            rocketnet_error( "server second_public_address is the same family as the public address" );
            if ( create_status )
            {
                *create_status = ROCKETNET_STATUS_INVALID_ADDRESS;
            }
            return NULL;
        }

        if ( second_address.port != public_address.port )
        {
            rocketnet_error( "server second_public_address is on a different port from the public address" );
            if ( create_status )
            {
                *create_status = ROCKETNET_STATUS_INVALID_ADDRESS;
            }
            return NULL;
        }

        if ( rocketnet_server_socket_link_local( &second_address ) )
        {
            rocketnet_error( "server public address is link-local (169.254.0.0/16, fe80::/10); a server's public address is global" );
            if ( create_status )
            {
                *create_status = ROCKETNET_STATUS_INVALID_ADDRESS;
            }
            return NULL;
        }

        serves_both = 1;
    }

    // VERIFY, then bind: the non-mutating pre-flight refuses unless
    // the machine is provisioned -- provisioning itself lives in
    // scripts/rocketnet-provision, run deliberately by the operator, and
    // nothing below this point changes machine state. everything from here
    // is the library's own per-socket work: its BPF program built, loaded
    // and attached, AF_XDP binds, the memlock rlimit.

    if ( !rocketnet_server_socket_preflight_with_cpus( public_address_string, num_queues, max_clients, num_os_cpus, low_bandwidth ) )
    {
        rocketnet_error( "xdp pre-flight failed: this machine is not provisioned for the XDP data plane (see scripts/rocketnet-provision)" );
        return NULL;
    }

    if ( max_clients < 1 || max_clients > ROCKETNET_MAX_CLIENTS )
    {
        rocketnet_error( "xdp transport max_clients %d is out of range (1 to %d)", max_clients, ROCKETNET_MAX_CLIENTS );
        return NULL;
    }

    rocketnet_server_socket_t * server_socket = (rocketnet_server_socket_t *) rocketnet_malloc( context, sizeof( rocketnet_server_socket_t ) );
    if ( !server_socket )
    {
        rocketnet_create_status( create_status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        return NULL;
    }

    new ( server_socket ) rocketnet_server_socket_t();

    server_socket->context = context;

    if ( !rocketnet_server_socket_sized_create( server_socket, context, max_clients ) )
    {
        rocketnet_create_status( create_status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        rocketnet_error( "server could not allocate the replay marks, reply MACs and receive view for %d clients", max_clients );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    // find the network interface that matches the public address -- the
    // same read-only lookup the pre-flight just passed

    char interface_name[1024];
    unsigned int interface_index = 0;
    if ( !rocketnet_server_socket_find_interface( &public_address, interface_name, sizeof( interface_name ), &interface_index ) )
    {
        rocketnet_error( "server could not find any network interface matching public address" );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    server_socket->interface_index = (int) interface_index;

    // the device the program and the sockets attach to, and the VLAN ID the
    // frames carry: the pre-flight just read the same. The name is needed
    // only during create (the attach and the socket binds); destroy detaches
    // by index

    char xdp_interface_name[IF_NAMESIZE] = { 0 };
    {
        unsigned int xdp_index = 0;
        int vlan_id = 0;
        if ( !rocketnet_server_socket_xdp_device( interface_name, interface_index, xdp_interface_name, sizeof( xdp_interface_name ), &xdp_index, &vlan_id ) )
        {
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        server_socket->xdp_interface_index = (int) xdp_index;
        server_socket->vlan_id = (uint16_t) vlan_id;
    }

    if ( serves_both )
    {
        char second_interface_name[1024];
        unsigned int second_interface_index = 0;
        if ( !rocketnet_server_socket_find_interface( &second_address, second_interface_name, sizeof( second_interface_name ), &second_interface_index ) )
        {
            rocketnet_error( "server could not find any network interface matching public address" );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        if ( second_interface_index != interface_index )
        {
            rocketnet_error( "server xdp cannot serve both families: the addresses are on different interfaces" );
            if ( create_status )
            {
                *create_status = ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED;
            }
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        server_socket->serves_both = 1;

        if ( public_address.type == ROCKETNET_ADDRESS_IPV4 )
        {
            server_socket->ipv4_address = public_address;
            server_socket->ipv6_address = second_address;
        }
        else
        {
            server_socket->ipv6_address = public_address;
            server_socket->ipv4_address = second_address;
        }
    }

    rocketnet_info( "server network interface is %s", interface_name );

    server_socket->num_queues = num_queues;

    // look up the ethernet address of the network interface

    if ( !get_interface_mac_address( interface_name, server_socket->server_ethernet_address ) )
    {
        rocketnet_error( "server could not get mac address of network interface" );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    rocketnet_info( "server ethernet address is %02x.%02x.%02x.%02x.%02x.%02x",
                    server_socket->server_ethernet_address[0],
                    server_socket->server_ethernet_address[1],
                    server_socket->server_ethernet_address[2],
                    server_socket->server_ethernet_address[3],
                    server_socket->server_ethernet_address[4],
                    server_socket->server_ethernet_address[5] );

    // the interface MTU: a frame larger than it is refused before the TX
    // ring and counted (rocketnet_xdp_frame_fits_mtu)

    server_socket->link_mtu = get_interface_mtu( interface_name );
    if ( server_socket->link_mtu > 0 && server_socket->link_mtu < ROCKETNET_LINK_MTU_BYTES )
    {
        rocketnet_warn( "server network interface %s has mtu %d, below %d: larger packets are refused and counted in SEND_FAILED",
                        interface_name, server_socket->link_mtu, ROCKETNET_LINK_MTU_BYTES );
    }

    // look up the gateway ethernet address for the network interface.
    // Both families discover one gateway MAC each. The env override still
    // covers both, because get_gateway_mac_address reads it for either family.

    const int gateway_family_index = public_address.type == ROCKETNET_ADDRESS_IPV6 ? 1 : 0;

    if ( serves_both )
    {
        bool ipv4_known = false;
        bool ipv6_known = false;
        uint8_t ipv4_mac[6];
        uint8_t ipv6_mac[6];
        if ( !get_gateway_mac_address( interface_name, server_socket->interface_index, ROCKETNET_ADDRESS_IPV4, ipv4_mac, &ipv4_known,
                                       server_socket->gateway_address[0], &server_socket->gateway_address_known[0] ) ||
             !get_gateway_mac_address( interface_name, server_socket->interface_index, ROCKETNET_ADDRESS_IPV6, ipv6_mac, &ipv6_known,
                                       server_socket->gateway_address[1], &server_socket->gateway_address_known[1] ) )
        {
            rocketnet_error( "server could not get gateway mac address" );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        if ( ipv4_known )
        {
            memcpy( server_socket->gateway_ethernet_address, ipv4_mac, 6 );
            server_socket->gateway_known = true;
        }

        rocketnet_xdp_reply_macs_reset( &server_socket->reply_macs, NULL );

        if ( ipv4_known )
        {
            memcpy( server_socket->reply_macs.gateway_ipv4, ipv4_mac, 6 );
            server_socket->reply_macs.gateway_ipv4_known = true;
        }

        if ( ipv6_known )
        {
            memcpy( server_socket->reply_macs.gateway_ipv6, ipv6_mac, 6 );
            server_socket->reply_macs.gateway_ipv6_known = true;
        }
    }
    else if ( !get_gateway_mac_address( interface_name, server_socket->interface_index, public_address.type, server_socket->gateway_ethernet_address, &server_socket->gateway_known,
                                        server_socket->gateway_address[gateway_family_index], &server_socket->gateway_address_known[gateway_family_index] ) )
    {
        rocketnet_error( "server could not get gateway mac address" );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    if ( server_socket->serves_both )
    {
        if ( server_socket->reply_macs.gateway_ipv4_known )
        {
            rocketnet_info( "ipv4 gateway ethernet address is %02x.%02x.%02x.%02x.%02x.%02x",
                            server_socket->reply_macs.gateway_ipv4[0],
                            server_socket->reply_macs.gateway_ipv4[1],
                            server_socket->reply_macs.gateway_ipv4[2],
                            server_socket->reply_macs.gateway_ipv4[3],
                            server_socket->reply_macs.gateway_ipv4[4],
                            server_socket->reply_macs.gateway_ipv4[5] );
        }
        else
        {
            rocketnet_warn( "no ipv4 gateway on %s: ipv4 replies go only to clients learned on link", interface_name );
        }
        if ( server_socket->reply_macs.gateway_ipv6_known )
        {
            rocketnet_info( "ipv6 gateway ethernet address is %02x.%02x.%02x.%02x.%02x.%02x",
                            server_socket->reply_macs.gateway_ipv6[0],
                            server_socket->reply_macs.gateway_ipv6[1],
                            server_socket->reply_macs.gateway_ipv6[2],
                            server_socket->reply_macs.gateway_ipv6[3],
                            server_socket->reply_macs.gateway_ipv6[4],
                            server_socket->reply_macs.gateway_ipv6[5] );
        }
        else
        {
            rocketnet_warn( "no ipv6 gateway on %s: ipv6 replies go only to clients learned on link", interface_name );
        }
    }
    else if ( server_socket->gateway_known )
    {
        rocketnet_info( "gateway ethernet address is %02x.%02x.%02x.%02x.%02x.%02x",
                        server_socket->gateway_ethernet_address[0],
                        server_socket->gateway_ethernet_address[1],
                        server_socket->gateway_ethernet_address[2],
                        server_socket->gateway_ethernet_address[3],
                        server_socket->gateway_ethernet_address[4],
                        server_socket->gateway_ethernet_address[5] );
    }
    else
    {
        rocketnet_warn( "server found no gateway on %s: replies go only to clients learned on link, and a reply to an unlearned address is refused", interface_name );
    }

    // replies go to the source MAC learned from each answered client, else
    // to the gateway

    if ( !serves_both )
    {
        rocketnet_xdp_reply_macs_reset( &server_socket->reply_macs, server_socket->gateway_known ? server_socket->gateway_ethernet_address : NULL );
    }

    // the gateway refresh resolves the served families again on its period;
    // ROCKETNET_GATEWAY_ETHERNET_ADDRESS names the gateway for the server's life

    char gateway_override[64];
    const int gateway_override_found = rocketnet_platform_getenv( "ROCKETNET_GATEWAY_ETHERNET_ADDRESS", gateway_override, sizeof( gateway_override ) );
    server_socket->gateway_refresh.enabled = !( gateway_override_found < 0 || ( gateway_override_found > 0 && gateway_override[0] != '\0' ) );
    server_socket->gateway_refresh.serves_both = serves_both != 0;
    server_socket->gateway_refresh.address_type = public_address.type;
    server_socket->gateway_resolve = rocketnet_server_socket_resolve_gateway;
    server_socket->gateway_resolve_context = server_socket;
    const size_t interface_name_bytes = strnlen( interface_name, sizeof( server_socket->interface_name ) - 1 );
    memcpy( server_socket->interface_name, interface_name, interface_name_bytes );
    server_socket->interface_name[interface_name_bytes] = '\0';

    // STATE IDENTITY (re-derived twice at review): the identity
    // input contains NOTHING process-derived -- a random 64-bit token
    // names the root, because pid+sequence fails deterministically in
    // containers (pid 1 always, the sequence resetting every restart).
    // the root's NAME carries the instance metadata a sweep needs to
    // judge staleness -- pid, process start time, and the host boot id --
    // because bpffs holds no regular files, and a directory name is
    // atomic with the mkdir that claims it:
    //
    //     rocketnet_xdp_<token16>_<pid>_<starttime>_<bootid32>
    //
    // (underscore-delimited: bpffs refuses '.' in names)
    //
    // the root is created by THIS create's own mkdir and never adopted
    // (an existing path -- astronomically unlikely under a random token --
    // refuses loudly rather than letting LIBBPF_PIN_BY_NAME resurrect
    // someone else's state). the four pin paths under it are recorded BY
    // CONSTRUCTION here, at mkdir, since their names are deterministic:
    // every failure path from here on unlinks exactly the recorded paths
    // and removes the root, so no create outcome -- grant, refusal, or
    // mid-create failure -- leaves state behind. only a crash can, and
    // the operator's deliberate sweep judges those by the metadata in the
    // name.

    {
        const uint64_t token = rocketnet_random_uint64();

        char boot_id[64] = "unknown";
        {
            char raw[128];
            if ( rocketnet_server_socket_read_sysfs( "/proc/sys/kernel/random/boot_id", raw, sizeof( raw ) ) )
            {
                int j = 0;
                for ( int i = 0; raw[i] != '\0' && j < (int) sizeof( boot_id ) - 1; i++ )
                {
                    if ( raw[i] != '-' )
                    {
                        boot_id[j++] = raw[i];
                    }
                }
                boot_id[j] = '\0';
            }
        }

        uint64_t start_time = 0;
        {
            char stat_line[1024];
            if ( rocketnet_server_socket_read_sysfs( "/proc/self/stat", stat_line, sizeof( stat_line ) ) )
            {
                const char * cursor = strrchr( stat_line, ')' );        // comm may contain spaces; fields resume after the last ')'
                if ( cursor )
                {
                    cursor++;
                    for ( int field = 0; field < 19 && cursor; field++ )        // state is field 3 overall; starttime is field 22 = 19 fields later
                    {
                        cursor = strchr( cursor + 1, ' ' );
                    }
                    if ( cursor )
                    {
                        start_time = strtoull( cursor + 1, NULL, 10 );
                    }
                }
            }
        }

        snprintf( server_socket->pin_root, sizeof( server_socket->pin_root ), "/sys/fs/bpf/rocketnet_xdp_%016" PRIx64 "_%d_%" PRIu64 "_%s",
                  token, (int) getpid(), start_time, boot_id );
    }

    if ( mkdir( server_socket->pin_root, 0700 ) != 0 )
    {
        // each errno is its own operator errand, named as one

        if ( errno == EEXIST )
        {
            rocketnet_error( "pin root %s already exists: stale state is never adopted -- sweep deliberately with scripts/rocketnet-provision sweep, or remove it by hand", server_socket->pin_root );
        }
        else if ( errno == ENOENT )
        {
            rocketnet_error( "could not create pin root %s: bpffs is not mounted (mount -t bpf bpf /sys/fs/bpf)", server_socket->pin_root );
        }
        else
        {
            rocketnet_error( "could not create pin root %s (%s)", server_socket->pin_root, rocketnet_platform_socket_error_text( errno ).text );
        }

        server_socket->pin_root[0] = '\0';
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    server_socket->pin_root_created = true;

    // the pins recorded by construction, at the moment the root exists

    {
        static const char * pinned_map_names[4] = { "server_xdp_config_map", "server_xdp_socket_map", "server_xdp_stats_map", "server_xdp_replay_map" };

        for ( int i = 0; i < 4; i++ )
        {
            snprintf( server_socket->pinned_paths[i], sizeof( server_socket->pinned_paths[0] ), "%s/%s", server_socket->pin_root, pinned_map_names[i] );
        }

        server_socket->num_pinned = 4;
    }

    // load the server_xdp program and attach it to the network interface.
    // server_xdp.o is compiled at build time and embedded as bytes
    // (cmake/EmbedXdp.cmake): it opens from memory, with no compiler, no
    // temporary directory and no child process on the server host.

    rocketnet_info( "loading server_xdp..." );

    {
        // the open opts carry this instance's pin root, so LIBBPF_PIN_BY_NAME
        // pins land under it -- never under a name another instance shares

        struct bpf_object_open_opts open_opts;
        memset( &open_opts, 0, sizeof( open_opts ) );
        open_opts.sz = sizeof( open_opts );
        open_opts.object_name = "server_xdp";
        open_opts.pin_root_path = server_socket->pin_root;

        struct bpf_object * object = bpf_object__open_mem( rocketnet_server_xdp_o, rocketnet_server_xdp_o_len, &open_opts );
        if ( !object || libbpf_get_error( object ) )
        {
            rocketnet_error( "could not load server_xdp program" );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        server_socket->program_object = object;

        // the kernel replay map holds an entry for every client of this
        // server's configured max_clients (rocketnet_xdp_replay_entries), set
        // before the object loads; the embedded program's
        // ROCKETNET_XDP_REPLAY_MAX_ENTRIES is the most it may hold

        struct bpf_map * replay_map = bpf_object__find_map_by_name( object, "server_xdp_replay_map" );
        if ( !replay_map || bpf_map__set_max_entries( replay_map, rocketnet_xdp_replay_entries( max_clients ) ) != 0 )
        {
            rocketnet_error( "could not size the server_xdp replay map for %d clients", max_clients );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        rocketnet_xdp_program_t * program = rocketnet_xdp_program_open( object );
        if ( !program )
        {
            rocketnet_error( "could not load server_xdp program" );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        server_socket->program = program;
    }

    rocketnet_info( "server_xdp loaded successfully." );

    rocketnet_info( "attaching server_xdp to network interface %s", xdp_interface_name );

    // native (driver) mode only. Generic (skb) mode runs the program after
    // the kernel has built an skb for every frame, the slow path this
    // transport exists to avoid, so a device whose driver cannot attach
    // natively refuses the create by name: "auto" falls to the next
    // transport, a pin on xdp refuses the server start

    const int ret = rocketnet_xdp_program_attach( server_socket->program, server_socket->xdp_interface_index, false );
    if ( ret != 0 )
    {
        // the driver's refusal is named as it came (errno and the device's
        // MTU): a driver with native XDP also refuses it for its own
        // reasons, an MTU above its XDP limit among them, so the message
        // does not guess

        const int attach_errno = ret < 0 ? -ret : ret;
        rocketnet_error( "xdp transport refused: server_xdp could not attach in native mode to %s (%s; mtu %d); generic (skb) mode is not used. the driver refused the attach: it may lack native XDP, or refuse it at this MTU or channel setup. use a NIC and setup its driver attaches natively, or another transport",
                         xdp_interface_name, rocketnet_platform_socket_error_text( attach_errno ).text, get_interface_mtu( xdp_interface_name ) );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    server_socket->attached_native = true;
    rocketnet_info( "server_xdp attached in native mode to %s", xdp_interface_name );

    // allow unlimited locking of memory, so all memory needed for packet buffers can be locked

    struct rlimit rlim = { RLIM_INFINITY, RLIM_INFINITY };

    if ( setrlimit( RLIMIT_MEMLOCK, &rlim ) )
    {
        rocketnet_error( "server could not setrlimit" );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    // get file descriptors for maps so we can communicate with the server_xdp
    // program running in kernel space -- under this instance's own pin root

    // the SAME recorded paths destroy will unlink: one construction, one
    // bound, no re-derivation to drift

    server_socket->config_map_fd = bpf_obj_get( server_socket->pinned_paths[0] );
    if ( server_socket->config_map_fd < 0 )
    {
        rocketnet_error( "server could not get config map: %s", rocketnet_platform_socket_error_text( errno ).text );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    server_socket->socket_map_fd = bpf_obj_get( server_socket->pinned_paths[1] );
    if ( server_socket->socket_map_fd < 0 )
    {
        rocketnet_error( "server could not get socket map: %s", rocketnet_platform_socket_error_text( errno ).text );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    server_socket->stats_map_fd = bpf_obj_get( server_socket->pinned_paths[2] );
    if ( server_socket->stats_map_fd < 0 )
    {
        rocketnet_error( "server could not get stats map: %s", rocketnet_platform_socket_error_text( errno ).text );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    // libbpf reads and allocates for this on its first call: here, not on
    // the frame path of the first counters read
    server_socket->stats_num_cpus = libbpf_num_possible_cpus();

    server_socket->replay_map_fd = bpf_obj_get( server_socket->pinned_paths[3] );
    if ( server_socket->replay_map_fd < 0 )
    {
        rocketnet_error( "server could not get replay map: %s", rocketnet_platform_socket_error_text( errno ).text );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    // configure the kernel prefilter: the destination it accepts and the
    // per-title filter value and epoch. until this write the program passes
    // every frame but undeliverable runt IP frames, so a server that fails
    // before this point never black-holed the box's other traffic.

    {
        struct rocketnet_server_xdp_config_t config;
        memset( &config, 0, sizeof( config ) );

        // the server's own family gets its public address. the other
        // family's slot gets that family's loopback address (127.0.0.1, ::1)
        // rather than zero, because zero accepts any destination: a NIC never
        // delivers a loopback destination (the stack drops it as martian), so
        // the program redirects only this server's family and passes the
        // other family's traffic to the kernel untouched

        if ( serves_both )
        {
            // Both destinations. A loopback placeholder would pass the other family.
            memcpy( &config.public_address, server_socket->ipv4_address.data.ipv4, 4 );
            rocketnet_server_socket_ipv6_bytes( &server_socket->ipv6_address, config.public_address_ipv6 );
        }
        else if ( public_address.type == ROCKETNET_ADDRESS_IPV4 )
        {
            memcpy( &config.public_address, public_address.data.ipv4, 4 );     // network order
            config.public_address_ipv6[15] = 1;
        }
        else
        {
            config.public_address = htonl( INADDR_LOOPBACK );
            rocketnet_server_socket_ipv6_bytes( &public_address, config.public_address_ipv6 );
        }

        config.public_port = rocketnet_platform_htons( public_address.port );
        memcpy( config.packet_filter, packet_filter, ROCKETNET_FILTER_VALUE_BYTES );
        config.filter_epoch = ROCKETNET_FILTER_EPOCH_UNKEYED;
        config.vlan_id = rocketnet_platform_htons( server_socket->vlan_id );     // 0 untagged: the bytes an untagged server always wrote

        __u32 key = 0;
        if ( bpf_map_update_elem( server_socket->config_map_fd, &key, &config, BPF_ANY ) != 0 )
        {
            rocketnet_error( "server could not write config map: %s", rocketnet_platform_socket_error_text( errno ).text );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }
    }

    // initialize server xdp sockets (one socket per-NIC queue)

    server_socket->socket = rocketnet_xdp_allocate_queues( server_socket->context, num_queues, low_bandwidth );
    if ( server_socket->socket == NULL )
    {
        rocketnet_create_status( create_status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        rocketnet_error( "server could not allocate sockets" );
        rocketnet_server_socket_abort_create( server_socket );
        return NULL;
    }

    const auto geometry = rocketnet_xdp_geometry( low_bandwidth );

    for ( int queue = 0; queue < num_queues; queue++ )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];

        socket->queue = queue;
        socket->num_os_cpus = num_os_cpus;

#if defined( ROCKETNET_DEV ) && ROCKETNET_DEV
        // development-only failure seam: ROCKETNET_TEST_XDP_FAIL_AT_QUEUE=<n>
        // fails create at the top of queue n, after the earlier queues are
        // fully built (their mutexes created, their xdp threads running) and
        // before queue n creates anything, so destroy meets a queue whose
        // mutexes were never created (xdp_create_fails_part_way_tears_down
        // in tests/test_xdp_filter.cpp)
        {
            char fail_at_queue[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
            if ( rocketnet_platform_getenv( "ROCKETNET_TEST_XDP_FAIL_AT_QUEUE", fail_at_queue, sizeof( fail_at_queue ) ) > 0 && atoi( fail_at_queue ) == queue )
            {
                rocketnet_error( "server xdp create failed at queue %d (injected by ROCKETNET_TEST_XDP_FAIL_AT_QUEUE)", queue );
                rocketnet_server_socket_abort_create( server_socket );
                return NULL;
            }
        }
#endif // #if defined( ROCKETNET_DEV ) && ROCKETNET_DEV

        // Send frames first, then the receive frames supplied to the fill ring.
        const int buffer_size = geometry.umem_bytes();

        if ( posix_memalign( &socket->buffer, (size_t) getpagesize(), (size_t) buffer_size ) )
        {
            socket->buffer = NULL;              // destroy removes the count only for a granted block
            rocketnet_create_status( create_status, ROCKETNET_STATUS_OUT_OF_MEMORY );
            rocketnet_error( "server could not allocate buffer" );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        rocketnet_direct_allocation_add( (uint64_t) buffer_size );

        // create umem and xdp socket: zero copy first, copy if the transport refuses the zero-copy bind.
        // A refused bind leaves the umem's rings set, so the fallback starts from a fresh umem.

        int result = 0;

        for ( int attempt = 0; attempt < 2; attempt++ )
        {
            const bool zero_copy = attempt == 0;

            struct xsk_umem_config umem_config;
            rocketnet_xdp_umem_config( &umem_config, (uint32_t) geometry.fill_ring() );

            result = xsk_umem__create( &socket->umem, socket->buffer, (__u64) buffer_size, &socket->fill_queue, &socket->complete_queue, &umem_config );
            if ( result )
            {
                rocketnet_error( "server could not create umem: %s", rocketnet_platform_socket_error_text( -result ).text );
                rocketnet_server_socket_abort_create( server_socket );
                return NULL;
            }

            struct xsk_socket_config xsk_config;
            rocketnet_xdp_socket_config( &xsk_config, (uint32_t) geometry.rx, (uint32_t) geometry.tx, zero_copy );

            result = xsk_socket__create( &socket->xsk, xdp_interface_name, (__u32) queue, socket->umem, &socket->receive_queue, &socket->send_queue, &xsk_config );
            if ( result == 0 )
            {
                break;
            }

            socket->xsk = NULL;

            if ( !zero_copy )
            {
                rocketnet_error( "server could not create xsk socket for queue %d: %s", queue, rocketnet_platform_socket_error_text( -result ).text );
                rocketnet_server_socket_abort_create( server_socket );
                return NULL;
            }

            rocketnet_info( "server xdp queue %d refused the zero copy bind (%s), binding in copy mode", queue, rocketnet_platform_socket_error_text( -result ).text );

            xsk_umem__delete( socket->umem );
            socket->umem = NULL;
        }

        // the kernel's fill, completion, receive and send rings, mapped by
        // libxdp at the umem and socket creates: their descriptor bytes join
        // the direct allocation count until destroy deletes them

        socket->ring_bytes = (uint64_t) ( geometry.fill_ring() + XSK_RING_CONS__DEFAULT_NUM_DESCS ) * sizeof( uint64_t ) +
                             rocketnet_xdp_ring_bytes( low_bandwidth );
        rocketnet_direct_allocation_add( socket->ring_bytes );

        // record the mode the kernel bound

        struct xdp_options xdp_options;
        memset( &xdp_options, 0, sizeof( xdp_options ) );

        socklen_t xdp_options_length = sizeof( xdp_options );
        if ( getsockopt( xsk_socket__fd( socket->xsk ), SOL_XDP, XDP_OPTIONS, &xdp_options, &xdp_options_length ) != 0 )
        {
            rocketnet_error( "server could not read the xdp options for queue %d", queue );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        socket->zero_copy = ( xdp_options.flags & XDP_OPTIONS_ZEROCOPY ) != 0;

        // configure the xdp socket to receive packets from the xdp program

        __u32 key = (__u32) queue;
        __u32 value = (__u32) xsk_socket__fd( socket->xsk );

        if ( bpf_map_update_elem( server_socket->socket_map_fd, &key, &value, BPF_ANY ) < 0 )
        {
            rocketnet_error( "server failed to add xdp socket for queue %d to map", queue );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        // copy across data needed by the socket to send packets

        memcpy( socket->server_ethernet_address, server_socket->server_ethernet_address, ETH_ALEN );
        socket->link_mtu = server_socket->link_mtu;
        socket->vlan_id = server_socket->vlan_id;
        socket->server_address = public_address;
        socket->serves_both = server_socket->serves_both;
        if ( server_socket->serves_both )
        {
            socket->ipv4_address = server_socket->ipv4_address;
            socket->ipv6_address = server_socket->ipv6_address;
        }

        // initialize send frame allocator

        rocketnet_assert( geometry.tx <= geometry.send_frames / 2 );
        rocketnet_assert( geometry.rx <= geometry.send_frames / 2 );

        for ( int j = 0; j < geometry.send_frames; j++ )
        {
            socket->send_frames[j] = (uint64_t) ( j * ROCKETNET_XDP_FRAME_SIZE );
        }

        socket->num_free_send_frames = geometry.send_frames;

        // make sure we start off with the correct send buffer index

        socket->send_flow_index.store( socket->send_handoff.producer, std::memory_order_relaxed );

        // populate fill ring for packets to be received in, once: every frame
        // of the receive region goes on it, and a received frame goes back to
        // it, never to a free list. The ring has room for twice these frames
        // in both profiles, so the worker always has a slot to
        // hand a frame back in

        {
            uint32_t index;
            result = (int) xsk_ring_prod__reserve( &socket->fill_queue, (uint32_t) geometry.fill_frames, &index );
            if ( result != geometry.fill_frames )
            {
                rocketnet_error( "server failed to populate fill queue: %d", result );
                rocketnet_server_socket_abort_create( server_socket );
                return NULL;
            }

            for ( int i = 0; i < geometry.fill_frames; i++ )
            {
                *xsk_ring_prod__fill_addr( &socket->fill_queue, index + (uint32_t) i ) =
                    (uint64_t) ( geometry.send_frames + i ) * ROCKETNET_XDP_FRAME_SIZE;
            }

            xsk_ring_prod__submit( &socket->fill_queue, (uint32_t) geometry.fill_frames );
        }

        // create send mutex

        if ( !rocketnet_platform_mutex_create( &socket->send_mutex ) )
        {
            rocketnet_error( "failed to create send mutex for queue %d", queue );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        // create receive mutex

        if ( !rocketnet_platform_mutex_create( &socket->receive_mutex ) )
        {
            rocketnet_error( "failed to create receive mutex for queue %d", queue );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }

        // start xdp thread

        rocketnet_info( "starting xdp thread for socket queue %d", socket->queue );

        socket->xdp_thread = rocketnet_platform_thread_create( server_socket->context, rocketnet_server_socket_xdp_thread_function, socket, create_status );
        if ( !socket->xdp_thread )
        {
            rocketnet_error( "server could not create xdp thread %d", queue );
            rocketnet_server_socket_abort_create( server_socket );
            return NULL;
        }
    }

    // the bound mode, once per server: zero copy or copy (each queue's mode is on its socket)

    int zero_copy_queues = 0;

    for ( int queue = 0; queue < num_queues; queue++ )
    {
        if ( server_socket->socket[queue].zero_copy )
        {
            zero_copy_queues++;
        }
    }

    if ( zero_copy_queues == num_queues )
    {
        rocketnet_info( "server xdp sockets bound in zero copy mode on %s", xdp_interface_name );
    }
    else if ( zero_copy_queues == 0 )
    {
        rocketnet_info( "server xdp sockets bound in copy mode on %s", xdp_interface_name );
    }
    else
    {
        rocketnet_info( "server xdp sockets bound in zero copy mode on %d of %d queues and copy mode on the rest on %s", zero_copy_queues, num_queues, xdp_interface_name );
    }

    // R4 again, read only, now the program is attached and the sockets are
    // bound: a driver that rebuilds its queue vectors on the attach (ixgbe)
    // has put them back on the default affinity after the pre-flight passed.
    // The library never changes interrupt affinity (standard/TRANSPORT.md
    // t2 rule 5); one warning names the command that does.

    {
        char first_off[256];
        const int off = rocketnet_server_socket_queue_irqs_off_worker( "", xdp_interface_name, num_queues, num_os_cpus, first_off, sizeof( first_off ) );
        if ( off > 0 )
        {
            char command[512];
            // the address's interface: given a VLAN device, the script
            // resolves the parent itself
            rocketnet_server_socket_provision_command( command, sizeof( command ), interface_name, num_queues, num_os_cpus, "repin" );
            rocketnet_warn( "xdp: attaching server_xdp moved %d of %s's %d queue interrupts off their xdp threads' cpus (%s): the driver most likely rebuilt its vectors on the attach (or something changed them since the pre-flight), so each packet on those queues takes its interrupt on another core. run %s now (docs/DEPLOYING.md, step 4a)",
                            off, xdp_interface_name, num_queues, first_off, command );
        }
    }

    // the server has started successfully

    char address_string[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    rocketnet_info( "server started on %s [xdp]", rocketnet_address_to_string( &public_address, address_string ) );

    server_socket->public_address = public_address;
    server_socket->state = ROCKETNET_SERVER_SOCKET_RUNNING;

    return server_socket;
}

void rocketnet_server_socket_destroy( rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    const bool stopped = rocketnet_server_socket_stopped( server_socket );
    rocketnet_assert( stopped );
    if ( !stopped )
    {
        return;
    }

    if ( server_socket->program != NULL )
    {
        if ( server_socket->attached_native )
        {
            const int result = rocketnet_xdp_program_detach( server_socket->program, server_socket->xdp_interface_index, false );
            if ( result != 0 )
            {
                char xdp_interface_name[IF_NAMESIZE] = { 0 };
                const bool named = if_indextoname( (unsigned int) server_socket->xdp_interface_index, xdp_interface_name ) != NULL;
                rocketnet_error( "could not detach server_xdp program (native) from interface %s (index %d, errno %d)", named ? xdp_interface_name : "?", server_socket->xdp_interface_index, -result );
            }
        }

        rocketnet_xdp_program_close( server_socket->program );
    }

    if ( server_socket->program_object != NULL )
    {
        bpf_object__close( server_socket->program_object );
    }

    if ( server_socket->config_map_fd >= 0 )
    {
        close( server_socket->config_map_fd );
    }
    if ( server_socket->socket_map_fd >= 0 )
    {
        close( server_socket->socket_map_fd );
    }
    if ( server_socket->stats_map_fd >= 0 )
    {
        close( server_socket->stats_map_fd );
    }
    if ( server_socket->replay_map_fd >= 0 )
    {
        close( server_socket->replay_map_fd );
    }

    rocketnet_server_socket_sized_destroy( server_socket, server_socket->context );

    // this instance's bpffs state goes with it: the paths recorded by
    // construction at mkdir -- so EVERY create outcome that reaches
    // destroy, mid-create failures included, unlinks them all (a pin that
    // never came to exist unlinks as a harmless ENOENT) -- and only the
    // directory this instance's own mkdir made. a directory that will not
    // empty is refused loudly, naming the operator's sweep.

    for ( int i = 0; i < server_socket->num_pinned; i++ )
    {
        unlink( server_socket->pinned_paths[i] );
    }

    if ( server_socket->pin_root_created && rmdir( server_socket->pin_root ) != 0 )
    {
        rocketnet_warn( "could not remove pin root %s (%s): sweep deliberately with scripts/rocketnet-provision sweep", server_socket->pin_root, rocketnet_platform_socket_error_text( errno ).text );
    }

    // the queue array is allocated late in create, so a create that failed
    // before it exists reaches here with num_queues already set and the
    // array still null -- walk it only when it is real

    for ( int i = 0; server_socket->socket != NULL && i < server_socket->num_queues; i++ )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[i];

        // stop xdp thread

        if ( socket->xdp_thread )
        {
            rocketnet_platform_thread_join( socket->xdp_thread );
            rocketnet_platform_thread_destroy( socket->xdp_thread );
        }

        // destroy mutexes: a create that failed part way reaches here with
        // later queues' mutexes never created, so only a created one is
        // destroyed, as rocketnet_server_iocp_destroy guards its mutexes

        if ( socket->send_mutex.ok )
        {
            rocketnet_platform_mutex_destroy( &socket->send_mutex );
        }
        if ( socket->receive_mutex.ok )
        {
            rocketnet_platform_mutex_destroy( &socket->receive_mutex );
        }

        // destroy xdp socket

        if ( socket->xsk )
        {
            xsk_socket__delete( socket->xsk );
        }

        if ( socket->umem )
        {
            xsk_umem__delete( socket->umem );
        }

        if ( socket->ring_bytes )
        {
            rocketnet_direct_allocation_remove( socket->ring_bytes );
            socket->ring_bytes = 0;
        }

        if ( socket->buffer )
        {
            free( socket->buffer );
            rocketnet_direct_allocation_remove( (uint64_t) socket->geometry.umem_bytes() );
        }

        socket->~rocketnet_server_xdp_socket_t();
    }

    rocketnet_free( server_socket->context, server_socket->socket );

    void * allocation_context = server_socket->context;
    server_socket->~rocketnet_server_socket_t();
    rocketnet_free( allocation_context, server_socket );
}

void rocketnet_server_socket_stop( rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    server_socket->state = ROCKETNET_SERVER_SOCKET_STOPPING;
    for ( int i = 0; server_socket->socket && i < server_socket->num_queues; ++i )
    {
        server_socket->socket[i].quit.store( true, std::memory_order_release );
    }
}

// Main, once, when stopped first finds every worker exited (its acquire), so
// main owns every buffer and ring: what the workers received that main never
// returned is counted RECEIVE_DROP_STOPPED. That is the unread tail, main's
// buffer past its cursor, committed or not, the worker's own buffer when it had
// moved on, and the frames on the RX ring at that time.
// Main takes nothing after stop (rocketnet_server_socket_receive_packets),
// so nothing is counted twice. The gso server's count is the same
// (proofs/tla/RNGsoHandoff.tla StopCount).
static void rocketnet_server_socket_count_stopped( rocketnet_server_socket_t * server_socket )
{
    for ( int i = 0; server_socket->socket && i < server_socket->num_queues; ++i )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[i];
        struct rocketnet_receive_handoff_t * handoff = &socket->receive_handoff;

        server_socket->receive_dropped_stopped += handoff->tail_end - handoff->tail_cursor;

        const uint32_t held = socket->receive_buffer[handoff->main].num_packets;
        if ( handoff->main_cursor < held )
        {
            server_socket->receive_dropped_stopped += held - handoff->main_cursor;
        }

        if ( handoff->worker != handoff->main )
        {
            server_socket->receive_dropped_stopped += socket->receive_buffer[handoff->worker].num_packets;
        }

        // a create that failed has queues without a ring
        if ( socket->xsk )
        {
            server_socket->receive_dropped_stopped += (uint32_t) ( __atomic_load_n( socket->receive_queue.producer, __ATOMIC_ACQUIRE ) - *socket->receive_queue.consumer );
        }
    }
}

// the driver's receive_drop_totals. Main thread. The frames dropped before a
// datagram was read from them are XDP_RECEIVE_FRAME_DROPPED, not here
void rocketnet_server_socket_receive_drop_totals( rocketnet_server_socket_t * server_socket, uint64_t * values )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( values );
    memset( values, 0, ROCKETNET_RECEIVE_NUM_DROPS * sizeof( uint64_t ) );
    values[ROCKETNET_RECEIVE_DROP_STOPPED] = server_socket->receive_dropped_stopped;
}

bool rocketnet_server_socket_stopped( rocketnet_server_socket_t * server_socket )
{
    if ( !server_socket || server_socket->state == ROCKETNET_SERVER_SOCKET_RUNNING )
    {
        return false;
    }
    for ( int i = 0; server_socket->socket && i < server_socket->num_queues; ++i )
    {
        if ( server_socket->socket[i].xdp_thread &&
             !server_socket->socket[i].stopped.load( std::memory_order_acquire ) )
        {
            return false;
        }
    }
    server_socket->state = ROCKETNET_SERVER_SOCKET_STOPPED;
    if ( !server_socket->stop_counted )
    {
        server_socket->stop_counted = true;
        rocketnet_server_socket_count_stopped( server_socket );
    }

    return true;
}

// the staging slot a finish or abort names, from the byte offset of its
// packet pointer past the staging buffer's first slot: a negative, unaligned
// or past-the-end offset is refused (-1) BEFORE it is divided, since C
// division truncates toward zero and would map -4095..-1 to slot 0. a
// pointer from before the last flip lands here too, and fails closed as a
// lost packet instead of an out-of-bounds write

int rocketnet_server_socket_send_slot( ptrdiff_t offset )
{
    return rocketnet_send_queue_slot( offset, ROCKETNET_XDP_FRAME_SIZE, ROCKETNET_XDP_SEND_QUEUE_SIZE );
}

// the TX queue for a destination: a hash of its address bytes and port, so
// every packet and fragment to one client goes through one queue and leaves
// in the order it was staged. the packet id carries the queue (id modulo the
// queue count), so finish and abort find it again (rocketnet_send_queue.h)

int rocketnet_server_socket_send_queue( const rocketnet_address_t * to, int num_queues )
{
    rocketnet_assert( to );
    rocketnet_assert( num_queues >= 1 );

    return rocketnet_send_queue_of( to, num_queues );
}

// proofs/tla/RNDriverSendStaging.tla XdpStart: stages a packet in the producer buffer
// being filled, or refuses it (NULL) when no producer buffer is filling.
// packet_id (may be NULL) gets the start's id from this queue's turn and
// the claimed slot (rocketnet_xdp_send_packet_id); a refused start's id
// names the queue and is never ROCKETNET_TRANSPORT_PACKET_UNREACHABLE

uint8_t * rocketnet_server_socket_start_packet_internal( struct rocketnet_server_socket_t * server_socket, uint64_t * packet_id, int queue, const rocketnet_address_t * to, const uint8_t * destination_mac )
{
    rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];

    if ( packet_id )
    {
        *packet_id = rocketnet_xdp_send_packet_id( 0, 0, socket->geometry.tx, server_socket->num_queues, queue );
    }

    const int flow_index = socket->send_flow_index.load( std::memory_order_acquire );
    if ( flow_index < 0 )
    {
        return NULL;
    }
    rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[flow_index];

    // the claim counts a refusal instead of logging on this hot path

    const int packet_index = rocketnet_xdp_send_claim( send_buffer->num_packets, socket->geometry.tx, socket->send_refused_overflow );
    if ( packet_index < 0 )
    {
        return NULL;
    }

    if ( packet_id )
    {
        const uint64_t turn = socket->send_turn.load( std::memory_order_relaxed );
        *packet_id = rocketnet_xdp_send_packet_id( turn, packet_index, socket->geometry.tx, server_socket->num_queues, queue );
    }

    // proofs/tla/RNXdpGatewayRefresh.tla ReadHigh and ReadLow: a fill copies
    // the reply MAC, the gateway's for an unlearned address, into the staged
    // packet; the xdp thread sends this copy and never reads the table

    send_buffer->packet_info[packet_index].to = *to;
    send_buffer->packet_info[packet_index].packet_bytes = 0;
    memcpy( send_buffer->packet_info[packet_index].destination_mac, destination_mac, ETH_ALEN );

    const uintptr_t learned_begin = (uintptr_t) &server_socket->reply_macs.entries[0];
    const uintptr_t learned_end = (uintptr_t) &server_socket->reply_macs.entries[(size_t) server_socket->reply_macs.mask + 1];
    send_buffer->packet_info[packet_index].mac_learned = (uintptr_t) destination_mac >= learned_begin && (uintptr_t) destination_mac < learned_end;

    return &send_buffer->packet_data[packet_index][0];
}

// proofs/tla/ServerStopSpread.tla Room: the fewest free slots of any queue

int rocketnet_server_socket_send_room( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    int room = server_socket->socket[0].geometry.tx;
    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        const int slots = rocketnet_server_socket_queue_room( &server_socket->socket[queue] );
        if ( slots < room )
        {
            room = slots;
        }
    }

    return room;
}

// the per-queue room the server's send reserve reads (rocketnet_driver.h
// send_queues, send_queue_of, send_room_queue). A queue's room is its free
// slots in the current producer buffer. From a fill thread during the fill
// phase these read only atomics: send_flow_index (acquire) and that
// buffer's num_packets (relaxed), each one whole value; fills only lower the
// room and a publish (main, outside the fill phase) only raises it. No lock
// is taken and nothing is written. A server with more queues than
// ROCKETNET_SERVER_MAX_SEND_QUEUES reads as one queue whose room is
// send_room, the fewest free slots of any queue.

static int rocketnet_server_socket_queue_room( rocketnet_server_xdp_socket_t * socket )
{
    const int flow_index = socket->send_flow_index.load( std::memory_order_acquire );
    if ( flow_index < 0 )
    {
        return 0;
    }
    const uint64_t used = socket->send_buffer[flow_index].num_packets.load( std::memory_order_relaxed );
    return used >= (uint64_t) socket->geometry.tx ? 0 : (int) ( (uint64_t) socket->geometry.tx - used );
}

int rocketnet_server_socket_send_queues( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    return server_socket->num_queues <= ROCKETNET_SERVER_MAX_SEND_QUEUES ? server_socket->num_queues : 1;
}

int rocketnet_server_socket_send_queue_of( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * to )
{
    rocketnet_assert( server_socket );
    if ( server_socket->num_queues > ROCKETNET_SERVER_MAX_SEND_QUEUES )
    {
        return 0;
    }
    return rocketnet_server_socket_send_queue( to, server_socket->num_queues );
}

int rocketnet_server_socket_send_room_queue( struct rocketnet_server_socket_t * server_socket, int queue )
{
    rocketnet_assert( server_socket );
    if ( server_socket->num_queues > ROCKETNET_SERVER_MAX_SEND_QUEUES )
    {
        return rocketnet_server_socket_send_room( server_socket );
    }
    rocketnet_assert( queue >= 0 && queue < server_socket->num_queues );
    if ( queue < 0 || queue >= server_socket->num_queues )
    {
        return 0;
    }
    return rocketnet_server_socket_queue_room( &server_socket->socket[queue] );
}

// proofs/tla/ServerStopSpread.tla RequestIoStop: every queue's buffers back
// with its producer, the producer empty; proofs/tla/RNXdpSendDrain.tla
// SendIdle: the TX ring drained too, or the queue given up on

bool rocketnet_server_socket_send_idle( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];

        // A queue whose worker's last TX wakeup failed hard, or whose TX
        // ring stalled during this stop, cannot drain its ring: give up on
        // it before waiting on its buffers or mutex.

        const int hard_send_error = socket->send_hard_error.load( std::memory_order_relaxed );
        const bool stalled = socket->send_stalled.load( std::memory_order_relaxed );
        if ( rocketnet_xdp_send_queue_released( hard_send_error, stalled, false, false ) )
        {
            continue;
        }

        const int flow_index = socket->send_flow_index.load( std::memory_order_acquire );
        if ( flow_index >= 0 && socket->send_buffer[flow_index].num_packets.load( std::memory_order_relaxed ) != 0 )
        {
            return false;
        }
        if ( !rocketnet_platform_mutex_try_acquire( &socket->send_mutex ) )
        {
            return false;
        }
        const bool handoff_idle = socket->send_handoff.ready_count == 0 && socket->send_handoff.free_count == ROCKETNET_XDP_NUM_BUFFERS - 1 &&
                                  !socket->send_pending.load( std::memory_order_relaxed );
        rocketnet_platform_mutex_release( &socket->send_mutex );
        if ( !rocketnet_xdp_send_queue_released( hard_send_error, stalled, true, handoff_idle ) )
        {
            return false;
        }
    }

    return true;
}

// proofs/tla/RNXdpSendDrain.tla BeginShutdown: the stop has begun, so each
// queue's worker may give up on a TX ring that has stopped draining

void rocketnet_server_socket_begin_shutdown( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    for ( int queue = 0; server_socket->socket && queue < server_socket->num_queues; queue++ )
    {
        server_socket->socket[queue].send_draining.store( true, std::memory_order_relaxed );
    }
}

uint8_t * rocketnet_server_socket_start_packet( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * to, uint64_t * packet_id )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( to );
    rocketnet_assert( packet_id );

    // the reply-MAC rule (rocketnet_xdp_frame.h), before a send slot is
    // taken: a response the transport reserves while processing a receive
    // view passes that view's own from[] entry, which names the frame it
    // answers, used only with no gateway. no MAC (no gateway, nothing
    // learned, no frame answered) is a refusal the transport counts
    // (ROCKETNET_TRANSPORT_PACKET_UNREACHABLE)

    const uint8_t * answered_mac = NULL;
    const uintptr_t view_begin = (uintptr_t) &server_socket->process_packets.from[0];
    const uintptr_t view_end = (uintptr_t) &server_socket->process_packets.from[server_socket->process_packets.num_packets];
    const uintptr_t to_pointer = (uintptr_t) to;
    if ( to_pointer >= view_begin && to_pointer < view_end )
    {
        answered_mac = server_socket->process_eth[( to_pointer - view_begin ) / sizeof( rocketnet_address_t )];
    }

    uint64_t refused = 0;
    const uint8_t * destination_mac = rocketnet_xdp_reply_mac( &server_socket->reply_macs, to, answered_mac, &refused );
    if ( !destination_mac )
    {
        *packet_id = ROCKETNET_TRANSPORT_PACKET_UNREACHABLE;
        return NULL;
    }

    // one queue per destination; the id is a multiple of the queue count
    // plus the queue, so finish and abort recover the queue from the id

    const int queue = rocketnet_server_socket_send_queue( to, server_socket->num_queues );

    return rocketnet_server_socket_start_packet_internal( server_socket, packet_id, queue, to, destination_mac );
}

// proofs/tla/RNDriverSendStaging.tla XdpStart: finish writes the byte count of the packet slot start_packet staged in the producer buffer
// proofs/tla/RNDriverSendStaging.tla Publish: a pointer outside the producer buffer (one from before the last flip) is refused instead of rewriting a published packet

void rocketnet_server_socket_finish_packet( struct rocketnet_server_socket_t * server_socket, uint64_t packet_id, uint8_t * packet_data, int packet_bytes )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( packet_data );
    rocketnet_assert( packet_bytes > 0 );
    rocketnet_assert( packet_bytes <= ROCKETNET_RECEIVE_CEILING );

    const int queue = rocketnet_send_queue_of_packet( packet_id, server_socket->num_queues );

    rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];

    const int flow_index = socket->send_flow_index.load( std::memory_order_relaxed );
    if ( flow_index < 0 )
    {
        return;
    }
    rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[flow_index];

    const ptrdiff_t offset = ( packet_data - send_buffer->packet_data[0] );

    const int packet_index = rocketnet_server_socket_send_slot( offset );

    // derived from pointer arithmetic against the CURRENT staging buffer: a
    // pointer from before the last flip lands wildly out of range here, and
    // failing closed turns a contract violation into a lost packet instead
    // of an out-of-bounds write

    if ( packet_index < 0 || packet_index >= socket->geometry.tx )
    {
        return;
    }

    // a packet started before its client's MAC was learned took the gateway
    // (or the answered frame's MAC). The reply to a client's first
    // authenticated packet is that case: the transport reserves it after
    // the packet is processed and before client_accepted learns the MAC,
    // which is before this commit.
    // Taking the learned MAC here sends it the way the same update's
    // payloads go; through the gateway it takes the router's hairpin and
    // arrives after them, and the client is handed payloads before the
    // keep-alive that connects it. The table is written only by update,
    // never during a fill.

    rocketnet_server_socket_send_packet_info_t * info = &send_buffer->packet_info[packet_index];
    if ( !info->mac_learned )
    {
        const struct rocketnet_xdp_reply_mac_entry_t * entry = rocketnet_xdp_reply_macs_find( &server_socket->reply_macs, &info->to );
        if ( entry )
        {
            memcpy( info->destination_mac, entry->mac, ETH_ALEN );
            info->mac_learned = true;
        }
    }

    // the packet is complete wire bytes as the protocol wrote them; nothing
    // is prepended here -- the xdp thread adds the ethernet, ip and udp
    // headers when it copies the packet into its umem frame

    info->packet_bytes = (size_t) packet_bytes;
}

void rocketnet_server_socket_abort_packet( struct rocketnet_server_socket_t * server_socket, uint64_t packet_id, uint8_t * packet_data )
{
    rocketnet_assert( server_socket );

    const int queue = rocketnet_send_queue_of_packet( packet_id, server_socket->num_queues );

    rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];

    const int flow_index = socket->send_flow_index.load( std::memory_order_relaxed );
    if ( flow_index < 0 )
    {
        return;
    }
    rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[flow_index];

    const ptrdiff_t offset = ( packet_data - send_buffer->packet_data[0] );

    const int packet_index = rocketnet_server_socket_send_slot( offset );

    if ( packet_index < 0 || packet_index >= socket->geometry.tx )
    {
        return;
    }

    send_buffer->packet_info[packet_index].packet_bytes = 0;
}

// proofs/tla/RNXdpReplay.tla Commit, HoldGreetingUntilMarked: before a producer
// buffer is published, drop each keep-alive to a session whose first mark
// (a zero) the kernel refused, or that the buffer could not queue: the first
// keep-alive is how a client learns it is connected, so until the mark lands
// the client sends no session packet and the old session's entry drops
// nothing of the new session. Only keep-alives: the client refuses payloads
// before it is connected, and a disconnect still leaves. The keep-alive is
// sent again when next due. Main thread, like the commit; nothing is held in
// steady state, and the check is then one load per publish.

static void rocketnet_server_socket_hold_greetings( struct rocketnet_server_socket_t * server_socket, rocketnet_server_socket_send_buffer_t * send_buffer )
{
    const bool hold_all = server_socket->replay_hold_all_greetings;
    if ( !hold_all && !( server_socket->replay_marks && rocketnet_xdp_replay_marks_holding_greetings( server_socket->replay_marks ) ) )
    {
        return;
    }
    const uint64_t num_packets = send_buffer->num_packets.load( std::memory_order_relaxed );
    for ( int i = 0; (uint64_t) i < num_packets && i < server_socket->socket[0].geometry.tx; i++ )
    {
        rocketnet_server_socket_send_packet_info_t * info = &send_buffer->packet_info[i];

        // the wire bytes start at the frame's wire offset, the type first

        if ( info->packet_bytes == 0 || send_buffer->packet_data[i][ROCKETNET_FRAME_WIRE_OFFSET] != ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET )
        {
            continue;
        }
        if ( rocketnet_xdp_replay_sink_holds_greeting( server_socket->replay_marks, hold_all, &info->to ) )
        {
            info->packet_bytes = 0;
            server_socket->replay_greetings_held++;
        }
    }
}

void rocketnet_server_socket_send_packets( struct rocketnet_server_socket_t * server_socket )
{
    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];
        const int index = socket->send_flow_index.load( std::memory_order_relaxed );
        if ( index < 0 || socket->send_buffer[index].num_packets.load( std::memory_order_relaxed ) == 0 )
        {
            continue;
        }
        rocketnet_server_socket_hold_greetings( server_socket, &socket->send_buffer[index] );

        // a few tries, never a wait: the xdp thread takes this lock only to
        // claim a ready buffer or recycle a sent one. A publish put off is
        // counted, and the producer stays staged for the next call; the
        // fills of the next frame share its room
        // (rocketnet_xdp_handoff_lock)

        if ( !rocketnet_xdp_handoff_lock( [socket]()
                                          { return rocketnet_platform_mutex_try_acquire( &socket->send_mutex ); }, ROCKETNET_XDP_HANDOFF_TRIES ) )
        {
            continue;
        }
        // proofs/tla/RNDriverSendStaging.tla Publish (PublishWith, retaining the
        // producer): with no free replacement, keep
        // the producer and its complete packets staged. The next call retries
        // after worker recycle (WorkerRetire).

        if ( socket->send_handoff.publish() )
        {
            const int replacement = socket->send_handoff.producer;
            socket->send_ready.store( socket->send_handoff.ready_count, std::memory_order_release );
            rocketnet_platform_mutex_release( &socket->send_mutex );

            // This newly acquired buffer has no other owner. Reset work
            // stays outside the handoff lock, before publication to fills.
            // The turn moves before the new buffer is published, so every
            // fill of it reads the new turn (rocketnet_xdp_send_packet_id)

            socket->send_buffer[replacement].num_packets.store( 0, std::memory_order_relaxed );
            socket->send_buffer[replacement].packet_start_index = 0;
            socket->send_turn.fetch_add( 1, std::memory_order_relaxed );
            socket->send_flow_index.store( replacement, std::memory_order_release );
            continue;
        }

        rocketnet_platform_mutex_release( &socket->send_mutex );
    }
}


#ifndef ENOTSUPP
#define ENOTSUPP 524
#endif // #ifndef ENOTSUPP

// The replay high-water writer. Main thread only, like the rest of the server
// update path. Forget and mark append to the socket's pending buffer; commit
// applies them to the pinned map and resets the buffer keeping every forget
// the kernel refused, failures counted and named by call, never by key.

bool rocketnet_server_socket_replay_forget( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * address )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( address );
    rocketnet_assert( server_socket->replay_marks );

    return rocketnet_xdp_replay_sink_forget( server_socket->replay_marks, &server_socket->reply_macs, address );
}

void rocketnet_server_socket_client_accepted( struct rocketnet_server_socket_t * server_socket, int view_index )
{
    rocketnet_assert( server_socket );
    if ( view_index < 0 || view_index >= server_socket->process_packets.num_packets )
    {
        return;
    }
    rocketnet_xdp_reply_macs_learn( &server_socket->reply_macs, &server_socket->process_packets.from[view_index], server_socket->process_eth[view_index] );
}

bool rocketnet_server_socket_replay_mark( struct rocketnet_server_socket_t * server_socket, const rocketnet_address_t * address, uint32_t high_water )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( address );
    rocketnet_assert( server_socket->replay_marks );

    return rocketnet_xdp_replay_sink_mark( server_socket->replay_marks, address, high_water, &server_socket->replay_zero_mark_refused );
}

static void rocketnet_server_socket_replay_commit_failed( struct rocketnet_server_socket_t * server_socket, const char * call )
{
    server_socket->replay_commit_failures++;
    rocketnet_debug( "replay commit: %s failed (%s)", call, rocketnet_platform_socket_error_text( errno ).text );
}

// the commit's calls into the kernel map for rocketnet_xdp_replay_apply: a
// delete batch and single delete of the forgets (a missing key is not a
// failure), an update batch and single update of the marks (BPF_ANY makes
// a repeat harmless)

static bool rocketnet_server_socket_replay_delete_batch( void * context, uint32_t first, uint32_t * batch_count )
{
    struct rocketnet_server_socket_t * server_socket = (struct rocketnet_server_socket_t *) context;
    struct bpf_map_batch_opts opts;
    memset( &opts, 0, sizeof( opts ) );
    opts.sz = sizeof( opts );
    __u32 count = *batch_count;
    const bool deleted = bpf_map_delete_batch( server_socket->replay_map_fd, &server_socket->replay_marks->forgets[first], &count, &opts ) == 0;
    *batch_count = count;
    return deleted;
}

static bool rocketnet_server_socket_replay_delete_single( void * context, uint32_t index )
{
    struct rocketnet_server_socket_t * server_socket = (struct rocketnet_server_socket_t *) context;
    if ( bpf_map_delete_elem( server_socket->replay_map_fd, &server_socket->replay_marks->forgets[index] ) != 0 && errno != ENOENT )
    {
        rocketnet_server_socket_replay_commit_failed( server_socket, "bpf_map_delete_elem" );
        return false;
    }
    return true;
}

static bool rocketnet_server_socket_replay_update_batch( void * context, uint32_t first, uint32_t * batch_count )
{
    struct rocketnet_server_socket_t * server_socket = (struct rocketnet_server_socket_t *) context;
    struct bpf_map_batch_opts opts;
    memset( &opts, 0, sizeof( opts ) );
    opts.sz = sizeof( opts );
    opts.elem_flags = BPF_ANY;
    __u32 count = *batch_count;
    const bool updated = bpf_map_update_batch( server_socket->replay_map_fd, &server_socket->replay_marks->mark_keys[first],
                                               &server_socket->replay_marks->mark_values[first], &count, &opts ) == 0;
    *batch_count = count;
    return updated;
}

static bool rocketnet_server_socket_replay_update_single( void * context, uint32_t index )
{
    struct rocketnet_server_socket_t * server_socket = (struct rocketnet_server_socket_t *) context;
    if ( bpf_map_update_elem( server_socket->replay_map_fd, &server_socket->replay_marks->mark_keys[index], &server_socket->replay_marks->mark_values[index], BPF_ANY ) != 0 )
    {
        rocketnet_server_socket_replay_commit_failed( server_socket, "bpf_map_update_elem" );
        return false;
    }
    return true;
}

void rocketnet_server_socket_replay_commit( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( server_socket->replay_marks );

    // the calls below count each kernel refusal in replay_commit_failures as
    // they make it; the buffer's own refusals are added after

    const uint64_t refused = rocketnet_xdp_replay_commit( server_socket->replay_marks, server_socket->replay_forget_failed, server_socket->replay_mark_applied,
                                                          rocketnet_server_socket_replay_delete_batch, rocketnet_server_socket_replay_delete_single,
                                                          rocketnet_server_socket_replay_update_batch, rocketnet_server_socket_replay_update_single,
                                                          server_socket, &server_socket->replay_zero_mark_refused, &server_socket->replay_hold_all_greetings );
    server_socket->replay_commit_failures += refused;
}

uint64_t rocketnet_server_socket_replay_commit_failures( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    return server_socket->replay_commit_failures;
}

uint64_t rocketnet_server_socket_replay_greetings_held( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    return server_socket->replay_greetings_held;
}

static_assert( ROCKETNET_XDP_NUM_BUFFERS == ROCKETNET_RECEIVE_HANDOFF_BUFFERS, "the receive handoff's roles index receive_buffer" );

// proofs/tla/RNReceiveHandoff.tla Commit: the end of an XDP worker pass. Under
// the receive mutex the worker makes its buffer's count visible to main and,
// when main has started on that buffer, moves to the free one, which main
// emptied before freeing it. The worker reads its own committed count
// outside the mutex (only the worker writes it) and commits only when the
// pass staged past it, or when its buffer is full and must move before the
// worker can stage again: an idle busy-poll pass takes no lock, and a full
// one whose buffer main has not started on takes it each pass until main
// starts on it (the old publish took it each pass with packets). Only
// indices and counts move under the mutex. Returns true when it committed.
static bool rocketnet_server_socket_end_receive_pass( rocketnet_server_xdp_socket_t * socket )
{
    struct rocketnet_receive_handoff_t * handoff = &socket->receive_handoff;
    const uint32_t count = socket->receive_buffer[handoff->worker].num_packets;
    if ( count == 0 || ( count == handoff->committed[handoff->worker] && count < (uint32_t) socket->geometry.rx ) )
    {
        return false;
    }
    rocketnet_platform_mutex_acquire( &socket->receive_mutex );
    rocketnet_receive_handoff_commit( handoff, count );
    rocketnet_platform_mutex_release( &socket->receive_mutex );
    return true;
}

#if ROCKETNET_DEV
// A fixture's server socket in the caller's raw storage, with its sized parts
// for the default configuration; the destruct frees them and leaves the
// storage to the caller. The allocation is a test's, so a refusal asserts.
static rocketnet_server_socket_t * rocketnet_server_socket_test_construct( void * storage )
{
    auto * server = new ( storage ) rocketnet_server_socket_t();
    const bool sized = rocketnet_server_socket_sized_create( server, NULL, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_assert( sized );
    (void) sized;
    return server;
}

static void rocketnet_server_socket_test_destruct( rocketnet_server_socket_t * server )
{
    rocketnet_server_socket_sized_destroy( server, NULL );
    server->~rocketnet_server_socket_t();
}

#if ROCKETNET_ASSERTS
static int rocketnet_server_socket_test_asserts;

static void rocketnet_server_socket_test_count_assert( const char * condition, const char * function, const char * file, int line )
{
    (void) condition;
    (void) function;
    (void) file;
    (void) line;
    rocketnet_server_socket_test_asserts++;
}
#endif // #if ROCKETNET_ASSERTS

// Exercise the native staging entry points without creating kernel resources.
static bool rocketnet_server_socket_test_profile( bool low_bandwidth )
{
    const int tx = low_bandwidth ? 4096 : ROCKETNET_XDP_SEND_QUEUE_SIZE;
    const int rx = 2 * tx;
    const uint64_t umem = (uint64_t) ( low_bandwidth ? 96 : 384 ) * 1024 * 1024;
    const uint64_t planned_bytes = sizeof( rocketnet_server_socket_t ) +
                                   rocketnet_server_socket_sized_bytes( ROCKETNET_DEFAULT_MAX_CLIENTS ) +
                                   sizeof( rocketnet_server_xdp_socket_t ) + (uint64_t) ( tx + rx ) * ROCKETNET_XDP_NUM_BUFFERS * ROCKETNET_XDP_FRAME_SIZE + umem;
    bool valid = rocketnet_server_socket_memory_required( 1, ROCKETNET_DEFAULT_MAX_CLIENTS, low_bandwidth ) == planned_bytes;
    valid &= rocketnet_xdp_umem_bytes( 2, low_bandwidth ) == 2 * umem;
    valid &= rocketnet_xdp_ring_bytes( low_bandwidth ) == (uint64_t) ( tx + rx ) * sizeof( struct xdp_desc );
    valid &= rocketnet_xdp_umem_bytes( 0, low_bandwidth ) == 0;
    valid &= rocketnet_xdp_umem_bytes( ROCKETNET_XDP_MAX_QUEUES + 1, low_bandwidth ) == 0;
    rocketnet_xdp_buffer_exchange_t<3> exchange;
    valid &= exchange.producer == 0;
    valid &= exchange.publish() && exchange.producer == 1;
    valid &= exchange.publish() && exchange.producer == 2;
    valid &= !exchange.publish() && exchange.producer == 2;
    valid &= exchange.claim() == 0;
    valid &= exchange.claim() == 1;
    exchange.recycle( 0 );
    valid &= exchange.publish() && exchange.producer == 0;
    valid &= exchange.claim() == 2;

#if ROCKETNET_ASSERTS
    // the producer always holds one buffer, so the free list holds at most
    // N - 1: a second recycle of a claimed buffer past that is caught
    rocketnet_server_socket_test_asserts = 0;
    rocketnet_assert_function( rocketnet_server_socket_test_count_assert );
    exchange.recycle( 2 );
    exchange.recycle( 1 );
    valid &= rocketnet_server_socket_test_asserts == 0;
    exchange.recycle( 1 );
    valid &= rocketnet_server_socket_test_asserts == 1;
    rocketnet_assert_function( NULL );
#endif // #if ROCKETNET_ASSERTS

    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1, low_bandwidth );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 1;
    server->socket = socket;

    const bool send_mutex_ok = rocketnet_platform_mutex_create( &socket->send_mutex );
    const bool receive_mutex_ok = rocketnet_platform_mutex_create( &socket->receive_mutex );
    if ( !send_mutex_ok || !receive_mutex_ok )
    {
        if ( send_mutex_ok )
        {
            rocketnet_platform_mutex_destroy( &socket->send_mutex );
        }
        if ( receive_mutex_ok )
        {
            rocketnet_platform_mutex_destroy( &socket->receive_mutex );
        }
        socket->~rocketnet_server_xdp_socket_t();
        rocketnet_server_socket_test_destruct( server );
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    socket->send_flow_index.store( socket->send_handoff.producer );

    // Room stays zero when a refused claim count crosses the 32-bit boundary.
    // In particular 2^32 must not narrow to an apparently empty buffer.
    const uint64_t claims[] = { 0, (uint64_t) tx - 1, (uint64_t) tx, 0xFFFFFFFFull, 0x100000000ull, UINT64_MAX };
    const int rooms[] = { tx, 1, 0, 0, 0, 0 };
    for ( int i = 0; i < 6; i++ )
    {
        socket->send_buffer[0].num_packets.store( claims[i], std::memory_order_relaxed );
        valid &= rocketnet_server_socket_send_room( server ) == rooms[i];
    }
    socket->send_buffer[0].num_packets.store( 0, std::memory_order_relaxed );

    static const uint8_t gateway_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 2 };
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, gateway_mac );

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;

    const auto geometry = socket->geometry;
    valid &= geometry.tx == tx && geometry.rx == rx && geometry.fill_frames == rx;
    xsk_umem_config config;
    rocketnet_xdp_umem_config( &config, (uint32_t) geometry.fill_ring() );
    valid &= config.frame_size == 4096 && config.fill_size == (uint32_t) ( 2 * rx );
    auto * end = reinterpret_cast<uint8_t *>( socket ) + rocketnet_xdp_queue_bytes( low_bandwidth );
    valid &= socket->receive_buffer[ROCKETNET_XDP_NUM_BUFFERS - 1].packet_data[rx - 1] + ROCKETNET_XDP_FRAME_SIZE == end;

    // Claim the last slot and check that the first excess claim is counted.
    socket->send_buffer[0].num_packets.store( (uint64_t) tx - 1 );
    uint64_t packet_id = 0;
    valid &= rocketnet_server_socket_start_packet( server, &to, &packet_id ) == socket->send_buffer[0].packet_data[tx - 1];
    valid &= rocketnet_server_socket_start_packet( server, &to, &packet_id ) == NULL;
    valid &= socket->send_refused_overflow.load() == 1 && rocketnet_server_socket_send_room( server ) == 0;
    socket->send_buffer[0].num_packets.store( 0 );
    uint8_t * packet = rocketnet_server_socket_start_packet( server, &to, &packet_id );
    valid &= packet == socket->send_buffer[0].packet_data[0];

    if ( packet )
    {
        rocketnet_server_socket_finish_packet( server, packet_id, packet, 64 );
        rocketnet_server_socket_send_packets( server );
        valid &= socket->send_flow_index.load() == 1;
        rocketnet_platform_mutex_acquire( &socket->send_mutex );

        const int worker_index = socket->send_handoff.claim();
        rocketnet_platform_mutex_release( &socket->send_mutex );
        valid &= worker_index == 0;
        valid &= socket->send_buffer[0].packet_info[0].packet_bytes == 64;
    }

    // the worker commits one staged packet and moves on (main shares its
    // buffer); main's call returns it in place, from the buffer the worker left
    socket->receive_buffer[0].num_packets = 1;
    socket->receive_buffer[0].packet_bytes[0] = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES;
    socket->receive_buffer[0].from[0] = to;
    valid &= rocketnet_server_socket_end_receive_pass( socket );
    valid &= socket->receive_handoff.worker == 1;
    rocketnet_server_socket_receive_packets( server );
    valid &= socket->receive_handoff.tail == 0 && socket->receive_handoff.main == 1;
    valid &= server->process_packets.num_packets == 1;
    valid &= server->process_packets.packet_data[0] == socket->receive_buffer[0].packet_data[0];

    // A failed game-thread try-lock may empty the expired, finished tail, but
    // the roles stay as they were until a call takes the lock.

    rocketnet_platform_mutex_acquire( &socket->receive_mutex );
    rocketnet_server_socket_receive_packets( server );
    valid &= socket->receive_handoff.tail == 0;
    valid &= socket->receive_buffer[0].num_packets == 0;
    valid &= server->process_packets.num_packets == 0;
    rocketnet_platform_mutex_release( &socket->receive_mutex );
    rocketnet_server_socket_receive_packets( server );
    valid &= socket->receive_handoff.tail == 0 && socket->receive_handoff.free == 2;
    valid &= socket->receive_buffer[0].num_packets == 0;

    // an idle pass commits nothing
    valid &= !rocketnet_server_socket_end_receive_pass( socket );

    if ( socket->send_mutex.ok )
    {
        rocketnet_platform_mutex_destroy( &socket->send_mutex );
    }
    if ( socket->receive_mutex.ok )
    {
        rocketnet_platform_mutex_destroy( &socket->receive_mutex );
    }
    socket->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

bool rocketnet_server_socket_test_buffer_exchange()
{
    return rocketnet_server_socket_test_profile( false ) && rocketnet_server_socket_test_profile( true );
}

// The receive handoff on a one-queue fixture with no kernel resources: the
// receive delivery check (sdk/rocketnet_receive_delivery_check.h) and the
// trace check's walk (tests/tla_trace_receive_handoff_xdp.cpp) step the
// worker's passes and main's calls on the calling thread. A pass stages
// datagrams into the worker's buffer as rocketnet_xdp_receive_take does and
// ends as the worker's pass does (rocketnet_server_socket_end_receive_pass);
// a call is rocketnet_server_socket_receive_packets. Each datagram carries its
// id in its first four bytes.

struct rocketnet_server_socket_test_receive_t
{
    void * server_storage;
    void * socket_storage;
    rocketnet_server_socket_t * server;
    rocketnet_server_xdp_socket_t * socket;
};

struct rocketnet_server_socket_test_receive_t * rocketnet_server_socket_test_receive_open()
{
    auto * fixture = (struct rocketnet_server_socket_test_receive_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_server_socket_test_receive_t ) );
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !fixture || !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        rocketnet_free( NULL, fixture );
        return NULL;
    }

    fixture->server_storage = server_storage;
    fixture->socket_storage = socket_storage;
    fixture->server = rocketnet_server_socket_test_construct( server_storage );
    // default-initialized: the members with initializers are set, and the
    // staging arrays (hundreds of MB) are left untouched until a pass writes
    // a slot, so the fixture's resident cost is the slots it uses
    fixture->socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    fixture->server->num_queues = 1;
    fixture->server->socket = fixture->socket;

    if ( !rocketnet_platform_mutex_create( &fixture->socket->receive_mutex ) )
    {
        fixture->socket->~rocketnet_server_xdp_socket_t();
        rocketnet_server_socket_test_destruct( fixture->server );
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        rocketnet_free( NULL, fixture );
        return NULL;
    }

    return fixture;
}

void rocketnet_server_socket_test_receive_close( struct rocketnet_server_socket_test_receive_t * fixture )
{
    if ( !fixture )
    {
        return;
    }
    rocketnet_platform_mutex_destroy( &fixture->socket->receive_mutex );
    fixture->socket->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( fixture->server );
    rocketnet_free( NULL, fixture->socket_storage );
    rocketnet_free( NULL, fixture->server_storage );
    rocketnet_free( NULL, fixture );
}

bool rocketnet_server_socket_test_receive_bank( struct rocketnet_server_socket_test_receive_t * fixture, uint32_t first, int count )
{
    rocketnet_assert( fixture );
    rocketnet_server_socket_receive_buffer_t * buffer = &fixture->socket->receive_buffer[fixture->socket->receive_handoff.worker];
    if ( count < 0 || (uint64_t) buffer->num_packets + (uint64_t) count > (uint64_t) ROCKETNET_XDP_RECV_QUEUE_SIZE )
    {
        return false;
    }
    for ( int i = 0; i < count; i++ )
    {
        const uint32_t index = buffer->num_packets;
        buffer->from[index] = {};
        buffer->from[index].type = ROCKETNET_ADDRESS_IPV4;
        memset( buffer->eth[index], 0, ETH_ALEN );
        buffer->packet_bytes[index] = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES;
        memset( buffer->packet_data[index], 0, (size_t) ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES );
        uint8_t * stamp = buffer->packet_data[index];
        rocketnet_write_uint32( &stamp, first + (uint32_t) i );
        buffer->num_packets++;
    }
    return true;
}

bool rocketnet_server_socket_test_receive_end_pass( struct rocketnet_server_socket_test_receive_t * fixture )
{
    rocketnet_assert( fixture );
    return rocketnet_server_socket_end_receive_pass( fixture->socket );
}

int rocketnet_server_socket_test_receive_call( struct rocketnet_server_socket_test_receive_t * fixture, int budget, bool busy, uint32_t * first )
{
    rocketnet_assert( fixture );
    rocketnet_assert( first );
    rocketnet_server_socket_t * server = fixture->server;
    const int capacity = server->process_packets.capacity;
    server->process_packets.capacity = budget < capacity ? budget : capacity;
    if ( busy )
    {
        rocketnet_platform_mutex_acquire( &fixture->socket->receive_mutex );
    }
    rocketnet_server_socket_receive_packets( server );
    if ( busy )
    {
        rocketnet_platform_mutex_release( &fixture->socket->receive_mutex );
    }
    server->process_packets.capacity = capacity;
    const int count = server->process_packets.num_packets;
    *first = 0;
    for ( int i = 0; i < count; i++ )
    {
        const uint8_t * stamp = server->process_packets.packet_data[i];
        const uint32_t id = rocketnet_read_uint32( &stamp );
        if ( i == 0 )
        {
            *first = id;
        }
        else if ( id != *first + (uint32_t) i )
        {
            return -1;
        }
    }
    return count;
}

void rocketnet_server_socket_test_receive_state( struct rocketnet_server_socket_test_receive_t * fixture, struct rocketnet_server_socket_test_receive_state_t * state )
{
    rocketnet_assert( fixture );
    rocketnet_assert( state );
    const struct rocketnet_receive_handoff_t * handoff = &fixture->socket->receive_handoff;
    state->worker = handoff->worker;
    state->main = handoff->main;
    state->tail = handoff->tail;
    state->free = handoff->free;
    state->main_cursor = handoff->main_cursor;
    state->main_limit = handoff->main_limit;
    state->tail_cursor = handoff->tail_cursor;
    state->tail_end = handoff->tail_end;
    state->consecutive = true;
    for ( int b = 0; b < ROCKETNET_RECEIVE_HANDOFF_BUFFERS; b++ )
    {
        const rocketnet_server_socket_receive_buffer_t * buffer = &fixture->socket->receive_buffer[b];
        state->committed[b] = handoff->committed[b];
        state->count[b] = buffer->num_packets;
        state->first[b] = 0;
        for ( uint32_t i = 0; i < buffer->num_packets; i++ )
        {
            const uint8_t * stamp = buffer->packet_data[i];
            const uint32_t id = rocketnet_read_uint32( &stamp );
            if ( i == 0 )
            {
                state->first[b] = id;
            }
            else if ( id != state->first[b] + i )
            {
                state->consecutive = false;
            }
        }
    }
    state->capacity = fixture->server->process_packets.capacity;
}

// one fixture for every script: opened once, then its handoff and buffers
// put back as a new socket has them
static bool rocketnet_server_socket_test_delivery_reset( void * user )
{
    auto ** fixture = (struct rocketnet_server_socket_test_receive_t **) user;
    if ( !*fixture )
    {
        *fixture = rocketnet_server_socket_test_receive_open();
        return *fixture != NULL;
    }
    rocketnet_server_xdp_socket_t * socket = ( *fixture )->socket;
    socket->receive_handoff = rocketnet_receive_handoff_initial();
    for ( int b = 0; b < ROCKETNET_XDP_NUM_BUFFERS; b++ )
    {
        socket->receive_buffer[b].num_packets = 0;
    }
    ( *fixture )->server->process_packets.num_packets = 0;
    return true;
}

static bool rocketnet_server_socket_test_delivery_pass( void * user, uint32_t first, int count )
{
    auto ** fixture = (struct rocketnet_server_socket_test_receive_t **) user;
    if ( !rocketnet_server_socket_test_receive_bank( *fixture, first, count ) )
    {
        return false;
    }
    rocketnet_server_socket_end_receive_pass( ( *fixture )->socket );
    return true;
}

static int rocketnet_server_socket_test_delivery_call( void * user, uint32_t * ids, int capacity )
{
    auto ** fixture = (struct rocketnet_server_socket_test_receive_t **) user;
    rocketnet_server_socket_t * server = ( *fixture )->server;
    rocketnet_server_socket_receive_packets( server );
    const int count = server->process_packets.num_packets;
    if ( count > capacity )
    {
        return -1;
    }
    for ( int i = 0; i < count; i++ )
    {
        const uint8_t * stamp = server->process_packets.packet_data[i];
        ids[i] = rocketnet_read_uint32( &stamp );
    }
    return count;
}

bool rocketnet_server_socket_test_receive_delivery()
{
    struct rocketnet_server_socket_test_receive_t * fixture = NULL;
    struct rocketnet_receive_delivery_rig_t rig = { reinterpret_cast<void *>( &fixture ), rocketnet_server_socket_test_delivery_pass, rocketnet_server_socket_test_delivery_call };
    const bool valid = rocketnet_receive_delivery_check_all( &rig, "xdp server", rocketnet_server_socket_test_delivery_reset );
    rocketnet_server_socket_test_receive_close( fixture );
    return valid;
}

// Datagrams the worker received that main never took are counted once, as
// RECEIVE_DROP_STOPPED, when stopped first finds the worker exited: the unread
// tail, main's buffer past its cursor, the worker's own and the RX ring's.
// totals is the driver's receive_drop_totals, as the server reads it.
bool rocketnet_server_socket_test_stop_counts( const rocketnet_server_transport_io_operations_t * xdp )
{
    struct rocketnet_server_socket_test_receive_t * fixture = rocketnet_server_socket_test_receive_open();
    if ( !fixture )
    {
        return false;
    }
    rocketnet_server_socket_t * server = fixture->server;
    rocketnet_server_xdp_socket_t * socket = fixture->socket;
    server->state = ROCKETNET_SERVER_SOCKET_RUNNING;
    int storage = 0;
    void * stand_in = &storage;
    socket->xdp_thread = static_cast<rocketnet_platform_thread_t *>( stand_in );     // stopped waits for the worker, and nothing here joins it
    socket->xsk = static_cast<struct xsk_socket *>( stand_in );                      // the queue has a ring

    // the ring's indexes wrap; three frames are left on it

    uint32_t producer = 1;
    uint32_t consumer = UINT32_MAX - 1;
    socket->receive_queue.producer = &producer;
    socket->receive_queue.consumer = &consumer;

    uint64_t totals[ROCKETNET_RECEIVE_NUM_DROPS];
    uint32_t first = 0;

    // main sees three and takes one: a tail of two. Two more are committed, and
    // the worker moves on; four are staged in its next buffer, not committed

    bool valid = xdp->receive_drop_totals != NULL;
    valid = valid && rocketnet_server_socket_test_receive_bank( fixture, 0, 3 ) && rocketnet_server_socket_test_receive_end_pass( fixture );
    valid = valid && rocketnet_server_socket_test_receive_call( fixture, 1, false, &first ) == 1 && first == 0;
    valid = valid && rocketnet_server_socket_test_receive_bank( fixture, 3, 2 ) && rocketnet_server_socket_test_receive_end_pass( fixture );
    valid = valid && rocketnet_server_socket_test_receive_bank( fixture, 5, 4 );

    // nothing is counted while the worker runs, and main takes nothing after stop

    rocketnet_server_socket_stop( server );
    valid = valid && rocketnet_server_socket_test_receive_call( fixture, 16, false, &first ) == 0;
    valid = valid && !rocketnet_server_socket_stopped( server );
    if ( valid )
    {
        xdp->receive_drop_totals( server, totals );
        valid = totals[ROCKETNET_RECEIVE_DROP_STOPPED] == 0;
    }

    // the worker exits: 2 + 2 + 4 staged and 3 on the ring, once

    socket->stopped.store( true, std::memory_order_release );
    for ( int i = 0; valid && i < 2; i++ )
    {
        valid = rocketnet_server_socket_stopped( server ) && rocketnet_server_socket_test_receive_call( fixture, 16, false, &first ) == 0;
        xdp->receive_drop_totals( server, totals );
        for ( int drop = 0; drop < ROCKETNET_RECEIVE_NUM_DROPS; drop++ )
        {
            valid = valid && totals[drop] == ( drop == ROCKETNET_RECEIVE_DROP_STOPPED ? 11u : 0u );
        }
    }

    socket->xdp_thread = NULL;
    socket->xsk = NULL;
    rocketnet_server_socket_test_receive_close( fixture );
    return valid;
}

// Two queues and a budget of one: the call fills its budget on queue 0, and
// queue 1, which it reaches after, returns nothing but still has its roles
// brought up to date (its worker had left the buffer main shared), as the
// old claim still recycled; the next call starts at queue 1 and returns its
// datagram first. Default-initialized sockets, so only the slots written are
// touched.
bool rocketnet_server_socket_test_receive_budget_spent()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 2 );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    rocketnet_server_socket_t * server = rocketnet_server_socket_test_construct( server_storage );
    auto * sockets = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 2;
    server->socket = sockets;

    bool valid = rocketnet_platform_mutex_create( &sockets[0].receive_mutex );
    const bool second = rocketnet_platform_mutex_create( &sockets[1].receive_mutex );
    valid &= second;

    if ( valid )
    {
        struct rocketnet_server_socket_test_receive_t fixture = { NULL, NULL, server, &sockets[0] };
        valid &= rocketnet_server_socket_test_receive_bank( &fixture, 1, 2 );
        valid &= rocketnet_server_socket_end_receive_pass( &sockets[0] );
        fixture.socket = &sockets[1];
        valid &= rocketnet_server_socket_test_receive_bank( &fixture, 101, 1 );
        valid &= rocketnet_server_socket_end_receive_pass( &sockets[1] );
        valid &= sockets[1].receive_handoff.worker == 1 && sockets[1].receive_handoff.main == 0;

        server->receive_start_queue = 0;
        uint32_t first = 0;
        valid &= rocketnet_server_socket_test_receive_call( &fixture, 1, false, &first ) == 1 && first == 1;

        // queue 1 returned nothing, and main there moved on to the worker's buffer
        const struct rocketnet_receive_handoff_t * later = &sockets[1].receive_handoff;
        valid &= later->main == 1 && later->tail == 0 && later->tail_cursor == 0 && later->tail_end == 1;
        valid &= server->receive_start_queue == 1;

        // queue 1's datagram, then the rest of queue 0's
        rocketnet_server_socket_receive_packets( server );
        valid &= server->process_packets.num_packets == 2;
        if ( server->process_packets.num_packets == 2 )
        {
            const uint8_t * stamp = server->process_packets.packet_data[0];
            valid &= rocketnet_read_uint32( &stamp ) == 101;
            stamp = server->process_packets.packet_data[1];
            valid &= rocketnet_read_uint32( &stamp ) == 2;
        }
    }

    for ( int q = 0; q < 2; q++ )
    {
        if ( sockets[q].receive_mutex.ok )
        {
            rocketnet_platform_mutex_destroy( &sockets[q].receive_mutex );
        }
    }
    sockets[1].~rocketnet_server_xdp_socket_t();
    sockets[0].~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );
    return valid;
}

// Two queues and a budget of two, queue 0 staging exactly two datagrams
// before every call and queue 1 holding one: the budget ends on queue 0's
// last datagram, so the next call starts at queue 1
// (proofs/tla/RNGsoRecvWalk.tla NoQueueStarves, the reversed witness
// MCRNGsoRecvWalkBrokenFillAtNextQueue.cfg). Recording queue 1, which the
// call reached with no budget left, as where the budget ended started every
// call at queue 0 again, and queue 1's datagram waited for as long as queue 0
// kept arriving two at a time.
bool rocketnet_server_socket_test_receive_budget_exact()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 2 );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    rocketnet_server_socket_t * server = rocketnet_server_socket_test_construct( server_storage );
    auto * sockets = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 2;
    server->socket = sockets;

    bool valid = rocketnet_platform_mutex_create( &sockets[0].receive_mutex );
    const bool second = rocketnet_platform_mutex_create( &sockets[1].receive_mutex );
    valid &= second;

    if ( valid )
    {
        struct rocketnet_server_socket_test_receive_t fixture = { NULL, NULL, server, &sockets[1] };
        valid &= rocketnet_server_socket_test_receive_bank( &fixture, 101, 1 );
        rocketnet_server_socket_end_receive_pass( &sockets[1] );
        fixture.socket = &sockets[0];

        server->receive_start_queue = 0;
        const int capacity = server->process_packets.capacity;
        server->process_packets.capacity = 2;

        // queue 1's datagram is returned within one call per queue
        int served = 0;
        uint32_t next = 1;
        for ( int call = 1; call <= 4 && valid; call++ )
        {
            valid &= rocketnet_server_socket_test_receive_bank( &fixture, next, 2 );
            rocketnet_server_socket_end_receive_pass( &sockets[0] );
            next += 2;
            rocketnet_server_socket_receive_packets( server );
            valid &= server->process_packets.num_packets == 2;
            for ( int i = 0; i < server->process_packets.num_packets; i++ )
            {
                const uint8_t * stamp = server->process_packets.packet_data[i];
                if ( rocketnet_read_uint32( &stamp ) == 101 && served == 0 )
                {
                    served = call;
                }
            }
        }
        valid &= served >= 1 && served <= 2;

        server->process_packets.capacity = capacity;
    }

    for ( int q = 0; q < 2; q++ )
    {
        if ( sockets[q].receive_mutex.ok )
        {
            rocketnet_platform_mutex_destroy( &sockets[q].receive_mutex );
        }
    }
    sockets[1].~rocketnet_server_xdp_socket_t();
    sockets[0].~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );
    return valid;
}

// The per-queue room the server's send reserve reads (send_queues,
// send_queue_of, send_room_queue) over two queues: the queue send_queue_of
// names is the one a start really takes a slot in, its room is one under the
// full size and the other queue's is full, send_room is the fewest of them,
// and an index outside the queues reads as no room. A server with more
// queues than ROCKETNET_SERVER_MAX_SEND_QUEUES reads as one queue (its
// per-queue room is not read here: that needs a socket for every queue).
bool rocketnet_server_socket_test_queue_room()
{
    const int queues = 2;
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, queues );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * sockets = (rocketnet_server_xdp_socket_t *) socket_storage;
    for ( int q = 0; q < queues; q++ )
    {
        sockets[q].send_flow_index.store( sockets[q].send_handoff.producer );
    }
    server->num_queues = queues;
    server->socket = sockets;

    static const uint8_t gateway_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 2 };
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, gateway_mac );

    const int full = ROCKETNET_XDP_SEND_QUEUE_SIZE;
    bool valid = rocketnet_server_socket_send_queues( server ) == queues;
    valid &= rocketnet_server_socket_send_room_queue( server, 0 ) == full && rocketnet_server_socket_send_room_queue( server, 1 ) == full;
    valid &= rocketnet_server_socket_send_room( server ) == full;

    // one IPv4 and one IPv6 start, the IPv6 one on the other queue

    rocketnet_address_t v4 = {};
    v4.type = ROCKETNET_ADDRESS_IPV4;
    v4.data.ipv4[0] = 192;
    v4.data.ipv4[1] = 168;
    v4.data.ipv4[2] = 1;
    v4.data.ipv4[3] = 78;
    v4.port = 36800;

    rocketnet_address_t v6 = {};
    v6.type = ROCKETNET_ADDRESS_IPV6;
    v6.data.ipv6[0] = 0x2001;
    v6.data.ipv6[1] = 0x0db8;
    v6.data.ipv6[7] = 1;
    const int q4 = rocketnet_server_socket_send_queue_of( server, &v4 );
    valid &= q4 >= 0 && q4 < queues;
    for ( int port = 40000; port < 40100; port++ )
    {
        v6.port = (uint16_t) port;
        if ( rocketnet_server_socket_send_queue_of( server, &v6 ) != q4 )
        {
            break;
        }
    }
    const int q6 = rocketnet_server_socket_send_queue_of( server, &v6 );
    valid &= q6 >= 0 && q6 < queues && q6 != q4;

    uint64_t id4 = 0;
    valid &= rocketnet_server_socket_start_packet( server, &v4, &id4 ) != NULL;
    valid &= rocketnet_send_queue_of_packet( id4, queues ) == q4;
    valid &= rocketnet_server_socket_send_room_queue( server, q4 ) == full - 1;
    valid &= rocketnet_server_socket_send_room_queue( server, 1 - q4 ) == full;
    valid &= rocketnet_server_socket_send_room( server ) == full - 1;

    uint64_t id6 = 0;
    valid &= rocketnet_server_socket_start_packet( server, &v6, &id6 ) != NULL;
    valid &= rocketnet_send_queue_of_packet( id6, queues ) == q6;
    valid &= rocketnet_server_socket_send_room_queue( server, q6 ) == full - 1;
    valid &= rocketnet_server_socket_send_room_queue( server, q4 ) == full - 1;

    // an index outside the queues has no room (the assert is counted, not taken)

#if ROCKETNET_ASSERTS
    rocketnet_server_socket_test_asserts = 0;
    rocketnet_assert_function( rocketnet_server_socket_test_count_assert );
#endif // #if ROCKETNET_ASSERTS
    valid &= rocketnet_server_socket_send_room_queue( server, -1 ) == 0;
    valid &= rocketnet_server_socket_send_room_queue( server, queues ) == 0;
#if ROCKETNET_ASSERTS
    valid &= rocketnet_server_socket_test_asserts == 2;
    rocketnet_assert_function( NULL );
#endif // #if ROCKETNET_ASSERTS

    // more queues than the reserve keeps room for read as one queue, whose
    // queue is 0

    server->num_queues = ROCKETNET_SERVER_MAX_SEND_QUEUES + 1;
    valid &= rocketnet_server_socket_send_queues( server ) == 1;
    valid &= rocketnet_server_socket_send_queue_of( server, &v4 ) == 0;
    valid &= rocketnet_server_socket_send_queue_of( server, &v6 ) == 0;
    server->num_queues = queues;

    for ( int q = 0; q < queues; q++ )
    {
        sockets[q].~rocketnet_server_xdp_socket_t();
    }
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

// A queue whose send flow index is -1 (constructed, before create publishes
// the producer) has no staging buffer. finish and abort through any pointer
// must return without forming send_buffer[-1]: tools/check_xdp_guard_control.py
// removes both guards and expects this check to trip the sanitizer.
bool rocketnet_server_socket_test_inactive_flow()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 1;
    server->socket = socket;

    static const uint8_t gateway_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 2 };
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, gateway_mac );

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;

    bool valid = socket->send_flow_index.load() == -1;
    for ( int i = 0; i < ROCKETNET_XDP_NUM_BUFFERS; i++ )
    {
        socket->send_buffer[i].packet_info[0].packet_bytes = size_t( 40 + i );
    }

    uint64_t packet_id = 0;
    valid &= rocketnet_server_socket_start_packet( server, &to, &packet_id ) == NULL;

    for ( int i = 0; i < ROCKETNET_XDP_NUM_BUFFERS; i++ )
    {
        uint8_t * packet = socket->send_buffer[i].packet_data[0];
        rocketnet_server_socket_finish_packet( server, packet_id, packet, 64 );
        rocketnet_server_socket_abort_packet( server, packet_id, packet );
    }

    rocketnet_server_socket_send_packets( server );

    valid &= socket->send_flow_index.load() == -1;

    for ( int i = 0; i < ROCKETNET_XDP_NUM_BUFFERS; i++ )
    {
        valid &= socket->send_buffer[i].packet_info[0].packet_bytes == size_t( 40 + i );
        valid &= socket->send_buffer[i].num_packets.load() == 0;
    }

    socket->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

// The reply that answers a client's first authenticated packet (the
// keep-alive that connects it) is reserved before that packet opens, so no
// MAC is learned yet and the rule picks the gateway; the open then learns
// the client's MAC, and finish takes it. Without that, on a LAN with a
// gateway the keep-alive took the router's hairpin and arrived ~200 us after
// the payloads sent to the learned MAC in the same update (Linux x64 XDP bench, 10-22).
bool rocketnet_server_socket_test_reply_mac_refreshed_at_finish()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 1;
    server->socket = socket;
    socket->send_flow_index.store( socket->send_handoff.producer );

    static const uint8_t gateway_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 2 };
    static const uint8_t client_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 0x4e };
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, gateway_mac );

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.data.ipv4[0] = 192;
    to.data.ipv4[1] = 168;
    to.data.ipv4[2] = 1;
    to.data.ipv4[3] = 78;
    to.port = 36800;

    bool valid = true;
    rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[socket->send_flow_index.load()];

    // reserved before the client's MAC is learned: the gateway, for now

    uint64_t reply_id = 0;
    uint8_t * reply = rocketnet_server_socket_start_packet( server, &to, &reply_id );
    valid &= reply != NULL;
    valid &= reply && memcmp( send_buffer->packet_info[0].destination_mac, gateway_mac, ETH_ALEN ) == 0;

    // the packet it answers opens and teaches the client's MAC

    rocketnet_xdp_reply_macs_learn( &server->reply_macs, &to, client_mac );

    // a payload staged after: the learned MAC

    uint64_t payload_id = 0;
    uint8_t * payload = rocketnet_server_socket_start_packet( server, &to, &payload_id );
    valid &= payload != NULL;

    if ( reply && payload )
    {
        rocketnet_server_socket_finish_packet( server, reply_id, reply, 41 );
        rocketnet_server_socket_finish_packet( server, payload_id, payload, 68 );
        valid &= memcmp( send_buffer->packet_info[0].destination_mac, client_mac, ETH_ALEN ) == 0;
        valid &= memcmp( send_buffer->packet_info[1].destination_mac, client_mac, ETH_ALEN ) == 0;
    }

    // a reply to an address never learned keeps the gateway

    rocketnet_address_t stranger = to;
    stranger.port = 36801;

    uint64_t stranger_id = 0;
    uint8_t * stranger_reply = rocketnet_server_socket_start_packet( server, &stranger, &stranger_id );
    valid &= stranger_reply != NULL;

    if ( stranger_reply )
    {
        rocketnet_server_socket_finish_packet( server, stranger_id, stranger_reply, 38 );
        valid &= memcmp( send_buffer->packet_info[2].destination_mac, gateway_mac, ETH_ALEN ) == 0;
    }

    socket->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

// the gateway refresh through the staging entry points, with a fake resolve
// and the clock as an argument: no netlink, no socket. A gateway MAC that
// changes reaches the packets fills stage for unlearned addresses once the
// period has passed; a learned client keeps its MAC; a failed resolve, no
// route and an unusable MAC keep the gateway; the env override's disabled
// refresh resolves nothing.

struct rocketnet_server_socket_test_gateway_t
{
    bool resolved;
    bool found;
    uint8_t mac[ETH_ALEN];
    int calls;
};

static bool rocketnet_server_socket_test_resolve_gateway( void * context, int, uint8_t * mac, bool * found )
{
    rocketnet_server_socket_test_gateway_t * gateway = (rocketnet_server_socket_test_gateway_t *) context;
    gateway->calls++;
    memcpy( mac, gateway->mac, ETH_ALEN );
    *found = gateway->found;
    return gateway->resolved;
}

// stages and finishes a packet to the address as a fill does; the MAC the xdp thread will send it to
static bool rocketnet_server_socket_test_staged_mac( rocketnet_server_socket_t * server, rocketnet_server_xdp_socket_t * socket, const rocketnet_address_t * to, uint8_t * mac )
{
    uint64_t packet_id = 0;
    uint8_t * packet = rocketnet_server_socket_start_packet( server, to, &packet_id );
    if ( !packet )
    {
        return false;
    }
    rocketnet_server_socket_finish_packet( server, packet_id, packet, 40 );
    rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[socket->send_flow_index.load()];
    const int packet_index = rocketnet_server_socket_send_slot( packet - send_buffer->packet_data[0] );
    memcpy( mac, send_buffer->packet_info[packet_index].destination_mac, ETH_ALEN );
    return true;
}

bool rocketnet_server_socket_test_gateway_refresh()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !server_storage || !socket_storage )
    {
        rocketnet_free( NULL, socket_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    server->num_queues = 1;
    server->socket = socket;
    socket->send_flow_index.store( socket->send_handoff.producer );

    static const uint8_t old_gateway[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 0x01 };
    static const uint8_t new_gateway[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 0x02 };
    static const uint8_t client_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 0x4e };
    static const uint8_t multicast_mac[ETH_ALEN] = { 0x01, 0, 0x5e, 0, 0, 0x01 };
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, old_gateway );

    rocketnet_server_socket_test_gateway_t gateway = {};
    gateway.resolved = true;
    gateway.found = true;
    memcpy( gateway.mac, old_gateway, ETH_ALEN );

    server->gateway_refresh.enabled = true;
    server->gateway_refresh.address_type = ROCKETNET_ADDRESS_IPV4;
    server->gateway_resolve = rocketnet_server_socket_test_resolve_gateway;
    server->gateway_resolve_context = &gateway;
    memcpy( server->interface_name, "test0", sizeof( "test0" ) );

    rocketnet_address_t client = {};
    client.type = ROCKETNET_ADDRESS_IPV4;
    client.data.ipv4[0] = 192;
    client.data.ipv4[1] = 168;
    client.data.ipv4[2] = 1;
    client.data.ipv4[3] = 78;
    client.port = 36800;
    rocketnet_xdp_reply_macs_learn( &server->reply_macs, &client, client_mac );

    rocketnet_address_t stranger = client;
    stranger.port = 36801;

    bool valid = true;
    uint8_t mac[ETH_ALEN];

    // the first refresh schedules: create has just resolved

    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 100 ) );
    valid &= gateway.calls == 0;

    // the router is replaced; before the period ends replies still take the old MAC

    memcpy( gateway.mac, new_gateway, ETH_ALEN );
    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_MS( 104900 ) );
    valid &= gateway.calls == 0;
    valid &= rocketnet_server_socket_test_staged_mac( server, socket, &stranger, mac ) && memcmp( mac, old_gateway, ETH_ALEN ) == 0;

    // at the period the refresh resolves, and the fills that follow use the new MAC

    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 105 ) );
    valid &= gateway.calls == 1;
    valid &= rocketnet_server_socket_test_staged_mac( server, socket, &stranger, mac ) && memcmp( mac, new_gateway, ETH_ALEN ) == 0;
    valid &= rocketnet_server_socket_test_staged_mac( server, socket, &client, mac ) && memcmp( mac, client_mac, ETH_ALEN ) == 0;

    // a failed resolve, no default route and a multicast MAC keep the gateway

    gateway.resolved = false;
    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 110 ) );
    gateway.resolved = true;
    gateway.found = false;
    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 115 ) );
    gateway.found = true;
    memcpy( gateway.mac, multicast_mac, ETH_ALEN );
    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 120 ) );
    valid &= gateway.calls == 4;
    valid &= rocketnet_server_socket_test_staged_mac( server, socket, &stranger, mac ) && memcmp( mac, new_gateway, ETH_ALEN ) == 0;

    // with the override the refresh is disabled and resolves nothing

    server->gateway_refresh.enabled = false;
    memcpy( gateway.mac, old_gateway, ETH_ALEN );
    rocketnet_server_socket_refresh_gateway( server, ROCKETNET_TIME_SECONDS( 200 ) );
    valid &= gateway.calls == 4;
    valid &= rocketnet_server_socket_test_staged_mac( server, socket, &stranger, mac ) && memcmp( mac, new_gateway, ETH_ALEN ) == 0;

    socket->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, socket_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

// Exercise the replay writer's pending buffer and its commit failure path
// without a map or a kernel resource: replay_map_fd -1 refuses every syscall.
bool rocketnet_server_socket_test_replay_marks()
{
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    if ( !server_storage )
    {
        return false;
    }
    auto * server = rocketnet_server_socket_test_construct( server_storage );
    if ( !server->replay_marks )
    {
        rocketnet_server_socket_test_destruct( server );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    rocketnet_xdp_replay_marks_reset( server->replay_marks );
    rocketnet_xdp_reply_macs_reset( &server->reply_macs, NULL );
    server->replay_map_fd = -1;

    rocketnet_address_t a = {};
    a.type = ROCKETNET_ADDRESS_IPV4;
    a.data.ipv4[0] = 198;
    a.data.ipv4[1] = 51;
    a.data.ipv4[2] = 100;
    a.data.ipv4[3] = 7;
    a.port = 50000;

    rocketnet_address_t b = a;
    b.port = 50001;

    // a queued forget drops the address's learned reply MAC

    const uint8_t learned_mac[6] = { 0x02, 0, 0, 0, 0, 0x0b };
    rocketnet_xdp_reply_macs_learn( &server->reply_macs, &a, learned_mac );
    rocketnet_xdp_reply_macs_learn( &server->reply_macs, &b, learned_mac );

    rocketnet_server_socket_replay_forget( server, &a );
    rocketnet_server_socket_replay_mark( server, &a, 41 );
    rocketnet_server_socket_replay_mark( server, &b, 7 );

    bool valid = rocketnet_xdp_reply_macs_find( &server->reply_macs, &a ) == NULL;
    valid &= server->replay_marks->forget_count == 1;
    valid &= server->replay_marks->mark_count == 2;

    const uint64_t failures_before = rocketnet_server_socket_replay_commit_failures( server );

    rocketnet_server_socket_replay_commit( server );

    // the refused forget and both refused marks stay pending for the next commit

    valid &= server->replay_marks->forget_count == 1;
    valid &= server->replay_marks->mark_count == 2;
    valid &= rocketnet_server_socket_replay_commit_failures( server ) > failures_before;

    // fill the forgets past the buffer: the refusal reaches the commit
    // failure count beside one failure per refused forget and per kept mark
    // retried and refused again (b's forget was not queued, so its mark stays)

    for ( uint32_t i = 1; i < server->replay_marks->capacity; i++ )
    {
        rocketnet_address_t c = a;
        c.port = (uint16_t) ( 2000 + i );
        rocketnet_server_socket_replay_forget( server, &c );
    }

    // a refused forget leaves b's learned reply MAC with the slot that owes it

    rocketnet_server_socket_replay_forget( server, &b );
    valid &= server->replay_marks->forget_count == server->replay_marks->capacity;
    valid &= server->replay_marks->refused == 1;
    valid &= rocketnet_xdp_reply_macs_find( &server->reply_macs, &b ) != NULL;

    const uint64_t failures_full = rocketnet_server_socket_replay_commit_failures( server );
    rocketnet_server_socket_replay_commit( server );
    valid &= rocketnet_server_socket_replay_commit_failures( server ) == failures_full + server->replay_marks->capacity + 2 + 1;
    valid &= server->replay_marks->forget_count == server->replay_marks->capacity;
    valid &= server->replay_marks->mark_count == 2;
    valid &= server->replay_marks->refused == 0;

    // proofs/tla/RNXdpReplay.tla HoldGreetingUntilMarked against a staged producer
    // buffer: a keep-alive to a session whose zero mark the kernel refused is
    // held at publish; its other packets, and a keep-alive to another
    // session, leave

    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( socket_storage )
    {
        auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
        server->num_queues = 1;
        server->socket = socket;
        socket->send_flow_index.store( socket->send_handoff.producer );

        static const uint8_t gateway_mac[ETH_ALEN] = { 0x02, 0, 0, 0, 0, 2 };
        rocketnet_xdp_reply_macs_reset( &server->reply_macs, gateway_mac );

        rocketnet_server_socket_send_buffer_t * send_buffer = &socket->send_buffer[socket->send_flow_index.load()];

        rocketnet_xdp_replay_marks_reset( server->replay_marks );
        valid &= rocketnet_server_socket_replay_mark( server, &a, 0 );
        rocketnet_server_socket_replay_commit( server );
        valid &= rocketnet_xdp_replay_marks_holds_greeting( server->replay_marks, &a );
        valid &= !rocketnet_xdp_replay_marks_holds_greeting( server->replay_marks, &b );

        const uint8_t types[3] = { ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET };
        const rocketnet_address_t * destinations[3] = { &a, &a, &b };

        for ( int i = 0; i < 3; i++ )
        {
            uint64_t id = 0;
            uint8_t * frame = rocketnet_server_socket_start_packet( server, destinations[i], &id );
            valid &= frame != NULL;
            if ( !frame )
            {
                continue;
            }
            frame[ROCKETNET_FRAME_WIRE_OFFSET] = types[i];
            rocketnet_server_socket_finish_packet( server, id, frame, 20 );
        }

        const uint64_t held_before = server->replay_greetings_held;
        rocketnet_server_socket_hold_greetings( server, send_buffer );
        valid &= send_buffer->packet_info[0].packet_bytes == 0;
        valid &= send_buffer->packet_info[1].packet_bytes == 20;
        valid &= send_buffer->packet_info[2].packet_bytes == 20;
        valid &= server->replay_greetings_held == held_before + 1;

        // a zero mark the full buffer refused names no key: the next publish
        // holds every keep-alive, until a commit with no such refusal

        rocketnet_xdp_replay_marks_reset( server->replay_marks );

        for ( uint32_t i = 0; i < server->replay_marks->capacity; i++ )
        {
            rocketnet_address_t c = a;
            c.port = (uint16_t) ( 3000 + i );
            rocketnet_xdp_replay_marks_mark( server->replay_marks, &c, 7 );
        }

        valid &= !rocketnet_server_socket_replay_mark( server, &a, 0 );
        rocketnet_server_socket_replay_commit( server );
        valid &= server->replay_hold_all_greetings;
        rocketnet_server_socket_hold_greetings( server, send_buffer );
        valid &= send_buffer->packet_info[2].packet_bytes == 0;
        valid &= send_buffer->packet_info[1].packet_bytes == 20;
        rocketnet_xdp_replay_marks_reset( server->replay_marks );
        rocketnet_server_socket_replay_commit( server );
        valid &= !server->replay_hold_all_greetings;

        // proofs/tla/RNServerReplaySlots.tla ZeroMarkWaitsForForgets: a zero
        // mark waits while the forget array is full, and holds every
        // keep-alive; a mark of an opened session is still queued

        for ( uint32_t i = 0; i < server->replay_marks->capacity; i++ )
        {
            rocketnet_address_t c = a;
            c.port = (uint16_t) ( 4000 + i );
            rocketnet_xdp_replay_marks_forget( server->replay_marks, &c );
        }

        valid &= !rocketnet_server_socket_replay_mark( server, &a, 0 );
        valid &= server->replay_marks->refused == 1;
        valid &= rocketnet_server_socket_replay_mark( server, &b, 5 );
        valid &= server->replay_marks->mark_count == 1;
        rocketnet_server_socket_replay_commit( server );
        valid &= server->replay_hold_all_greetings;

        // the kernel refused b's mark and every forget, so both stay kept:
        // a zero mark of b waits too, kept key or not, and leaves b's kept
        // mark as it was; it holds every keep-alive

        valid &= server->replay_marks->forget_count == server->replay_marks->capacity;
        const uint32_t refused_kept = server->replay_marks->refused;
        valid &= !rocketnet_server_socket_replay_mark( server, &b, 0 );
        valid &= server->replay_marks->refused == refused_kept + 1;
        valid &= server->replay_marks->mark_count == 1 && server->replay_marks->mark_values[0].high_water == 5;
        rocketnet_server_socket_replay_commit( server );
        valid &= server->replay_hold_all_greetings;
        rocketnet_xdp_replay_marks_reset( server->replay_marks );
        rocketnet_server_socket_replay_commit( server );
        valid &= !server->replay_hold_all_greetings;

        server->num_queues = 0;
        server->socket = NULL;
        socket->~rocketnet_server_xdp_socket_t();
        rocketnet_free( NULL, socket_storage );
    }
    else
    {
        valid = false;
    }

    rocketnet_server_socket_destroy( server );

    return valid;
}
#endif // #if ROCKETNET_DEV

void rocketnet_server_socket_process_staged_packet( rocketnet_server_socket_t * server_socket, uint8_t * eth, rocketnet_address_t * from, uint8_t * packet_data, int packet_bytes )
{
    if ( packet_bytes < ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES )
    {
        return;
    }

    // Bound by the arrays, not by the queue depth: process_packets.from,
    // packet_bytes, packet_data and process_eth hold process_packets.capacity
    // entries. num_packets accumulates across every queue and both
    // off-buffers before receive_packets resets it, so one flooded queue can
    // reach the array bound. A write past it would put attacker-timed pointers
    // past the allocation, which the caller dereferences.

    if ( server_socket->process_packets.num_packets >= server_socket->process_packets.capacity )
    {
        return;
    }

    const int index = server_socket->process_packets.num_packets++;

    // the packet is complete wire bytes as they left the client; the
    // protocol's own reading order takes it from here

    server_socket->process_packets.from[index] = *from;
    server_socket->process_packets.packet_data[index] = packet_data;
    server_socket->process_packets.packet_bytes[index] = packet_bytes;
    memcpy( server_socket->process_eth[index], eth, ETH_ALEN );
}

// the two affinity calls a pin makes on its own thread. The xdp thread passes
// the real ones; the development seam (rocketnet_server_socket_test_pin_refusals)
// passes fakes, so the refusal paths run without changing any thread's affinity

struct rocketnet_xdp_affinity_calls_t
{
    int ( *get )( cpu_set_t * mask );
    int ( *set )( const cpu_set_t * mask );
    int ( *set_round_robin )( int priority );   // SCHED_RR on the calling thread
};

static int xdp_affinity_get_real( cpu_set_t * mask )
{
    return pthread_getaffinity_np( pthread_self(), sizeof( cpu_set_t ), mask );
}

static int xdp_affinity_set_real( const cpu_set_t * mask )
{
    return pthread_setaffinity_np( pthread_self(), sizeof( cpu_set_t ), mask );
}

static int xdp_set_round_robin_real( int priority )
{
    struct sched_param param;
    param.sched_priority = priority;
    return pthread_setschedparam( pthread_self(), SCHED_RR, &param );
}

static const rocketnet_xdp_affinity_calls_t xdp_affinity_real = { xdp_affinity_get_real, xdp_affinity_set_real, xdp_set_round_robin_real };

// one warning for a thread left on a mask that holds core 0, naming the
// queue and the mask (NULL: the mask could not be read)
static void xdp_thread_warn_left_on_core_zero( int queue, const cpu_set_t * mask, const char * why )
{
    if ( !mask )
    {
        rocketnet_warn( "xdp thread %d left on cpus unknown, cpu 0 may be among them: %s; it asks for no real-time scheduling", queue, why );
        return;
    }
    char cpus[128] = { 0 };
    unsigned char in_mask[CPU_SETSIZE] = { 0 };
    for ( int cpu = 0; cpu < CPU_SETSIZE; cpu++ )
    {
        in_mask[cpu] = CPU_ISSET( (size_t) cpu, mask ) ? 1 : 0;
    }
    rocketnet_platform_cpu_list_text( in_mask, CPU_SETSIZE, cpus, (int) sizeof( cpus ) );
    rocketnet_warn( "xdp thread %d left on cpus %s, cpu 0 among them: %s; it asks for no real-time scheduling", queue, cpus, why );
}

// a refused pin leaves the thread on the mask it inherited, which may hold
// core 0: take that mask less core 0 (rocketnet_xdp_mask_without_core_zero),
// so a busy-polling XDP thread never runs on the operating system's core.
// true when the thread is kept off core 0; false, with one warning naming
// the queue and the mask it is left on, when it is not (the refused pin is
// already counted: the row counts pins, so this is not counted again)

static bool xdp_thread_leave_core_zero( int queue, const rocketnet_xdp_affinity_calls_t * calls )
{
    cpu_set_t allowed;
    CPU_ZERO( &allowed );
    if ( calls->get( &allowed ) != 0 )
    {
        xdp_thread_warn_left_on_core_zero( queue, NULL, "its affinity cannot be read" );
        return false;
    }

    // a mask without core 0 already keeps the thread off it
    if ( !CPU_ISSET( 0, &allowed ) )
    {
        return true;
    }

    cpu_set_t fallback;
    CPU_ZERO( &fallback );
    const int left = rocketnet_xdp_mask_without_core_zero( (const uint8_t *) &allowed, (uint8_t *) &fallback, (int) sizeof( cpu_set_t ) );
    if ( left == 0 )
    {
        xdp_thread_warn_left_on_core_zero( queue, &allowed, "core 0 is the only cpu it may run on" );
        return false;
    }

    const int result = calls->set( &fallback );
    if ( result != 0 )
    {
        char why[192];
        (void) snprintf( why, sizeof( why ), "leaving core 0 was refused (%s)", rocketnet_platform_socket_error_text( result ).text );
        xdp_thread_warn_left_on_core_zero( queue, &allowed, why );
        return false;
    }
    return true;
}

// The queue's xdp thread pins itself to rocketnet_xdp_thread_cpu (never core
// 0), given online, the count of online cpus. Each refusal -- the cpu outside
// the set, not online, or the affinity call refused -- is counted once in the
// queue's pin_refusals (ROCKETNET_COUNTER_XDP_PIN_REFUSALS) and the thread
// leaves core 0 (xdp_thread_leave_core_zero), flagged (left_on_core_zero) when
// it cannot. The thread pins once, at start. true only when the pin was
// granted.

static bool xdp_thread_pin( rocketnet_server_xdp_socket_t * socket, int online, const rocketnet_xdp_affinity_calls_t * calls )
{
    const int cpu = rocketnet_xdp_thread_cpu( socket->num_os_cpus, socket->queue );

    // CPU_SET writes bit cpu of a CPU_SETSIZE-bit set: a cpu outside it is
    // refused here in every build, before CPU_SET

    if ( !rocketnet_xdp_cpu_in_set( cpu, CPU_SETSIZE ) )
    {
        socket->pin_refusals.fetch_add( 1, std::memory_order_relaxed );
        rocketnet_error( "xdp thread not pinned: cpu %d is outside 0 .. %d; it asks for no real-time scheduling", cpu, CPU_SETSIZE - 1 );
        socket->left_on_core_zero.store( !xdp_thread_leave_core_zero( socket->queue, calls ), std::memory_order_relaxed );
        return false;
    }

    // an offline cpu refuses like an out-of-set one: the queue stays
    // unpinned rather than aborting inside its thread

    if ( cpu >= online )
    {
        socket->pin_refusals.fetch_add( 1, std::memory_order_relaxed );
        rocketnet_error( "xdp thread not pinned: cpu %d is not online (0 .. %d); it asks for no real-time scheduling", cpu, online - 1 );
        socket->left_on_core_zero.store( !xdp_thread_leave_core_zero( socket->queue, calls ), std::memory_order_relaxed );
        return false;
    }

    cpu_set_t cpuset;
    CPU_ZERO( &cpuset );
    CPU_SET( (size_t) cpu, &cpuset );

    const int result = calls->set( &cpuset );
    if ( result != 0 )
    {
        socket->pin_refusals.fetch_add( 1, std::memory_order_relaxed );
        char call[64];
        snprintf( call, sizeof( call ), "pthread_setaffinity_np cpu %d", cpu );
        rocketnet_platform_thread_priority_refused( ROCKETNET_PLATFORM_PRIORITY_CALL_SET_AFFINITY, "thread affinity", call,
                                                    rocketnet_platform_socket_error_text( result ).text,
                                                    "the thread runs on its allowed cpus less core 0 and asks for no real-time scheduling" );
        socket->left_on_core_zero.store( !xdp_thread_leave_core_zero( socket->queue, calls ), std::memory_order_relaxed );
        return false;
    }
    socket->left_on_core_zero.store( false, std::memory_order_relaxed );
    return true;
}

// The thread's placement at start: the pin, then SCHED_RR at the minimum on
// itself when the priority switch is on, and only when the pin was granted:
// a real-time busy-polling thread on cpus it shares -- the operating system's
// core 0, or the game's cores a refused pin leaves it on (a cpuset) -- would
// starve every normal-priority thread there. A thread whose pin was refused
// carries on at its default priority: a one cpu host still runs.

static void xdp_thread_place( rocketnet_server_xdp_socket_t * socket, int online, const rocketnet_xdp_affinity_calls_t * calls )
{
    const bool pinned = xdp_thread_pin( socket, online, calls );

    if ( pinned && rocketnet_platform_thread_priority_enabled() )
    {
        const int priority = sched_get_priority_min( SCHED_RR );
        const int result = calls->set_round_robin( priority );
        if ( result != 0 )
        {
            char call[64];
            (void) snprintf( call, sizeof( call ), "pthread_setschedparam SCHED_RR %d", priority );
            rocketnet_platform_thread_priority_refused( ROCKETNET_PLATFORM_PRIORITY_CALL_SET_SCHED, "thread priority", call, rocketnet_platform_socket_error_text( result ).text, "the thread runs at its default priority" );
        }
    }
}

uint64_t rocketnet_server_socket_pin_refusals( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    uint64_t refusals = 0;
    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        refusals += server_socket->socket[queue].pin_refusals.load( std::memory_order_relaxed );
    }
    return refusals;
}

struct rocketnet_server_socket_process_packets_t * rocketnet_server_socket_process_packets( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );
    return &server_socket->process_packets;
}

// The transport's send_failures operation sums frames each queue's flush drops
// because the copy rejects their length or the codec refuses to build them.
// A start refused because its queue is full is not one of them: the server
// counts that once, as SEND_RING_FULL, by the queue's room (the overflow
// count stays the worker's, for its warning only).
// The worker publishes these counts atomically so a request/query never waits
// behind its send mutex while it copies a batch into UMEM.

uint64_t rocketnet_server_socket_send_failures( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    uint64_t failures = 0;

    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];
        failures += socket->send_refused_length.load( std::memory_order_relaxed ) +
                    socket->send_refused_build.load( std::memory_order_relaxed ) +
                    socket->send_wakeup_failures.load( std::memory_order_relaxed );
    }

    return failures;
}

// The transport's XDP_RECEIVE_FRAME_DROPPED: the frames every queue's receive
// dropped before reading a UDP datagram from them, and the frames the kernel
// dropped on every queue's socket before its worker saw them, as each worker
// last published them. Main thread; never waits on a worker, makes no call.

uint64_t rocketnet_server_socket_receive_dropped( struct rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    uint64_t dropped = 0;
    for ( int queue = 0; queue < server_socket->num_queues; queue++ )
    {
        dropped += server_socket->socket[queue].receive_dropped.load( std::memory_order_relaxed ) +
                   server_socket->socket[queue].kernel_dropped.load( std::memory_order_relaxed );
    }

    return dropped;
}

#if ROCKETNET_DEV
bool rocketnet_server_socket_test_receive_dropped( rocketnet_server_socket_test_frames_dropped_t * dispatch,
                                                   rocketnet_server_socket_test_replay_counts_t * replay_dispatch,
                                                   const rocketnet_server_transport_io_operations_t * xdp )
{
    // two synthetic queues, no worker: each queue's receive drops by reason
    // reach the transport's XDP_RECEIVE_FRAME_DROPPED through dispatch (the
    // builtin one the transport's counter read calls, given the xdp table)
    // only once the queue publishes them, summed over reasons and queues
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * queue_storage = rocketnet_xdp_allocate_queues( NULL, 2 );
    if ( !server_storage || !queue_storage )
    {
        rocketnet_free( NULL, queue_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = new ( server_storage ) rocketnet_server_socket_t();
    auto * queues = (rocketnet_server_xdp_socket_t *) queue_storage;
    server->num_queues = 2;
    server->socket = queues;

    uint64_t dropped = 99;
    bool valid = dispatch( xdp, server, &dropped ) && dropped == 0;

    queues[0].receive_drops.not_ip = 1;
    queues[0].receive_drops.ipv6_extension = 2;
    queues[0].receive_drops.other_family = 4;
    queues[1].receive_drops.malformed = 8;
    queues[1].receive_drops.descriptor = 16;

    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 0;

    rocketnet_server_socket_publish_receive_dropped( &queues[0] );
    rocketnet_server_socket_publish_receive_dropped( &queues[1] );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 31;

    // the kernel's drops on queue 0's socket: rx_dropped and rx_ring_full,
    // not the fill ring's empty reads. Each answer is the socket's total, so
    // reading the counter again, or the worker publishing the same answer
    // again, adds nothing; a later answer adds only what it grew by. Queue 1
    // answers with no drops, and a three-field answer (an older kernel) has
    // no rx_ring_full to read.

    struct xdp_statistics statistics;
    memset( &statistics, 0, sizeof( statistics ) );
    statistics.rx_dropped = 32;
    statistics.rx_ring_full = 64;
    statistics.rx_fill_ring_empty_descs = 1000;
    rocketnet_server_socket_publish_kernel_dropped( &queues[0], &statistics, sizeof( statistics ) );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 127;
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 127;
    rocketnet_server_socket_publish_kernel_dropped( &queues[0], &statistics, sizeof( statistics ) );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 127;

    statistics.rx_ring_full = 65;
    rocketnet_server_socket_publish_kernel_dropped( &queues[0], &statistics, sizeof( statistics ) );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 128;

    struct xdp_statistics none;
    memset( &none, 0, sizeof( none ) );
    rocketnet_server_socket_publish_kernel_dropped( &queues[1], &none, sizeof( none ) );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 128;

    rocketnet_server_socket_publish_kernel_dropped( &queues[0], &statistics, 3 * sizeof( uint64_t ) );
    valid = valid && dispatch( xdp, server, &dropped ) && dropped == 63;

    // the replay writer's counts, which the main thread keeps on the server
    // socket (rocketnet_server_socket_replay_commit, hold_greetings), reach
    // XDP_REPLAY_COMMIT_FAILED and XDP_REPLAY_GREETING_HELD the same way

    uint64_t commit_failed = 99;
    uint64_t greetings_held = 99;
    valid = valid && replay_dispatch( xdp, server, &commit_failed, &greetings_held ) && commit_failed == 0 && greetings_held == 0;
    server->replay_commit_failures = 5;
    server->replay_greetings_held = 3;
    valid = valid && replay_dispatch( xdp, server, &commit_failed, &greetings_held ) && commit_failed == 5 && greetings_held == 3;

    queues[1].~rocketnet_server_xdp_socket_t();
    queues[0].~rocketnet_server_xdp_socket_t();
    server->~rocketnet_server_socket_t();
    rocketnet_free( NULL, queue_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

// the fake affinity calls of rocketnet_server_socket_test_pin_refusals: the
// thread may run on cpus 0 .. pin_fake_cpus - 1 (4, or 1: core 0 alone); a pin
// to one cpu is refused while pin_fake_refuse is set, every set while
// pin_fake_refuse_all is set, and any other mask is taken and kept in
// pin_fake_mask; a SCHED_RR request is counted in pin_fake_round_robin

static bool pin_fake_refuse = false;
static bool pin_fake_refuse_all = false;
static int pin_fake_cpus = 4;
static int pin_fake_sets = 0;
static int pin_fake_round_robin = 0;
static cpu_set_t pin_fake_mask;

static int pin_fake_get( cpu_set_t * mask )
{
    CPU_ZERO( mask );
    for ( int cpu = 0; cpu < pin_fake_cpus; cpu++ )
    {
        CPU_SET( (size_t) cpu, mask );
    }
    return 0;
}

static int pin_fake_set_round_robin( int priority )
{
    (void) priority;
    pin_fake_round_robin++;
    return 0;
}

static int pin_fake_set( const cpu_set_t * mask )
{
    if ( pin_fake_refuse_all || ( pin_fake_refuse && CPU_COUNT( mask ) == 1 ) )
    {
        return EPERM;
    }
    pin_fake_sets++;
    pin_fake_mask = *mask;
    return 0;
}

// the public row XDP_PIN_REFUSALS as the transport's counter read takes it,
// by value; a dispatch that does not answer reads UINT64_MAX
static uint64_t pin_row( rocketnet_server_socket_test_transport_counters_t * dispatch, const rocketnet_server_transport_io_operations_t * xdp,
                         rocketnet_server_socket_t * server )
{
    uint64_t values[ROCKETNET_NUM_COUNTERS] = {};
    values[ROCKETNET_COUNTER_XDP_PIN_REFUSALS] = UINT64_MAX;
    if ( !dispatch( xdp, server, values ) )
    {
        return UINT64_MAX;
    }
    return values[ROCKETNET_COUNTER_XDP_PIN_REFUSALS];
}

bool rocketnet_server_socket_test_pin_refusals( rocketnet_server_socket_test_transport_counters_t * dispatch,
                                                const rocketnet_server_transport_io_operations_t * xdp )
{
    // two synthetic queues, no worker, no affinity changed: each queue's pin
    // runs through xdp_thread_pin with fake affinity calls. A granted pin is
    // not counted and asks for SCHED_RR; each refusal (the affinity call
    // refused, the cpu not online, the cpu outside the set) is counted once on
    // its queue, summed over the queues, asks for no SCHED_RR, and leaves the
    // thread on its allowed cpus less core 0.
    // The sum reaches the public row XDP_PIN_REFUSALS through dispatch (the
    // builtin one the transport's counter read calls, given the xdp table),
    // read by value
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * queue_storage = rocketnet_xdp_allocate_queues( NULL, 2 );
    if ( !server_storage || !queue_storage )
    {
        rocketnet_free( NULL, queue_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    // value-initialised, as rocketnet_server_socket_test_receive_dropped's: the
    // transport's whole counter read may walk the queues
    auto * server = new ( server_storage ) rocketnet_server_socket_t();
    auto * queues = (rocketnet_server_xdp_socket_t *) queue_storage;
    for ( int q = 0; q < 2; q++ )
    {
        queues[q].queue = q;
        queues[q].num_os_cpus = 1;
    }
    server->num_queues = 2;
    server->socket = queues;

    const rocketnet_xdp_affinity_calls_t fake = { pin_fake_get, pin_fake_set, pin_fake_set_round_robin };
    const int online = 4;

    // the priority switch on for the SCHED_RR request to show, restored below
    const bool priority_enabled = rocketnet_platform_thread_priority_enabled();
    rocketnet_platform_set_thread_priority_enabled( true );
    pin_fake_cpus = 4;
    pin_fake_refuse_all = false;

    // granted: queue 0 on cpu 1, queue 1 on cpu 2, each asking for SCHED_RR
    pin_fake_refuse = false;
    pin_fake_sets = 0;
    pin_fake_round_robin = 0;
    xdp_thread_place( &queues[0], online, &fake );
    xdp_thread_place( &queues[1], online, &fake );
    bool valid = pin_fake_sets == 2 && CPU_COUNT( &pin_fake_mask ) == 1 && CPU_ISSET( 2, &pin_fake_mask ) && pin_fake_round_robin == 2;
    valid = valid && !queues[0].left_on_core_zero.load() && !queues[1].left_on_core_zero.load();
    valid = valid && pin_row( dispatch, xdp, server ) == 0 && rocketnet_server_socket_pin_refusals( server ) == 0;

    // the affinity call refused: counted, and the thread leaves core 0 (1 ..
    // 3), cpus it shares with other threads, so it asks for no SCHED_RR
    pin_fake_refuse = true;
    pin_fake_sets = 0;
    pin_fake_round_robin = 0;
    xdp_thread_place( &queues[0], online, &fake );
    valid = valid && pin_fake_sets == 1 && CPU_COUNT( &pin_fake_mask ) == 3 && !CPU_ISSET( 0, &pin_fake_mask );
    valid = valid && pin_fake_round_robin == 0 && !queues[0].left_on_core_zero.load();
    valid = valid && queues[0].pin_refusals.load() == 1 && pin_row( dispatch, xdp, server ) == 1 && rocketnet_server_socket_pin_refusals( server ) == 1;

    // the cpu not online (queue 1 asks for cpu 2 of 2 online): counted, no pin tried
    pin_fake_refuse = false;
    pin_fake_sets = 0;
    xdp_thread_pin( &queues[1], 2, &fake );
    valid = valid && pin_fake_sets == 1 && CPU_COUNT( &pin_fake_mask ) == 3 && !CPU_ISSET( 0, &pin_fake_mask );
    valid = valid && queues[1].pin_refusals.load() == 1 && pin_row( dispatch, xdp, server ) == 2 && rocketnet_server_socket_pin_refusals( server ) == 2;

    // the cpu outside the set: counted, no pin tried
    queues[1].num_os_cpus = CPU_SETSIZE;
    pin_fake_sets = 0;
    xdp_thread_pin( &queues[1], online, &fake );
    valid = valid && pin_fake_sets == 1 && !CPU_ISSET( 0, &pin_fake_mask );
    valid = valid && queues[1].pin_refusals.load() == 2 && pin_row( dispatch, xdp, server ) == 3 && rocketnet_server_socket_pin_refusals( server ) == 3;

    // the pin refused and the fallback refused too: the refused pin counted
    // once (the row counts pins), the thread flagged left on core 0, and no
    // SCHED_RR asked for. It carries on: the call returns
    pin_fake_refuse_all = true;
    pin_fake_sets = 0;
    pin_fake_round_robin = 0;
    xdp_thread_place( &queues[0], online, &fake );
    valid = valid && pin_fake_sets == 0 && pin_fake_round_robin == 0 && queues[0].left_on_core_zero.load();
    valid = valid && queues[0].pin_refusals.load() == 2 && pin_row( dispatch, xdp, server ) == 4 && rocketnet_server_socket_pin_refusals( server ) == 4;

    // core 0 the only cpu it may run on (a one cpu host, or a cpuset of core
    // 0 alone): the pin refused (cpu 2 not online), counted once, no fallback
    // set tried, flagged, no SCHED_RR asked for
    pin_fake_refuse_all = false;
    pin_fake_cpus = 1;
    queues[1].num_os_cpus = 1;
    pin_fake_sets = 0;
    pin_fake_round_robin = 0;
    xdp_thread_place( &queues[1], 1, &fake );
    valid = valid && pin_fake_sets == 0 && pin_fake_round_robin == 0 && queues[1].left_on_core_zero.load();
    valid = valid && queues[1].pin_refusals.load() == 3 && pin_row( dispatch, xdp, server ) == 5 && rocketnet_server_socket_pin_refusals( server ) == 5;

    // a later granted pin (one set, of one cpu, not counted) clears the flag
    // and asks for SCHED_RR again
    pin_fake_cpus = 4;
    pin_fake_sets = 0;
    pin_fake_round_robin = 0;
    xdp_thread_place( &queues[1], online, &fake );
    valid = valid && pin_fake_sets == 1 && CPU_COUNT( &pin_fake_mask ) == 1 && !CPU_ISSET( 0, &pin_fake_mask );
    valid = valid && !queues[1].left_on_core_zero.load() && pin_fake_round_robin == 1 && pin_row( dispatch, xdp, server ) == 5;

    pin_fake_cpus = 4;
    pin_fake_refuse = false;
    pin_fake_refuse_all = false;
    rocketnet_platform_set_thread_priority_enabled( priority_enabled );

    queues[1].~rocketnet_server_xdp_socket_t();
    queues[0].~rocketnet_server_xdp_socket_t();
    server->~rocketnet_server_socket_t();
    rocketnet_free( NULL, queue_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

bool rocketnet_server_socket_test_send_failures_without_mutex()
{
    // A query must be valid even while the worker owns the send mutex. These
    // synthetic queues deliberately have no mutexes to acquire.
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * queue_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !server_storage || !queue_storage )
    {
        rocketnet_free( NULL, queue_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * queue = (rocketnet_server_xdp_socket_t *) queue_storage;
    server->num_queues = 1;
    server->socket = queue;
    queue->send_refused_length.store( 5 );
    queue->send_refused_build.store( 7 );
    queue->send_refused_overflow.store( 3 );

    // the overflow's 3 are a full staging, counted by the server, not here
    const bool valid = rocketnet_server_socket_send_failures( server ) == 12;
    queue->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, queue_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}

bool rocketnet_server_socket_test_send_idle_hard_error()
{
    // A staged packet keeps the producer buffer non-empty. With no hard
    // worker error the stop waits; once the worker reports a hard TX wakeup
    // error the queue is released even though its TX ring still holds frames.
    void * server_storage = rocketnet_malloc( NULL, sizeof( rocketnet_server_socket_t ) );
    void * queue_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !server_storage || !queue_storage )
    {
        rocketnet_free( NULL, queue_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    auto * server = rocketnet_server_socket_test_construct( server_storage );
    auto * queue = (rocketnet_server_xdp_socket_t *) queue_storage;
    server->num_queues = 1;
    server->socket = queue;

    if ( !rocketnet_platform_mutex_create( &queue->send_mutex ) )
    {
        queue->~rocketnet_server_xdp_socket_t();
        rocketnet_server_socket_test_destruct( server );
        rocketnet_free( NULL, queue_storage );
        rocketnet_free( NULL, server_storage );
        return false;
    }

    queue->send_flow_index.store( queue->send_handoff.producer );
    queue->send_buffer[queue->send_handoff.producer].num_packets.store( 1, std::memory_order_relaxed );

    bool valid = !rocketnet_server_socket_send_idle( server );

    queue->send_hard_error.store( ENETDOWN, std::memory_order_relaxed );
    valid &= rocketnet_server_socket_send_idle( server );

    queue->send_wakeup_failures.store( 3, std::memory_order_relaxed );
    valid &= rocketnet_server_socket_send_failures( server ) == 3;

    queue->send_hard_error.store( 0, std::memory_order_relaxed );
    valid &= !rocketnet_server_socket_send_idle( server );

    // a TX ring the worker found stalled during the stop releases it too
    queue->send_stalled.store( true, std::memory_order_relaxed );
    valid &= rocketnet_server_socket_send_idle( server );
    queue->send_stalled.store( false, std::memory_order_relaxed );
    valid &= !rocketnet_server_socket_send_idle( server );

    queue->send_buffer[queue->send_handoff.producer].num_packets.store( 0, std::memory_order_relaxed );
    valid &= rocketnet_server_socket_send_idle( server );

    // frames the TX ring's consumer has not taken keep the queue busy
    queue->send_pending.store( true, std::memory_order_relaxed );
    valid &= !rocketnet_server_socket_send_idle( server );
    queue->send_pending.store( false, std::memory_order_relaxed );
    valid &= rocketnet_server_socket_send_idle( server );

    // begin_shutdown starts every queue's stall watch
    valid &= !queue->send_draining.load();
    rocketnet_server_socket_begin_shutdown( server );
    valid &= queue->send_draining.load();

    rocketnet_platform_mutex_destroy( &queue->send_mutex );
    queue->~rocketnet_server_xdp_socket_t();
    rocketnet_server_socket_test_destruct( server );
    rocketnet_free( NULL, queue_storage );
    rocketnet_free( NULL, server_storage );

    return valid;
}
#endif // #if ROCKETNET_DEV

void rocketnet_server_socket_xdp_counters( struct rocketnet_server_socket_t * server_socket, uint64_t * counters )
{
    rocketnet_assert( server_socket );
    rocketnet_assert( counters );

    // the stats map is per-CPU: one value struct per possible CPU, summed by
    // rocketnet_xdp_stats_publish; a failed read publishes the last good one

    const int num_cpus = server_socket->stats_num_cpus;
    const bool fit = rocketnet_xdp_stats_cpus_fit( num_cpus );

    bool read = false;
    int read_error = 0;
    if ( fit )
    {
        __u32 key = 0;
        read = bpf_map_lookup_elem( server_socket->stats_map_fd, &key, server_socket->stats_values ) == 0;
        if ( !read )
        {
            read_error = errno;
        }
    }

    if ( rocketnet_xdp_stats_publish( read, server_socket->stats_values, num_cpus, server_socket->stats_last,
                                      &server_socket->stats_failing, counters ) )
    {
        if ( !fit )
        {
            rocketnet_error( "xdp stats not read: %d possible cpus is outside 1 .. %d; the last read stands", num_cpus, ROCKETNET_XDP_STATS_MAX_CPUS );
        }
        else
        {
            rocketnet_error( "xdp stats not read: map lookup failed: %s; the last read stands", rocketnet_platform_socket_error_text( read_error ).text );
        }
    }
}

// main takes a queue's receive lock in a few tries, never a wait
// (rocketnet_xdp_handoff_lock); a call that finds it held reads only what it
// already holds, and the next call that takes it with no backlog catches up
// (nothing counts the miss)

static bool rocketnet_server_socket_receive_lock( rocketnet_server_xdp_socket_t * socket )
{
    if ( rocketnet_xdp_handoff_lock( [socket]()
                                     { return rocketnet_platform_mutex_try_acquire( &socket->receive_mutex ); }, ROCKETNET_XDP_HANDOFF_TRIES ) )
    {
        return true;
    }
    return false;
}

// main returns a queue's staged packets in place, from cursor up to end,
// within the call's budget; false when the budget has ended, including on the
// range's own last packet: then this queue, not the next one holding packets,
// is where the budget ended (proofs/tla/RNGsoRecvWalk.tla Receive)
static bool rocketnet_server_socket_take_range( rocketnet_server_socket_t * server_socket, rocketnet_server_socket_receive_buffer_t * receive_buffer,
                                                uint32_t * cursor, uint32_t end )
{
    for ( uint32_t i = *cursor; i < end; i++ )
    {
        if ( server_socket->process_packets.num_packets >= server_socket->process_packets.capacity )
        {
            return false;
        }

        uint8_t * eth = receive_buffer->eth[i];
        rocketnet_address_t from = receive_buffer->from[i];
        uint8_t * packet_data = receive_buffer->packet_data[i];
        const int packet_bytes = (int) receive_buffer->packet_bytes[i];

        rocketnet_assert( packet_bytes >= ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES );
        rocketnet_server_socket_process_staged_packet( server_socket, eth, &from, packet_data, packet_bytes );
        *cursor = i + 1;
    }
    return server_socket->process_packets.num_packets < server_socket->process_packets.capacity;
}

// proofs/tla/RNXdpReceiveRing.tla Drain and proofs/tla/RNReceiveHandoff.tla Call
// (bound by the trace check tests/tla_trace_receive_handoff_xdp.cpp): the
// application takes what the XDP worker staged. Per queue the previous call's
// view has expired, so a finished tail is emptied for the worker's later use;
// then a few tries of the receive mutex bring main up to what the worker has
// committed (rocketnet_receive_handoff_begin), and main returns the tail of
// the buffer the worker left, then its own buffer up to the committed count,
// read in place. A held mutex leaves main returning what it already held; the
// next call that takes it with no backlog catches up. Once the budget has
// ended on an earlier queue, a later queue still has its finished tail
// emptied and its roles brought up to date (a call that returns nothing),
// as the old claim still recycled, so its worker can move on.

void rocketnet_server_socket_receive_packets( rocketnet_server_socket_t * server_socket )
{
    rocketnet_assert( server_socket );

    server_socket->process_packets.num_packets = 0;

    // after stop main takes nothing: what is left is counted once the workers
    // have exited (rocketnet_server_socket_count_stopped)

    if ( server_socket->state == ROCKETNET_SERVER_SOCKET_STOPPING || server_socket->stop_counted )
    {
        return;
    }

    // proofs/tla/RNXdpGatewayRefresh.tla Join, Refresh, Resolve and WriteLow:
    // the fills are joined before receive (rocketnet_driver.h), so the
    // refresh's stores land before the next fill copies a gateway MAC; the
    // platform monotonic clock is read once, for this call

    rocketnet_server_socket_refresh_gateway( server_socket, rocketnet_platform_time() );

    const int num_queues = server_socket->num_queues;
    int filled_queue = -1;

    // a rotating start: queue 0 is not served first on every call

    for ( int step = 0; step < num_queues; step++ )
    {
        const int queue = rocketnet_xdp_drain_queue( server_socket->receive_start_queue, step, num_queues );
        rocketnet_server_xdp_socket_t * socket = &server_socket->socket[queue];
        struct rocketnet_receive_handoff_t * handoff = &socket->receive_handoff;

        if ( rocketnet_receive_handoff_tail_finished( handoff ) )
        {
            socket->receive_buffer[handoff->tail].num_packets = 0;
        }

        if ( rocketnet_server_socket_receive_lock( socket ) )
        {
#if defined( ROCKETNET_XDP_RECEIVE_HANDOFF_PLANT )
            // the trace check's plant (tests/tla_trace_receive_handoff_xdp.cpp):
            // main reads only a buffer the worker has left, as the old FIFO
            // claim did (proofs/tla/RNReceiveHandoff.tla ReadOnlyLeft)
            const uint32_t seen = handoff->main_limit;
            const int left = rocketnet_receive_handoff_begin( handoff );
            if ( handoff->main == handoff->worker )
            {
                handoff->main_limit = left >= 0 ? 0 : seen;
            }
#else  // #if defined( ROCKETNET_XDP_RECEIVE_HANDOFF_PLANT )
            rocketnet_receive_handoff_begin( handoff );
#endif // #if defined( ROCKETNET_XDP_RECEIVE_HANDOFF_PLANT )
            rocketnet_platform_mutex_release( &socket->receive_mutex );
        }

        // the budget already ended on an earlier queue: take no packet here

        if ( filled_queue >= 0 )
        {
            continue;
        }

        if ( !rocketnet_server_socket_take_range( server_socket, &socket->receive_buffer[handoff->tail], &handoff->tail_cursor, handoff->tail_end ) ||
             !rocketnet_server_socket_take_range( server_socket, &socket->receive_buffer[handoff->main], &handoff->main_cursor, handoff->main_limit ) )
        {
            filled_queue = queue;
        }
    }

    if ( num_queues > 0 )
    {
        // the budget ended on filled_queue: the next call starts after it.
        // a call that did not fill the budget still advances by one.
        // proofs/tla/RNGsoRecvWalk.tla Receive and NoQueueStarves.
        const int origin = filled_queue >= 0 ? filled_queue : server_socket->receive_start_queue;
        server_socket->receive_start_queue = rocketnet_xdp_drain_queue( origin, 1, num_queues );
    }
}

static void rocketnet_server_socket_xdp_thread_function( rocketnet_platform_thread_t *, void * data )
{
    rocketnet_server_xdp_socket_t * socket = (rocketnet_server_xdp_socket_t *) data;

    rocketnet_assert( socket );

    // pin, then SCHED_RR at the minimum on itself unless it was left on core
    // 0. the priority call follows the off switch; the pin is the queue's cpu
    // and always runs

    xdp_thread_place( socket, (int) sysconf( _SC_NPROCESSORS_ONLN ), &xdp_affinity_real );

    rocketnet_info( "pinning xdp thread %d to CPU %d", socket->queue, rocketnet_xdp_thread_cpu( socket->num_os_cpus, socket->queue ) );

    struct pollfd fds[1];
    fds[0].fd = xsk_socket__fd( socket->xsk );
    fds[0].events = POLLIN;

    int num_batch_packets = 0;
    int send_worker_index = -1;
    uint64_t batch_frames[ROCKETNET_XDP_SEND_BATCH_SIZE];
    int batch_packet_bytes[ROCKETNET_XDP_SEND_BATCH_SIZE];

    auto & pending_return = socket->pending_return;

    auto return_pending_frames = [&]()
    {
        return rocketnet_xdp_fill_flush( &pending_return, &socket->fill_queue );
    };

    bool reported_frame_pressure = false;
    bool reported_over_mtu = false;

    // the last errno the tx wakeup saw, so a hard failure is logged once
    // per contiguous run rather than every pass

    int send_error = 0;

    // the TX ring's consumer index and, during a stop, since when it has not
    // moved with frames pending (rocketnet_xdp_send_stall_pass)

#if ROCKETNET_FIXED_POINT
    rocketnet_xdp_send_stall_t send_stall = { 0, false, 0 };
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_xdp_send_stall_t send_stall = { 0, false, 0.0 };
#endif // #if ROCKETNET_FIXED_POINT

    // passes since the socket's XDP_STATISTICS were last read, and whether a
    // failed read was logged

    int statistics_passes = 0;
    bool reported_statistics_error = false;

    for ( ;; )
    {
        const bool stopping = socket->quit.load( std::memory_order_acquire );

        // Complete one final nonwaiting I/O pass after stop was requested.
        // busy poll the transport

        poll( fds, 1, 0 );

        // return pending frames to the fill queue

        // libxdp reserves the entire requested count or zero. A failed
        // reservation retains the entire batch for a later iteration. The
        // fill ring has a slot for every frame beyond the kernel's unpublished
        // batch, so a flush never waits on the
        // kernel ending its batch (proofs/tla/RNXdpReceiveRing.tla Refill: the
        // pending return flushed at the top of the pass).

        return_pending_frames();

        // see if there are any packets to receive (proofs/tla/RNXdpReceiveRing.tla
        // Peek: xsk_ring_cons__peek, at most the staging room and pending storage)

        uint32_t receive_index;

        rocketnet_server_socket_receive_buffer_t * receive_buffer =
            &socket->receive_buffer[socket->receive_handoff.worker];
        uint32_t num_packets = rocketnet_xdp_receive_peek( &socket->receive_queue, receive_buffer, (uint32_t) socket->geometry.rx, &pending_return, &receive_index );

        if ( num_packets > 0 )
        {
            // receive packets

            // How many descriptors this pass took. The peek is capped by the
            // staging room (receive_limit), so the loop below takes every
            // peeked descriptor; the release, the refill and the
            // pending-return spill each cover exactly num_consumed. Releasing
            // more than were read would hand the kernel uninitialized stack
            // as umem addresses: rejected, leaking the frame, or in range and
            // aliasing a live frame.
            //
            // The peek advanced the ring's cached consumer past all
            // num_packets descriptors; rocketnet_xdp_receive_ring_finish
            // cancels any num_packets - num_consumed descriptors not taken
            // (xsk_ring_cons__cancel) before releasing num_consumed
            // (xsk_ring_cons__release), so a later peek returns them first.
            // The frame ownership is modelled in proofs/tla/RNXdpReceiveRing.tla;
            // the loop below is its Take, one descriptor read and its frame
            // held while the staging buffer has room (sdk/rocketnet_xdp_receive_pass.h).
            // The staging is proofs/tla/RNReceiveHandoff.tla Bank: the worker
            // appends at or past its buffer's committed count, outside the
            // receive mutex.

            uint32_t num_consumed = 0;

            // The frames this pass hands back to the fill ring: one per
            // descriptor read whose frame lies in the receive region, so it
            // can be fewer than num_consumed (rocketnet_xdp_fill_return).

            uint32_t num_returned = 0;

            uint64_t * frame = socket->receive_frames;

            const uint64_t receive_region_begin = (uint64_t) socket->geometry.send_frames * ROCKETNET_XDP_FRAME_SIZE;
            const uint64_t receive_region_end = (uint64_t) socket->geometry.umem_bytes();

            // a server of one family takes only that family's frames
            // (rocketnet_xdp_frame_receive's address_type)

            const int address_type = socket->serves_both ? -1 : socket->server_address.type;

            while ( num_consumed < num_packets )
            {
                rocketnet_xdp_receive_take( &socket->receive_queue, receive_index, &num_consumed,
                                            socket->buffer, receive_region_begin, receive_region_end, address_type,
                                            receive_buffer, (uint32_t) socket->geometry.rx,
                                            frame, &num_returned, &socket->receive_drops, socket->vlan_id );
            }

            // the drop counts the loop wrote, published before the pass's end
            // (only this thread writes them)

            rocketnet_server_socket_publish_receive_dropped( socket );

            const bool retained = rocketnet_xdp_receive_end( &socket->receive_queue, num_packets, num_consumed, frame, num_returned, &pending_return );

            if ( !retained )
            {
                rocketnet_error( "xdp pending frame ownership invariant failed" );
                socket->quit = true;
                break;
            }

            return_pending_frames();
        }

        // The worker finished every write of the pass before committing it.
        // A full buffer main has not started on is kept, and the worker stops
        // peeking; the kernel RX ring supplies backpressure without overwrites.

        rocketnet_server_socket_end_receive_pass( socket );

        // mark any completed send packet frames as free to be reused

        uint32_t complete_index;

        unsigned int num_completed = xsk_ring_cons__peek( &socket->complete_queue, XSK_RING_CONS__DEFAULT_NUM_DESCS, &complete_index );

        if ( num_completed > 0 )
        {
            for ( int i = 0; i < (int) num_completed; i++ )
            {
                uint64_t frame = *xsk_ring_cons__comp_addr( &socket->complete_queue, complete_index + (uint32_t) i );
                free_send_frame( socket, frame );
            }

            xsk_ring_cons__release( &socket->complete_queue, num_completed );
        }

        // if we don't already have a batch of packets to send, get one

        if ( num_batch_packets == 0 )
        {
            // the lock only when main has published a buffer: an idle pass
            // reads one atomic, so the busy poll does not hold the lock
            // main publishes under (send_ready)

            if ( send_worker_index < 0 && socket->send_ready.load( std::memory_order_acquire ) > 0 )
            {
                rocketnet_platform_mutex_acquire( &socket->send_mutex );
                send_worker_index = socket->send_handoff.claim();
                socket->send_ready.store( socket->send_handoff.ready_count, std::memory_order_relaxed );
                rocketnet_platform_mutex_release( &socket->send_mutex );
            }

            const int on_index = send_worker_index;
            if ( on_index >= 0 )
            {
                rocketnet_server_socket_send_buffer_t * __restrict__ send_buffer = &socket->send_buffer[on_index];

                // IMPORTANT: clamp num packets because it's an atomic increment across multiple threads so it can go over max if unlucky

                const uint64_t num_claimed = send_buffer->num_packets;
                const int num_staged_packets = num_claimed < (uint64_t) socket->geometry.tx ? (int) num_claimed : socket->geometry.tx;

                rocketnet_assert( num_staged_packets >= 0 );
                rocketnet_assert( num_staged_packets <= socket->geometry.tx );

                // grab a batch of non-zero byte packets from the send buffer

                const int start_index = send_buffer->packet_start_index;

                rocketnet_assert( start_index >= 0 );
                rocketnet_assert( start_index <= socket->geometry.tx );

                for ( int i = start_index; i < num_staged_packets; i++ )
                {
                    if ( num_batch_packets >= ROCKETNET_XDP_SEND_BATCH_SIZE )
                    {
                        break;
                    }

                    if ( send_buffer->packet_info[i].packet_bytes > 0 )
                    {
                        const uint64_t frame = alloc_send_frame( socket );

                        if ( frame == INVALID_FRAME )
                        {
                            // Leave packet_start_index untouched. Completions in
                            // the next iteration may release frames; never kill
                            // the host or lose the staged packet on pressure.
                            if ( !reported_frame_pressure )
                            {
                                rocketnet_error( "xdp send frames exhausted; retaining staged packets for retry" );
                            }
                            reported_frame_pressure = true;
                            break;
                        }

                        reported_frame_pressure = false;

                        uint8_t * packet_data = (uint8_t *) socket->buffer + frame;

                        // the server's own address is the source, in the
                        // family it serves; the codec builds IPv4 or IPv6
                        // (with the mandatory UDP checksum) and refuses a
                        // destination of the other family, which is counted
                        // and never sent as a malformed frame

                        // the length is checked before the copy: 0 or past
                        // ROCKETNET_RECEIVE_CEILING is refused and counted in
                        // send_refused_length, and its frame is freed

                        const rocketnet_address_t * source = &socket->server_address;
                        if ( socket->serves_both )
                        {
                            source = send_buffer->packet_info[i].to.type == ROCKETNET_ADDRESS_IPV4 ? &socket->ipv4_address : &socket->ipv6_address;
                        }
                        uint64_t refused_length = 0;
                        const int copied_bytes = rocketnet_xdp_send_copy_vlan( packet_data, ROCKETNET_XDP_FRAME_SIZE, send_buffer->packet_info[i].to.type, socket->vlan_id, send_buffer->packet_data[i] + ROCKETNET_FRAME_WIRE_OFFSET, send_buffer->packet_info[i].packet_bytes, &refused_length );
                        if ( refused_length )
                        {
                            socket->send_refused_length.fetch_add( refused_length, std::memory_order_relaxed );
                        }

                        const int frame_bytes = ( copied_bytes < 0 ) ? 0 : rocketnet_xdp_frame_build_vlan( packet_data, ROCKETNET_XDP_FRAME_SIZE, socket->server_ethernet_address, send_buffer->packet_info[i].destination_mac, source, &send_buffer->packet_info[i].to, copied_bytes, socket->vlan_id );

                        if ( copied_bytes < 0 )
                        {
                            free_send_frame( socket, frame );
                        }
                        else if ( frame_bytes <= 0 )
                        {
                            free_send_frame( socket, frame );
                            socket->send_refused_build.fetch_add( 1, std::memory_order_relaxed );
                        }
                        else if ( !rocketnet_xdp_frame_fits_mtu_vlan( frame_bytes, socket->link_mtu, socket->vlan_id ) )
                        {
                            // the kernel would hand it to the device, which
                            // drops it or sends it past the link's MTU: one
                            // datagram lost, counted, logged once per queue

                            free_send_frame( socket, frame );
                            socket->send_refused_build.fetch_add( 1, std::memory_order_relaxed );
                            if ( !reported_over_mtu )
                            {
                                rocketnet_warn( "xdp queue %d refused a %d-byte frame over the interface mtu %d; counted in SEND_FAILED", socket->queue, frame_bytes, socket->link_mtu );
                                reported_over_mtu = true;
                            }
                        }
                        else
                        {
                            batch_frames[num_batch_packets] = frame;
                            batch_packet_bytes[num_batch_packets] = frame_bytes;
                            num_batch_packets++;
                        }
                    }

                    send_buffer->packet_start_index++;
                }

                // UMEM now owns every copied packet. Only after the final copy
                // may this worker reset and return staging to the free ring
                // (proofs/tla/RNDriverSendStaging.tla WorkerRetire).

                if ( send_buffer->packet_start_index == num_staged_packets )
                {
                    send_buffer->num_packets.store( 0, std::memory_order_relaxed );
                    send_buffer->packet_start_index = 0;
                    rocketnet_platform_mutex_acquire( &socket->send_mutex );
                    socket->send_handoff.recycle( on_index );
                    socket->send_pending.store( true, std::memory_order_relaxed ); // proofs/tla/RNXdpSendDrain.tla Load
                    rocketnet_platform_mutex_release( &socket->send_mutex );

                    // one warning per queue per flush for the starts this
                    // queue refused, naming the queue and the count

                    const uint64_t refused_total = socket->send_refused_overflow.load( std::memory_order_relaxed );
                    if ( refused_total > socket->send_refused_overflow_warned )
                    {
                        rocketnet_warn( "xdp queue %d refused %llu packet starts past its send queue size",
                                        socket->queue, (unsigned long long) ( refused_total - socket->send_refused_overflow_warned ) );
                        socket->send_refused_overflow_warned = refused_total;
                    }

                    send_worker_index = -1;
                }
            }
        }

        // actually send the packets

        if ( num_batch_packets > 0 )
        {
            // reserve entries in the send queue

            uint32_t send_queue_index = 0;
            int send_packets = (int) xsk_ring_prod__reserve( &socket->send_queue, (uint32_t) num_batch_packets, &send_queue_index );

            // All-or-zero: zero keeps the batch intact for retry.

            if ( send_packets == num_batch_packets )
            {
                // setup descriptors for packets in batch to be sent

                for ( int i = 0; i < send_packets; i++ )
                {
                    struct xdp_desc * __restrict__ desc = xsk_ring_prod__tx_desc( &socket->send_queue, send_queue_index + (uint32_t) i );
                    desc->addr = batch_frames[i];
                    desc->len = (__u32) batch_packet_bytes[i];
                }

                // submit send queue to transport

                xsk_ring_prod__submit( &socket->send_queue, (uint32_t) send_packets );

                // batch has been sent

                num_batch_packets = 0;
            }
        }

        if ( xsk_ring_prod__needs_wakeup( &socket->send_queue ) )
        {
            if ( sendto( xsk_socket__fd( socket->xsk ), NULL, 0, MSG_DONTWAIT, NULL, 0 ) < 0 )
            {
                const int error = errno;
                rocketnet_xdp_send_wakeup_failed( error, socket->send_wakeup_failures, socket->send_hard_error );
                if ( rocketnet_xdp_send_wakeup_report( error, send_error ) )
                {
                    if ( rocketnet_xdp_send_wakeup_unexpected( error ) )
                    {
                        socket->send_wakeup_failures.fetch_add( 1, std::memory_order_relaxed );
                        rocketnet_error( "xdp queue %d tx wakeup failed (errno %d); counted once until it changes", socket->queue, error );
                    }
                    else
                    {
                        rocketnet_error( "xdp queue %d tx wakeup failed: %s; the tx ring cannot drain and stop will not wait for it",
                                         socket->queue, rocketnet_platform_socket_error_text( error ).text );
                    }
                }
            }
            else
            {
                send_error = 0;
                rocketnet_xdp_send_wakeup_succeeded( socket->send_hard_error );
            }
        }

        // the stop drain's view of this queue's TX side: pending while this
        // thread holds frames the ring's consumer has not taken; stalled
        // once that consumer has not moved for ROCKETNET_XDP_SEND_STALL_SECONDS
        // during a stop, when what is abandoned is counted and logged once.
        // The clock is read only during a stop with frames pending
        // (proofs/tla/RNXdpSendDrain.tla Pass)

        {
            const uint32_t consumer = __atomic_load_n( socket->send_queue.consumer, __ATOMIC_ACQUIRE );
            const uint32_t on_ring = *socket->send_queue.producer - consumer;
            const bool pending = num_batch_packets > 0 || send_worker_index >= 0 || on_ring != 0;
            if ( socket->send_pending.load( std::memory_order_relaxed ) != pending )
            {
                socket->send_pending.store( pending, std::memory_order_relaxed );
            }
            const bool draining = socket->send_draining.load( std::memory_order_relaxed );
#if ROCKETNET_FIXED_POINT
            const rocketnet_time_t now = draining && pending ? rocketnet_platform_time() : 0;
#else // #if ROCKETNET_FIXED_POINT
            const double now = draining && pending ? rocketnet_platform_time() : 0.0;
#endif // #if ROCKETNET_FIXED_POINT
            if ( rocketnet_xdp_send_stall_pass( send_stall, consumer, pending, draining, now, ROCKETNET_XDP_SEND_STALL_SECONDS, socket->send_stalled ) )
            {
                const uint32_t abandoned = on_ring + (uint32_t) num_batch_packets;
                socket->send_wakeup_failures.fetch_add( abandoned, std::memory_order_relaxed );
#if ROCKETNET_FIXED_POINT
                rocketnet_error( "xdp queue %d tx ring has not drained for " ROCKETNET_TIME_FORMAT " s during the stop; stop gives up on its %u queued frames",
                                 socket->queue, ROCKETNET_TIME_PRINT( ROCKETNET_XDP_SEND_STALL_SECONDS ), abandoned );
#else // #if ROCKETNET_FIXED_POINT
                rocketnet_error( "xdp queue %d tx ring has not drained for %.1f s during the stop; stop gives up on its %u queued frames",
                                 socket->queue, ROCKETNET_XDP_SEND_STALL_SECONDS, abandoned );
#endif // #if ROCKETNET_FIXED_POINT
            }
        }

        // The SCHED_RR worker spins on its dedicated isolated queue CPU by
        // design: NAPI runs in softirq on the queue CPUs, and the isolated-CPU
        // pre-flight above is the guard that keeps every queue on its own core.
        // This pass deliberately does not sleep. rocketnet_platform_sleep
        // returns at once for a non-positive request, so a zero-duration call
        // would never yield the CPU.

        // the frames the kernel dropped on this socket before this thread saw
        // them (a full RX ring, an empty fill ring): read every
        // ROCKETNET_XDP_STATISTICS_PASSES passes, and on the final pass so
        // the count is complete once the queue has stopped

        if ( ++statistics_passes >= ROCKETNET_XDP_STATISTICS_PASSES || stopping )
        {
            statistics_passes = 0;
            if ( fds[0].fd >= 0 )
            {
                struct xdp_statistics statistics;
                memset( &statistics, 0, sizeof( statistics ) );
                socklen_t statistics_bytes = sizeof( statistics );
                if ( getsockopt( fds[0].fd, SOL_XDP, XDP_STATISTICS, &statistics, &statistics_bytes ) == 0 )
                {
                    rocketnet_server_socket_publish_kernel_dropped( socket, &statistics, statistics_bytes );
                }
                else if ( !reported_statistics_error )
                {
                    rocketnet_error( "xdp queue %d could not read its socket statistics (errno %d); its kernel drops stay at the last read", socket->queue, errno );
                    reported_statistics_error = true;
                }
            }
        }

        if ( stopping )
        {
            break;
        }
    }

    // Last access to queue storage, acquired by stopped before destruction.

    socket->stopped.store( true, std::memory_order_release );
}

#if ROCKETNET_DEV

static void * rocketnet_server_socket_test_worker_entry( void * data )
{
    rocketnet_server_socket_xdp_thread_function( NULL, data );
    return NULL;
}

// The xdp worker fits a 128 KiB thread stack, musl's default pthread stack.
// The worker runs one pass over four empty rings on the top 128 KiB of a
// mapping painted with a pattern; the mapping below those 128 KiB is the
// overflow, and any byte of it changed fails the check. The pin is refused
// (cpu past CPU_SETSIZE), so the thread keeps its affinity.
bool rocketnet_server_socket_test_worker_stack()
{
    const size_t stack_bytes = size_t( 128 ) * 1024;
    const size_t overflow_bytes = size_t( 1024 ) * 1024;
    const size_t map_bytes = overflow_bytes + stack_bytes;
    const uint8_t paint = 0xA5;

    uint8_t * map = (uint8_t *) mmap( NULL, map_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    if ( map == MAP_FAILED )
    {
        return false;
    }

    void * socket_storage = rocketnet_xdp_allocate_queues( NULL, 1 );
    if ( !socket_storage )
    {
        munmap( map, map_bytes );
        return false;
    }

    auto * socket = (rocketnet_server_xdp_socket_t *) socket_storage;
    const bool send_mutex_ok = rocketnet_platform_mutex_create( &socket->send_mutex );
    const bool receive_mutex_ok = rocketnet_platform_mutex_create( &socket->receive_mutex );
    if ( !send_mutex_ok || !receive_mutex_ok )
    {
        if ( send_mutex_ok )
        {
            rocketnet_platform_mutex_destroy( &socket->send_mutex );
        }
        if ( receive_mutex_ok )
        {
            rocketnet_platform_mutex_destroy( &socket->receive_mutex );
        }
        socket->~rocketnet_server_xdp_socket_t();
        rocketnet_free( NULL, socket_storage );
        munmap( map, map_bytes );
        return false;
    }
    socket->num_os_cpus = CPU_SETSIZE;
    socket->quit = true;

    uint32_t producer[4] = {};
    uint32_t consumer[4] = {};
    uint32_t flags[4] = {};
    uint64_t ring[4][4] = {};

    struct xsk_ring_cons * cons[2] = { &socket->receive_queue, &socket->complete_queue };
    struct xsk_ring_prod * prod[2] = { &socket->send_queue, &socket->fill_queue };
    for ( int i = 0; i < 2; i++ )
    {
        cons[i]->mask = 3;
        cons[i]->size = 4;
        cons[i]->producer = &producer[i];
        cons[i]->consumer = &consumer[i];
        cons[i]->ring = ring[i];
        cons[i]->flags = &flags[i];
        prod[i]->mask = 3;
        prod[i]->size = 4;
        prod[i]->cached_cons = 4;
        prod[i]->producer = &producer[2 + i];
        prod[i]->consumer = &consumer[2 + i];
        prod[i]->ring = ring[2 + i];
        prod[i]->flags = &flags[2 + i];
    }

    memset( map, paint, map_bytes );

    bool valid = false;

    pthread_attr_t attr;
    if ( pthread_attr_init( &attr ) == 0 )
    {
        pthread_t thread;
        if ( pthread_attr_setstack( &attr, map + overflow_bytes, stack_bytes ) == 0 &&
             pthread_create( &thread, &attr, rocketnet_server_socket_test_worker_entry, socket ) == 0 )
        {
            pthread_join( thread, NULL );
            valid = socket->stopped.load() && socket->pin_refusals.load() == 1;
        }
        pthread_attr_destroy( &attr );
    }

    size_t lowest = map_bytes;
    for ( size_t i = 0; i < map_bytes; i++ )
    {
        if ( map[i] != paint )
        {
            lowest = i;
            break;
        }
    }

    if ( lowest < overflow_bytes )
    {
        (void) fprintf( stderr, "xdp worker used %zu bytes of stack, past its %zu\n", map_bytes - lowest, stack_bytes );
        valid = false;
    }

    rocketnet_platform_mutex_destroy( &socket->send_mutex );
    rocketnet_platform_mutex_destroy( &socket->receive_mutex );
    socket->~rocketnet_server_xdp_socket_t();
    rocketnet_free( NULL, socket_storage );
    munmap( map, map_bytes );

    return valid;
}

#endif // #if ROCKETNET_DEV

#else // #if ROCKETNET_XDP

int rocketnet_server_socket_linux_cpp_dummy = 0;

#endif // #if ROCKETNET_XDP
