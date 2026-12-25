/* RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under AGPL-3.0-or-later or MBSL-1.0. See LICENSE and MBSL.md. */

#include "rocketnet_driver.h"
#include "rocketnet_platform.h"
#include "rocketnet_memory.h"
#include "rocketnet_receive_prefilter.h"
#include <new>
#include <atomic>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#if defined( __linux__ )
#include "rocketnet_gso_pin.h"
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <unistd.h>
static const int PORTABLE_WORKERS = 2; // the TX worker (0) and the RX worker (1), placed on Linux
#endif // #if defined( __linux__ )

static void * portable_socket_create( void * context, const char * name, rocketnet_address_t * bind, int send_buffer_bytes, int receive_buffer_bytes, int * status )
{
    // adapters preserve the existing native backend entry points. New backends
    // can define their operations directly in their own implementation file.
    // Both requests are resolved before any socket is opened.

    return rocketnet_platform_socket_create_with_pump( context, bind,
#if ROCKETNET_FIXED_POINT
                                                       ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, send_buffer_bytes,
#else // #if ROCKETNET_FIXED_POINT
                                                       ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, send_buffer_bytes,
#endif // #if ROCKETNET_FIXED_POINT
                                                       receive_buffer_bytes, name, status );
}

// the buffered interface borrows caller packets for the duration of send_batch.
// This adapter copies them into one of three owned banks before returning. The
// TX and RX workers own only their respective banks; main never calls socket
// I/O. The portable server uses this ownership. The msgx server does not
// (msgx is registered on macOS only, sdk/rocketnet_drivers.inc): it is its own staged
// transport (rocketnet_server_msgx_apple.cpp, below); the msgx client is the
// portable client, with the msgx pump selected at create.
static const int PORTABLE_TX_BANKS = 3;
static const int PORTABLE_RX_BANKS = 3;

// the TX handoff is modelled with these fields and this arithmetic in
// proofs/tla/RNPortableTx.tla (README-RNPortableTx.md): the free and ready
// queues are arrays of PORTABLE_TX_BANKS entries with a head and a count, the
// tail position is ( head + count ) % PORTABLE_TX_BANKS, and the banks' arrays
// lie end to end in one allocation, so a write one past a bank's capacity
// lands in the next bank (portable_tx_storage_create).

static int portable_tx_capacity( const rocketnet_server_transport_config_t * config )
{
    // a TX bank holds ROCKETNET_SEND_PACKETS_PER_CLIENT packets per configured
    // client, and never fewer than the server's portable send batch
    // (rocketnet_server_send_batch_packets), so a burst queues behind the worker
    // instead of finding every bank in flight. The banks are one allocation
    // sized at create from max_clients, as the RX banks are.

    const int max_clients = config && config->max_clients > 0 ? config->max_clients : ROCKETNET_DEFAULT_MAX_CLIENTS;
    const int capacity = ROCKETNET_SEND_PACKETS_PER_CLIENT * max_clients;
    const int batch = rocketnet_server_send_batch_packets( max_clients );
    return capacity > batch ? capacity : batch;
}

static uint64_t portable_tx_storage_bytes( int capacity )
{
    return (uint64_t) PORTABLE_TX_BANKS * (uint64_t) capacity *
           ( sizeof( rocketnet_address_t ) + sizeof( int ) + ROCKETNET_RECEIVE_CEILING + sizeof( rocketnet_platform_send_t ) );
}

static int portable_rx_capacity( const rocketnet_server_transport_config_t * config )
{
    // an RX bank holds one update's receive budget for the configured clients
    // (16 per client), so main can take a full update from one bank and the worker
    // can fill the next meanwhile. The banks are one allocation sized at create
    // from max_clients: a 4-client server does not carry the 70 MB a 1000-client
    // server needs.

    const int max_clients = config && config->max_clients > 0 ? config->max_clients : ROCKETNET_DEFAULT_MAX_CLIENTS;
    return ROCKETNET_RECEIVE_PACKETS_PER_CLIENT * max_clients;
}

static uint64_t portable_rx_storage_bytes( int capacity )
{
    return (uint64_t) PORTABLE_RX_BANKS * (uint64_t) capacity *
           ( sizeof( rocketnet_address_t ) + sizeof( int ) + ROCKETNET_RECEIVE_CEILING );
}

// every packet the send handoff drops is counted by the path that dropped it,
// apart from the socket's own send failures; SEND_FAILED reads the sum, and
// the transport logs each path's count when it closes.
static const int PORTABLE_TX_DROP_NO_FREE_BANK = 0;  // the producer bank is full and every other bank is in flight
static const int PORTABLE_TX_DROP_HANDOFF_BUSY = 1;  // the producer bank is full and the handoff lock was held
static const int PORTABLE_TX_DROP_STOPPING = 2;      // sent after stop
static const int PORTABLE_TX_DROP_INVALID = 3;       // no address, no data, or a size outside the datagram ceiling
static const int PORTABLE_TX_DROP_PATHS = 4;
static const char * const portable_tx_drop_path_name[PORTABLE_TX_DROP_PATHS] = { "no-free-bank", "handoff-busy", "stopping", "invalid-packet" };

struct portable_tx_bank_t
{
    int count = 0;
    rocketnet_address_t * to = NULL;                    // tx_capacity entries in tx_storage
    int * bytes = NULL;
    uint8_t ( *data )[ROCKETNET_RECEIVE_CEILING] = NULL;
    rocketnet_platform_send_t * sends = NULL;           // worker-owned batch descriptors
};

struct portable_rx_bank_t
{
    int count = 0;
    rocketnet_address_t * from = NULL;                  // rx_capacity entries in rx_storage
    int * bytes = NULL;
    uint8_t ( *data )[ROCKETNET_RECEIVE_CEILING] = NULL;
};

struct portable_server_t
{
    void * context = NULL;
    rocketnet_platform_socket_t * socket = NULL;
    rocketnet_platform_wake_t * wake = NULL;
    rocketnet_platform_thread_t * thread = NULL;
    rocketnet_platform_mutex_t mutex = {};
    rocketnet_platform_wake_t * rx_wake = NULL;
    rocketnet_platform_thread_t * rx_thread = NULL;
    rocketnet_platform_mutex_t rx_mutex = {};

    std::atomic<bool> stopping{ false };
    std::atomic<bool> quit{ false };
    std::atomic<bool> terminal_drain{ false }; // stop intent precedes the final disconnect batches
    std::atomic<bool> exited{ false };
    std::atomic<bool> rx_exited{ false };
    std::atomic<uint64_t> dropped{ 0 };
    std::atomic<uint64_t> dropped_by_path[PORTABLE_TX_DROP_PATHS] = {}; // the paths of dropped, by PORTABLE_TX_DROP_*
    int publish_refusal = PORTABLE_TX_DROP_HANDOFF_BUSY; // main only: why the last publish try failed
    bool stop_publish_owed = false; // main only: stop's last producer waits for its publish

#if ROCKETNET_DEV
    bool stop_publish_saw_quit = false;
    bool force_publish_busy = false;
    bool force_rx_acquire_busy = false;
    void ( *after_worker_empty )( portable_server_t * ) = NULL;
    bool skip_socket_send = false;
    int ( *send_progress_for_test )( portable_server_t *, const rocketnet_platform_send_t *, int ) = NULL;
    void ( *send_terminal_for_test )( portable_server_t *, const rocketnet_platform_send_t *, int ) = NULL;
    std::atomic<int> test_sent_banks{ 0 };
    std::atomic<int> test_rx_full_waits{ 0 };
#endif // #if ROCKETNET_DEV

    int producer = 0; // main thread only
    // proofs/tla/RNBankFifoLayout.tla Init: this literal holds banks 1 and 2, right for three banks only;
    // MCRNBankFifoLayoutBrokenLiteralFour.cfg is the same literal at four.
    int free_index[PORTABLE_TX_BANKS] = { 1, 2, 0 };
    int free_head = 0;
    int free_count = PORTABLE_TX_BANKS - 1;
    int ready_index[PORTABLE_TX_BANKS] = {};
    int ready_head = 0;
    int ready_count = 0;
    int tx_consumer = -1; // TX worker writes it under the mutex, main reads it there: retained until its complete prefix is consumed
    int tx_cursor = 0;   // TX worker only: first unconsumed entry of that bank
    portable_tx_bank_t bank[PORTABLE_TX_BANKS];
    int tx_capacity = 0;
    uint8_t * tx_storage = NULL; // the three TX banks' arrays, one allocation

    int rx_producer = 0; // RX worker only
    int rx_consumer = -1; // main only, retained until completely consumed
    int rx_cursor = 0; // main only
    // proofs/tla/RNBankFifoLayout.tla Init: the same three-bank literal as the TX free queue.
    int rx_free_index[PORTABLE_RX_BANKS] = { 1, 2, 0 };
    int rx_free_head = 0;
    int rx_free_count = PORTABLE_RX_BANKS - 1;
    int rx_ready_index[PORTABLE_RX_BANKS] = {};
    int rx_ready_head = 0;
    int rx_ready_count = 0;
    int rx_capacity = 0;
    uint8_t * rx_storage = NULL; // the three banks' arrays, one allocation
    portable_rx_bank_t rx_bank[PORTABLE_RX_BANKS];

#if defined( __linux__ )
    // the workers' placement on Linux (portable_place_worker), the gso
    // transport's rule: worker 0 (TX) and worker 1 (RX) pin to
    // rocketnet_network_thread_cpu, cpu num_os_cpus + worker, or cpu worker
    // when cpu 0 is not reserved. Each worker writes its own entries once, at
    // its start; any thread reads them
    int num_os_cpus = 1;
    // the online cpu count, read at create on the creating thread: glibc's
    // sysconf( _SC_NPROCESSORS_ONLN ) opens /sys/devices/system/cpu/online,
    // so a worker reading it at its start would hold a descriptor after
    // create returned. Create settles every descriptor the server holds.
    int online_cpus = 1;
    bool reserve_cpu_0 = true;
    std::atomic<uint64_t> pin_refusals{ 0 }; // PORTABLE_PIN_REFUSALS: refused pins and failed confinements after them
    std::atomic<int> pin_cpu[PORTABLE_WORKERS] = { { ROCKETNET_GSO_PIN_PENDING }, { ROCKETNET_GSO_PIN_PENDING } };
    std::atomic<bool> left_on_core_zero[PORTABLE_WORKERS] = { { false }, { false } }; // pin and confinement both refused, mask holds cpu 0
#endif // #if defined( __linux__ )
};

#if defined( __linux__ )

// the affinity calls a worker makes on its own thread. The worker passes the
// real ones; the development seam (rocketnet_portable_server_test_place_worker)
// passes fakes, so the refusal paths run without changing any thread's
// affinity

struct portable_affinity_calls_t
{
    int ( *get )( cpu_set_t * mask );
    int ( *set )( const cpu_set_t * mask );
};

static int portable_affinity_get_real( cpu_set_t * mask )
{
    return rocketnet_get_affinity( pthread_self(), mask );
}

static int portable_affinity_set_real( const cpu_set_t * mask )
{
    return rocketnet_set_current_affinity( mask );
}

static const struct portable_affinity_calls_t portable_affinity_real = { portable_affinity_get_real, portable_affinity_set_real };

static const char * const portable_worker_name[PORTABLE_WORKERS] = { "send", "receive" };

// one warning for a worker whose confinement off cpu 0 failed, naming the
// worker and the mask it stays on (read back). true when that mask holds cpu
// 0 or cannot be read: the worker is left on cpu 0
static bool portable_warn_not_confined( int worker, const struct portable_affinity_calls_t * calls, const char * why )
{
    cpu_set_t mask;
    CPU_ZERO( &mask );
    if ( calls->get( &mask ) != 0 )
    {
        rocketnet_warn( "portable %s worker left on cpus unknown, cpu 0 may be among them: %s", portable_worker_name[worker], why );
        return true;
    }
    char cpus[128] = { 0 };
    unsigned char in_mask[CPU_SETSIZE] = { 0 };
    for ( int cpu = 0; cpu < CPU_SETSIZE; cpu++ )
    {
        in_mask[cpu] = CPU_ISSET( (size_t) cpu, &mask ) ? 1 : 0;
    }
    rocketnet_platform_cpu_list_text( in_mask, CPU_SETSIZE, cpus, (int) sizeof( cpus ) );
    if ( !in_mask[0] )
    {
        rocketnet_warn( "portable %s worker not confined: %s; it stays on cpus %s, which do not hold cpu 0", portable_worker_name[worker], why, cpus );
        return false;
    }
    rocketnet_warn( "portable %s worker left on cpus %s, cpu 0 among them: %s", portable_worker_name[worker], cpus, why );
    return true;
}

// The worker's placement, its first call: a pin to one cpu,
// rocketnet_network_thread_cpu( worker, num_os_cpus, reserve_cpu_0 ), as the
// gso workers pin (rocketnet_gso_pin.h). A refused pin (the cpu outside the
// set or not online, or affinity refused) is a warning naming the worker and
// the cpu, counted in pin_refusals, and the worker's pin_cpu stays NONE. With
// cpu 0 reserved a refused worker is confined to the online cpus from
// num_os_cpus up (rocketnet_gso_pin_fallback); a confinement that fails is
// counted too, with one warning naming the mask the worker stays on, and
// flagged when that mask holds cpu 0. Not reserved, it stays on the mask it
// inherited. The portable workers ask for no real-time scheduling either way,
// and the worker carries on: a one cpu host still runs.

static void portable_place_worker( portable_server_t * server, int worker, int online, const struct portable_affinity_calls_t * calls )
{
    const char * name = portable_worker_name[worker];
    const int cpu = rocketnet_network_thread_cpu( worker, server->num_os_cpus, server->reserve_cpu_0 );
    const char * fallback = server->reserve_cpu_0 ? "it falls back to the cpus from num_os_cpus up" : "it stays on the cpus it inherited";
    const int check = rocketnet_gso_pin_check( cpu, CPU_SETSIZE, online );
    if ( check == ROCKETNET_GSO_PIN_OK )
    {
        cpu_set_t cpuset;
        CPU_ZERO( &cpuset );
        CPU_SET( (size_t) cpu, &cpuset );
        const int result = calls->set( &cpuset );
        if ( result == 0 )
        {
            rocketnet_info( "portable %s worker pinned to cpu %d", name, cpu );
            server->left_on_core_zero[worker].store( false, std::memory_order_relaxed );
            server->pin_cpu[worker].store( cpu, std::memory_order_release );
            return;
        }
        rocketnet_warn( "portable %s worker not pinned: pthread_setaffinity_np cpu %d refused (%s); %s", name, cpu, rocketnet_platform_socket_error_text( result ).text, fallback );
    }
    else if ( check == ROCKETNET_GSO_PIN_OUTSIDE_SET )
    {
        rocketnet_warn( "portable %s worker not pinned: cpu %d is outside 0 .. %d; %s", name, cpu, CPU_SETSIZE - 1, fallback );
    }
    else
    {
        rocketnet_warn( "portable %s worker not pinned: cpu %d is not online (0 .. %d); %s", name, cpu, online - 1, fallback );
    }
    server->pin_refusals.fetch_add( 1, std::memory_order_relaxed );

    bool left_on_core_zero = false;
    if ( server->reserve_cpu_0 )
    {
        unsigned char allowed[CPU_SETSIZE];
        if ( rocketnet_gso_pin_fallback( allowed, CPU_SETSIZE, online, server->num_os_cpus ) == 0 )
        {
            server->pin_refusals.fetch_add( 1, std::memory_order_relaxed );
            left_on_core_zero = portable_warn_not_confined( worker, calls, "no cpu from num_os_cpus up is online" );
        }
        else
        {
            cpu_set_t confined;
            CPU_ZERO( &confined );
            for ( int c = 0; c < CPU_SETSIZE; c++ )
            {
                if ( allowed[c] )
                {
                    CPU_SET( (size_t) c, &confined );
                }
            }
            const int result = calls->set( &confined );
            if ( result != 0 )
            {
                server->pin_refusals.fetch_add( 1, std::memory_order_relaxed );
                char why[192];
                (void) snprintf( why, sizeof( why ), "confining it away from the OS's cpus was refused (%s)", rocketnet_platform_socket_error_text( result ).text );
                left_on_core_zero = portable_warn_not_confined( worker, calls, why );
            }
        }
    }
    server->left_on_core_zero[worker].store( left_on_core_zero, std::memory_order_relaxed );
    server->pin_cpu[worker].store( ROCKETNET_GSO_PIN_NONE, std::memory_order_release );
}

// A Linux transport's <name>_reserve_cpu_0 (gso, io_uring, portable): true,
// cpu 0 kept for the OS, for 0 (the default) and ROCKETNET_CPU_0_RESERVED;
// false for ROCKETNET_CPU_0_NOT_RESERVED, with one info line at create, which
// says that an explicit num_os_cpus is not applied to that transport (the
// setting wins). The config table has refused any other value.

static bool rocketnet_builtin_reserve_cpu_0( const char * transport_name, int setting, int num_os_cpus )
{
    if ( setting != ROCKETNET_CPU_0_NOT_RESERVED )
    {
        return true;
    }
    if ( num_os_cpus > 0 )
    {
        rocketnet_info( "server transport %s: cpu 0 is not reserved for the OS (%s_reserve_cpu_0), so num_os_cpus %d is not applied to it: network thread q runs on cpu q",
                        transport_name, transport_name, num_os_cpus );
    }
    else
    {
        rocketnet_info( "server transport %s: cpu 0 is not reserved for the OS (%s_reserve_cpu_0): network thread q runs on cpu q", transport_name, transport_name );
    }
    return false;
}

#endif // #if defined( __linux__ )

