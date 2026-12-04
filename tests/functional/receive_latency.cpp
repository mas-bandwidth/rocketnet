/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    Receive latency: a functional test (real sockets on 127.0.0.1, real time,
    threads) of how many updates a message waits between its send and the
    receive call that returns it. Over loopback the wire takes microseconds,
    so a message sent well inside a frame must be returned by the first update
    after its send. A transport whose worker-to-main handoff holds a datagram
    back returns it one update late (sdk/rocketnet_receive_delivery_check.h is
    the same rule as a unit test, with no time).

    The server updates at RECEIVE_LATENCY_RATE on the case's thread and the two
    clients run on a second thread. Each frame, every message goes out at 15%
    and again at 55% of the frame, so the receiver's handoff gets two datagrams
    a frame some time apart. Each row is one transport pair and one direction,
    and is one case:

      server  each client sends the server a message at both phases, timed
              from the server's update; the receive call is the server's
              update.
      client  the server sends each client a message at both phases, between
              its updates; the clients update on their own thread at 75% of
              the frame, and the receive call is the client's update. The
              row measures the client transport it names (the I/O thread's
              receive handoff, sdk/rocketnet_receive_handoff.h); its server
              may be any. The clients keep updating until two updates have
              begun after the server's last send, the later a full update
              after it (at most `frames` updates more): a host that stalls
              the server's thread delays its sends,
              and a send made after the clients' last update would otherwise
              count as never arrived when nothing dropped it.

    A message is late when the receive call that returned it is not the first
    one to begin after its send. The case asserts on the count of late
    messages, never on wall time: at most RECEIVE_LATENCY_LATE_PERCENT of them.
    A rule that holds datagrams back an update makes at least the second
    message of each frame late (half of all, and nearly all in practice); a
    loaded runner that stalls a thread for a fifth of a frame makes a few late.
    A probe thread beside the measurement records the host's stalls (its own
    late wakes, and its own datagrams slow or lost on the loopback path); the bound
    holds on the messages no stall touched, and an attempt over it only through
    stalled ones is VOID and runs again (RECEIVE_LATENCY_ATTEMPTS; every attempt
    VOID fails the case as VOID).
    It also requires every message to arrive. A client row in a DEV build also
    requires that the clients' update opened no session packet on its own
    thread (rocketnet_crypto_tally): once connected, the I/O thread opens
    every payload (proofs/tla/RNClientIoDecrypt.tla OpenPayloads).
    ROCKETNET_RECEIVE_LATENCY_REPORT names a file each run appends its counts
    to, for a repeated run (a passing case's output is not shown). To add a
    transport, add a row to receive_latency_rows and register its case in
    rocketnet_functional_tests.cpp.

    The xdp row runs only where the veth cases run (root in the xdp guest,
    rocketnet_test_xdp_veth_runs_here): the server binds the near end of the
    case's veth pair, and the clients connect from the far end's network
    namespace, where their sockets stay for the case.
*/

#include "../../examples/shutdown.h"
#include "../time_scale.h"
#include "../token_string.h"
#include "rocketnet.h"
#include "rocketnet_crypto_tally.h"
#include "rocketnet_driver.h"
#include "rocketnet_internal.h"
#include "rocketnet_platform.h"

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
#include "../native_shutdown.h"
#include "rocketnet_server_socket.h"
#include <fcntl.h>
#include <sched.h>
#include <unistd.h>
struct rocketnet_server_transport_t * rocketnet_xdp_veth_start( bool ipv6, const char * case_name, char * server_address, size_t server_address_bytes );
void rocketnet_xdp_veth_note_server( struct rocketnet_server_transport_t * server );
void rocketnet_xdp_veth_pair_down( struct rocketnet_server_transport_t * destroyed );
const char * rocketnet_xdp_veth_netns_path();
const char * rocketnet_xdp_veth_host( bool ipv6, bool far );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>

// at a case time scale of 1; a scaled run (Debug, sanitizers, emulation)
// slows the rate and shortens the run by its scale, so a thread the host
// stalls for a third of a frame stays as rare and the case's wall time stays
// about five seconds
#define RECEIVE_LATENCY_RATE 20.0
#define RECEIVE_LATENCY_FRAMES 100
#define RECEIVE_LATENCY_MIN_FRAMES 20
#define RECEIVE_LATENCY_CLIENTS 2
#define RECEIVE_LATENCY_PHASES 2
#define RECEIVE_LATENCY_CLIENT_PHASE 0.75
#define RECEIVE_LATENCY_LATE_PERCENT 10
#define RECEIVE_LATENCY_PROTOCOL_ID 0x524c4154454e4359ULL

// the host-stall probe beside the measurement: a thread that sleeps
// RECEIVE_LATENCY_PROBE_SLEEP at a time and records every wake that came
// RECEIVE_LATENCY_STALL_FRACTION of a frame or more past its due (the
// slack a message sent at the later phase has before the next update is
// 0.45 of a frame). An enforced row that is over the late bound only because
// of messages whose due window such a stall overlapped measured the host,
// not the transport: the attempt is VOID and runs again, at most
// RECEIVE_LATENCY_ATTEMPTS times, and a case whose every attempt was VOID
// fails as VOID. Late messages the host did not stall are held to the same
// bound in every attempt, so a transport that holds datagrams back fails at
// once (Glenn's rule: a wall-clock check needs a host that can honour it)
#define RECEIVE_LATENCY_PROBE_SLEEP 0.001
#define RECEIVE_LATENCY_STALL_FRACTION 0.2
#define RECEIVE_LATENCY_ATTEMPTS 3

uint64_t rocketnet_functional_token_timestamp( uint64_t token_epoch_unix_seconds, double time );

// any filter but the published test filter, which a production library refuses
static const uint8_t receive_latency_packet_filter[ROCKETNET_PACKET_FILTER_BYTES] = { 0x52, 0x4C, 0x41, 0x54 };

enum receive_latency_direction_t
{
    RECEIVE_LATENCY_SERVER,
    RECEIVE_LATENCY_CLIENT,
};

struct receive_latency_row_t
{
    const char * name;
    const char * server_transport;
    const char * client_transport;
    enum receive_latency_direction_t direction;
    bool veth; // the server on the near end of the case's veth pair, the clients on the far end
    bool delay_enforced; // the late bound and never-arrived fail the case; false: reported only
    bool loss_counts_late; // a message that never arrived counts against the late bound instead of failing the case alone
};

// server_msgx counts a lost message as late: the row runs on macOS, where CI's
// two functional suites share one runner machine, and a test over a real UDP
// socket never asserts that every datagram arrives. The late bound stays: the
// ready-slot rule this row guards against left every message of the row a
// whole update late (400 of 400 on the studio), far past the bound. The msgx
// client is held to the same bound, with loss counted the same way: the host
// stalls of a shared runner VOID an attempt instead of passing it unmeasured
// (0 late and 0 lost in 20 runs quiet and 20 under 72 busy loops on mini-m5,
// 2026-12-04)

// the rows: one case each (rocketnet_functional_tests.cpp registers them)
static const struct receive_latency_row_t receive_latency_rows[] = {
    { "server_gso", "gso", "portable", RECEIVE_LATENCY_SERVER, false, true, false },
    { "server_io_uring", "io_uring", "portable", RECEIVE_LATENCY_SERVER, false, true, false },
    { "server_xdp", "xdp", "portable", RECEIVE_LATENCY_SERVER, true, true, false },
    { "server_rio", "rio", "portable", RECEIVE_LATENCY_SERVER, false, true, false },
    { "server_iocp", "iocp", "portable", RECEIVE_LATENCY_SERVER, false, true, false },
    { "server_msgx", "msgx", "portable", RECEIVE_LATENCY_SERVER, false, true, true },
    { "client_portable", "portable", "portable", RECEIVE_LATENCY_CLIENT, false, false, false },
    { "client_gso", "portable", "gso", RECEIVE_LATENCY_CLIENT, false, true, false },
    { "client_msgx", "portable", "msgx", RECEIVE_LATENCY_CLIENT, false, true, true },
    { "client_iocp", "iocp", "iocp", RECEIVE_LATENCY_CLIENT, false, true, false },
};

// the phase of each send in the frame
static const double receive_latency_phase[RECEIVE_LATENCY_PHASES] = { 0.15, 0.55 };

// message frame, phase, client: each message's index and sequence
static uint32_t receive_latency_sequence( int frame, int phase, int client )
{
    return (uint32_t) ( ( frame * RECEIVE_LATENCY_PHASES + phase ) * RECEIVE_LATENCY_CLIENTS + client );
}

struct receive_latency_payload_t
{
    uint32_t sequence;
    uint32_t pad;
    double send_time;
};

static void receive_latency_check( bool condition, const char * row, const char * what )
{
    if ( condition )
    {
        return;
    }
    printf( "check failed: receive latency %s: %s\n", row, what );
    fflush( stdout );
    exit( 1 );
}

// the index of the first update in times[0 .. count) that began at or after t
static int receive_latency_first_after( const std::vector<double> & times, double t )
{
    int lo = 0;
    int hi = (int) times.size();
    while ( lo < hi )
    {
        const int mid = ( lo + hi ) / 2;
        if ( times[(size_t) mid] < t )
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo;
}

// sleeps to within a millisecond of due, then spins to it
static double receive_latency_wait_until( double due )
{
    double now = rocketnet_time();
    if ( due - now > 0.002 )
    {
        rocketnet_sleep( due - now - 0.001 );
    }
    while ( ( now = rocketnet_time() ) < due )
    {
    }
    return now;
}

static bool receive_latency_send( struct rocketnet_client_t * client, uint32_t sequence, double * sent_at )
{
    struct receive_latency_payload_t payload;
    memset( &payload, 0, sizeof( payload ) );
    payload.sequence = sequence;
    if ( !rocketnet_client_can_send_message( client, 0, ROCKETNET_RELIABILITY_UNRELIABLE, (int) sizeof( payload ) ) )
    {
        return false;
    }
    uint8_t * data = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_UNRELIABLE, (int) sizeof( payload ) );
    if ( !data )
    {
        return false;
    }
    payload.send_time = rocketnet_time();
    *sent_at = payload.send_time;
    memcpy( data, &payload, sizeof( payload ) );
    if ( !rocketnet_client_finish_message( client, (int) sizeof( payload ) ) )
    {
        return false;
    }
    rocketnet_client_send_packets( client );
    return true;
}

static void receive_latency_pump( struct rocketnet_client_t * client )
{
    rocketnet_client_update( client, rocketnet_time() );
    while ( rocketnet_client_receive_messages( client ) != NULL )
    {
    }
    rocketnet_client_send_packets( client );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

// the veth row's teardown, on every path out of the case: the pair down and
// the two environment variables back as they were

static void receive_latency_veth_down( const char * name, bool restore_xdp_threads, const char * saved_xdp_threads, bool restore_os_cpus, const char * saved_os_cpus )
{
    rocketnet_xdp_veth_pair_down( NULL );
    receive_latency_check( restore_xdp_threads ? setenv( "ROCKETNET_SERVER_NUM_XDP_THREADS", saved_xdp_threads, 1 ) == 0
                                               : unsetenv( "ROCKETNET_SERVER_NUM_XDP_THREADS" ) == 0,
                           name, "xdp threads restored" );
    receive_latency_check( restore_os_cpus ? setenv( "ROCKETNET_SERVER_NUM_OS_CPUS", saved_os_cpus, 1 ) == 0 : unsetenv( "ROCKETNET_SERVER_NUM_OS_CPUS" ) == 0,
                           name, "os cpus restored" );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

// the io_uring row in a build without liburing: the transport has no
// backend, and its documented fallback (rocketnet_test_server_pin_allows_io_uring)
// runs the row on another transport, which the case does not measure
static bool receive_latency_io_uring_unbuilt( const struct receive_latency_row_t * row )
{
    return strcmp( row->server_transport, "io_uring" ) == 0 && !rocketnet_transport_definition( ROCKETNET_TRANSPORT_IO_URING )->backend;
}

// one attempt: false when it was VOID (the host stalled it), true when it
// measured the row within the bound or had nothing to measure; a measured
// failure ends the process through receive_latency_check
static bool receive_latency_run( const struct receive_latency_row_t * row, int attempt )
{
    const char * name = row->name;

    double env_scale = 1.0;
    receive_latency_check( rocketnet_test_case_env_time_scale( &env_scale ) != 0, name, "ROCKETNET_TEST_CASE_TIME_SCALE is not a number in (0, 1000]" );
    const double scale = ROCKETNET_TEST_CASE_TIME_SCALE * env_scale;
    const double rate = RECEIVE_LATENCY_RATE / scale;
    const int scaled_frames = (int) ( RECEIVE_LATENCY_FRAMES / scale );
    const int frames = scaled_frames > RECEIVE_LATENCY_MIN_FRAMES ? scaled_frames : RECEIVE_LATENCY_MIN_FRAMES;

    uint8_t seed[32];
    for ( int i = 0; i < 32; i++ )
    {
        seed[i] = (uint8_t) ( 0x6C ^ i );
    }
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    rn_test_server_key_from_seed( seed, server_key );

    struct rocketnet_server_config_t server_config;
    receive_latency_check( rocketnet_server_default_config( &server_config ) == ROCKETNET_STATUS_OK, name, "server default config" );
    server_config.protocol_id = RECEIVE_LATENCY_PROTOCOL_ID;
    memcpy( server_config.server_key, server_key, sizeof( server_config.server_key ) );
    memcpy( server_config.packet_filter, receive_latency_packet_filter, sizeof( server_config.packet_filter ) );
    server_config.transport = row->server_transport;
    server_config.max_clients = RECEIVE_LATENCY_CLIENTS;

    char bind_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES] = "127.0.0.1:0";
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    // the pair comes up with a transport of its own, which is then
    // destroyed; the server takes the near end with one xdp thread
    char saved_xdp_threads[64] = { 0 };
    char saved_os_cpus[64] = { 0 };
    const char * had_xdp_threads = getenv( "ROCKETNET_SERVER_NUM_XDP_THREADS" );
    const char * had_os_cpus = getenv( "ROCKETNET_SERVER_NUM_OS_CPUS" );
    if ( had_xdp_threads )
    {
        snprintf( saved_xdp_threads, sizeof( saved_xdp_threads ), "%s", had_xdp_threads );
    }
    if ( had_os_cpus )
    {
        snprintf( saved_os_cpus, sizeof( saved_os_cpus ), "%s", had_os_cpus );
    }
    const bool restore_xdp_threads = had_xdp_threads != NULL;
    const bool restore_os_cpus = had_os_cpus != NULL;
    if ( row->veth )
    {
        char veth_address[128];
        struct rocketnet_server_transport_t * pair = rocketnet_xdp_veth_start( false, "test_receive_latency_server_xdp", veth_address, sizeof( veth_address ) );
        receive_latency_check( pair != NULL, name, "veth pair" );
        rocketnet_xdp_veth_note_server( NULL );
        rocketnet_server_transport_stop( pair );
        for ( int i = 0; i < 100 && rocketnet_server_transport_state( pair ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; ++i )
        {
            rocketnet_server_transport_update( pair, rocketnet_platform_time() );
            rocketnet_platform_sleep( 0.001 );
        }
        rn_native_server_transport_stop_and_destroy( pair );
#if ROCKETNET_DEV
        rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV
        receive_latency_check( setenv( "ROCKETNET_SERVER_NUM_XDP_THREADS", "1", 1 ) == 0, name, "xdp threads" );
        receive_latency_check( setenv( "ROCKETNET_SERVER_NUM_OS_CPUS", "1", 1 ) == 0, name, "os cpus" );
        snprintf( bind_address, sizeof( bind_address ), "%s", veth_address ); // the pair's port, which its capture records
    }
#else  // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    receive_latency_check( !row->veth, name, "a veth row in a build without xdp" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, bind_address, NULL, &server_config, &status );
    receive_latency_check( server && status == ROCKETNET_STATUS_OK, name, "server create" );
    receive_latency_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK, name, "server start" );

    // a server row measures the server transport it names. A leg whose server
    // pin excludes it, or a host that cannot grant it, skips the row through
    // its predicate before it runs (SKIPPED with that predicate's name,
    // expected_skips.txt); a row that runs asked for a transport the leg
    // allows, so being granted another fails the case. The one fallback that
    // passes is the io_uring row's documented one
    // (rocketnet_test_server_pin_allows_io_uring): a build without liburing
    // still runs the row and the request falls to portable, which the case
    // reports and does not measure. A client row measures the client's
    // transport, so its server may be any (a leg's server pin).
    const char * server_granted = rocketnet_server_transport_name( server );
    if ( row->direction == RECEIVE_LATENCY_SERVER && ( !server_granted || strcmp( server_granted, row->server_transport ) != 0 ) )
    {
        const bool unbuilt_io_uring = receive_latency_io_uring_unbuilt( row );
        printf( "receive latency %s: granted %s, not %s: %s\n", name, server_granted ? server_granted : "none", row->server_transport,
                unbuilt_io_uring ? "io_uring is not built, so the pin falls to another transport: nothing to measure" : "the requested transport was not granted" );
        fflush( stdout );
        rn_cli_server_stop_and_destroy( server );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
        if ( row->veth )
        {
            receive_latency_veth_down( name, restore_xdp_threads, saved_xdp_threads, restore_os_cpus, saved_os_cpus );
        }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
        receive_latency_check( unbuilt_io_uring, name, "the server was granted another transport than the row measures" );
        return true;
    }

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    receive_latency_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ), name, "server address" );
    const char * server_addresses[] = { server_address };

    struct rocketnet_client_config_t client_config;
    receive_latency_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK, name, "client default config" );
    client_config.transport = row->client_transport;
    memcpy( client_config.packet_filter, receive_latency_packet_filter, sizeof( client_config.packet_filter ) );

    struct rocketnet_client_t * clients[RECEIVE_LATENCY_CLIENTS];
    for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
    {
        const uint64_t create_timestamp = rocketnet_functional_token_timestamp( 0, rocketnet_time() );
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        receive_latency_check( rn_test_production_token_string( server_key, RECEIVE_LATENCY_PROTOCOL_ID, server_addresses, 1, (uint64_t) c + 1,
                                                                create_timestamp, create_timestamp + 120, 10, NULL, token ) == ROCKETNET_STATUS_OK,
                               name, "connect token" );
        clients[c] = rocketnet_client_create( NULL, &client_config, &status );
        receive_latency_check( clients[c] && status == ROCKETNET_STATUS_OK, name, "client create" );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
        if ( row->veth )
        {
            // the client's socket opens in the far namespace and stays there
            const int self_ns = open( "/proc/self/ns/net", O_RDONLY );
            const int far_ns = open( rocketnet_xdp_veth_netns_path(), O_RDONLY );
            receive_latency_check( self_ns >= 0 && far_ns >= 0 && setns( far_ns, CLONE_NEWNET ) == 0, name, "enter the far namespace" );
            status = rocketnet_client_connect( clients[c], token );
            receive_latency_check( setns( self_ns, CLONE_NEWNET ) == 0, name, "leave the far namespace" );
            close( self_ns );
            close( far_ns );
            receive_latency_check( status == ROCKETNET_STATUS_OK, name, "client connect" );
            continue;
        }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
        receive_latency_check( rocketnet_client_connect( clients[c], token ) == ROCKETNET_STATUS_OK, name, "client connect" );
    }

    // connect, both sides on this thread

    const double connect_deadline = rocketnet_time() + 10.0;
    for ( ;; )
    {
        rocketnet_server_update( server, rocketnet_time() );
        while ( rocketnet_server_receive_messages( server ) != NULL )
        {
        }
        rocketnet_server_send_packets( server );
        int connected = 0;
        for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
        {
            receive_latency_pump( clients[c] );
            connected += rocketnet_client_state( clients[c] ) == ROCKETNET_CLIENT_STATE_CONNECTED;
        }
        if ( connected == RECEIVE_LATENCY_CLIENTS )
        {
            break;
        }
        receive_latency_check( rocketnet_time() < connect_deadline, name, "clients did not connect within 10 s" );
        rocketnet_sleep( 0.001 );
    }

    int slot[RECEIVE_LATENCY_CLIENTS];
    for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
    {
        slot[c] = rocketnet_client_index( clients[c] );
        receive_latency_check( slot[c] >= 0, name, "client has no slot" );
    }

    // a client row measures the client transport it names, and is registered
    // only where that transport ships and no pin excludes it: a client
    // granted any other transport fails the row, so a leg meant to measure it
    // never passes having measured something else
    if ( row->direction == RECEIVE_LATENCY_CLIENT )
    {
        for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
        {
            const char * granted = rocketnet_client_transport_name( clients[c] );
            if ( !granted || strcmp( granted, row->client_transport ) != 0 )
            {
                printf( "receive latency %s: client %d granted %s, not %s\n", name, c, granted ? granted : "none", row->client_transport );
                fflush( stdout );
                receive_latency_check( false, name, "the client was granted another transport than the row measures" );
            }
        }
    }

    const int total = frames * RECEIVE_LATENCY_PHASES * RECEIVE_LATENCY_CLIENTS;
    std::vector<double> send_time( (size_t) total, 0.0 );
    std::vector<int> received_at( (size_t) total, -1 );
    // each message's send time as its sender took it, whether or not it
    // arrived (written by the sending thread, read after the join)
    std::vector<double> sent_at( (size_t) total, 0.0 );
    // both sides update frames + 2 times, the last two after the last send;
    // in a client row the clients go on until two of their updates have begun
    // after the server's last send, at most frames updates more
    std::vector<double> server_update( (size_t) frames + 2, 0.0 );
    std::vector<double> client_update;
    client_update.reserve( (size_t) frames * 2 + 2 );
    // a client row: the time of the server's last send, 0 until it is made
    std::atomic<double> server_last_send( 0.0 );

    // the server's update starts, published to the client thread
    std::atomic<int> server_updates( 0 );
    std::atomic<double> last_update( 0.0 );
    std::atomic<bool> stop( false );
    // the session packets the clients' update opened on the client thread.
    // The I/O thread passes a payload raw, and update opens it, when it read
    // the payload before it saw the client connected (rocketnet_client_io_open_payloads):
    // the connect window's fallback, which can reach update after the connect
    // loop has ended, and any payload read while its view of that word still
    // lags the store. Records reach update in arrival order and the view only
    // goes from 0 to 1, so every such payload reaches update no later than the
    // first payload the I/O thread opened. An update that delivers a measured
    // message and opens nothing has received an opened payload: from then on
    // that client's update opens nothing more.
    uint64_t client_window_opens = 0;
    uint64_t client_steady_opens = 0;