static bool portable_rx_storage_create( portable_server_t * server, int capacity, int * status = NULL )
{
    // points the three banks into one allocation of capacity datagrams each:
    // the data arrays first (aligned as the allocation is), then the addresses,
    // then the byte counts.

    const uint64_t bytes = portable_rx_storage_bytes( capacity );
    if ( capacity <= 0 || bytes > (uint64_t) SIZE_MAX )
    {
        return false;
    }

    server->rx_storage = (uint8_t *) rocketnet_malloc( server->context, (size_t) bytes );
    if ( !server->rx_storage )
    {
        rocketnet_create_status( status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        return false;
    }

    server->rx_capacity = capacity;

    uint8_t * p = server->rx_storage;
    for ( int i = 0; i < PORTABLE_RX_BANKS; ++i )
    {
        server->rx_bank[i].data = (uint8_t( * )[ROCKETNET_RECEIVE_CEILING]) p;
        p += (size_t) capacity * ROCKETNET_RECEIVE_CEILING;
    }

    for ( int i = 0; i < PORTABLE_RX_BANKS; ++i )
    {
        server->rx_bank[i].from = (rocketnet_address_t *) p;
        p += (size_t) capacity * sizeof( rocketnet_address_t );
    }

    for ( int i = 0; i < PORTABLE_RX_BANKS; ++i )
    {
        server->rx_bank[i].bytes = (int *) p;
        p += (size_t) capacity * sizeof( int );
    }

    return true;
}

static bool portable_tx_storage_create( portable_server_t * server, int capacity, int * status = NULL )
{
    // points the three TX banks into one allocation of capacity packets each: the
    // worker's send descriptors first (pointer aligned, as the allocation is),
    // then the data arrays, the addresses and the byte counts, as the RX banks.

    const uint64_t bytes = portable_tx_storage_bytes( capacity );
    if ( capacity <= 0 || bytes > (uint64_t) SIZE_MAX )
    {
        return false;
    }

    server->tx_storage = (uint8_t *) rocketnet_malloc( server->context, (size_t) bytes );
    if ( !server->tx_storage )
    {
        rocketnet_create_status( status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        return false;
    }

    server->tx_capacity = capacity;

    uint8_t * p = server->tx_storage;
    for ( int i = 0; i < PORTABLE_TX_BANKS; ++i )
    {
        server->bank[i].sends = (rocketnet_platform_send_t *) p;
        p += (size_t) capacity * sizeof( rocketnet_platform_send_t );
    }

    for ( int i = 0; i < PORTABLE_TX_BANKS; ++i )
    {
        server->bank[i].data = (uint8_t( * )[ROCKETNET_RECEIVE_CEILING]) p;
        p += (size_t) capacity * ROCKETNET_RECEIVE_CEILING;
    }

    for ( int i = 0; i < PORTABLE_TX_BANKS; ++i )
    {
        server->bank[i].to = (rocketnet_address_t *) p;
        p += (size_t) capacity * sizeof( rocketnet_address_t );
    }

    for ( int i = 0; i < PORTABLE_TX_BANKS; ++i )
    {
        server->bank[i].bytes = (int *) p;
        p += (size_t) capacity * sizeof( int );
    }

    return true;
}

static void portable_tx_drop( portable_server_t * server, int path, uint64_t packets )
{
    // main only: counts packets dropped on one path into SEND_FAILED and into
    // that path's count. The first drop on each path logs once; later ones are
    // only counted, and the transport logs every path's count when it closes.

    if ( packets == 0 )
    {
        return;
    }

    server->dropped.fetch_add( packets, std::memory_order_relaxed );

    if ( server->dropped_by_path[path].fetch_add( packets, std::memory_order_relaxed ) == 0 )
    {
        rocketnet_info( "server send handoff dropped %llu packets (%s): first of its kind; later ones are counted and logged when the transport closes",
                        (unsigned long long) packets, portable_tx_drop_path_name[path] );
    }
}

static bool portable_tx_publish( portable_server_t * server )
{
    // the only shared ownership transition. No copy, allocation or socket call
    // occurs with the mutex held. A failed try retains the main-owned producer
    // and records why in publish_refusal.
    // proofs/tla/RNPortableTx.tla MPubEmpty: an empty producer needs no exchange.

    if ( server->bank[server->producer].count == 0 )
    {
        return true;
    }

    server->publish_refusal = PORTABLE_TX_DROP_HANDOFF_BUSY;

#if ROCKETNET_DEV
    if ( server->stopping.load( std::memory_order_relaxed ) && server->quit.load( std::memory_order_relaxed ) )
    {
        server->stop_publish_saw_quit = true;
    }

    if ( server->force_publish_busy )
    {
        return false;
    }
#endif // #if ROCKETNET_DEV

    // proofs/tla/RNPortableTx.tla MPubTry and MPubBusy: main only ever tries the
    // mutex; a held mutex ends the publish and the producer stays with main.

    if ( !rocketnet_platform_mutex_try_acquire( &server->mutex ) )
    {
        return false;
    }

    // proofs/tla/RNPortableTx.tla MPubSwap: under the mutex an empty free queue
    // refuses; otherwise the producer joins the ready queue at
    // ( ready_head + ready_count ) % PORTABLE_TX_BANKS and the oldest free bank
    // becomes the producer (HeadMod and TailMod in the model are these moduli).
    // proofs/tla/RNBankFifoLayout.tla Publish: the same exchange with every bank in exactly one place.

    if ( server->free_count == 0 )
    {
        const bool retained = server->tx_consumer >= 0 || server->ready_count > 0;
        rocketnet_platform_mutex_release( &server->mutex );
        server->publish_refusal = PORTABLE_TX_DROP_NO_FREE_BANK;
        if ( retained )
        {
            rocketnet_platform_wake_set( server->wake );
        }
        return false;
    }

    const int old = server->producer;
    server->producer = server->free_index[server->free_head];
    server->free_head = ( server->free_head + 1 ) % PORTABLE_TX_BANKS;
    server->free_count--;
    server->ready_index[( server->ready_head + server->ready_count ) % PORTABLE_TX_BANKS] = old;
    server->ready_count++;

    rocketnet_platform_mutex_release( &server->mutex );

    // proofs/tla/RNPortableTx.tla MPubAfter: after the release the new producer's
    // count is cleared and the worker is signalled (MCRNPortableTxBrokenNoWake.cfg).

    server->bank[server->producer].count = 0;
    rocketnet_platform_wake_set( server->wake );

    return true;
}

enum portable_tx_step_t
{
    PORTABLE_TX_EXIT,
    PORTABLE_TX_SENT,
    PORTABLE_TX_WAIT,       // empty, or a retained bank's suffix is unsent (ENOBUFS): wait on the wake for the idle timeout
    PORTABLE_TX_WAIT_CARRY, // a retained bank's suffix is unsent (EAGAIN): wait for writability, not the idle timeout
};

#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
static portable_tx_step_t portable_tx_step( portable_server_t * server )
{
    // one pass of the TX worker loop, without its wait (proofs/tla/RNPortableTx.tla
    // WTop through WRetSwap): send the oldest ready bank and return it, or
    // observe empty, and exit only when empty and quit were seen together.

    // proofs/tla/RNPortableTx.tla WTop: the worker's acquire blocks; main's never does.

    int index = server->tx_consumer;
    bool exit_empty = false;
    if ( index < 0 )
    {
        rocketnet_platform_mutex_acquire( &server->mutex );
        // proofs/tla/RNPortableTx.tla WTake: take the oldest ready bank, or
        // observe empty and quit together under the mutex. A retained bank
        // never re-enters this exchange until its suffix is consumed.
        if ( server->ready_count > 0 )
        {
            index = server->ready_index[server->ready_head];
            // proofs/tla/RNBankFifoLayout.tla Take: advance the ready head modulo the bank count.
            server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
            server->ready_count--;
            server->tx_consumer = index;
            server->tx_cursor = 0;
        }
        else
        {
            exit_empty = server->quit.load( std::memory_order_acquire );
        }
        rocketnet_platform_mutex_release( &server->mutex );
    }

    if ( index < 0 )
    {
#if ROCKETNET_DEV
        if ( server->after_worker_empty )
        {
            server->after_worker_empty( server );
        }
#endif // #if ROCKETNET_DEV

        // empty and quit were observed together under the handoff lock.
        // A stop publication after an earlier empty observation must win.
        // proofs/tla/RNPortableTx.tla WEmpty: exit on empty and quit, else WWait.

        return exit_empty ? PORTABLE_TX_EXIT : PORTABLE_TX_WAIT;
    }

    portable_tx_bank_t * bank = &server->bank[index];

#if ROCKETNET_DEV
    if ( server->skip_socket_send )
    {
        server->test_sent_banks.fetch_add( 1, std::memory_order_relaxed );
    }
    else
#endif // #if ROCKETNET_DEV
    {
        // proofs/tla/RNPortableTx.tla WSend: the bank in flight is read outside the mutex.

        for ( int i = server->tx_cursor; i < bank->count; ++i )
        {
            bank->sends[i] = { &bank->to[i], bank->data[i], bank->bytes[i] };
        }

#if defined( __linux__ )
        if ( !server->terminal_drain.load( std::memory_order_acquire ) && !server->quit.load( std::memory_order_acquire ) )
        {
            const int remaining = bank->count - server->tx_cursor;
            int consumed;
            errno = 0;
#if ROCKETNET_DEV
            if ( server->send_progress_for_test )
            {
                consumed = server->send_progress_for_test( server, bank->sends + server->tx_cursor, remaining );
            }
            else
#endif // #if ROCKETNET_DEV
            {
                consumed = rocketnet_platform_socket_send_packets_mmsg_progress( server->socket, bank->sends + server->tx_cursor, remaining );
            }
            const bool no_buffers = errno == ENOBUFS;
            rocketnet_assert( consumed >= 0 && consumed <= remaining );
            server->tx_cursor += consumed;
            // ENOBUFS leaves the socket writable, so a writable wait would
            // return at once and spin: it takes the idle wait instead
            if ( server->tx_cursor < bank->count )
            {
                return no_buffers ? PORTABLE_TX_WAIT : PORTABLE_TX_WAIT_CARRY;
            }
        }
        else
#endif // #if defined( __linux__ )
        {
#if ROCKETNET_DEV
            if ( server->send_terminal_for_test )
            {
                server->send_terminal_for_test( server, bank->sends + server->tx_cursor, bank->count - server->tx_cursor );
            }
            else
#endif // #if ROCKETNET_DEV
            {
                rocketnet_platform_socket_send_packets( server->socket, bank->sends + server->tx_cursor, bank->count - server->tx_cursor );
            }
        }
    }

    // proofs/tla/RNPortableTx.tla WSendDone, WRetLock and WRetSwap: the count is
    // zeroed before the bank rejoins the free queue at
    // ( free_head + free_count ) % PORTABLE_TX_BANKS under the mutex.

    bank->count = 0;
    server->tx_cursor = 0;
    rocketnet_platform_mutex_acquire( &server->mutex );
    // main reads tx_consumer under the mutex when a publish finds no free
    // bank, so it is cleared under the mutex, as WTake sets it
    server->tx_consumer = -1;
    // proofs/tla/RNBankFifoLayout.tla Release: the bank returns at the free tail.
    server->free_index[( server->free_head + server->free_count ) % PORTABLE_TX_BANKS] = index;
    server->free_count++;
    rocketnet_platform_mutex_release( &server->mutex );

    return PORTABLE_TX_SENT;
}

static void portable_tx_worker( rocketnet_platform_thread_t *, void * arg )
{
    // proofs/tla/RNPortableTx.tla WWait: on empty without quit the worker
    // waits on the wake, which a publish signals.

    portable_server_t * server = (portable_server_t *) arg;
#if defined( __linux__ )
    portable_place_worker( server, 0, server->online_cpus, &portable_affinity_real );
#endif // #if defined( __linux__ )
    for ( ;; )
    {
        const portable_tx_step_t step = portable_tx_step( server );
        if ( step == PORTABLE_TX_EXIT )
        {
            break;
        }

        if ( step == PORTABLE_TX_WAIT )
        {
            rocketnet_platform_wake_wait( server->wake, false, ROCKETNET_TIME_MS( 100 ) );
        }
        else if ( step == PORTABLE_TX_WAIT_CARRY )
        {
            rocketnet_platform_wake_wait_writable( server->wake, ROCKETNET_TIME_MS( 1 ) );
        }
    }

    server->exited.store( true, std::memory_order_release );
}
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )

// the RX handoff (proofs/tla/RNPortableRx.tla). The worker owns one producer bank
// and reads the socket into it only when it is empty; it publishes a filled
// producer onto the ready FIFO in exchange for a free bank. Main owns at most
// one consumer bank and a cursor, and returns the consumer only when it is
// completely copied. Only queue indices change under rx_mutex: the socket
// read, the copies and the producer reset run outside it, and main only ever
// tries the mutex.

static bool portable_rx_publish( portable_server_t * server )
{
    // proofs/tla/RNPortableRx.tla WPublishEmpty, WLock, WSwap and WReset: true when
    // the producer is empty or was queued for a free bank. Without a free bank
    // the worker keeps its full producer (HoldOnFull) and stops reading the
    // socket.
    // proofs/tla/RNBankFifoLayout.tla Publish: the free head and the ready tail, each % PORTABLE_RX_BANKS.

    if ( server->rx_bank[server->rx_producer].count == 0 )
    {
        return true;
    }

    rocketnet_platform_mutex_acquire( &server->rx_mutex );

    if ( server->rx_free_count == 0 )
    {
        rocketnet_platform_mutex_release( &server->rx_mutex );
        return false;
    }

    const int old = server->rx_producer;
    server->rx_producer = server->rx_free_index[server->rx_free_head];
    server->rx_free_head = ( server->rx_free_head + 1 ) % PORTABLE_RX_BANKS;
    server->rx_free_count--;
    server->rx_ready_index[( server->rx_ready_head + server->rx_ready_count ) % PORTABLE_RX_BANKS] = old;
    server->rx_ready_count++;
    rocketnet_platform_mutex_release( &server->rx_mutex );
    server->rx_bank[server->rx_producer].count = 0; // RNPortableRx WReset

    return true;
}

static bool portable_rx_acquire( portable_server_t * server )
{
    // proofs/tla/RNPortableRx.tla MTry, MTryFail, MSwap and MWake: true while main
    // owns a consumer with datagrams left to copy. A completely copied consumer
    // is returned and the oldest ready bank taken under one try; a failed try
    // keeps the consumer and its cursor and ends the call. Main wakes the worker only when it returns a bank to an empty
    // free FIFO: only then can the worker be waiting for one (WakeOnReturn).
    // proofs/tla/RNBankFifoLayout.tla Release and Take: the consumer back at the free tail, then the oldest
    // ready bank from the ready head.

    if ( server->rx_consumer >= 0 && server->rx_cursor < server->rx_bank[server->rx_consumer].count )
    {
        return true;
    }

#if ROCKETNET_DEV
    if ( server->force_rx_acquire_busy )
    {
        return false;
    }
#endif // #if ROCKETNET_DEV

    if ( !rocketnet_platform_mutex_try_acquire( &server->rx_mutex ) )
    {
        return false;
    }

    const bool freed = server->rx_consumer >= 0 && server->rx_free_count == 0;

    if ( server->rx_consumer >= 0 )
    {
        server->rx_free_index[( server->rx_free_head + server->rx_free_count ) % PORTABLE_RX_BANKS] = server->rx_consumer;
        server->rx_free_count++;
        server->rx_consumer = -1;
    }

    if ( server->rx_ready_count > 0 )
    {
        server->rx_consumer = server->rx_ready_index[server->rx_ready_head];
        server->rx_ready_head = ( server->rx_ready_head + 1 ) % PORTABLE_RX_BANKS;
        server->rx_ready_count--;
    }

    rocketnet_platform_mutex_release( &server->rx_mutex );
    server->rx_cursor = 0;

    if ( freed )
    {
        rocketnet_platform_wake_set( server->rx_wake );
    }

    return server->rx_consumer >= 0;
}

enum portable_rx_step_t
{
    PORTABLE_RX_EXIT,
    PORTABLE_RX_AGAIN,
    PORTABLE_RX_WAIT_FULL,
    PORTABLE_RX_WAIT_IDLE,
};

static portable_rx_step_t portable_rx_step( portable_server_t * server )
{
    // one pass of the RX worker loop, without its waits (proofs/tla/RNPortableRx.tla WTop,
    // publish and WRead). Quit is read at the top of every pass, so a stop that
    // sets quit before its wake (QuitBeforeWake) always ends the worker.

    if ( server->quit.load( std::memory_order_acquire ) )
    {
        return PORTABLE_RX_EXIT;
    }

    if ( !portable_rx_publish( server ) )
    {
#if ROCKETNET_DEV
        server->test_rx_full_waits.fetch_add( 1, std::memory_order_relaxed );
#endif // #if ROCKETNET_DEV
        return PORTABLE_RX_WAIT_FULL;
    }

    // proofs/tla/RNPortableRx.tla WRead, WReadOne and WReadEnd: one call reads
    // at most rx_capacity datagrams, kept or discarded (BoundedRead), so the
    // next pass tests quit after a bounded read whatever the socket holds.

    portable_rx_bank_t * bank = &server->rx_bank[server->rx_producer];
    bank->count = rocketnet_platform_socket_receive_packets( server->socket,
                                                             bank->from, &bank->data[0][0], ROCKETNET_RECEIVE_CEILING, bank->bytes, server->rx_capacity );
    if ( bank->count < 0 )
    {
        bank->count = 0;
    }

    return bank->count > 0 ? PORTABLE_RX_AGAIN : PORTABLE_RX_WAIT_IDLE;
}

#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
static void portable_rx_worker( rocketnet_platform_thread_t *, void * arg )
{
    // proofs/tla/RNPortableRx.tla WWaitFull and WWaitIdle: the worker waits on its wake
    // alone when every bank is full, and on the wake or socket readability
    // after an empty read.

    portable_server_t * server = (portable_server_t *) arg;
#if defined( __linux__ )
    portable_place_worker( server, 1, server->online_cpus, &portable_affinity_real );
#endif // #if defined( __linux__ )
    for ( ;; )
    {
        const portable_rx_step_t step = portable_rx_step( server );
        if ( step == PORTABLE_RX_EXIT )
        {
            break;
        }

        if ( step == PORTABLE_RX_WAIT_FULL )
        {
            // full banks: readability cannot help. A bank returned to an empty
            // free FIFO or stop signals this wake; the bounded timeout also
            // tolerates a lost hint.

            rocketnet_platform_wake_wait( server->rx_wake, false, ROCKETNET_TIME_MS( 100 ) );
        }
        else if ( step == PORTABLE_RX_WAIT_IDLE )
        {
#if defined( ROCKETNET_PLATFORM_HAS_WAKE )
            rocketnet_platform_wake_wait( server->rx_wake, true, ROCKETNET_TIME_MS( 100 ) );
#else
            // BSD has event-only wakes; preserve its supported portable transport

            rocketnet_platform_wake_wait( server->rx_wake, false, ROCKETNET_TIME_MS( 1 ) );
#endif // #if defined( ROCKETNET_PLATFORM_HAS_WAKE )
        }
    }

    server->rx_exited.store( true, std::memory_order_release );
}
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )

static void portable_server_cleanup( portable_server_t * server )
{
    // also handles RX creation failure after TX has already started

    server->quit.store( true, std::memory_order_release );

    if ( server->wake )
    {
        rocketnet_platform_wake_set( server->wake );
    }

    if ( server->rx_wake )
    {
        rocketnet_platform_wake_set( server->rx_wake );
    }

    if ( server->thread )
    {
        rocketnet_platform_thread_join( server->thread );
        rocketnet_platform_thread_destroy( server->thread );
    }

    if ( server->rx_thread )
    {
        rocketnet_platform_thread_join( server->rx_thread );
        rocketnet_platform_thread_destroy( server->rx_thread );
    }

    if ( server->rx_wake )
    {
        rocketnet_platform_wake_destroy( server->rx_wake );
    }

    if ( server->rx_mutex.ok )
    {
        rocketnet_platform_mutex_destroy( &server->rx_mutex );
    }

    if ( server->wake )
    {
        rocketnet_platform_wake_destroy( server->wake );
    }

    if ( server->mutex.ok )
    {
        rocketnet_platform_mutex_destroy( &server->mutex );
    }

    if ( server->socket )
    {
        // every drop path once, zeros included, beside the socket's own failures

        rocketnet_info( "server send handoff drops: %s %llu, %s %llu, %s %llu, %s %llu packets; socket send failures %llu",
                        portable_tx_drop_path_name[PORTABLE_TX_DROP_NO_FREE_BANK], (unsigned long long) server->dropped_by_path[PORTABLE_TX_DROP_NO_FREE_BANK].load(),
                        portable_tx_drop_path_name[PORTABLE_TX_DROP_HANDOFF_BUSY], (unsigned long long) server->dropped_by_path[PORTABLE_TX_DROP_HANDOFF_BUSY].load(),
                        portable_tx_drop_path_name[PORTABLE_TX_DROP_STOPPING], (unsigned long long) server->dropped_by_path[PORTABLE_TX_DROP_STOPPING].load(),
                        portable_tx_drop_path_name[PORTABLE_TX_DROP_INVALID], (unsigned long long) server->dropped_by_path[PORTABLE_TX_DROP_INVALID].load(),
                        (unsigned long long) rocketnet_platform_socket_send_failures( server->socket ) );
        rocketnet_platform_socket_destroy( server->socket );
    }

    void * context = server->context;

    // the receive banks hold datagrams, never a secret: freed as they are,
    // so destroy touches no bank page the run did not (proofs/tla/RNDestroyWipe.tla)

    if ( server->rx_storage )
    {
        rocketnet_free( context, server->rx_storage );
    }

    if ( server->tx_storage )
    {
        rocketnet_free( context, server->tx_storage );
    }

    server->~portable_server_t();
    rocketnet_free( context, server );
}

static void * portable_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    (void) context;
    (void) config;
    (void) bind;
    rocketnet_warn( "server I/O workers require an event-only wake on this platform" );
    return NULL;
#else
#if defined( __OpenBSD__ )
    if ( config->transport && config->transport->second_public_address[0] != '\0' )
    {
        if ( config->status )
        {
            *config->status = ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED;
        }

        rocketnet_error( "server transport portable cannot serve both families on this platform: IPV6_V6ONLY cannot be cleared" );
        return NULL;
    }
#else
    (void) config;
#endif // #if defined( __OpenBSD__ )

    portable_server_t * server = (portable_server_t *) rocketnet_malloc( context, sizeof( portable_server_t ) );
    if ( !server )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        return NULL;
    }

    new ( server ) portable_server_t();
    server->context = context;
#if defined( __linux__ )
    // the workers' placement (portable_place_worker): the server's num_os_cpus
    // (0, the default, reads as 1: the OS keeps cpu 0) and portable_reserve_cpu_0
    server->num_os_cpus = config->transport && config->transport->num_os_cpus > 0 ? config->transport->num_os_cpus : 1;
    server->online_cpus = (int) sysconf( _SC_NPROCESSORS_ONLN );
    server->reserve_cpu_0 = rocketnet_builtin_reserve_cpu_0( "portable", config->transport ? config->transport->portable_reserve_cpu_0 : 0,
                                                             config->transport ? config->transport->num_os_cpus : 0 );
#endif // #if defined( __linux__ )

    if ( !portable_rx_storage_create( server, portable_rx_capacity( config->transport ), config->status ) ||
         !portable_tx_storage_create( server, portable_tx_capacity( config->transport ), config->status ) )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    // one update's inbound packets at max_clients: the RX worker stops
    // reading while every bank waits for main (RNPortableRx HoldOnFull), so
    // the kernel holds whatever arrives until the next update

    const int max_clients = config->transport && config->transport->max_clients > 0 ? config->transport->max_clients : ROCKETNET_DEFAULT_MAX_CLIENTS;
    const bool low_bandwidth = config->transport && config->transport->low_bandwidth != 0;
    const int receive_buffer_bytes = rocketnet_server_transport_receive_buffer_request( "portable", max_clients, low_bandwidth );
    const int send_buffer_bytes = rocketnet_server_send_buffer_request( max_clients, low_bandwidth );
    server->socket = (rocketnet_platform_socket_t *) portable_socket_create( context, config->name, bind, send_buffer_bytes, receive_buffer_bytes, config->status );
    if ( !server->socket )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    rocketnet_server_receive_buffer_granted( config->name, receive_buffer_bytes,
                                             rocketnet_platform_socket_receive_buffer_bytes( server->socket ) );

    if ( !rocketnet_platform_mutex_create( &server->mutex ) ||
         !rocketnet_platform_mutex_create( &server->rx_mutex ) )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_MUTEX_CREATE_FAILED );

        portable_server_cleanup( server );
        return NULL;
    }

#if defined( __linux__ )
    // the TX wake polls its socket for POLLOUT while a bank is retained
    server->wake = rocketnet_platform_wake_create( context, server->socket, config->status );
#else
    server->wake = rocketnet_platform_wake_create( context, NULL, config->status );
#endif // #if defined( __linux__ )
#if defined( ROCKETNET_PLATFORM_HAS_WAKE )
    server->rx_wake = rocketnet_platform_wake_create( context, server->socket, config->status );
#else
    server->rx_wake = rocketnet_platform_wake_create( context, NULL, config->status );
#endif // #if defined( ROCKETNET_PLATFORM_HAS_WAKE )

    if ( !server->wake || !server->rx_wake )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    server->thread = rocketnet_platform_thread_create( context, portable_tx_worker, server, config->status );
    if ( !server->thread )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_THREAD_CREATE_FAILED );

        portable_server_cleanup( server );
        return NULL;
    }

    server->rx_thread = rocketnet_platform_thread_create( context, portable_rx_worker, server, config->status );
    if ( !server->rx_thread )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_THREAD_CREATE_FAILED );

        portable_server_cleanup( server );
        return NULL;
    }

    return server;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

static void portable_destroy( void * transport ) { portable_server_cleanup( (portable_server_t *) transport ); }

#if !defined( ROCKETNET_PLATFORM_HAS_WAKE )
// the synchronous portable client below is the only user of the bare socket
static void portable_socket_destroy( void * transport ) { rocketnet_platform_socket_destroy( (rocketnet_platform_socket_t *) transport ); }
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_WAKE )

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && !ROCKETNET_XDP
// the disabled xdp transport below is the only synchronous server transport
static void synchronous_stop( void * ) {}

static bool synchronous_stopped( void * ) { return true; }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && !ROCKETNET_XDP

static void portable_send( void * transport, const rocketnet_platform_send_t * packets, int count )
{
    // proofs/tla/RNPortableTx.tla MCall and MPut: a call copies each packet to the slot at
    // the producer's count. A full producer (count == tx_capacity; the test one
    // late is MCRNPortableTxBrokenFullOffByOne.cfg) is published first, and
    // MReturn: a refused publish drops the rest of the call's batch.

    portable_server_t * server = (portable_server_t *) transport;
    for ( int i = 0; i < count; ++i )
    {
        if ( server->stopping.load( std::memory_order_acquire ) )
        {
            portable_tx_drop( server, PORTABLE_TX_DROP_STOPPING, (uint64_t) ( count - i ) );
            return;
        }

        portable_tx_bank_t * bank = &server->bank[server->producer];
        if ( bank->count == server->tx_capacity && !portable_tx_publish( server ) )
        {
            portable_tx_drop( server, server->publish_refusal, (uint64_t) ( count - i ) );
            return;
        }

        bank = &server->bank[server->producer];

        const rocketnet_platform_send_t * packet = &packets[i];
        if ( !packet->to || !packet->packet_data || packet->packet_bytes <= 0 || packet->packet_bytes > ROCKETNET_RECEIVE_CEILING )
        {
            portable_tx_drop( server, PORTABLE_TX_DROP_INVALID, 1 );
            continue;
        }

        const int slot = bank->count;
        bank->to[slot] = *packet->to;
        memcpy( bank->data[slot], packet->packet_data, (size_t) packet->packet_bytes );
        bank->bytes[slot] = packet->packet_bytes;
        bank->count++;
    }

    // proofs/tla/RNPortableTx.tla MPutEnd: the call ends with one publish try; a failed try
    // leaves the batch in the producer for the next retry.

    portable_tx_publish( server );
}

static int portable_receive( void * transport, rocketnet_address_t * from, uint8_t * data, int stride, int * bytes, int count )
{
    // proofs/tla/RNPortableRx.tla MCall, MCopy and MEnd: a call copies datagrams from
    // the consumer at its cursor within the caller's count and returns when the
    // count is spent or no consumer is left; a stopping server returns nothing.

    portable_server_t * server = (portable_server_t *) transport;
    portable_tx_publish( server ); // retry a deferred batch even on an idle update (proofs/tla/RNPortableTx.tla MRecv)

    if ( count <= 0 || stride <= 0 || server->stopping.load( std::memory_order_acquire ) )
    {
        return 0;
    }

    int received = 0;
    while ( received < count && portable_rx_acquire( server ) )
    {
        const portable_rx_bank_t * bank = &server->rx_bank[server->rx_consumer];
        int n = bank->count - server->rx_cursor;
        if ( n > count - received )
        {
            n = count - received;
        }

        for ( int i = 0; i < n; ++i )
        {
            const int source = server->rx_cursor + i;
            const int target = received + i;
            from[target] = bank->from[source];
            bytes[target] = bank->bytes[source]; // preserve the oversize marker

            int copy = bank->bytes[source];
            if ( copy > ROCKETNET_RECEIVE_CEILING )
            {
                copy = ROCKETNET_RECEIVE_CEILING;
            }

            if ( copy > stride )
            {
                copy = stride;
            }

            if ( copy > 0 )
            {
                memcpy( data + (size_t) target * (size_t) stride, bank->data[source], (size_t) copy );
            }
        }

        server->rx_cursor += n;
        received += n;
    }

    return received;
}

// proofs/tla/RNPortableRx.tla MStop1 and MStop2: quit, then the RX wake
// (QuitBeforeWake). proofs/tla/RNPortableTx.tla MStopQuit then MStopWake: the
// last producer is published before quit, since an empty-ready worker exits
// on quit and would never take a bank published after it
// (MCRNPortableTxBrokenQuitFirst.cfg for the reverse order).
static void portable_stop_quit( portable_server_t * server )
{
    server->quit.store( true, std::memory_order_release );
    rocketnet_platform_wake_set( server->wake );

    if ( server->rx_wake )
    {
        rocketnet_platform_wake_set( server->rx_wake );
    }
}

static void portable_begin_shutdown( void * transport )
{
    // The outer stop waits for send_idle before stop/quit. Publish terminal
    // drain intent now, while disconnect batches may still be admitted.
    portable_server_t * server = (portable_server_t *) transport;
    server->terminal_drain.store( true, std::memory_order_release );
    rocketnet_platform_wake_set( server->wake );
}

static void portable_stop( void * transport )
{
    // proofs/tla/RNPortableRx.tla MStop: stopping first.

    portable_server_t * server = (portable_server_t *) transport;
    if ( server->stopping.exchange( true, std::memory_order_acq_rel ) )
    {
        return;
    }

    // proofs/tla/RNPortableTx.tla MStop and MReturn: the worker never reads
    // the main-owned unpublished producer, so stop publishes it. A refused try
    // (the worker on the handoff lock, or no free bank while it sends) keeps
    // the producer, and each portable_stopped poll tries again (MStopRetry)
    // until it is published; nothing is dropped and stop never waits.

    if ( !portable_tx_publish( server ) )
    {
        server->stop_publish_owed = true;
        return;
    }

    portable_stop_quit( server );
}

static bool portable_stopped( void * transport )
{
    // proofs/tla/RNPortableRx.tla MPollStopped and proofs/tla/RNPortableTx.tla
    // MPollStopped and MStopRetry: main polls between frames; while stop's last
    // producer waits, each poll is one more publish try, and quit follows it.

    portable_server_t * server = (portable_server_t *) transport;
    if ( server->stop_publish_owed )
    {
        if ( !portable_tx_publish( server ) )
        {
            return false;
        }
        server->stop_publish_owed = false;
        portable_stop_quit( server );
    }

    return server->exited.load( std::memory_order_acquire ) && server->rx_exited.load( std::memory_order_acquire );
}

static uint64_t portable_send_failures( void * transport )
{
    portable_server_t * server = (portable_server_t *) transport;
    return rocketnet_platform_socket_send_failures( server->socket ) + server->dropped.load( std::memory_order_relaxed );
}

#if !defined( ROCKETNET_PLATFORM_HAS_WAKE )
static uint64_t portable_socket_send_failures( void * transport )
{
    return rocketnet_platform_socket_send_failures( (rocketnet_platform_socket_t *) transport );
}
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_WAKE )

#if ROCKETNET_DEV
bool rocketnet_portable_tx_test_drained( void * transport )
{
    // development library only. Sends leave the main thread when the worker takes
    // a published bank, so a functional case that injects socket send errors
    // waits for this before it clears the injection: true when nothing is
    // unpublished and every published bank has been sent and returned free.

    portable_server_t * server = (portable_server_t *) transport;
    if ( server->bank[server->producer].count != 0 )
    {
        return false;
    }

    rocketnet_platform_mutex_acquire( &server->mutex );

    const bool drained = server->free_count == PORTABLE_TX_BANKS - 1;
    rocketnet_platform_mutex_release( &server->mutex );

    return drained;
}

rocketnet_platform_socket_t * rocketnet_portable_server_test_socket( void * transport )
{
    // development library only: the platform socket under a portable or msgx
    // server, for the functional cases that read its pump or send raw datagrams
    // from the server's own address. The transport instance is the
    // portable_server_t, never the socket itself.

    return ( (portable_server_t *) transport )->socket;
}

#if defined( __linux__ )
// development library only (Linux): the portable workers' placement.
// worker_cpu is the cpu worker 0 (send) or 1 (receive) pinned to,
// ROCKETNET_GSO_PIN_PENDING before it has run its placement, or
// ROCKETNET_GSO_PIN_NONE when the pin was refused. worker_affinity reads the
// worker thread's own mask into allowed[0 .. count - 1] (1 or 0) and returns
// how many are set, or -1 when it cannot be read.

int rocketnet_portable_server_test_worker_cpu( void * transport, int worker )
{
    if ( !transport || worker < 0 || worker >= PORTABLE_WORKERS )
    {
        return ROCKETNET_GSO_PIN_NONE;
    }
    return ( (portable_server_t *) transport )->pin_cpu[worker].load( std::memory_order_acquire );
}

int rocketnet_portable_server_test_worker_affinity( void * transport, int worker, unsigned char * allowed, int count )
{
    if ( !transport || worker < 0 || worker >= PORTABLE_WORKERS || !allowed || count < 1 )
    {
        return -1;
    }
    portable_server_t * server = (portable_server_t *) transport;
    rocketnet_platform_thread_t * thread = worker == 0 ? server->thread : server->rx_thread;
    if ( !thread )
    {
        return -1;
    }
    cpu_set_t mask;
    CPU_ZERO( &mask );
    if ( rocketnet_get_affinity( thread->handle, &mask ) != 0 )
    {
        return -1;
    }
    int set = 0;
    for ( int cpu = 0; cpu < count; cpu++ )
    {
        allowed[cpu] = cpu < CPU_SETSIZE && CPU_ISSET( (size_t) cpu, &mask ) ? 1 : 0;
        set += allowed[cpu];
    }
    return set;
}

// the fakes of rocketnet_portable_server_test_place_worker: only the refusals
// are injected; the transport's own placement code counts and records
static int portable_fake_cpus = 4;
static bool portable_fake_without_cpu_zero = false;
static bool portable_fake_refuse_pin = false;
static bool portable_fake_refuse_all = false;
static int portable_fake_set_calls = 0;
static int portable_fake_granted_first = -1;

static int portable_fake_get( cpu_set_t * mask )
{
    CPU_ZERO( mask );
    for ( int cpu = portable_fake_without_cpu_zero ? 1 : 0; cpu < portable_fake_cpus && cpu < CPU_SETSIZE; cpu++ )
    {
        CPU_SET( (size_t) cpu, mask );
    }
    return 0;
}

static int portable_fake_set( const cpu_set_t * mask )
{
    portable_fake_set_calls++;
    if ( portable_fake_refuse_all || ( portable_fake_refuse_pin && CPU_COUNT( mask ) == 1 ) )
    {
        return EPERM;
    }
    portable_fake_granted_first = -1;
    for ( int cpu = 0; cpu < CPU_SETSIZE; cpu++ )
    {
        if ( CPU_ISSET( (size_t) cpu, mask ) )
        {
            portable_fake_granted_first = cpu;
            break;
        }
    }
    return 0;
}

#endif // #if defined( __linux__ )

bool rocketnet_portable_tx_test_handoff()
{
    // no socket, thread or timed wait: each path is forced at an exact
    // ownership transition, and the worker's passes run on this thread

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    // exercise the same cleanup entry with each partially constructed owner.
    // Sanitizer/allocator gates can detect a leaked wake or bank allocation.

    for ( int stage = 0; stage < 3; ++stage )
    {
        void * partial_storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
        if ( !partial_storage )
        {
            return false;
        }

        portable_server_t * partial = new ( partial_storage ) portable_server_t();
        if ( stage >= 1 && !rocketnet_platform_mutex_create( &partial->mutex ) )
        {
            portable_server_cleanup( partial );
            return false;
        }

        if ( stage >= 2 )
        {
            partial->wake = rocketnet_platform_wake_create( NULL, NULL );
            if ( !partial->wake )
            {
                portable_server_cleanup( partial );
                return false;
            }
        }

        portable_server_cleanup( partial );
    }

    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return false;
    }

    portable_server_t * server = new ( storage ) portable_server_t();
    if ( !portable_tx_storage_create( server, rocketnet_server_send_batch_packets( ROCKETNET_DEFAULT_MAX_CLIENTS ) ) ||
         !rocketnet_platform_mutex_create( &server->mutex ) )
    {
        portable_server_cleanup( server );
        return false;
    }

    server->wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !server->wake )
    {
        portable_server_cleanup( server );
        return false;
    }

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;

    uint8_t bytes[4] = { 1, 2, 3, 4 };
    rocketnet_platform_send_t send = { &to, bytes, 4 };
    portable_send( server, &send, 1 );

    bytes[0] = 99;
    to.port = 5678;

    bool valid = server->ready_count == 1 && server->bank[0].count == 1 &&
                 server->bank[0].data[0][0] == 1 && server->bank[0].to[0].port == 1234;

    // a contended publish retains the complete producer; a later try moves
    // it, and the worker may inspect bank 0 independently of caller storage.

    server->force_publish_busy = true;
    portable_send( server, &send, 1 );
    valid &= server->producer == 1 && server->bank[1].count == 1;
    server->force_publish_busy = false;
    valid &= portable_tx_publish( server ) && server->ready_count == 2;

    // stop must expose the last bank before quit permits an empty-ready exit

    portable_send( server, &send, 1 );
    valid &= server->bank[2].count == 1 && server->ready_count == 2;

    for ( int i = 1; i < server->tx_capacity; ++i )
    {
        portable_send( server, &send, 1 );
    }

    portable_send( server, &send, 1 ); // full producer and no free bank: one drop
    valid &= server->bank[2].count == server->tx_capacity && server->dropped.load() == 1;

    // no free bank: stop keeps the full producer and holds quit back; the
    // poll after the worker returns a bank publishes it, then sets quit

    portable_stop( server );
    valid &= server->stop_publish_owed && !server->quit.load() &&
             server->ready_count == 2 && server->bank[2].count == server->tx_capacity &&
             server->dropped.load() == 1;

    const int returned = server->ready_index[server->ready_head];
    server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
    server->ready_count--;
    server->bank[returned].count = 0;
    server->free_index[( server->free_head + server->free_count ) % PORTABLE_TX_BANKS] = returned;
    server->free_count++;

    (void) portable_stopped( server );
    valid &= !server->stop_publish_owed && !server->stop_publish_saw_quit && server->quit.load() &&
             server->ready_count == 2 && server->producer == returned &&
             server->dropped.load() == 1;
    portable_server_cleanup( server );

    // the exit race: worker observes empty, pauses after releasing the
    // handoff mutex, stop publishes the last bank and sets quit, then worker
    // resumes its exit decision. A post-unlock quit read would strand bank 0.
    // No thread: each worker pass runs here, in order.

    void * race_storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !race_storage )
    {
        return false;
    }

    portable_server_t * race = new ( race_storage ) portable_server_t();
    if ( !rocketnet_platform_mutex_create( &race->mutex ) )
    {
        portable_server_cleanup( race );
        return false;
    }

    race->wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !race->wake )
    {
        portable_server_cleanup( race );
        return false;
    }

    // the test thread plays the worker one pass at a time (portable_tx_step):
    // the first pass observes empty without quit, and its paused point runs
    // stop; that pass must wait, not exit, and the next sends bank 0.

    race->bank[0].count = 1;
    race->skip_socket_send = true;
    race->after_worker_empty = []( portable_server_t * owner )
    {
        owner->after_worker_empty = NULL;
        portable_stop( owner );
    };

    valid &= portable_tx_step( race ) == PORTABLE_TX_WAIT;
#if ROCKETNET_FIXED_POINT
    valid &= race->quit.load() && rocketnet_platform_wake_wait( race->wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= race->quit.load() && rocketnet_platform_wake_wait( race->wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    valid &= portable_tx_step( race ) == PORTABLE_TX_SENT;
    valid &= portable_tx_step( race ) == PORTABLE_TX_EXIT;
    valid &= race->test_sent_banks.load() == 1 && !race->stop_publish_saw_quit && race->dropped.load() == 0;
    portable_server_cleanup( race );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

static portable_server_t * portable_tx_test_owner( int capacity )
{
    // a TX owner of the given bank capacity with no worker and no socket: the
    // caller plays the worker by taking ready banks itself.

    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return NULL;
    }

    portable_server_t * server = new ( storage ) portable_server_t();
    if ( !portable_tx_storage_create( server, capacity ) ||
         !rocketnet_platform_mutex_create( &server->mutex ) )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    server->wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !server->wake )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    return server;
}

static uint64_t portable_tx_test_burst( portable_server_t * server, int updates )
{
    // the burst the bank count could not hold: the worker is busy with one bank
    // and another waits, while main sends updates of 1100 packets. Returns the
    // packets dropped for want of a free bank.

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;

    uint8_t bytes[4] = { 1, 2, 3, 4 };
    rocketnet_platform_send_t sends[1100];
    for ( int i = 0; i < 1100; ++i )
    {
        sends[i] = { &to, bytes, 4 };
    }

    // the worker takes the first published bank and keeps it in flight

    portable_send( server, sends, 1 );
    server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
    server->ready_count--;

    for ( int update = 0; update < updates; ++update )
    {
        portable_send( server, sends, 1100 );
    }

    return server->dropped.load();
}

bool rocketnet_portable_tx_test_sizing()
{
    // sizing: one bank holds ROCKETNET_SEND_PACKETS_PER_CLIENT per configured
    // client, never fewer than the portable send batch, and the memory
    // plan counts the allocation. A burst of three updates of 1100 packets behind
    // a busy worker drops at banks of 1000 packets (one per client at 1000
    // clients, whatever ROCKETNET_MAX_CLIENTS is) and drops nothing at the banks
    // sized for 1000 clients.

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    rocketnet_server_transport_config_t config = {};
    bool valid = portable_tx_capacity( NULL ) == ROCKETNET_SEND_PACKETS_PER_CLIENT * ROCKETNET_DEFAULT_MAX_CLIENTS;

    config.max_clients = 1;
    valid &= portable_tx_capacity( &config ) == rocketnet_server_send_batch_packets( 1 );
    config.max_clients = rocketnet_server_send_batch_packets( 1 ) / ROCKETNET_SEND_PACKETS_PER_CLIENT + 1;
    valid &= portable_tx_capacity( &config ) == ROCKETNET_SEND_PACKETS_PER_CLIENT * config.max_clients;
    config.max_clients = 1000;

    const int sized = portable_tx_capacity( &config );
    valid &= sized == ROCKETNET_SEND_PACKETS_PER_CLIENT * 1000;
    valid &= portable_tx_storage_bytes( sized ) == (uint64_t) PORTABLE_TX_BANKS * (uint64_t) sized *
                                                       ( sizeof( rocketnet_address_t ) + sizeof( int ) + ROCKETNET_RECEIVE_CEILING + sizeof( rocketnet_platform_send_t ) );
    valid &= portable_tx_storage_bytes( 0 ) == 0;

    portable_server_t * fixed = portable_tx_test_owner( 1000 );
    if ( !fixed )
    {
        return false;
    }

    valid &= portable_tx_test_burst( fixed, 3 ) > 0;
    portable_server_cleanup( fixed );

    portable_server_t * server = portable_tx_test_owner( sized );
    if ( !server )
    {
        return false;
    }

    valid &= portable_tx_test_burst( server, 3 ) == 0;

    // every packet is queued: one in the worker's bank, the rest behind it

    int queued = 0;
    for ( int i = 0; i < PORTABLE_TX_BANKS; ++i )
    {
        queued += server->bank[i].count;
    }

    valid &= queued == 1 + 3 * 1100;
    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

// Stop meets no free bank (one in flight, one ready, a full producer): the
// producer is kept, not dropped, quit waits, and the poll after the worker
// returns a bank publishes it and then sets quit. No worker: the test plays it.
bool rocketnet_portable_tx_test_stop_publishes_across_polls()
{
#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    portable_server_t * server = portable_tx_test_owner( 4 );
    if ( !server )
    {
        return false;
    }

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;

    uint8_t bytes[4] = { 1, 2, 3, 4 };
    const rocketnet_platform_send_t send = { &to, bytes, 4 };

    // each send ends with a publish try: the first bank is published and
    // taken into flight, the second published and left ready, and the third,
    // the producer, keeps two packets no free bank can take

    portable_send( server, &send, 1 );
    const int in_flight = server->ready_index[server->ready_head];
    server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
    server->ready_count--;
    portable_send( server, &send, 1 );
    portable_send( server, &send, 1 );
    portable_send( server, &send, 1 );

    bool valid = server->free_count == 0 && server->ready_count == 1 && server->bank[server->producer].count == 2;

    portable_stop( server );
    valid &= server->stop_publish_owed && !server->quit.load() && server->bank[server->producer].count == 2;
    valid &= server->dropped_by_path[PORTABLE_TX_DROP_STOPPING].load() == 0;

    // a poll with still no free bank changes nothing

    valid &= !portable_stopped( server );
    valid &= server->stop_publish_owed && !server->quit.load() && server->bank[server->producer].count == 2;

    // the worker finishes its bank and returns it: the next poll publishes
    // the producer, then quit

    server->bank[in_flight].count = 0;
    server->free_index[( server->free_head + server->free_count ) % PORTABLE_TX_BANKS] = in_flight;
    server->free_count++;
    (void) portable_stopped( server );
    valid &= !server->stop_publish_owed && server->quit.load() && server->ready_count == 2;
    valid &= server->bank[server->producer].count == 0 && server->dropped.load() == 0;

    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

bool rocketnet_portable_tx_test_drop_paths()
{
    // drop paths: each way the handoff drops a packet is counted on its own path,
    // and SEND_FAILED's handoff part is their sum. No worker and no socket: the
    // test takes a ready bank by hand to keep it in flight.

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    portable_server_t * server = portable_tx_test_owner( rocketnet_server_send_batch_packets( ROCKETNET_DEFAULT_MAX_CLIENTS ) );
    if ( !server )
    {
        return false;
    }

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;

    uint8_t bytes[4] = { 1, 2, 3, 4 };
    const rocketnet_platform_send_t send = { &to, bytes, 4 };
    const rocketnet_platform_send_t empty = { &to, bytes, 0 };
    portable_send( server, &empty, 1 );

    bool valid = server->dropped_by_path[PORTABLE_TX_DROP_INVALID].load() == 1;

    // one bank in flight, one ready, and a full producer: no free bank

    portable_send( server, &send, 1 );
    server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
    server->ready_count--;
    portable_send( server, &send, 1 );

    for ( int i = 0; i < server->tx_capacity; ++i )
    {
        portable_send( server, &send, 1 );
    }

    valid &= server->bank[server->producer].count == server->tx_capacity && server->dropped.load() == 1;
    portable_send( server, &send, 1 );
    portable_send( server, &send, 1 );
    valid &= server->dropped_by_path[PORTABLE_TX_DROP_NO_FREE_BANK].load() == 2;

    // the worker returns a bank, but the handoff lock is held: handoff busy

    server->free_index[( server->free_head + server->free_count ) % PORTABLE_TX_BANKS] = 0;
    server->free_count++;
    server->force_publish_busy = true;
    portable_send( server, &send, 1 );
    valid &= server->dropped_by_path[PORTABLE_TX_DROP_HANDOFF_BUSY].load() == 1;
    server->force_publish_busy = false;

    // stop publishes the full producer into the free bank; later sends drop

    portable_stop( server );
    valid &= server->bank[server->producer].count == 0 && server->dropped_by_path[PORTABLE_TX_DROP_STOPPING].load() == 0;

    rocketnet_platform_send_t sends[5] = { send, send, send, send, send };
    portable_send( server, sends, 5 );
    valid &= server->dropped_by_path[PORTABLE_TX_DROP_STOPPING].load() == 5;

    uint64_t sum = 0;
    for ( int path = 0; path < PORTABLE_TX_DROP_PATHS; ++path )
    {
        sum += server->dropped_by_path[path].load();
    }

    valid &= sum == 1 + 2 + 1 + 5 && server->dropped.load() == sum;
    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

static portable_server_t * portable_rx_test_owner()
{
    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return NULL;
    }

    portable_server_t * server = new ( storage ) portable_server_t();
    if ( !portable_rx_storage_create( server, 1024 ) ||
         !rocketnet_platform_mutex_create( &server->mutex ) ||
         !rocketnet_platform_mutex_create( &server->rx_mutex ) )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    server->wake = rocketnet_platform_wake_create( NULL, NULL );
    server->rx_wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !server->wake || !server->rx_wake )
    {
        portable_server_cleanup( server );
        return NULL;
    }

    return server;
}

bool rocketnet_portable_rx_test_handoff()
{
    // exercise the actual ownership/copy functions without sockets or scheduling.
    // The separate worker case below proves full-queue stop and partial creation.

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    portable_server_t * server = portable_rx_test_owner();
    if ( !server )
    {
        return false;
    }

    auto fill = []( portable_rx_bank_t & bank, int count, int first )
    {
        bank.count = count;

        for ( int i = 0; i < count; ++i )
        {
            bank.from[i] = {};
            bank.from[i].type = ROCKETNET_ADDRESS_IPV4;
            bank.from[i].port = (uint16_t) ( first + i );
            bank.bytes[i] = 4;
            memset( bank.data[i], ( first + i ) & 255, 4 );
        }
    };

    fill( server->rx_bank[0], 3, 100 );

    bool valid = portable_rx_publish( server );

    rocketnet_address_t from[4] = {};
    int bytes[4] = {};
    uint8_t data[4][8] = {};
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 1 &&
             from[0].port == 100 && data[0][0] == 100 && server->rx_cursor == 1;

    fill( server->rx_bank[1], 2, 200 );
    valid &= portable_rx_publish( server );

    fill( server->rx_bank[2], 1, 300 );
    valid &= !portable_rx_publish( server ) && server->rx_producer == 2 &&
             server->rx_bank[2].count == 1 && server->rx_bank[0].data[1][0] == 101;

    // contention never hides the caller-owned partial bank. Once it is empty,
    // a failed exchange retains the bank and cursor and does not overwrite it.

    server->force_rx_acquire_busy = true;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 4 ) == 2 &&
             from[0].port == 101 && from[1].port == 102 && server->rx_consumer == 0 && server->rx_cursor == 3;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 0 &&
             server->rx_consumer == 0 && server->rx_cursor == 3 && server->rx_ready_count == 1;

    server->force_rx_acquire_busy = false;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 2 ) == 2 &&
             from[0].port == 200 && from[1].port == 201;

    // returning the first consumed bank unblocks the retained worker tail

    valid &= portable_rx_publish( server ) && server->rx_producer == 0 && server->rx_bank[0].count == 0;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 1 && from[0].port == 300;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 0;

    fill( server->rx_bank[server->rx_producer], 1, 400 );

    portable_rx_bank_t & oversized = server->rx_bank[server->rx_producer];
    oversized.bytes[0] = ROCKETNET_RECEIVE_CEILING + 1;
    memset( oversized.data[0], 0x5a, ROCKETNET_RECEIVE_CEILING );
    valid &= portable_rx_publish( server );

    memset( data, 0xcc, sizeof( data ) );
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 1 &&
             bytes[0] == ROCKETNET_RECEIVE_CEILING + 1 && data[0][7] == 0x5a && data[1][0] == 0xcc;

    fill( server->rx_bank[server->rx_producer], server->rx_capacity, 1000 );
    valid &= portable_rx_publish( server );
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 1 &&
             server->rx_cursor == 1 && server->rx_bank[server->rx_consumer].count == server->rx_capacity;

    portable_stop( server );
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 0 &&
             server->rx_cursor == 1; // stop cannot recycle an exposed tail

    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