#if ROCKETNET_DEV
    bool client_delivered[RECEIVE_LATENCY_CLIENTS] = {};
#endif // #if ROCKETNET_DEV

    const double start = rocketnet_time() + 0.1;

    // the host-stall probe, from before the first update to after the last:
    // each wake RECEIVE_LATENCY_STALL_FRACTION of a frame or more past its due
    // is a stall, [the sleep's start, the wake]
    struct receive_latency_stall_t
    {
        double begin;
        double end;
    };
    std::vector<struct receive_latency_stall_t> stalls;
    std::atomic<bool> probe_stop( false );
    const double stall_seconds = RECEIVE_LATENCY_STALL_FRACTION / rate;
    // the loopback path itself: each probe wake sends a numbered datagram
    // between two sockets of the probe's own on 127.0.0.1, and every one that
    // takes the stall fraction or more to come back up, or never comes back,
    // is a stall [its send, the read that saw it]. A host busy on its loopback
    // path (two functional suites at once on one host, 2026-12-04) delays
    // every datagram there by more than a sleeping thread's wake shows
    struct rocketnet_address_t probe_address;
    receive_latency_check( rocketnet_address_parse( &probe_address, "127.0.0.1:0" ), name, "probe address" );
    struct rocketnet_platform_socket_t * probe_receiver =
        rocketnet_platform_socket_create( NULL, &probe_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, 65536, 65536 );
    struct rocketnet_address_t probe_sender_address;
    receive_latency_check( rocketnet_address_parse( &probe_sender_address, "127.0.0.1:0" ), name, "probe address" );
    struct rocketnet_platform_socket_t * probe_sender =
        rocketnet_platform_socket_create( NULL, &probe_sender_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, 65536, 65536 );
    receive_latency_check( probe_receiver && probe_sender, name, "probe sockets" );
    double probe_transit_max = 0.0;
    uint64_t probe_sent = 0;
    uint64_t probe_lost = 0;
    std::thread probe_thread( [&]()
                              {
        std::vector<double> probe_send_time;
        uint64_t expected = 0;
        double before = rocketnet_time();
        while ( !probe_stop.load() )
        {
            rocketnet_sleep( RECEIVE_LATENCY_PROBE_SLEEP );
            const double after = rocketnet_time();
            if ( after - before - RECEIVE_LATENCY_PROBE_SLEEP >= stall_seconds )
            {
                stalls.push_back( { before, after } );
            }
            before = after;

            uint64_t sequence = (uint64_t) probe_send_time.size();
            probe_send_time.push_back( after );
            rocketnet_platform_socket_send_packet( probe_sender, &probe_address, &sequence, (int) sizeof( sequence ) );
            for ( ;; )
            {
                struct rocketnet_address_t from;
                uint64_t got = 0;
                if ( rocketnet_platform_socket_receive_packet( probe_receiver, &from, &got, (int) sizeof( got ) ) != (int) sizeof( got ) )
                {
                    break;
                }
                const double now = rocketnet_time();
                if ( got < expected || got >= (uint64_t) probe_send_time.size() )
                {
                    continue;
                }
                for ( uint64_t missing = expected; missing < got; missing++ )
                {
                    stalls.push_back( { probe_send_time[(size_t) missing], now } );
                    probe_lost++;
                }
                const double transit = now - probe_send_time[(size_t) got];
                probe_transit_max = transit > probe_transit_max ? transit : probe_transit_max;
                if ( transit >= stall_seconds )
                {
                    stalls.push_back( { probe_send_time[(size_t) got], now } );
                }
                expected = got + 1;
            }
        }
        probe_sent = (uint64_t) probe_send_time.size(); } );

    std::thread client_thread( [&]()
                               {
        if ( row->direction == RECEIVE_LATENCY_SERVER )
        {
            // each frame: every client sends at each phase, timed from the
            // server's update. A frame the thread missed (the host stalled it
            // past an update) is sent at once, so every message is still
            // sent; its lateness is measured from its own send time
            int sent_frame = -1;
            while ( !stop.load() )
            {
                for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
                {
                    receive_latency_pump( clients[c] );
                }
                const int k = server_updates.load() - 1;
                const int last = k < frames ? k : frames - 1;
                for ( int f = sent_frame + 1; f <= last; f++ )
                {
                    const double begun = last_update.load();
                    for ( int phase = 0; phase < RECEIVE_LATENCY_PHASES; phase++ )
                    {
                        if ( f == k )
                        {
                            receive_latency_wait_until( begun + receive_latency_phase[phase] / rate );
                        }
                        for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
                        {
                            const uint32_t sequence = receive_latency_sequence( f, phase, c );
                            receive_latency_check( receive_latency_send( clients[c], sequence, &sent_at[sequence] ), name, "client send refused" );
                        }
                    }
                    sent_frame = f;
                }
                rocketnet_sleep( 0.0005 );
            }
            return;
        }

        // client direction: the clients update late in each frame, at least
        // frames + 2 times, and on until two updates have begun after the
        // server's last send, the later a full update after it (a stalled
        // client thread catching up runs updates back to back), at most
        // frames updates more
        for ( int j = 0; j < frames * 2 + 2; j++ )
        {
            if ( j >= frames + 2 )
            {
                const double last_send = server_last_send.load();
                if ( last_send > 0.0 && client_update[(size_t) j - 2] >= last_send && client_update[(size_t) j - 1] >= last_send + 1.0 / rate )
                {
                    break;
                }
            }
            const double now = receive_latency_wait_until( start + ( j + RECEIVE_LATENCY_CLIENT_PHASE ) / rate );
            client_update.push_back( now );
            for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
            {
#if ROCKETNET_DEV
                const uint64_t opens_before = rocketnet_crypto_tally_get().aead_open;
#endif // #if ROCKETNET_DEV
                rocketnet_client_update( clients[c], now );
                bool delivered = false;
                const struct rocketnet_message_batch_t * batch;
                while ( ( batch = rocketnet_client_receive_messages( clients[c] ) ) != NULL )
                {
                    for ( int i = 0; i < batch->num_messages; i++ )
                    {
                        struct receive_latency_payload_t payload;
                        if ( batch->bytes[i] != (int) sizeof( payload ) )
                        {
                            continue;
                        }
                        memcpy( &payload, batch->data[i], sizeof( payload ) );
                        if ( payload.sequence < (uint32_t) total )
                        {
                            delivered = true;
                        }
                        if ( payload.sequence < (uint32_t) total && received_at[payload.sequence] < 0 )
                        {
                            received_at[payload.sequence] = j;
                            send_time[payload.sequence] = payload.send_time;
                        }
                    }
                }
                rocketnet_client_send_packets( clients[c] );
#if ROCKETNET_DEV
                const uint64_t opens = rocketnet_crypto_tally_get().aead_open - opens_before;
                if ( client_delivered[c] )
                {
                    client_steady_opens += opens;
                }
                else
                {
                    client_window_opens += opens;
                }
                client_delivered[c] = client_delivered[c] || ( delivered && opens == 0 );
#else  // #if ROCKETNET_DEV
                (void) delivered;
#endif // #if ROCKETNET_DEV
            }
        } } );

    // the server, on an absolute schedule

    for ( int k = 0; k < frames + 2; k++ )
    {
        const double now = receive_latency_wait_until( start + (double) k / rate );
        server_update[(size_t) k] = now;
        rocketnet_server_update( server, now );
        const struct rocketnet_message_batch_t * batch;
        while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
        {
            for ( int i = 0; i < batch->num_messages; i++ )
            {
                struct receive_latency_payload_t payload;
                if ( row->direction != RECEIVE_LATENCY_SERVER || batch->bytes[i] != (int) sizeof( payload ) )
                {
                    continue;
                }
                memcpy( &payload, batch->data[i], sizeof( payload ) );
                if ( payload.sequence < (uint32_t) total && received_at[payload.sequence] < 0 )
                {
                    received_at[payload.sequence] = k;
                    send_time[payload.sequence] = payload.send_time;
                }
            }
        }
        rocketnet_server_send_packets( server );
        if ( row->direction == RECEIVE_LATENCY_CLIENT && k < frames )
        {
            // each frame: the server sends every client a message at each phase
            for ( int phase = 0; phase < RECEIVE_LATENCY_PHASES; phase++ )
            {
                receive_latency_wait_until( now + receive_latency_phase[phase] / rate );
                for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
                {
                    struct receive_latency_payload_t payload;
                    memset( &payload, 0, sizeof( payload ) );
                    payload.sequence = receive_latency_sequence( k, phase, c );
                    payload.send_time = rocketnet_time();
                    sent_at[payload.sequence] = payload.send_time;
                    uint8_t * data = rocketnet_server_start_message( server, (uint64_t) slot[c], 0, ROCKETNET_RELIABILITY_UNRELIABLE, (int) sizeof( payload ) );
                    receive_latency_check( data != NULL, name, "server send refused" );
                    memcpy( data, &payload, sizeof( payload ) );
                    receive_latency_check( rocketnet_server_finish_message( server, (int) sizeof( payload ) ) != 0, name, "server finish refused" );
                }
                rocketnet_server_send_packets( server );
            }
            if ( k == frames - 1 )
            {
                server_last_send.store( rocketnet_time() );
            }
        }
        last_update.store( now );
        server_updates.store( k + 1 );
    }

    stop.store( true );
    client_thread.join();
    probe_stop.store( true );
    probe_thread.join();
    rocketnet_platform_socket_destroy( probe_sender );
    rocketnet_platform_socket_destroy( probe_receiver );

    // count: a message is late when the update that returned it is not the
    // first to begin after its send

    const std::vector<double> & updates = row->direction == RECEIVE_LATENCY_SERVER ? server_update : client_update;
    // a late (or, where loss counts late, lost) message is stalled when a
    // probe stall overlaps its due window: from a frame before its send (the
    // backlog a stall leaves: the sender's catch-up and the receiver's banked
    // reads) to the first update after it, the one that should have returned it
    auto stalled = [&]( double sent ) -> bool
    {
        const int due = receive_latency_first_after( updates, sent );
        const double due_time = due < (int) updates.size() ? updates[(size_t) due] : sent + 1.0 / rate;
        for ( const struct receive_latency_stall_t & stall : stalls )
        {
            if ( stall.begin < due_time && stall.end > sent - 1.0 / rate )
            {
                return true;
            }
        }
        return false;
    };

    int late = 0;
    int lost = 0;
    int late_stalled = 0;
    int lost_stalled = 0;
    double sum = 0.0;
    double worst = 0.0;
    for ( int s = 0; s < total; s++ )
    {
        if ( received_at[(size_t) s] < 0 )
        {
            lost++;
            lost_stalled += stalled( sent_at[(size_t) s] ) ? 1 : 0;
            continue;
        }
        const int due = receive_latency_first_after( updates, send_time[(size_t) s] );
        late += received_at[(size_t) s] > due ? 1 : 0;
        late_stalled += received_at[(size_t) s] > due && stalled( send_time[(size_t) s] ) ? 1 : 0;
        const double wait = ( updates[(size_t) received_at[(size_t) s]] - send_time[(size_t) s] ) * rate;
        sum += wait;
        worst = wait > worst ? wait : worst;
    }

    // wait is in updates; reported in milliseconds at the rate run, updates after
    const double mean = total > lost ? sum / ( total - lost ) : 0.0;
    char line[256];
    snprintf( line, sizeof( line ), "receive latency %s: %d messages, %d late, %d lost, wait mean %.1f ms max %.1f ms at %.0f Hz (mean %.3f max %.3f updates)\n",
              name, total, late, lost, mean * 1000.0 / rate, worst * 1000.0 / rate, rate, mean, worst );
    printf( "%s", line );
    double longest_stall = 0.0;
    for ( const struct receive_latency_stall_t & stall : stalls )
    {
        longest_stall = stall.end - stall.begin > longest_stall ? stall.end - stall.begin : longest_stall;
    }
    char host_line[384];
    snprintf( host_line, sizeof( host_line ),
              "receive latency %s: attempt %d: host stalls of %.1f ms or more: %d, longest %.1f ms; %d late and %d lost inside one; loopback probe %llu sent, %llu "
              "lost, longest transit %.1f ms\n",
              name, attempt, stall_seconds * 1000.0, (int) stalls.size(), longest_stall * 1000.0, late_stalled, lost_stalled, (unsigned long long) probe_sent,
              (unsigned long long) probe_lost, probe_transit_max * 1000.0 );
    printf( "%s", host_line );
    if ( row->direction == RECEIVE_LATENCY_CLIENT )
    {
        printf( "receive latency %s: update opened %llu raw-fallback payloads, %llu after the I/O thread opened one\n", name,
                (unsigned long long) client_window_opens, (unsigned long long) client_steady_opens );
    }
    // the wire under the measurement: the datagrams each end handed to its
    // socket and the ones the other end's socket handed up
    char wire_line[256];
    {
        uint64_t down_sent = 0, down_received = 0, up_sent = 0, up_received = 0;
        for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
        {
            struct rocketnet_server_client_stats_t server_stats;
            rocketnet_server_client_stats( server, slot[c], &server_stats );
            struct rocketnet_client_stats_t client_stats;
            rocketnet_client_stats( clients[c], &client_stats );
            down_sent += server_stats.packets_sent;
            down_received += client_stats.packets_received;
            up_sent += client_stats.packets_sent;
            up_received += server_stats.packets_received;
        }
        snprintf( wire_line, sizeof( wire_line ), "receive latency %s: wire: down %llu sent %llu received, up %llu sent %llu received\n", name,
                  (unsigned long long) down_sent, (unsigned long long) down_received, (unsigned long long) up_sent, (unsigned long long) up_received );
    }
    printf( "%s", wire_line );
    fflush( stdout );

    // a passing case's output is not shown (tests/suite_runner.h): a repeated
    // run that wants the counts names a file to append them to
    char report[512];
    if ( rocketnet_test_getenv( "ROCKETNET_RECEIVE_LATENCY_REPORT", report, sizeof( report ) ) && report[0] != '\0' )
    {
        FILE * file = rocketnet_test_fopen( report, "a" );
        if ( file )
        {
            fputs( line, file );
            fputs( host_line, file );
            fputs( wire_line, file );
            fclose( file );
        }
    }

    for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
    {
        rn_cli_client_stop_and_destroy( clients[c], rocketnet_time() );
    }
    rn_cli_server_stop_and_destroy( server );

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    if ( row->veth )
    {
        receive_latency_veth_down( name, restore_xdp_threads, saved_xdp_threads, restore_os_cpus, saved_os_cpus );
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

    // the portable client's delay under load is reported, not enforced
    // (Glenn, 2026-11-13: "we don't care about delay if we are under load for
    // portable client")
    bool void_attempt = false;
    if ( row->delay_enforced )
    {
        int counted_late = late;
        int counted_stalled = late_stalled;
        if ( row->loss_counts_late )
        {
            counted_late += lost;
            counted_stalled += lost_stalled;
        }
        else
        {
            receive_latency_check( lost == 0, name, "a message never arrived" );
        }
        char too_late[200];
        snprintf( too_late, sizeof( too_late ), "more messages than the bound waited an extra %.1f ms at %.0f Hz (one update)%s, with no host stall in their due window",
                  1000.0 / rate, rate, row->loss_counts_late ? " or never arrived" : "" );
        // the bound holds on the messages the host did not stall, in every
        // attempt; over it only through stalled messages, the attempt is VOID
        receive_latency_check( ( counted_late - counted_stalled ) * 100 <= total * RECEIVE_LATENCY_LATE_PERCENT, name, too_late );
        if ( counted_late * 100 > total * RECEIVE_LATENCY_LATE_PERCENT )
        {
            printf( "receive latency %s: VOID attempt %d of %d: %d of the %d late%s messages waited through a host stall of %.1f ms or more beside them; "
                    "the %d the host did not stall are within the bound. This attempt measured the host, not the transport\n",
                    name, attempt, RECEIVE_LATENCY_ATTEMPTS, counted_stalled, counted_late, row->loss_counts_late ? " or lost" : "", stall_seconds * 1000.0,
                    counted_late - counted_stalled );
            fflush( stdout );
            void_attempt = true;
        }
    }
    else
    {
        // the portable client is the one row whose delay is not enforced
        receive_latency_check( strcmp( row->name, "client_portable" ) == 0, name, "a row other than the portable client has its delay unenforced" );
        printf( "receive latency %s: the delay bound and never-arrived are reported and not enforced for the portable client (owner's ruling 2026-11-13)\n", name );
        fflush( stdout );
    }
    receive_latency_check( client_steady_opens == 0, name, "a client's update opened a session packet after the I/O thread opened one: a steady-state payload passed raw" );
#if ROCKETNET_DEV
    // the check above arms only once a client's update delivers a measured
    // message while opening nothing; a client whose every payload passed raw
    // never arms it, so each client must have armed by the end of the run
    if ( row->direction == RECEIVE_LATENCY_CLIENT )
    {
        for ( int c = 0; c < RECEIVE_LATENCY_CLIENTS; c++ )
        {
            receive_latency_check( client_delivered[c], name, "a client never received a measured message its I/O thread opened: every payload passed raw" );
        }
    }
#endif // #if ROCKETNET_DEV
    return !void_attempt;
}