bool rocketnet_portable_rx_test_worker_steps()
{
    // the worker pass, stepped on this thread with no socket reads reached and
    // no clock: a full FIFO holds the producer (WAIT_FULL, nothing overwritten);
    // main copying its consumer out returns it to the empty free FIFO and signals
    // the wake; the next pass publishes the held producer; stop sets quit before
    // its wake, so the pass after a stop exits however the wait ended.

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    portable_server_t * server = portable_rx_test_owner();
    if ( !server )
    {
        return false;
    }

    // bank 0 is main's partly copied consumer, bank 1 is ready, bank 2 is
    // the worker's full producer and nothing is free.

    server->rx_consumer = 0;
    server->rx_cursor = 0;
    server->rx_bank[0].count = 1;
    server->rx_bank[0].from[0].port = 10;
    server->rx_bank[0].bytes[0] = 4;

    server->rx_ready_index[0] = 1;
    server->rx_ready_head = 0;
    server->rx_ready_count = 1;

    server->rx_bank[1].count = 1;
    server->rx_bank[1].from[0].port = 11;
    server->rx_bank[1].bytes[0] = 4;

    server->rx_producer = 2;
    server->rx_bank[2].count = 1;
    server->rx_bank[2].from[0].port = 12;
    server->rx_bank[2].bytes[0] = 4;
    server->rx_free_count = 0;

    bool valid = portable_rx_step( server ) == PORTABLE_RX_WAIT_FULL &&
                 server->rx_producer == 2 && server->rx_bank[2].count == 1 && server->rx_bank[2].from[0].port == 12;

    // a pending wake would end the full wait at once; there is none yet

#if ROCKETNET_FIXED_POINT
    valid &= !rocketnet_platform_wake_wait( server->rx_wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= !rocketnet_platform_wake_wait( server->rx_wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_address_t from[2] = {};
    int bytes[2] = {};
    uint8_t data[2][8] = {};

    // copying the consumer and the ready bank returns bank 0 to the empty free
    // FIFO (the wake) and takes bank 1; bank 1 is returned in turn.

    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 2 ) == 2 && from[0].port == 10 && from[1].port == 11;
#if ROCKETNET_FIXED_POINT
    valid &= rocketnet_platform_wake_wait( server->rx_wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= rocketnet_platform_wake_wait( server->rx_wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 1 ) == 0 &&
             server->rx_consumer == -1 && server->rx_free_count == 2;

    // a bank returned to a non-empty free FIFO needs no wake

#if ROCKETNET_FIXED_POINT
    valid &= !rocketnet_platform_wake_wait( server->rx_wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= !rocketnet_platform_wake_wait( server->rx_wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

    // the held producer is published now, and main receives it

    valid &= portable_rx_publish( server ) && server->rx_ready_count == 1 && server->rx_bank[server->rx_producer].count == 0;
    valid &= portable_receive( server, from, &data[0][0], 8, bytes, 2 ) == 1 && from[0].port == 12;

    // stop: quit, then the wake. Both waits end and the next pass exits.

    portable_stop( server );
#if ROCKETNET_FIXED_POINT
    valid &= server->quit.load() && rocketnet_platform_wake_wait( server->rx_wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= server->quit.load() && rocketnet_platform_wake_wait( server->rx_wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    valid &= portable_rx_step( server ) == PORTABLE_RX_EXIT;

    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}

#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
static int portable_rx_test_empty_receive( void * user, void *, int, struct sockaddr_storage * )
{
    // a zero-length datagram on every read, for far longer than any budget
    int * reads = (int *) user;
    return ++*reads > 1000000 ? -1 : 0;
}
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )

bool rocketnet_portable_rx_test_chaff_drain()
{
    // the worker pass against a socket that answers only zero-length
    // datagrams, through the platform receive seam (no descriptor, nothing
    // opened): the pass returns idle after rx_capacity reads with nothing
    // kept (proofs/tla/RNPortableRx.tla WReadOne and WReadEnd, BoundedRead),
    // and a quit set then ends the next pass before any read.

#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    return false; // no portable transport here: the unit case is left out (UNIT_TEST_SKIPPED_UNLESS), never passed
#else
    portable_server_t * server = portable_rx_test_owner();
    if ( !server )
    {
        return false;
    }

    rocketnet_platform_socket_t socket;
    memset( &socket, 0, sizeof( socket ) );
    int reads = 0;
    rocketnet_platform_socket_set_receive_hook( &socket, portable_rx_test_empty_receive, &reads );
    server->socket = &socket;

    bool valid = portable_rx_step( server ) == PORTABLE_RX_WAIT_IDLE && reads == server->rx_capacity &&
                 server->rx_bank[server->rx_producer].count == 0;

    server->quit.store( true, std::memory_order_release );
    valid &= portable_rx_step( server ) == PORTABLE_RX_EXIT && reads == server->rx_capacity;

    rocketnet_platform_socket_set_receive_hook( &socket, NULL, NULL );
    server->socket = NULL;
    portable_server_cleanup( server );

    return valid;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
}
#endif // #if ROCKETNET_DEV

// proofs/tla/ServerStopSpread.tla Room: the packets the producer bank takes
// with no publish, so a send of at most this many never meets a refused
// publish; a stopping server takes none
static int portable_send_room( void * transport )
{
    portable_server_t * server = (portable_server_t *) transport;
    if ( server->stopping.load( std::memory_order_acquire ) )
    {
        return 0;
    }
    const int used = server->bank[server->producer].count;
    return used >= server->tx_capacity ? 0 : server->tx_capacity - used;
}

// proofs/tla/ServerStopSpread.tla RequestIoStop: the producer published (a
// deferred publish is retried here) and every bank back in the free queue,
// the worker's sends finished
static bool portable_send_idle( void * transport )
{
    portable_server_t * server = (portable_server_t *) transport;
    if ( !portable_tx_publish( server ) )
    {
        return false;
    }
    if ( !rocketnet_platform_mutex_try_acquire( &server->mutex ) )
    {
        return false;
    }
    const bool idle = server->ready_count == 0 && server->free_count == PORTABLE_TX_BANKS - 1;
    rocketnet_platform_mutex_release( &server->mutex );

    return idle;
}

#if ROCKETNET_DEV && defined( __linux__ )
// Fake only socket outcomes; the real publish/take/release/stop code owns
// the banks. A short result leaves portable_carry_errno in errno, as the
// real call leaves its refusal: EAGAIN unless a case sets ENOBUFS.
static int portable_carry_allow;
static int portable_carry_errno = EAGAIN;
static int portable_carry_sent[8];
static int portable_carry_count;
static int portable_carry_terminal_count;
static int portable_carry_progress_calls;

static int portable_carry_progress( portable_server_t *, const rocketnet_platform_send_t * sends, int count )
{
    portable_carry_progress_calls++;
    const int consumed = count < portable_carry_allow ? count : portable_carry_allow;
    for ( int i = 0; i < consumed; i++ )
    {
        portable_carry_sent[portable_carry_count++] = sends[i].packet_data[0];
    }
    if ( consumed < count )
    {
        errno = portable_carry_errno;
    }
    return consumed;
}

static void portable_carry_terminal( portable_server_t *, const rocketnet_platform_send_t * sends, int count )
{
    for ( int i = 0; i < count; i++ )
    {
        portable_carry_sent[portable_carry_count++] = sends[i].packet_data[0];
    }
    portable_carry_terminal_count += count;
}

bool rocketnet_portable_tx_test_carry()
{
    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return false;
    }
    portable_server_t * server = new ( storage ) portable_server_t();
    if ( !portable_tx_storage_create( server, 4 ) || !rocketnet_platform_mutex_create( &server->mutex ) )
    {
        portable_server_cleanup( server );
        return false;
    }
    server->wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !server->wake )
    {
        portable_server_cleanup( server );
        return false;
    }
    server->send_progress_for_test = portable_carry_progress;
    server->send_terminal_for_test = portable_carry_terminal;
    portable_carry_count = portable_carry_terminal_count = portable_carry_progress_calls = 0;
    portable_carry_allow = 1;
    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;
    uint8_t data[] = { 10, 20, 30, 40 };
    rocketnet_platform_send_t sends[4];
    for ( int i = 0; i < 4; i++ )
    {
        sends[i] = { &to, &data[i], 1 };
    }
    portable_send( server, sends, 3 );
    portable_send( server, sends + 3, 1 );
    bool valid = server->ready_count == 2 && server->free_count == 0;
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT_CARRY;
    valid &= server->tx_consumer == 0 && server->tx_cursor == 1 && server->free_count == 0;
    valid &= portable_carry_count == 1 && portable_carry_sent[0] == 10;
    portable_carry_allow = 0;
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT_CARRY;
    valid &= !portable_send_idle( server ) && portable_carry_progress_calls == 2;
    valid &= server->tx_consumer == 0 && server->tx_cursor == 1 && portable_carry_count == 1;
    portable_begin_shutdown( server );
    valid &= !server->stopping.load( std::memory_order_acquire ) && !server->quit.load( std::memory_order_acquire );
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT;
    valid &= server->free_count == 1 && portable_carry_terminal_count == 2;
    valid &= portable_carry_sent[1] == 20 && portable_carry_sent[2] == 30;
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT;
    valid &= portable_carry_count == 4 && portable_carry_sent[3] == 40 && portable_send_idle( server );
    // Terminal intent still admits a final disconnect batch before stop.
    portable_send( server, sends + 3, 1 );
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT && portable_carry_count == 5;
    valid &= portable_carry_sent[4] == 40 && portable_carry_terminal_count == 4;
    portable_stop( server );
    valid &= portable_tx_step( server ) == PORTABLE_TX_EXIT;
    valid &= portable_carry_progress_calls == 2;
    portable_server_cleanup( server );
    return valid;
}

bool rocketnet_portable_tx_test_carry_wake()
{
    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return false;
    }
    portable_server_t * server = new ( storage ) portable_server_t();
    if ( !portable_tx_storage_create( server, 4 ) || !rocketnet_platform_mutex_create( &server->mutex ) )
    {
        portable_server_cleanup( server );
        return false;
    }
    server->wake = rocketnet_platform_wake_create( NULL, NULL );
    if ( !server->wake )
    {
        portable_server_cleanup( server );
        return false;
    }
    server->send_progress_for_test = portable_carry_progress;
    server->send_terminal_for_test = portable_carry_terminal;
    portable_carry_count = portable_carry_terminal_count = portable_carry_progress_calls = 0;
    portable_carry_allow = 1;
    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;
    uint8_t data[] = { 10, 20, 30, 40 };
    rocketnet_platform_send_t sends[4];
    for ( int i = 0; i < 4; i++ )
    {
        sends[i] = { &to, &data[i], 1 };
    }
    portable_send( server, sends, 3 );
    portable_send( server, sends + 3, 1 );
    bool valid = server->ready_count == 2 && server->free_count == 0;
    // EAGAIN retains the bank: the step is the carry wait, not the idle wait
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT_CARRY;
    valid &= server->tx_consumer == 0 && server->tx_cursor == 1 && portable_carry_count == 1;
    portable_carry_allow = 0;
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT_CARRY;
    valid &= server->tx_cursor == 1 && portable_carry_progress_calls == 2;
    // ENOBUFS also retains the bank, but the socket stays writable through
    // it: the step is the idle wait, so the worker cannot spin on POLLOUT
    portable_carry_errno = ENOBUFS;
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT;
    valid &= server->tx_consumer == 0 && server->tx_cursor == 1 && portable_carry_progress_calls == 3;
    portable_carry_errno = EAGAIN;
    // drain the publishes' wake, then a publish refused for NO_FREE_BANK
    // while the bank is retained must wake the worker again
#if ROCKETNET_FIXED_POINT
    (void) rocketnet_platform_wake_wait( server->wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    (void) rocketnet_platform_wake_wait( server->wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    portable_send( server, sends, 4 );
    valid &= server->publish_refusal == PORTABLE_TX_DROP_NO_FREE_BANK;
#if ROCKETNET_FIXED_POINT
    valid &= rocketnet_platform_wake_wait( server->wake, false, 0 );
    valid &= !rocketnet_platform_wake_wait( server->wake, false, 0 );
#else // #if ROCKETNET_FIXED_POINT
    valid &= rocketnet_platform_wake_wait( server->wake, false, 0.0 );
    valid &= !rocketnet_platform_wake_wait( server->wake, false, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    portable_carry_allow = 10;
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT;
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT;
    valid &= portable_tx_step( server ) == PORTABLE_TX_WAIT;
    valid &= !portable_send_idle( server );
    valid &= portable_tx_step( server ) == PORTABLE_TX_SENT;
    valid &= portable_send_idle( server );
    portable_stop( server );
    valid &= portable_tx_step( server ) == PORTABLE_TX_EXIT;
    portable_server_cleanup( server );
    return valid;
}
#endif // #if ROCKETNET_DEV && defined( __linux__ )

static const rocketnet_server_transport_io_operations_t portable_server_operations = {
    ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE, portable_create, portable_destroy, portable_stop, portable_stopped,
    NULL, NULL, NULL, NULL, NULL, portable_send, portable_receive,
    NULL, NULL, NULL, NULL, NULL, portable_send_failures, portable_send, portable_send_room, portable_send_idle, portable_begin_shutdown, NULL, NULL, NULL, NULL
};

#if ROCKETNET_DEV
// The unit seam for the server's sweep over the real portable send path with
// no socket and no worker: a TX owner of `capacity` whose producer already
// holds capacity - room packets and whose every publish is refused as a busy
// handoff refuses it, behind the portable operations with an
// empty receive. The caller swaps it in as the server's io and plays the
// worker with drain, which counts what the banks held as sent.
static int portable_sweep_test_receive( void *, rocketnet_address_t *, uint8_t *, int, int *, int ) { return 0; }
static void portable_sweep_test_stop( void * ) {}
static bool portable_sweep_test_stopped( void * ) { return true; }
static uint64_t portable_sweep_test_send_failures( void * transport )
{
    return ( (portable_server_t *) transport )->dropped.load( std::memory_order_relaxed );
}

void * rocketnet_portable_tx_test_sweep_owner( int capacity, int room, const rocketnet_server_transport_io_operations_t ** operations )
{
    static rocketnet_server_transport_io_operations_t sweep_operations;
    sweep_operations = portable_server_operations;
    sweep_operations.create = NULL;
    sweep_operations.destroy = NULL;
    sweep_operations.stop = portable_sweep_test_stop;
    sweep_operations.stopped = portable_sweep_test_stopped;
    sweep_operations.receive_batch = portable_sweep_test_receive;
    sweep_operations.send_failures = portable_sweep_test_send_failures;
    *operations = &sweep_operations;

    portable_server_t * server = portable_tx_test_owner( capacity );
    if ( !server )
    {
        return NULL;
    }
    server->force_publish_busy = true;

    rocketnet_address_t to = {};
    to.type = ROCKETNET_ADDRESS_IPV4;
    to.port = 1234;
    uint8_t byte = 0;
    const rocketnet_platform_send_t send = { &to, &byte, 1 };
    for ( int i = 0; i < capacity - room; ++i )
    {
        portable_send( server, &send, 1 );
    }
    return server;
}

// plays the worker: publishes the producer, sends every ready bank and
// returns it free; publishes stay refused outside this call
uint64_t rocketnet_portable_tx_test_sweep_drain( void * transport )
{
    portable_server_t * server = (portable_server_t *) transport;
    server->force_publish_busy = false;
    portable_tx_publish( server );
    server->force_publish_busy = true;
    uint64_t sent = 0;
    while ( server->ready_count > 0 )
    {
        const int bank = server->ready_index[server->ready_head];
        server->ready_head = ( server->ready_head + 1 ) % PORTABLE_TX_BANKS;
        server->ready_count--;
        sent += (uint64_t) server->bank[bank].count;
        server->bank[bank].count = 0;
        server->free_index[( server->free_head + server->free_count ) % PORTABLE_TX_BANKS] = bank;
        server->free_count++;
    }
    return sent;
}

uint64_t rocketnet_portable_tx_test_sweep_dropped( void * transport )
{
    return ( (portable_server_t *) transport )->dropped.load( std::memory_order_relaxed );
}

int rocketnet_portable_tx_test_sweep_room( void * transport ) { return portable_send_room( transport ); }

void rocketnet_portable_tx_test_sweep_destroy( void * transport ) { portable_server_cleanup( (portable_server_t *) transport ); }
#endif // #if ROCKETNET_DEV

#if defined( ROCKETNET_PLATFORM_HAS_WAKE )
// the portable client on a platform with the client I/O wake: a twelve-callback
// table over the socket and its wake, so the transport runs the I/O thread of
// docs/CLIENT-IO.md (RNClientIo) instead of the BASE receive thread.
struct portable_io_client_t
{
    rocketnet_platform_socket_t * socket;
    rocketnet_platform_wake_t * wake;
    void * context;
};

// the bytes portable_io_client_create allocates for its record, so the client
// memory plan counts the record itself, never a copy of its layout
uint64_t rocketnet_portable_io_client_allocation_bytes()
{
    return rocketnet_memory_allocations( { sizeof( portable_io_client_t ) } );
}

static void * portable_io_client_create( void * context, const rocketnet_client_transport_io_config_t * config, rocketnet_address_t * bind )
{
    // proofs/tla/RNClientIo.tla Init, Stop, Join, Free (portable_io_client_create): create owns
    // the socket and the wake beside it; any failure releases what it opened.

    struct portable_io_client_t * client = (struct portable_io_client_t *) rocketnet_malloc( context, sizeof( *client ) );
    if ( !client )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_OUT_OF_MEMORY );
        return NULL;
    }

    client->socket = (rocketnet_platform_socket_t *) portable_socket_create( context, config->name, bind, rocketnet_client_socket_send_buffer( config ), rocketnet_client_socket_receive_buffer( config ), config->status );
    if ( !client->socket )
    {
        rocketnet_free( context, client );
        return NULL;
    }

    client->wake = rocketnet_platform_wake_create( context, client->socket, config->status );
    if ( !client->wake )
    {
        rocketnet_platform_socket_destroy( client->socket );
        rocketnet_free( context, client );
        return NULL;
    }

    client->context = context;

    return client;
}

static void portable_io_client_close( void * transport )
{
    // the family race's losing family, on the reading thread
    // (proofs/tla/RNClientRace.tla ReaderStep), and at the I/O thread's exit
    // the transport, or every race family still open (ReaderExit): the wake's
    // handles, then the socket's; the memory stays for destroy on the
    // caller's thread

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    rocketnet_platform_wake_close( client->wake );
    rocketnet_platform_socket_close( client->socket );
}

static void portable_io_client_destroy( void * transport )
{
    // proofs/tla/RNClientIo.tla Stop, Join, Free, FreedOnlyAfterJoin (portable_io_client_destroy): the transport joins
    // the I/O thread before closing the transport, so the wake goes, then the socket.

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    if ( !client )
    {
        return;
    }

    rocketnet_platform_wake_destroy( client->wake );
    rocketnet_platform_socket_destroy( client->socket );
    rocketnet_free( client->context, client );
}

static void portable_io_client_send( void * transport, const rocketnet_address_t * to, const uint8_t * data, int bytes )
{
    // proofs/tla/RNClientIo.tla IoSend, IoReceive (rocketnet_client_io_step): the
    // per-packet platform functions on the instance's socket.

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    rocketnet_platform_socket_send_packet( client->socket, to, data, bytes );
}

static int portable_io_client_receive( void * transport, rocketnet_address_t * from, uint8_t * data, int capacity )
{
    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    return rocketnet_platform_socket_receive_packet( client->socket, from, data, capacity );
}

static void portable_io_client_send_batch( void * transport, const rocketnet_platform_send_t * sends, int num_packets )
{
    // proofs/tla/RNClientIo.tla IoSend, IoReceive (rocketnet_client_io_step): the
    // batch pump seam; on Linux it is rocketnet_platform_socket_send_packets_mmsg / rocketnet_platform_socket_receive_packets_mmsg,
    // otherwise the seam's portable loop. Still off the main thread.

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
#if defined( __linux__ )
    rocketnet_platform_socket_send_packets_mmsg( client->socket, sends, num_packets );
#else
    rocketnet_platform_socket_send_packets( client->socket, sends, num_packets );
#endif // #if defined( __linux__ )
}

static int portable_io_client_send_batch_progress( void * transport, const rocketnet_platform_send_t * sends, int num_packets )
{
#if defined( __linux__ )
    portable_io_client_t * client = (portable_io_client_t *) transport;
    return rocketnet_platform_socket_send_packets_mmsg_progress( client->socket, sends, num_packets );
#else
    portable_io_client_send_batch( transport, sends, num_packets );
    return num_packets;
#endif // #if defined( __linux__ )
}

static int portable_io_client_receive_batch( void * transport, rocketnet_address_t * from, uint8_t * packet_data, int packet_stride, int * packet_bytes, int max_packets )
{
    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
#if defined( __linux__ )
    return rocketnet_platform_socket_receive_packets_mmsg( client->socket, from, packet_data, packet_stride, packet_bytes, max_packets );
#else
    return rocketnet_platform_socket_receive_packets( client->socket, from, packet_data, packet_stride, packet_bytes, max_packets );
#endif // #if defined( __linux__ )
}

static bool portable_io_client_wait( void * transport, bool readable, rocketnet_time_t timeout_seconds )
{
    // proofs/tla/RNClientIo.tla IoWait, IoWake, FullWaitsOnWake (rocketnet_client_io_step, operations->wake):
    // readable passes through, so with it false the socket is not polled and a
    // full receive buffer waits on the eventfd alone.

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    return rocketnet_platform_wake_wait( client->wake, readable, timeout_seconds );
}

static void portable_io_client_wake( void * transport )
{
    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    rocketnet_platform_wake_set( client->wake );
}

static uint64_t portable_io_client_send_failures( void * transport )
{
    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    return rocketnet_platform_socket_send_failures( client->socket );
}

static bool portable_io_client_connect( void * transport, const rocketnet_address_t * server_address )
{
    // the client trusts only the server: the socket is connected to it, so the
    // kernel drops datagrams from any other source (TRANSPORT.md t11)

    struct portable_io_client_t * client = (struct portable_io_client_t *) transport;
    return rocketnet_platform_socket_connect( client->socket, server_address );
}

static const rocketnet_client_transport_io_operations_t portable_client_operations = {
    portable_io_client_create, portable_io_client_destroy, portable_io_client_send, portable_io_client_receive,
    portable_io_client_send_batch, portable_io_client_receive_batch, portable_io_client_wait, portable_io_client_wake,
    portable_io_client_send_failures, portable_io_client_connect, portable_io_client_close, portable_io_client_send_batch_progress
};
#else // #if defined( ROCKETNET_PLATFORM_HAS_WAKE )
static void * portable_client_create( void * context, const rocketnet_client_transport_io_config_t * config, rocketnet_address_t * bind )
{
    return portable_socket_create( context, config->name, bind, rocketnet_client_socket_send_buffer( config ), rocketnet_client_socket_receive_buffer( config ), config->status );
}

static void portable_client_send( void * transport, const rocketnet_address_t * to, const uint8_t * data, int bytes )
{
    rocketnet_platform_socket_send_packet( (rocketnet_platform_socket_t *) transport, to, data, bytes );
}

static int portable_client_receive( void * transport, rocketnet_address_t * from, uint8_t * data, int capacity )
{
    return rocketnet_platform_socket_receive_packet( (rocketnet_platform_socket_t *) transport, from, data, capacity );
}

#if defined( __linux__ )
static void portable_client_send_batch( void * transport, const rocketnet_platform_send_t * sends, int count )
{
    rocketnet_platform_socket_send_packets_mmsg( (rocketnet_platform_socket_t *) transport, sends, count );
}

static int portable_client_receive_batch( void * transport, rocketnet_address_t * from, uint8_t * data, int stride, int * bytes, int count )
{
    return rocketnet_platform_socket_receive_packets_mmsg( (rocketnet_platform_socket_t *) transport, from, data, stride, bytes, count );
}
#endif // #if defined( __linux__ )

static bool portable_client_connect( void * transport, const rocketnet_address_t * server_address )
{
    // the client trusts only the server: the socket is connected to it, so the
    // kernel drops datagrams from any other source (TRANSPORT.md t11)

    return rocketnet_platform_socket_connect( (rocketnet_platform_socket_t *) transport, server_address );
}

static void portable_client_close( void * transport )
{
    // the family race's losing family, on the reading thread
    // (proofs/tla/RNClientRace.tla ReaderStep), and at the I/O thread's exit
    // the transport, or every race family still open (ReaderExit): the
    // socket's handle; the memory stays for destroy on the caller's thread

    rocketnet_platform_socket_close( (rocketnet_platform_socket_t *) transport );
}

static const rocketnet_client_transport_io_operations_t portable_client_operations = { portable_client_create, portable_socket_destroy, portable_client_send, portable_client_receive,
#if defined( __linux__ )
                                                                                       portable_client_send_batch, portable_client_receive_batch,
#else
                                                                                       NULL, NULL,
#endif // #if defined( __linux__ )
                                                                                       NULL, NULL, portable_socket_send_failures, portable_client_connect, portable_client_close, NULL };
#endif // #if defined( ROCKETNET_PLATFORM_HAS_WAKE )

extern const rocketnet_transport_backend_t rocketnet_portable_transport = { &portable_server_operations, &portable_client_operations };
#if !( defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC )
extern const rocketnet_transport_backend_t rocketnet_msgx_transport = { &portable_server_operations, &portable_client_operations };
#endif // #if !( defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC )

#define ROCKETNET_STAGED_ADAPTER( name, type, prefix ) \
    static uint8_t * name##_start( void * transport, const rocketnet_address_t * to, uint64_t * id ) \
    { return prefix##_start_packet( (type*) transport, to, id ); } \
    static void name##_finish( void * transport, uint64_t id, uint8_t * frame, int bytes ) \
    { prefix##_finish_packet( (type*) transport, id, frame, bytes ); } \
    static void name##_abort( void * transport, uint64_t id, uint8_t * frame ) \
    { prefix##_abort_packet( (type*) transport, id, frame ); } \
    static void name##_flush( void * transport ) { prefix##_send_packets( (type*) transport ); } \
    static rocketnet_server_socket_process_packets_t * name##_receive( void * transport ) \
    { prefix##_receive_packets( (type*) transport ); return prefix##_process_packets( (type*) transport ); } \
    static int name##_send_room( void * transport ) { return prefix##_send_room( (type*) transport ); } \
    static bool name##_send_idle( void * transport ) { return prefix##_send_idle( (type*) transport ); }

#if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#include "rocketnet_server_msgx.h"

// the macOS batched server, staged: a connected socket per client sent with
// sendmsg_x from per-queue transmit workers (sdk/rocketnet_server_msgx_apple.cpp).
// The replay walk's forget and mark feed its socket table (the high water is
// not used: the table only needs to know which addresses hold a connected
// client); its client side is the portable one, which batches with msgx.

static void * msgx_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
    const int workers = rocketnet_network_threads_count( config->transport->num_msgx_transmit_workers, ROCKETNET_MSGX_DEFAULT_TRANSMIT_WORKERS );
    return rocketnet_server_msgx_create( context, bind, workers, config->transport->max_clients, config->transport->packet_filter, config->status, config->transport->low_bandwidth != 0 );
}

static void msgx_destroy( void * transport ) { rocketnet_server_msgx_destroy( (rocketnet_server_msgx_t *) transport ); }
static void msgx_stop( void * transport ) { rocketnet_server_msgx_stop( (rocketnet_server_msgx_t *) transport ); }
static bool msgx_stopped( void * transport ) { return rocketnet_server_msgx_stopped( (rocketnet_server_msgx_t *) transport ); }

ROCKETNET_STAGED_ADAPTER( msgx, rocketnet_server_msgx_t, rocketnet_server_msgx )

static bool msgx_replay_forget( void * transport, const rocketnet_address_t * address )
{
    return rocketnet_server_msgx_forget( (rocketnet_server_msgx_t *) transport, address );
}

static bool msgx_replay_mark( void * transport, const rocketnet_address_t * address, uint32_t high_water )
{
    (void) high_water;
    return rocketnet_server_msgx_mark( (rocketnet_server_msgx_t *) transport, address );
}

static void msgx_replay_commit( void * transport ) { rocketnet_server_msgx_commit( (rocketnet_server_msgx_t *) transport ); }

static uint64_t msgx_send_failures( void * transport ) { return rocketnet_server_msgx_send_failures( (rocketnet_server_msgx_t *) transport ); }

static void msgx_begin_shutdown( void * transport ) { rocketnet_server_msgx_begin_shutdown( (rocketnet_server_msgx_t *) transport ); }

static void msgx_receive_drop_totals( void * transport, uint64_t * values )
{
    rocketnet_server_msgx_receive_drop_totals( (rocketnet_server_msgx_t *) transport, values );
}

static int msgx_send_queues( void * transport ) { return rocketnet_server_msgx_send_queues( (rocketnet_server_msgx_t *) transport ); }

static int msgx_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_msgx_send_queue_of( (rocketnet_server_msgx_t *) transport, to );
}

static int msgx_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_msgx_send_room_queue( (rocketnet_server_msgx_t *) transport, queue );
}

static const rocketnet_server_transport_io_operations_t msgx_server_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE | ROCKETNET_TRANSPORT_REFLUSHES,
    msgx_create, msgx_destroy, msgx_stop, msgx_stopped,
    msgx_start, msgx_finish, msgx_abort, msgx_flush, msgx_receive, NULL, NULL,
    NULL, msgx_replay_forget, msgx_replay_mark, msgx_replay_commit, NULL, msgx_send_failures, NULL, msgx_send_room, msgx_send_idle,
    msgx_begin_shutdown, msgx_receive_drop_totals, msgx_send_queues, msgx_send_queue_of, msgx_send_room_queue
};

extern const rocketnet_transport_backend_t rocketnet_msgx_transport = { &msgx_server_operations, &portable_client_operations };
#endif // #if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#include "rocketnet_server_gso.h"
#include "rocketnet_client_gso.h"

#if ROCKETNET_XDP
#include "rocketnet_server_socket.h"
#endif // #if ROCKETNET_XDP

// the native transports' drop counts behind send_failures,
// defined as rocketnet_server_socket_send_failures (sdk/rocketnet_server_socket_linux.cpp)
// gso's begin_shutdown hook, rocketnet_server_gso_begin_shutdown in sdk/rocketnet_server_gso_linux.cpp
void rocketnet_server_gso_begin_shutdown( struct rocketnet_server_gso_t * gso );

#if ROCKETNET_XDP
uint64_t rocketnet_server_socket_send_failures( struct rocketnet_server_socket_t * server_socket );
uint64_t rocketnet_server_socket_receive_dropped( struct rocketnet_server_socket_t * server_socket );
uint64_t rocketnet_server_socket_replay_commit_failures( struct rocketnet_server_socket_t * server_socket );
uint64_t rocketnet_server_socket_replay_greetings_held( struct rocketnet_server_socket_t * server_socket );
#endif // #if ROCKETNET_XDP

// gso runs num_gso_workers queue workers (the config table has refused a
// value outside 1 .. ROCKETNET_GSO_MAX_WORKERS; zero is the default)
static void * gso_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
    const int workers = rocketnet_network_threads_count( config->transport->num_gso_workers, ROCKETNET_GSO_DEFAULT_WORKERS );
    const int os_cpus = config->transport->num_os_cpus > 0 ? config->transport->num_os_cpus : 1; // the XDP transport's default
    const int flags = rocketnet_builtin_reserve_cpu_0( "gso", config->transport->gso_reserve_cpu_0, config->transport->num_os_cpus ) ? 0 : ROCKETNET_SERVER_GSO_CPU_0_NOT_RESERVED;
    return rocketnet_server_gso_create_pinned( context, bind, workers, config->transport->max_clients, flags, os_cpus, config->status,
                                               config->transport->packet_filter, config->transport->low_bandwidth != 0 );
}

static void gso_destroy( void * transport ) { rocketnet_server_gso_destroy( (rocketnet_server_gso_t *) transport ); }

static void gso_stop( void * transport ) { rocketnet_server_gso_stop( (rocketnet_server_gso_t *) transport ); }

static bool gso_stopped( void * transport ) { return rocketnet_server_gso_stopped( (rocketnet_server_gso_t *) transport ); }

ROCKETNET_STAGED_ADAPTER( gso, rocketnet_server_gso_t, rocketnet_server_gso )

static uint64_t gso_send_failures( void * transport )
{
    // SEND_DROPPED: the datagrams a refused sendmmsg dropped; and the frames a
    // refused finish never staged

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_gso_counters( (rocketnet_server_gso_t *) transport, counters );
    return counters[ROCKETNET_COUNTER_GSO_SEND_DROPPED] + rocketnet_server_gso_send_finish_refused( (rocketnet_server_gso_t *) transport );
}

// the queue workers' prefilter and bank drops (sdk/rocketnet_receive_prefilter.h)
static void gso_receive_drop_totals( void * transport, uint64_t * values )
{
    rocketnet_server_gso_receive_drop_totals( (rocketnet_server_gso_t *) transport, values );
}

// per-queue staging: the queue a destination's frames are staged in is the
// one rocketnet_server_gso_start_packet uses
static int gso_send_queues( void * transport ) { return rocketnet_server_gso_send_queues( (rocketnet_server_gso_t *) transport ); }

static int gso_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_gso_send_queue( to, rocketnet_server_gso_send_queues( (rocketnet_server_gso_t *) transport ) );
}

static int gso_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_gso_send_room_queue( (rocketnet_server_gso_t *) transport, queue );
}

static void gso_begin_shutdown( void * transport ) { rocketnet_server_gso_begin_shutdown( (rocketnet_server_gso_t *) transport ); }

static const rocketnet_server_transport_io_operations_t gso_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE | ROCKETNET_TRANSPORT_REFLUSHES,
    gso_create, gso_destroy, gso_stop, gso_stopped,
    gso_start, gso_finish, gso_abort, gso_flush, gso_receive, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, gso_send_failures, NULL, gso_send_room, gso_send_idle, gso_begin_shutdown, gso_receive_drop_totals,
    gso_send_queues, gso_send_queue_of, gso_send_room_queue
};

// the client side: sendmmsg with UDP_SEGMENT, recvmmsg (sdk/rocketnet_client_gso_linux.cpp)
extern const rocketnet_transport_backend_t rocketnet_gso_transport = { &gso_operations, &rocketnet_client_gso_operations };

#include "rocketnet_server_uring.h"

bool rocketnet_server_uring_set_datagram_hooks( struct rocketnet_server_uring_t * uring, const struct rocketnet_server_datagram_hooks_t * hooks );
void rocketnet_server_uring_receive_drops( struct rocketnet_server_uring_t * uring, uint64_t * too_short, uint64_t * too_large ); // rocketnet_server_uring_receive_drops in sdk/rocketnet_server_uring_linux.cpp
// io_uring runs num_io_uring_workers workers (the config table has refused a
// value outside 1 .. ROCKETNET_IO_URING_MAX_WORKERS; zero is the default)
static void * io_uring_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
    const int workers = rocketnet_network_threads_count( config->transport->num_io_uring_workers, ROCKETNET_IO_URING_DEFAULT_WORKERS );
    const int os_cpus = config->transport->num_os_cpus > 0 ? config->transport->num_os_cpus : 1; // the XDP transport's default
    const int flags = rocketnet_builtin_reserve_cpu_0( "io_uring", config->transport->io_uring_reserve_cpu_0, config->transport->num_os_cpus ) ? 0 : ROCKETNET_SERVER_URING_CPU_0_NOT_RESERVED;
    return rocketnet_server_uring_create_pinned( context, bind, workers, config->transport->max_clients, flags, os_cpus, config->status,
                                                 config->transport->packet_filter, config->transport->low_bandwidth != 0 );
}

static void io_uring_destroy( void * transport ) { rocketnet_server_uring_destroy( (rocketnet_server_uring_t *) transport ); }

static void io_uring_stop( void * transport ) { rocketnet_server_uring_stop( (rocketnet_server_uring_t *) transport ); }