static void receive_latency_run_named( const char * row_name )
{
    for ( size_t i = 0; i < sizeof( receive_latency_rows ) / sizeof( receive_latency_rows[0] ); i++ )
    {
        if ( strcmp( receive_latency_rows[i].name, row_name ) == 0 )
        {
            for ( int attempt = 1; attempt <= RECEIVE_LATENCY_ATTEMPTS; attempt++ )
            {
                if ( receive_latency_run( &receive_latency_rows[i], attempt ) )
                {
                    return;
                }
            }
            receive_latency_check( false, row_name, "VOID: the host stalled every attempt past the bound, so the transport's latency was never measured on this host" );
            return;
        }
    }
    receive_latency_check( false, row_name, "no such row" );
}

void rocketnet_test_receive_latency_server_gso();
void rocketnet_test_receive_latency_server_io_uring();
void rocketnet_test_receive_latency_server_xdp();
void rocketnet_test_receive_latency_client_portable();
void rocketnet_test_receive_latency_client_gso();
void rocketnet_test_receive_latency_client_msgx();
void rocketnet_test_receive_latency_client_iocp();

void rocketnet_test_receive_latency_server_gso()
{
    receive_latency_run_named( "server_gso" );
}

void rocketnet_test_receive_latency_server_io_uring()
{
    receive_latency_run_named( "server_io_uring" );
}

void rocketnet_test_receive_latency_server_xdp()
{
    receive_latency_run_named( "server_xdp" );
}

void rocketnet_test_receive_latency_client_portable()
{
    receive_latency_run_named( "client_portable" );
}

void rocketnet_test_receive_latency_client_gso()
{
    receive_latency_run_named( "client_gso" );
}

void rocketnet_test_receive_latency_client_msgx()
{
    receive_latency_run_named( "client_msgx" );
}

void rocketnet_test_receive_latency_client_iocp()
{
    receive_latency_run_named( "client_iocp" );
}

void rocketnet_test_receive_latency_server_rio();
void rocketnet_test_receive_latency_server_iocp();

void rocketnet_test_receive_latency_server_rio()
{
    receive_latency_run_named( "server_rio" );
}

void rocketnet_test_receive_latency_server_iocp()
{
    receive_latency_run_named( "server_iocp" );
}

void rocketnet_test_receive_latency_server_msgx();

void rocketnet_test_receive_latency_server_msgx()
{
    receive_latency_run_named( "server_msgx" );
}