// the begin_shutdown hook (sdk/rocketnet_driver.h): the server asks the stop
// only once send_idle, and a worker holding a bank on a full socket learns of
// the shutdown here, so its retries are bounded and send_idle turns true
static void io_uring_begin_shutdown( void * transport ) { rocketnet_server_uring_begin_shutdown( (rocketnet_server_uring_t *) transport ); }

static bool io_uring_stopped( void * transport ) { return rocketnet_server_uring_stopped( (rocketnet_server_uring_t *) transport ); }

ROCKETNET_STAGED_ADAPTER( io_uring, rocketnet_server_uring_t, rocketnet_server_uring )

static uint64_t io_uring_send_failures( void * transport )
{
    // SEND_DROPPED: send CQEs with a negative result, and destinations the
    // socket family cannot carry

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( (rocketnet_server_uring_t *) transport, counters );
    return counters[ROCKETNET_COUNTER_URING_SEND_DROPPED];
}

// what the workers' prefilter and bank refused, by reason (rocketnet_driver.h)
static void io_uring_receive_drop_totals( void * transport, uint64_t * values )
{
    rocketnet_server_uring_receive_drop_totals( (rocketnet_server_uring_t *) transport, values );
}

// per-queue staging: the queue a destination's frames are staged in is the
// one rocketnet_server_uring_start_packet uses
static int io_uring_send_queues( void * transport ) { return rocketnet_server_uring_send_queues( (rocketnet_server_uring_t *) transport ); }

static int io_uring_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_uring_send_queue_of( (rocketnet_server_uring_t *) transport, to );
}

static int io_uring_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_uring_send_room_queue( (rocketnet_server_uring_t *) transport, queue );
}

static void io_uring_receive_drops( void * transport, uint64_t * too_short, uint64_t * too_large )
{
    rocketnet_server_uring_receive_drops( (rocketnet_server_uring_t *) transport, too_short, too_large );
}

static const rocketnet_server_transport_io_operations_t io_uring_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE | ROCKETNET_TRANSPORT_REFLUSHES,
    io_uring_create, io_uring_destroy, io_uring_stop, io_uring_stopped,
    io_uring_start, io_uring_finish, io_uring_abort, io_uring_flush, io_uring_receive, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, io_uring_send_failures, NULL, io_uring_send_room, io_uring_send_idle, io_uring_begin_shutdown, io_uring_receive_drop_totals,
    io_uring_send_queues, io_uring_send_queue_of, io_uring_send_room_queue
};

extern const rocketnet_transport_backend_t rocketnet_io_uring_transport = { &io_uring_operations, NULL };

#if ROCKETNET_XDP
static void * xdp_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * )
{
    const int queues = rocketnet_network_threads_count( config->transport->num_xdp_threads, ROCKETNET_XDP_DEFAULT_THREADS );
    const int cpus = config->transport->num_os_cpus > 0 ? config->transport->num_os_cpus : 1;

    // the backend retains its existing verify-and-bind preflight and commit
    // barrier. Registration never bypasses either or provisions the machine.

    const char * second = NULL;
    if ( config->transport->second_public_address[0] != '\0' )
    {
        second = config->transport->second_public_address;
    }

    return rocketnet_server_socket_create( context, config->public_address, config->transport->packet_filter, config->transport->max_clients, queues, cpus, second, config->status, config->transport->low_bandwidth != 0 );
}

static void xdp_stop( void * transport )
{
    rocketnet_server_socket_stop( (rocketnet_server_socket_t *) transport );
}

static bool xdp_stopped( void * transport )
{
    return rocketnet_server_socket_stopped( (rocketnet_server_socket_t *) transport );
}

static void xdp_destroy( void * transport )
{
    rocketnet_server_socket_destroy( (rocketnet_server_socket_t *) transport );
}

ROCKETNET_STAGED_ADAPTER( xdp, rocketnet_server_socket_t, rocketnet_server_socket )

static void xdp_prefilter_counters( void * transport, uint64_t * values )
{
    rocketnet_server_socket_xdp_counters( (rocketnet_server_socket_t *) transport, values );
}

static bool xdp_replay_forget( void * transport, const rocketnet_address_t * address )
{
    return rocketnet_server_socket_replay_forget( (rocketnet_server_socket_t *) transport, address );
}

static bool xdp_replay_mark( void * transport, const rocketnet_address_t * address, uint32_t high_water )
{
    return rocketnet_server_socket_replay_mark( (rocketnet_server_socket_t *) transport, address, high_water );
}

static void xdp_replay_commit( void * transport )
{
    rocketnet_server_socket_replay_commit( (rocketnet_server_socket_t *) transport );
}

static void xdp_client_accepted( void * transport, int view_index )
{
    rocketnet_server_socket_client_accepted( (rocketnet_server_socket_t *) transport, view_index );
}

static uint64_t xdp_send_failures( void * transport )
{
    return rocketnet_server_socket_send_failures( (rocketnet_server_socket_t *) transport );
}

static void xdp_begin_shutdown( void * transport )
{
    rocketnet_server_socket_begin_shutdown( (rocketnet_server_socket_t *) transport );
}

static void xdp_receive_drop_totals( void * transport, uint64_t * values )
{
    rocketnet_server_socket_receive_drop_totals( (rocketnet_server_socket_t *) transport, values );
}

static int xdp_send_queues( void * transport )
{
    return rocketnet_server_socket_send_queues( (rocketnet_server_socket_t *) transport );
}

static int xdp_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_socket_send_queue_of( (rocketnet_server_socket_t *) transport, to );
}

static int xdp_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_socket_send_room_queue( (rocketnet_server_socket_t *) transport, queue );
}

static const rocketnet_server_transport_io_operations_t xdp_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FINISH_FINAL | ROCKETNET_TRANSPORT_BINDS_PUBLIC_ADDRESS | ROCKETNET_TRANSPORT_REFLUSHES,
    xdp_create, xdp_destroy, xdp_stop, xdp_stopped,
    xdp_start, xdp_finish, xdp_abort, xdp_flush, xdp_receive, NULL, NULL, xdp_prefilter_counters,
    xdp_replay_forget, xdp_replay_mark, xdp_replay_commit, xdp_client_accepted, xdp_send_failures, NULL, xdp_send_room, xdp_send_idle, xdp_begin_shutdown, xdp_receive_drop_totals,
    xdp_send_queues, xdp_send_queue_of, xdp_send_room_queue
};
#else
static void * xdp_disabled_create( void *, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * )
{
    // keep a refusing rung: removing this known row would make an all-skipped
    // pin expand to auto under the fleet-wide list policy. No socket is opened.
    // XDP is compiled out (CMakeLists.txt: ROCKETNET_XDP=OFF, or no clang with the
    // BPF target, libbpf or an AF_XDP provider at configure), so a list naming xdp refuses it
    // with TRANSPORT_NOT_BUILT and auto falls past it to the next transport.

    if ( config->status )
    {
        *config->status = ROCKETNET_STATUS_TRANSPORT_NOT_BUILT;
    }

    rocketnet_error( "xdp create refused: XDP is compiled out of this build (ROCKETNET_XDP=OFF, or no clang with the BPF target, libbpf or an AF_XDP provider at configure)" );
    return NULL;
}

static void xdp_disabled_destroy( void * ) {}

static void xdp_disabled_send( void *, const rocketnet_platform_send_t *, int ) {}

static int xdp_disabled_receive( void *, rocketnet_address_t *, uint8_t *, int, int *, int ) { return 0; }

static const rocketnet_server_transport_io_operations_t xdp_operations = {
    0, xdp_disabled_create, xdp_disabled_destroy, synchronous_stop, synchronous_stopped,
    NULL, NULL, NULL, NULL, NULL, xdp_disabled_send, xdp_disabled_receive,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL
};
#endif // #if ROCKETNET_XDP

extern const rocketnet_transport_backend_t rocketnet_xdp_transport = { &xdp_operations, NULL };
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#include "rocketnet_server_iocp.h"
#include "rocketnet_client_iocp.h"

#if ROCKETNET_DEV
// Test seam: a unit test swaps the create iocp_create calls, so it reads the
// arguments the transport is created with and no socket is opened. NULL restores it.
typedef rocketnet_server_iocp_t * iocp_create_function_t( void *, rocketnet_address_t *, int, int, int, int, int, int *, bool );
static iocp_create_function_t * iocp_create_function = rocketnet_server_iocp_create_threads;

void rocketnet_server_iocp_set_create_for_test( iocp_create_function_t * function )
{
    iocp_create_function = function ? function : rocketnet_server_iocp_create_threads;
}
#endif // #if ROCKETNET_DEV

// A bind address several sockets can share by processor: neither the
// wildcard (0.0.0.0, ::) nor IPv4-mapped, the two the RIO lanes and the IOCP
// workers refuse when there is more than one. Any other type is neither.
static bool builtin_bind_takes_several( const rocketnet_address_t * bind )
{
    if ( bind->type == ROCKETNET_ADDRESS_IPV4 )
    {
        return bind->data.ip != 0;
    }
    rocketnet_address_t copy = *bind;
    if ( bind->type != ROCKETNET_ADDRESS_IPV6 || rocketnet_address_is_ipv4_in_ipv6( &copy ) )
    {
        return false;
    }
    for ( int i = 0; i < 8; ++i )
    {
        if ( bind->data.ipv6[i] != 0 )
        {
            return true;
        }
    }
    return false;
}

// The same answer from the config alone, for the memory plan: a bind address
// field set to an address several sockets can share. Unset, both fields, is
// the wildcard (rocketnet_server_transport_resolve_bind_address).
static bool builtin_config_binds_several( const rocketnet_server_transport_config_t * config )
{
    const char * fields[] = { config->bind_ipv4_address, config->bind_ipv6_address };
    for ( int i = 0; i < 2; ++i )
    {
        rocketnet_address_t address;
        if ( fields[i][0] != '\0' && rocketnet_address_parse( &address, fields[i] ) && builtin_bind_takes_several( &address ) )
        {
            return true;
        }
    }
    return false;
}

// the completion workers: num_iocp_completion_workers when asked; else the
// default on a bind address the workers can share, and one on the wildcard
static int iocp_workers( int asked, bool several )
{
    return rocketnet_network_threads_per_socket( asked, ROCKETNET_IOCP_DEFAULT_COMPLETION_WORKERS, several ? 0 : 1 );
}

static void * iocp_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
    const int asked = config->transport->num_iocp_completion_workers;
    const bool several = builtin_bind_takes_several( bind );
    const int workers = iocp_workers( asked, several );
    if ( workers < 1 || workers > ROCKETNET_IOCP_MAX_WORKERS )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE );
        rocketnet_warn( "iocp transport refused: num_iocp_completion_workers %d is outside 1..%d", asked, ROCKETNET_IOCP_MAX_WORKERS );
        return NULL;
    }
    if ( asked == 0 && !several )
    {
        rocketnet_warn( "iocp transport: running 1 completion worker because the bind address is the wildcard or IPv4-mapped. "
                        "The default of %d completion workers needs a specific local address (the send threads run either way): to reach "
                        "10 Gb/s set bind_ipv4_address or bind_ipv6_address (ROCKETNET_SERVER_BIND_IPV4_ADDRESS, "
                        "ROCKETNET_SERVER_BIND_IPV6_ADDRESS) to the network card's address. To run 1 completion worker without this "
                        "warning, set num_iocp_completion_workers (ROCKETNET_SERVER_NUM_IOCP_COMPLETION_WORKERS) to 1",
                        ROCKETNET_IOCP_DEFAULT_COMPLETION_WORKERS );
    }
    const int send_threads = config->transport->num_iocp_send_threads;

#if ROCKETNET_DEV
    rocketnet_server_iocp_t * iocp = iocp_create_function( context, bind, workers, send_threads, config->transport->max_clients, 0, 0, config->status, config->transport->low_bandwidth != 0 );
#else // #if ROCKETNET_DEV
    rocketnet_server_iocp_t * iocp = rocketnet_server_iocp_create_threads( context, bind, workers, send_threads, config->transport->max_clients, config->status, config->transport->low_bandwidth != 0 );
#endif // #if ROCKETNET_DEV

    // the completion workers refuse what main's stateless rungs would, before
    // it takes a bank slot (rocketnet_receive_prefilter)

    if ( iocp )
    {
        rocketnet_server_iocp_set_packet_filter( iocp, config->transport->packet_filter );
    }
    return iocp;
}

static void iocp_destroy( void * transport ) { rocketnet_server_iocp_destroy( (rocketnet_server_iocp_t *) transport ); }

static void iocp_stop( void * transport )
{
    rocketnet_server_iocp_stop( (rocketnet_server_iocp_t *) transport );
}

static bool iocp_stopped( void * transport )
{
    return rocketnet_server_iocp_stopped( (rocketnet_server_iocp_t *) transport );
}

ROCKETNET_STAGED_ADAPTER( iocp, rocketnet_server_iocp_t, rocketnet_server_iocp )

static uint64_t iocp_send_failures( void * transport )
{
    // SEND_FAILED: the transport's own count of datagrams a refused post or a failed
    // send completion dropped (ROCKETNET_COUNTER_IOCP_SEND_FAILED)

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_iocp_counters( (rocketnet_server_iocp_t *) transport, counters );
    return counters[ROCKETNET_COUNTER_IOCP_SEND_FAILED];
}

static void iocp_receive_drops( void * transport, uint64_t * too_short, uint64_t * too_large )
{
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_iocp_counters( (rocketnet_server_iocp_t *) transport, counters );
    *too_short = counters[ROCKETNET_COUNTER_IOCP_RECEIVE_TOO_SHORT];
    *too_large = counters[ROCKETNET_COUNTER_IOCP_RECEIVE_TOO_LARGE];
}

static void iocp_receive_drop_totals( void * transport, uint64_t * values )
{
    rocketnet_server_iocp_receive_drop_totals( (rocketnet_server_iocp_t *) transport, values );
}

// the send lanes are the server's send queues: the protocol reserve is held
// in the lane each client's frames stage in

ROCKETNET_STATIC_ASSERT( ROCKETNET_IOCP_MAX_LANES <= ROCKETNET_SERVER_MAX_SEND_QUEUES, "every send lane must be a queue the server's reserve can hold" );

static int iocp_send_queues( void * transport )
{
    return rocketnet_server_iocp_send_lane_count( (rocketnet_server_iocp_t *) transport );
}

static int iocp_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_iocp_send_lane( (rocketnet_server_iocp_t *) transport, to );
}

static int iocp_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_iocp_send_lane_room( (rocketnet_server_iocp_t *) transport, queue );
}

static const rocketnet_server_transport_io_operations_t iocp_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE,
    iocp_create, iocp_destroy, iocp_stop, iocp_stopped,
    iocp_start, iocp_finish, iocp_abort, iocp_flush, iocp_receive, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, iocp_send_failures, NULL, iocp_send_room, iocp_send_idle, NULL, iocp_receive_drop_totals,
    iocp_send_queues, iocp_send_queue_of, iocp_send_room_queue
};

// the client column is the iocp client (sdk/rocketnet_client_iocp_windows.cpp):
// its own completion port, never this server's
extern const rocketnet_transport_backend_t rocketnet_iocp_transport = { &iocp_operations, &rocketnet_client_iocp_operations };

#include "rocketnet_server_rio.h"

// The lanes the server runs, for the memory plan and for create alike: one
// answer, rocketnet_rio_lanes_for (sdk/rocketnet_network_threads.h), with the
// development library's ROCKETNET_TEST_RIO_LANES read here once, so the plan
// sizes the lanes create makes.
static int rio_lanes( int asked, bool several )
{
    int test_lanes = 0;
#if ROCKETNET_DEV
    char text[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    if ( rocketnet_platform_getenv( "ROCKETNET_TEST_RIO_LANES", text, sizeof( text ) ) > 0 )
    {
        test_lanes = atoi( text );
    }
#endif // #if ROCKETNET_DEV
    return rocketnet_rio_lanes_for( asked, several ? 1 : 0, test_lanes );
}

// every lane's worker prefilters with the server's packet filter
static void * rio_create( void * context, const rocketnet_server_transport_io_config_t * config, rocketnet_address_t * bind )
{
    const int asked = config->transport->num_rio_lanes;
    if ( !rocketnet_server_rio_lane_count( asked ) )
    {
        rocketnet_create_status( config->status, ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE );
        rocketnet_warn( "rio transport refused: num_rio_lanes %d is outside 1..%d", asked, ROCKETNET_RIO_MAX_LANES );
        return NULL;
    }
    const bool several = builtin_bind_takes_several( bind );
    if ( asked == 0 && !several )
    {
        rocketnet_warn( "rio transport: running 1 lane because the bind address is the wildcard or IPv4-mapped. "
                        "The default of %d lanes needs a specific local address: to reach 10 Gb/s set bind_ipv4_address or "
                        "bind_ipv6_address (ROCKETNET_SERVER_BIND_IPV4_ADDRESS, ROCKETNET_SERVER_BIND_IPV6_ADDRESS) to the network "
                        "card's address. To run 1 lane without this warning, set num_rio_lanes (ROCKETNET_SERVER_NUM_RIO_LANES) to 1",
                        ROCKETNET_RIO_DEFAULT_LANES );
    }
    rocketnet_server_rio_options_t options;
    options.lanes = rio_lanes( asked, several );
    options.packet_filter = config->transport->packet_filter;
    options.low_bandwidth = config->transport->low_bandwidth != 0;
#if ROCKETNET_DEV
    return rocketnet_server_rio_create( context, bind, config->transport->max_clients, 0, config->status, &options );
#else // #if ROCKETNET_DEV
    return rocketnet_server_rio_create( context, bind, config->transport->max_clients, config->status, &options );
#endif // #if ROCKETNET_DEV
}

static void rio_destroy( void * transport ) { rocketnet_server_rio_destroy( (rocketnet_server_rio_t *) transport ); }

static void rio_stop( void * transport )
{
    rocketnet_server_rio_stop( (rocketnet_server_rio_t *) transport );
}

static bool rio_stopped( void * transport )
{
    return rocketnet_server_rio_stopped( (rocketnet_server_rio_t *) transport );
}

ROCKETNET_STAGED_ADAPTER( rio, rocketnet_server_rio_t, rocketnet_server_rio )

static uint64_t rio_send_failures( void * transport )
{
    // SEND_FAILED: the transport's own count of datagrams a refused post or a failed
    // send completion dropped (ROCKETNET_COUNTER_RIO_SEND_FAILED)

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( (rocketnet_server_rio_t *) transport, counters );
    return counters[ROCKETNET_COUNTER_RIO_SEND_FAILED];
}

static void rio_receive_drop_totals( void * transport, uint64_t * values )
{
    // the lanes' worker tallies (the prefilter's refusals by reason, and
    // datagrams with no room or left at stop), summed over every lane; plus
    // RECEIVE_FAILED, read from the rio row the I/O worker already counts at
    // the same site, so the pair agrees: a receive completed with an error
    // status or an unreadable source (RECEIVE_FAILED is RIO_RECEIVE_FAILED)

    rocketnet_server_rio_receive_drop_totals( (rocketnet_server_rio_t *) transport, values );
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( (rocketnet_server_rio_t *) transport, counters );
    values[ROCKETNET_RECEIVE_DROP_RECEIVE_FAILED] = counters[ROCKETNET_COUNTER_RIO_RECEIVE_FAILED];
}

// each lane is a send queue for the server's protocol send reserve
static int rio_send_queues( void * transport ) { return rocketnet_server_rio_lanes( (rocketnet_server_rio_t *) transport ); }

static int rio_send_queue_of( void * transport, const rocketnet_address_t * to )
{
    return rocketnet_server_rio_lane_of( (rocketnet_server_rio_t *) transport, to );
}

static int rio_send_room_queue( void * transport, int queue )
{
    return rocketnet_server_rio_lane_send_room( (rocketnet_server_rio_t *) transport, queue );
}

static void rio_receive_drops( void * transport, uint64_t * too_short, uint64_t * too_large )
{
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( (rocketnet_server_rio_t *) transport, counters );
    *too_short = counters[ROCKETNET_COUNTER_RIO_RECEIVE_TOO_SHORT];
    *too_large = counters[ROCKETNET_COUNTER_RIO_RECEIVE_TOO_LARGE];
}

static const rocketnet_server_transport_io_operations_t rio_operations = {
    ROCKETNET_TRANSPORT_STAGED | ROCKETNET_TRANSPORT_FLUSH_ON_UPDATE,
    rio_create, rio_destroy, rio_stop, rio_stopped,
    rio_start, rio_finish, rio_abort, rio_flush, rio_receive, NULL, NULL,
    NULL, NULL, NULL, NULL, NULL, rio_send_failures, NULL, rio_send_room, rio_send_idle, NULL, rio_receive_drop_totals,
    rio_send_queues, rio_send_queue_of, rio_send_room_queue
};

extern const rocketnet_transport_backend_t rocketnet_rio_transport = { &rio_operations, NULL };
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

#undef ROCKETNET_STAGED_ADAPTER

void rocketnet_forbid_xdp_commit()
{
    // existing public compatibility hook; the backend policy stays in this layer

#if ROCKETNET_XDP
    rocketnet_server_socket_forbid_commit();
#endif // #if ROCKETNET_XDP
}

bool rocketnet_builtin_server_memory_plan( const rocketnet_server_transport_config_t * config,
                                           const char * transport, rocketnet_server_memory_plan_t & plan )
{
    // built-in resource policy belongs beside the native adapters, never in the
    // transport. Custom transports may report their own plan without changing create.

    (void) config; // max_clients sizes the portable RX and TX banks; also read by the Linux and Windows transports below

    if ( strcmp( transport, "loopback" ) == 0 )
    {
        // nothing: the endpoint's record and queue are in the caller's hub,
        // allocated at hub create, and loopback starts no worker and opens
        // no socket

        plan.transport_io_bytes = 0;
        plan.worker_threads = 0;
        plan.sockets = 0;
    }
#if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    else if ( strcmp( transport, "msgx" ) == 0 )
    {
        // the staged msgx server: its workers' banks, the receive banks and
        // the socket table; a shared socket, a kqueue and a socket per client
        const int workers = rocketnet_network_threads_count( config->num_msgx_transmit_workers, ROCKETNET_MSGX_DEFAULT_WORKERS );
        if ( workers < 1 )
        {
            return false;
        }
        plan.transport_io_bytes = rocketnet_server_msgx_allocation_bytes( workers, config->max_clients );
        plan.worker_threads = workers + 1;
        plan.sockets = 1 + config->max_clients;

        // the shared socket asks for the shared send buffer and the receive
        // request at the client count; each client's connected socket asks for
        // the per-client request each way (rocketnet_server_msgx_create
        // and its table's open). What Darwin grants the shared socket may be
        // less (its halving walk): the estimate is what is asked
        plan.socket_buffers_planned = true;
        plan.socket_send_buffer_bytes = (uint64_t) rocketnet_server_send_buffer_request( config->max_clients, config->low_bandwidth != 0 ) +
                                        (uint64_t) config->max_clients * (uint64_t) rocketnet_server_msgx_client_buffer( config->low_bandwidth != 0 );
        plan.socket_receive_buffer_bytes = (uint64_t) rocketnet_server_transport_receive_buffer_request( "msgx", config->max_clients, config->low_bandwidth != 0 ) +
                                           (uint64_t) config->max_clients * (uint64_t) rocketnet_server_msgx_client_buffer( config->low_bandwidth != 0 );
    }
#endif // #if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    else if ( strcmp( transport, "portable" ) == 0 )
    {
#if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
        return false;
#else
        uint64_t bytes = rocketnet_memory_allocations( { sizeof( portable_server_t ),
                                                         portable_rx_storage_bytes( portable_rx_capacity( config ) ),
                                                         portable_tx_storage_bytes( portable_tx_capacity( config ) ) } );
        if ( !bytes || !rocketnet_memory_add( bytes, 1, rocketnet_platform_socket_allocation_bytes() ) ||
             !rocketnet_memory_add( bytes, 2, rocketnet_platform_wake_allocation_bytes() ) ||
             !rocketnet_memory_add( bytes, 2, rocketnet_platform_thread_allocation_bytes() ) )
        {
            return false;
        }

        plan.transport_io_bytes = bytes;
        plan.worker_threads = 2;
        plan.sockets = 1;
#endif // #if !defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    else if ( strcmp( transport, "gso" ) == 0 )
    {
        // a worker per queue, each with its own socket (rocketnet_server_gso_create)
        const int queues = rocketnet_network_threads_count( config->num_gso_workers, ROCKETNET_GSO_DEFAULT_QUEUES );
        if ( queues < 1 )
        {
            return false;
        }
        plan.transport_io_bytes = rocketnet_server_gso_allocation_bytes( queues, config->max_clients );
        plan.worker_threads = queues;
        plan.sockets = queues;
    }
    else if ( strcmp( transport, "io_uring" ) == 0 )
    {
        const int queues = rocketnet_network_threads_count( config->num_io_uring_workers, ROCKETNET_URING_DEFAULT_QUEUES );
        if ( queues < 1 )
        {
            return false;
        }
        plan.transport_io_bytes = rocketnet_server_uring_allocation_bytes( queues, config->max_clients, config->low_bandwidth != 0 );
        plan.mapped_ring_bytes = rocketnet_server_uring_mapped_bytes( queues, config->low_bandwidth != 0 );
        plan.worker_threads = queues; // a worker per queue owns its ring
        plan.sockets = queues;
    }
#if ROCKETNET_XDP
    else if ( strcmp( transport, "xdp" ) == 0 )
    {
        const int queues = rocketnet_network_threads_count( config->num_xdp_threads, ROCKETNET_XDP_DEFAULT_QUEUES );
        if ( queues < 1 )
        {
            return false;
        }
        plan.transport_io_bytes = rocketnet_server_xdp_allocation_bytes( queues, config->max_clients, config->low_bandwidth != 0 );
        plan.umem_bytes = rocketnet_xdp_umem_bytes( queues, config->low_bandwidth != 0 );
        plan.worker_threads = queues;
        plan.sockets = queues;
    }
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    else if ( strcmp( transport, "iocp" ) == 0 )
    {
        // the completion workers (iocp_workers: the default on a bind address
        // field the workers can share, else one), each with its own socket,
        // plus the send threads (num_iocp_send_threads, default
        // ROCKETNET_IOCP_SEND_THREADS or the lanes when fewer). The plan
        // refuses what create refuses for want of a size: workers outside
        // 1..ROCKETNET_IOCP_MAX_WORKERS, send threads past the lanes.

        const int workers = iocp_workers( config->num_iocp_completion_workers, builtin_config_binds_several( config ) );
        if ( workers < 1 || workers > ROCKETNET_IOCP_MAX_WORKERS )
        {
            return false;
        }
        const int send_threads =
            rocketnet_server_iocp_send_threads_for( config->num_iocp_send_threads, rocketnet_server_iocp_send_lanes( config->max_clients ) );
        plan.transport_io_bytes = rocketnet_server_iocp_allocation_bytes_threads( workers, config->num_iocp_send_threads, config->max_clients );
        if ( !plan.transport_io_bytes || !send_threads )
        {
            return false;
        }
        plan.worker_threads = workers + send_threads;
        plan.sockets = workers;
    }
    else if ( strcmp( transport, "rio" ) == 0 )
    {
        // a socket, an I/O worker and a registered region per lane
        // (rio_lanes: num_rio_lanes, else the default on a bind address field
        // the lanes can share, else one; rocketnet_server_rio_create)

        const int lanes = rio_lanes( config->num_rio_lanes, builtin_config_binds_several( config ) );
        plan.transport_io_bytes = rocketnet_server_rio_allocation_bytes( config->max_clients, lanes );

        // each lane's registered region is one rocketnet_malloc

        const uint64_t region = rocketnet_server_rio_registered_region_bytes( config->max_clients );
        if ( !lanes || !region )
        {
            return false;
        }

        plan.registered_region_bytes = 0;
        if ( !rocketnet_memory_add( plan.registered_region_bytes, (uint64_t) lanes, rocketnet_memory_allocations( { region } ) ) ||
             !plan.registered_region_bytes )
        {
            return false;
        }

        plan.worker_threads = lanes;
        plan.sockets = lanes;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    else
    {
        return false; // A custom transport's resource policy remains native to it.
    }

    // a transport that opens sockets plans their bytes; loopback opens none
    return plan.sockets == 0 || plan.transport_io_bytes != 0;
}

// the game's own datagrams (rocketnet_server_set_datagram_hooks), io_uring only
bool rocketnet_server_transport_io_set_datagram_hooks( const rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                       const rocketnet_server_datagram_hooks_t * hooks )
{
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    if ( operations == &io_uring_operations )
    {
        return rocketnet_server_uring_set_datagram_hooks( (rocketnet_server_uring_t *) transport, hooks );
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    (void) operations;
    (void) transport;
    (void) hooks;
    return false;
}

bool rocketnet_server_transport_io_receive_drops( const rocketnet_server_transport_io_operations_t * operations,
                                                  void * transport, uint64_t * too_short, uint64_t * too_large )
{
    // builtin-only receive-drop hook. Match the operations table, not a configured
    // name, so custom transports retain their own counter policy without a cast.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    if ( operations == &io_uring_operations )
    {
        io_uring_receive_drops( transport, too_short, too_large );
    }
    else
    {
        return false;
    }

    return true;
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    // match the transport-counter promise in rocketnet_server_transport.cpp.

    if ( operations == &iocp_operations )
    {
        iocp_receive_drops( transport, too_short, too_large );
    }
    else if ( operations == &rio_operations )
    {
        rio_receive_drops( transport, too_short, too_large );
    }
    else
    {
        return false;
    }

    return true;
#else
    (void) operations;
    (void) transport;
    (void) too_short;
    (void) too_large;

    return false;
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
}

bool rocketnet_server_transport_io_receive_frames_dropped( const rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                           uint64_t * dropped )
{
    // builtin-only, matched on the operations table as receive_drops is: the
    // xdp transport's frames its userspace receive, or the kernel on its
    // sockets, dropped before a UDP datagram was read from them
    // (XDP_RECEIVE_FRAME_DROPPED)

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    if ( operations == &xdp_operations )
    {
        *dropped = rocketnet_server_socket_receive_dropped( (rocketnet_server_socket_t *) transport );
        return true;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    (void) operations;
    (void) transport;
    (void) dropped;

    return false;
}

bool rocketnet_server_transport_io_transport_counters( const rocketnet_server_transport_io_operations_t * operations, void * transport, uint64_t * values )
{
    // builtin-only, matched on the operations table as receive_drops is: the
    // transport's own counts are rows of the public table (the GSO_, URING_,
    // IOCP_ and RIO_ rows, XDP_PIN_REFUSALS and PORTABLE_PIN_REFUSALS of
    // sdk/rocketnet_counters.h);
    // the transport writes its rows of values, an array of
    // ROCKETNET_NUM_COUNTERS, and nothing else

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_XDP
    if ( operations == &xdp_operations )
    {
        values[ROCKETNET_COUNTER_XDP_PIN_REFUSALS] = rocketnet_server_socket_pin_refusals( (rocketnet_server_socket_t *) transport );
        return true;
    }
#endif // #if ROCKETNET_XDP
    if ( operations == &gso_operations )
    {
        rocketnet_server_gso_counters( (rocketnet_server_gso_t *) transport, values );
        return true;
    }
    if ( operations == &io_uring_operations )
    {
        rocketnet_server_uring_counters( (rocketnet_server_uring_t *) transport, values );
        return true;
    }
    if ( operations == &portable_server_operations )
    {
        // the portable server: its workers' refused pins
        values[ROCKETNET_COUNTER_PORTABLE_PIN_REFUSALS] = ( (portable_server_t *) transport )->pin_refusals.load( std::memory_order_relaxed );
        return true;
    }
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    if ( operations == &iocp_operations )
    {
        rocketnet_server_iocp_counters( (rocketnet_server_iocp_t *) transport, values );
        return true;
    }
    if ( operations == &rio_operations )
    {
        rocketnet_server_rio_counters( (rocketnet_server_rio_t *) transport, values );
        return true;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    (void) operations;
    (void) transport;
    (void) values;

    return false;
}

bool rocketnet_server_transport_io_replay_counts( const rocketnet_server_transport_io_operations_t * operations, void * transport, uint64_t * commit_failed,
                                                  uint64_t * greetings_held )
{
    // builtin-only, matched on the operations table as receive_frames_dropped
    // is: the xdp transport's replay writer, the forgets and marks its commit
    // could not apply (XDP_REPLAY_COMMIT_FAILED) and the keep-alives held for
    // a first mark not yet applied (XDP_REPLAY_GREETING_HELD)

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    if ( operations == &xdp_operations )
    {
        *commit_failed = rocketnet_server_socket_replay_commit_failures( (rocketnet_server_socket_t *) transport );
        *greetings_held = rocketnet_server_socket_replay_greetings_held( (rocketnet_server_socket_t *) transport );
        return true;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    (void) operations;
    (void) transport;
    (void) commit_failed;
    (void) greetings_held;

    return false;
}

#if ROCKETNET_DEV && defined( __linux__ )
// runs portable_place_worker for worker 0 or 1 on a portable server with no
// socket and no thread, with the affinity calls faked: online cpus online,
// the inherited mask cpus 0 .. cpus - 1 (less cpu 0 when without_cpu_zero),
// the single cpu pin refused when refuse_pin, every set refused when
// refuse_all. Writes the row PORTABLE_PIN_REFUSALS as dispatch reads it
// (given the portable table and this instance: the test's own reader, through
// the server's counter fold), the left flag, the pinned cpu (or NONE), how many affinity
// sets the worker made, and the lowest cpu of the last set it was granted
// (-1 for none). No real thread's affinity changes.

typedef bool rocketnet_portable_server_test_transport_counters_t( const rocketnet_server_transport_io_operations_t * operations, void * transport,
                                                                  uint64_t * values );

bool rocketnet_portable_server_test_place_worker( rocketnet_portable_server_test_transport_counters_t * dispatch, int worker, int num_os_cpus, bool reserve_cpu_0, int online, int cpus, bool without_cpu_zero, bool refuse_pin,
                                                  bool refuse_all, uint64_t * row, bool * left_on_core_zero, int * pinned_cpu, int * set_calls,
                                                  int * granted_first )
{
    if ( !dispatch || worker < 0 || worker >= PORTABLE_WORKERS || !row || !left_on_core_zero || !pinned_cpu || !set_calls || !granted_first )
    {
        return false;
    }
    void * storage = rocketnet_malloc( NULL, sizeof( portable_server_t ) );
    if ( !storage )
    {
        return false;
    }
    portable_server_t * server = new ( storage ) portable_server_t();
    server->num_os_cpus = num_os_cpus > 1 ? num_os_cpus : 1;
    server->reserve_cpu_0 = reserve_cpu_0;

    portable_fake_cpus = cpus;
    portable_fake_without_cpu_zero = without_cpu_zero;
    portable_fake_refuse_pin = refuse_pin;
    portable_fake_refuse_all = refuse_all;
    portable_fake_set_calls = 0;
    portable_fake_granted_first = -1;
    const struct portable_affinity_calls_t fake = { portable_fake_get, portable_fake_set };
    portable_place_worker( server, worker, online, &fake );

    uint64_t values[ROCKETNET_NUM_COUNTERS] = {};
    const bool dispatched = dispatch( &portable_server_operations, server, values );
    *row = values[ROCKETNET_COUNTER_PORTABLE_PIN_REFUSALS];
    *left_on_core_zero = server->left_on_core_zero[worker].load( std::memory_order_relaxed );
    *pinned_cpu = server->pin_cpu[worker].load( std::memory_order_acquire );
    *set_calls = portable_fake_set_calls;
    *granted_first = portable_fake_granted_first;

    server->~portable_server_t();
    rocketnet_free( NULL, storage );
    return dispatched;
}
#endif // #if ROCKETNET_DEV && defined( __linux__ )
