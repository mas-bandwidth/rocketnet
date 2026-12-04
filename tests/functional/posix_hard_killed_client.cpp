/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    A hard-killed client or an ICMP error never stalls or degrades a receive
    (TRANSPORTS.md, ICMP errors). A UDP send to a vanished client comes back as
    ICMP port unreachable; a BSD stack reports it to the next receive on a
    connected socket as ECONNREFUSED. These cases run per server transport
    cell (macOS: portable and msgx; Linux: portable, gso, io_uring and the
    xdp veth guest cell),
    per address family, per client transport (macOS: portable and msgx;
    Linux: portable, the one client transport there):

      posix_hard_killed_client  one of four clients runs in a child process
                                (a child mode of this binary started by
                                posix_spawn) and is killed with SIGKILL
                                mid-stream; the server keeps sending to it,
                                the other three continue bidirectional receive
                                progress, the dead slot times out and frees,
                                and a fifth connects.
      posix_send_to_closed_port the server sends 1000 datagrams to a port no
                                socket holds while live clients exchange
                                traffic; no stall, no disconnect, no pause.
      posix_client_server_gone  a client sends to a closed server port, then a
                                server comes up on it and the client connects.

    and the receive seam cases inject each errno into the next recvmsg_x and
    recvmsg return and prove the drain continues and msgx stays up (macOS
    only: the seam is the msgx arm's).

    What a cell proves on Linux. Linux reports ICMP port unreachable to an
    unconnected UDP socket only when IP_RECVERR is set, and no server socket
    sets it: every server socket of the portable, gso and io_uring transports
    is unconnected, so the kernel takes each ICMP answer to a send to the
    killed child or the closed port and reports nothing to the server. The
    server cells there prove that sends drawing ICMP port unreachable (to a
    SIGKILLed client mid-stream, 1000 to a closed port, the closed-port sends
    staged on the transport's own sockets) never stall or degrade the other
    clients, that the dead slot times out and frees by the normal timeout,
    and that a fifth client connects. The client socket is connected, and
    Linux reports ICMP errors to a connected UDP socket without IP_RECVERR:
    posix_client_server_gone proves the portable client's receive takes each
    ECONNREFUSED as weather and connects once the server comes up. The io_uring
    cells register only where rocketnet_server_uring_available() is true. The
    xdp cell is the veth guest cell.

    The macOS and Linux cells live here; the file builds on every POSIX
    platform, and other platforms register no cells of their own here.
*/

#include "../native_shutdown.h"
#include "../time_scale.h"
#include "rocketnet_internal.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_layers.h"
#include "rocketnet_platform.h"
#include "rocketnet_address.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#include <errno.h>
#include <signal.h>
#include <spawn.h>
#include <unistd.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#include <mach-o/dyld.h>
#include "rocketnet_server_msgx.h"
#else
#include <sys/random.h>
#include "rocketnet_server_gso.h"
#include "rocketnet_server_uring.h"
#include <fcntl.h>
#include <sched.h>
#if ROCKETNET_XDP
#include "rocketnet_server_socket.h"
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#include <string>
#include <vector>

extern char ** environ;

// the suite's capture of the library's log lines (harness.inc), printed before
// a failed check so the error lines behind it (an errno, a refused rung) are
// in the case's output
void rocketnet_functional_log_ring_dump();

#define ROCKETNET_COUNTERS_CHECK posix_hard_killed_require
static void posix_hard_killed_check( bool condition, const char * expression, const char * function, int line )
{
    if ( condition )
    {
        return;
    }
    rocketnet_functional_log_ring_dump();
    printf( "check failed: ( %s ), function %s, file %s, line %d\n", expression, function, __FILE__, line );
    fflush( stdout );
    exit( 1 );
}
#define posix_hard_killed_require( condition ) posix_hard_killed_check( (condition), #condition, __FUNCTION__, __LINE__ )
#include "../counters_expect.h"

// The server's update interval and the original receive-gap reference: one
// interval plus 50 ms. Keep reporting it for comparison, but do not make it a
// correctness bound: the portable server now hands send and receive work to
// background threads, whose scheduling latency is not an API guarantee.

static const double POSIX_HK_TICK = 1.0 / 60.0;
static const double POSIX_HK_GAP_REFERENCE = POSIX_HK_TICK + 0.050;

// Completion guard for connecting the test client and server: 5 s on real
// hardware, scaled only in a full-system emulated guest
// (rocketnet_test_emulated_bound_scale, tests/time_scale.h), where the s390x
// nightly's connect tripped it under host load.
static const double POSIX_HK_HANDSHAKE_SECONDS = 5.0 * rocketnet_test_emulated_bound_scale();

#define POSIX_HK_CHILD_FLAG "--posix-hard-killed-child"

struct posix_hk_cell_t
{
    const char * server;        // the server transport: portable | msgx (macOS), portable | gso | io_uring | xdp (Linux)
    bool ipv6;
    const char * client;        // the client transport: portable | msgx (macOS), portable (Linux)
};

static bool posix_hk_is_xdp( const posix_hk_cell_t & cell )
{
#if defined( __linux__ ) && ROCKETNET_XDP
    return cell.server && strcmp( cell.server, "xdp" ) == 0;
#else
    (void) cell;
    return false;
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
}

#if defined( __linux__ ) && ROCKETNET_XDP
static char posix_hk_xdp_address[128];
static uint8_t posix_hk_xdp_far_mac[6];

struct rocketnet_server_transport_t * rocketnet_xdp_veth_start( bool ipv6, const char * case_name, char * server_address, size_t server_address_bytes );
void rocketnet_xdp_veth_note_server( struct rocketnet_server_transport_t * server );
void rocketnet_xdp_veth_pair_down( struct rocketnet_server_transport_t * destroyed );
void rocketnet_xdp_veth_copy_far_mac( uint8_t * mac );
const char * rocketnet_xdp_veth_netns_path();
const char * rocketnet_xdp_veth_host( bool ipv6, bool far );
uint8_t * rocketnet_server_socket_start_packet_internal( struct rocketnet_server_socket_t * server_socket, uint64_t * packet_id, int queue, const rocketnet_address_t * to, const uint8_t * destination_mac );

static struct rocketnet_server_transport_t * posix_hk_xdp_server = NULL;

// the veth cases' setup brings up the pair, the capture and the xdp server;
// the cell takes that server as its own
static void posix_hk_xdp_up( const posix_hk_cell_t & cell )
{
    setenv( "ROCKETNET_SERVER_TRANSPORT", "xdp", 1 );
    posix_hk_xdp_server = rocketnet_xdp_veth_start( cell.ipv6, "posix_hard_killed_xdp", posix_hk_xdp_address, sizeof( posix_hk_xdp_address ) );
}

static void posix_hk_xdp_down( struct rocketnet_server_transport_t * destroyed )
{
    rocketnet_xdp_veth_pair_down( destroyed );
}

// the far end's host, bracketed for IPv6: the case's own address
// (tests/functional/xdp_test_net.h)
static const char * posix_hk_xdp_far_host( bool ipv6 )
{
    static char host[64];
    snprintf( host, sizeof( host ), ipv6 ? "[%s]" : "%s", rocketnet_xdp_veth_host( ipv6, true ) );
    return host;
}

static void posix_hk_enter_far( int * self_ns, int * far_ns )
{
    *self_ns = open( "/proc/self/ns/net", O_RDONLY );
    *far_ns = open( rocketnet_xdp_veth_netns_path(), O_RDONLY );
    if ( *self_ns < 0 || *far_ns < 0 || setns( *far_ns, CLONE_NEWNET ) != 0 )
    {
        if ( *self_ns >= 0 )
        {
            close( *self_ns );
        }

        if ( *far_ns >= 0 )
        {
            close( *far_ns );
        }

        posix_hard_killed_require( false );
    }
}

static void posix_hk_leave_far( int self_ns, int far_ns )
{
    const int back = setns( self_ns, CLONE_NEWNET );

    close( self_ns );
    close( far_ns );
    posix_hard_killed_require( back == 0 );
}
#endif // #if defined( __linux__ ) && ROCKETNET_XDP

// the transports whose server owns one platform socket the case reads its
// live pump from; gso and io_uring own a socket group and no single socket,
// and msgx (macOS) owns a shared socket and one connected socket per client

static bool posix_hk_server_has_socket( const posix_hk_cell_t & cell )
{
    return strcmp( cell.server, "portable" ) == 0;
}

static void posix_hk_setenv( const char * name, const char * value )
{
    if ( value )
    {
        setenv( name, value, 1 );
    }
    else
    {
        unsetenv( name );
    }
}

static const char * posix_hk_expected_server_pump( const posix_hk_cell_t & )
{
    return "portable";
}

static void posix_hk_server_address( const posix_hk_cell_t & cell, int port, char * out, size_t bytes )
{
    if ( cell.ipv6 )
    {
        snprintf( out, bytes, "[::1]:%d", port );
    }
    else
    {
        snprintf( out, bytes, "127.0.0.1:%d", port );
    }
}

// the server is the cell's transport: by name always, and, on a transport
// with one platform socket, by that socket's live pump too

static void posix_hk_require_server_io( struct rocketnet_server_transport_t * server, const posix_hk_cell_t & cell )
{
    posix_hard_killed_require( strcmp( rocketnet_server_transport_io_name( server ), cell.server ) == 0 );
    if ( !posix_hk_server_has_socket( cell ) )
    {
        return;
    }

    struct rocketnet_platform_socket_t * socket = rocketnet_server_transport_platform_socket_for_testing( server );
    posix_hard_killed_require( socket );
    posix_hard_killed_require( strcmp( rocketnet_platform_socket_pump( socket ), posix_hk_expected_server_pump( cell ) ) == 0 );
}

// what the report lines name as the server's pump: the socket's live pump,
// or the transport's name where there is no single socket

static const char * posix_hk_server_pump( struct rocketnet_server_transport_t * server, const posix_hk_cell_t & cell )
{
    if ( !posix_hk_server_has_socket( cell ) )
    {
        return rocketnet_server_transport_io_name( server );
    }
    return rocketnet_platform_socket_pump( rocketnet_server_transport_platform_socket_for_testing( server ) );
}

// Create the cell server with its canonical transport pin. A refusal prints the
// library's reason (its status and the address) and fails the case, or, given
// `refused`, returns NULL with the status there for the caller to judge (the
// plain socket path only; the XDP path always fails the case).

static struct rocketnet_server_transport_t * posix_hk_server_create( const posix_hk_cell_t & cell, int port, int max_clients, int * refused = NULL )
{
    posix_hk_setenv( "ROCKETNET_SERVER_TRANSPORT", cell.server );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = max_clients;

    char address[128];
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        // the server the veth setup brought up, or, once the cell has
        // taken that one, a fresh one on the same address

        struct rocketnet_server_transport_t * xdp_server = posix_hk_xdp_server;

        posix_hk_xdp_server = NULL;
        if ( xdp_server )
        {
            posix_hk_require_server_io( xdp_server, cell );
            return xdp_server;
        }

        if ( config.max_clients < 4 )
        {
            config.max_clients = 4;
        }

        config.num_xdp_threads = 1;
        config.num_os_cpus = 1;
        snprintf( config.transport, sizeof( config.transport ), "xdp" );
        posix_hard_killed_require( posix_hk_xdp_address[0] != '\0' );
        snprintf( address, sizeof( address ), "%s", posix_hk_xdp_address );
#if ROCKETNET_DEV
        rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

        const enum rocketnet_log_level_t log_level = rocketnet_log_level_current();

        rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );
        xdp_server = rocketnet_server_transport_create( NULL, address, &config );
        rocketnet_log_level( log_level );
        posix_hard_killed_require( xdp_server );
        rocketnet_xdp_veth_note_server( xdp_server );
        posix_hk_require_server_io( xdp_server, cell );
        return xdp_server;
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    if ( port == 0 )
    {
        snprintf( address, sizeof( address ), "%s", cell.ipv6 ? "[::1]" : "127.0.0.1" );
    }
    else
    {
        posix_hk_server_address( cell, port, address, sizeof( address ) );
    }

    int status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_internal( NULL, address, &config, 0.0, &status );
    if ( !server )
    {
        printf( "posix_hk_server_create server=%s: create on %s refused: %s\n", cell.server, address, rocketnet_status_name( (enum rocketnet_status_t) status ) );
        fflush( stdout );
        if ( refused )
        {
            *refused = status;
            return NULL;
        }
    }
    posix_hard_killed_require( server );
    posix_hk_require_server_io( server, cell );
    return server;
}

static struct rocketnet_client_transport_t * posix_hk_client_create( const char * server_address, uint64_t client_id )
{
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    posix_hard_killed_require( rocketnet_write_test_connect_token( server_address, client_id, (uint64_t) time( NULL ), token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, token, NULL, rocketnet_platform_time() );
    posix_hard_killed_require( client );
    return client;
}

// an xdp cell opens the client socket in the far namespace, then returns
// this thread to its own namespace. The child's threads stay where create
// started them.
static struct rocketnet_client_transport_t * posix_hk_client_open( const posix_hk_cell_t & cell, const char * server_address, uint64_t client_id )
{
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        int self_ns = -1;
        int far_ns = -1;
        posix_hk_enter_far( &self_ns, &far_ns );

        uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
        const bool token_ok = rocketnet_write_test_connect_token( server_address, client_id, (uint64_t) time( NULL ), token, sizeof( token ) ) == ROCKETNET_STATUS_OK;
        struct rocketnet_client_transport_t * client = token_ok ? rocketnet_client_transport_create( NULL, token, NULL, rocketnet_platform_time() ) : NULL;

        posix_hk_leave_far( self_ns, far_ns );
        posix_hard_killed_require( client );
        return client;
    }
#else
    (void) cell;
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    return posix_hk_client_create( server_address, client_id );
}

static void posix_hk_server_stop_and_destroy( struct rocketnet_server_transport_t * server )
{
    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
    }

    rocketnet_counters_assert_conserved( rocketnet_server_transport_counters( server ) );
    rn_native_server_transport_stop_and_destroy( server );
}

static void posix_hk_client_disconnect_and_destroy( struct rocketnet_client_transport_t * client )
{
    rocketnet_client_transport_disconnect( client );
    rocketnet_counters_assert_conserved( rocketnet_client_transport_counters( client ) );
    rn_native_client_transport_stop_and_destroy( client );
}

// one tracked in-process client: its slot, what it sent and received, the
// longest receive gap on each side of the wire, and each transport's wire
// datagram totals at the last posix_hk_wire_mark

struct posix_hk_live_t
{
    struct rocketnet_client_transport_t * client;
    int slot;
    uint64_t sent_up;
    uint64_t received_up;       // at the server, from this client's slot
    uint64_t sent_down;
    uint64_t received_down;     // at this client
    double last_up;
    double last_down;
    double max_gap_up;
    double max_gap_down;
    uint64_t wire_up_sent;      // the client transport's datagrams sent
    uint64_t wire_up_received;  // the server transport's datagrams received on the slot
    uint64_t wire_down_sent;    // the server transport's datagrams sent on the slot
    uint64_t wire_down_received;// the client transport's datagrams received
    uint8_t epoch;              // byte 2 of every payload to and from this client; only the current epoch counts
};

static void posix_hk_live_init( posix_hk_live_t & live, struct rocketnet_client_transport_t * client )
{
    memset( &live, 0, sizeof( live ) );
    live.client = client;
    live.slot = -1;
}

// the counting epoch of the live client on a slot, stamped into byte 2 of a
// payload down to it; 0 for a slot no live client holds

static uint8_t posix_hk_slot_epoch( const std::vector<posix_hk_live_t> & live, int slot )
{
    for ( size_t i = 0; i < live.size(); i++ )
    {
        if ( live[i].slot == slot )
        {
            return live[i].epoch;
        }
    }
    return 0;
}

// one server update interval of traffic: every live client drains, the
// server drains and sends one payload down to every connected slot (a dead
// one included, until it times out), then every connected live client sends
// one payload up. gaps are measured only while measure is set.

static void posix_hk_tick( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, bool measure, uint64_t * sent_to_slot_total )
{
    const double now = rocketnet_platform_time();
    uint8_t payload[32];

    for ( size_t i = 0; i < live.size(); i++ )
    {
        rocketnet_client_transport_update( live[i].client, now );

        const int num = rocketnet_client_transport_num_payloads( live[i].client );
        for ( int p = 0; p < num; p++ )
        {
            int bytes = 0;
            uint8_t * data = rocketnet_client_transport_payload( live[i].client, p, &bytes );
            if ( !data || bytes != (int) sizeof( payload ) || data[0] != 0xD0 || data[2] != live[i].epoch )
            {
                continue;
            }
            live[i].received_down++;
            if ( measure && live[i].last_down > 0.0 && now - live[i].last_down > live[i].max_gap_down )
            {
                live[i].max_gap_down = now - live[i].last_down;
            }

            live[i].last_down = now;
        }
    }

    rocketnet_server_transport_update( server, now );

    const int num = rocketnet_server_transport_num_payloads( server );
    for ( int p = 0; p < num; p++ )
    {
        int slot = -1;
        int bytes = 0;
        uint8_t * data = rocketnet_server_transport_payload( server, p, &slot, &bytes );
        if ( !data || bytes != (int) sizeof( payload ) || data[0] != 0x0U )
        {
            continue;
        }

        for ( size_t i = 0; i < live.size(); i++ )
        {
            if ( live[i].slot != slot || data[2] != live[i].epoch )
            {
                continue;
            }
            live[i].received_up++;
            if ( measure && live[i].last_up > 0.0 && now - live[i].last_up > live[i].max_gap_up )
            {
                live[i].max_gap_up = now - live[i].last_up;
            }

            live[i].last_up = now;
        }
    }

    for ( int slot = 0; slot < ROCKETNET_MAX_CLIENTS; slot++ )
    {
        if ( !rocketnet_server_transport_is_client_connected( server, slot ) )
        {
            if ( slot >= 8 )
            {
                break;
            }
            continue;
        }

        memset( payload, 0, sizeof( payload ) );
        payload[0] = 0xD0;
        payload[1] = (uint8_t) slot;
        payload[2] = posix_hk_slot_epoch( live, slot );
        rocketnet_server_transport_send_packet( server, slot, payload, (int) sizeof( payload ) );

        if ( sent_to_slot_total )
        {
            sent_to_slot_total[slot]++;
        }

        for ( size_t i = 0; i < live.size(); i++ )
        {
            if ( live[i].slot == slot )
            {
                live[i].sent_down++;
            }
        }
    }

    rocketnet_server_transport_send_packets( server );

    // the live clients send up last, so each payload has the rest of the tick
    // to reach the server's receive thread before the next
    // rocketnet_server_transport_update takes it, as the server's payloads
    // down have before the next client update. sent just ahead of the
    // server's update, a payload the receive thread had not yet read waited a
    // second update, a gap of two intervals with no receive at fault.

    for ( size_t i = 0; i < live.size(); i++ )
    {
        if ( rocketnet_client_transport_state( live[i].client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            memset( payload, 0, sizeof( payload ) );
            payload[0] = 0x0U;
            payload[1] = (uint8_t) i;
            payload[2] = live[i].epoch;
            rocketnet_client_transport_send_packet( live[i].client, payload, (int) sizeof( payload ) );
            rocketnet_client_transport_send_packets( live[i].client );
            live[i].sent_up++;
            if ( live[i].slot < 0 )
            {
                live[i].slot = rocketnet_client_transport_client_index( live[i].client );
            }
        }
    }

    // a gap still open counts too: a receive that stopped outright is the
    // longest gap of all, not an absent one

    if ( measure )
    {
        const double after = rocketnet_platform_time();

        for ( size_t i = 0; i < live.size(); i++ )
        {
            if ( live[i].last_up > 0.0 && after - live[i].last_up > live[i].max_gap_up )
            {
                live[i].max_gap_up = after - live[i].last_up;
            }

            if ( live[i].last_down > 0.0 && after - live[i].last_down > live[i].max_gap_down )
            {
                live[i].max_gap_down = after - live[i].last_down;
            }
        }
    }
}

static void posix_hk_sleep_rest_of_tick( double tick_start )
{
    const double spent = rocketnet_platform_time() - tick_start;
    if ( spent < POSIX_HK_TICK )
    {
        rocketnet_platform_sleep( POSIX_HK_TICK - spent );
    }
}

// run ticks until every live client is connected and has its slot

static void posix_hk_connect_all( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, double deadline_seconds )
{
    const double start = rocketnet_platform_time();

    for ( ;; )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, live, false, NULL );

        bool all = true;

        for ( size_t i = 0; i < live.size(); i++ )
        {
            if ( rocketnet_client_transport_state( live[i].client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED || live[i].slot < 0 )
            {
                all = false;
            }
        }

        if ( all )
        {
            return;
        }
        posix_hard_killed_require( rocketnet_platform_time() - start < deadline_seconds );
        posix_hk_sleep_rest_of_tick( tick_start );
    }
}

// drain in-flight traffic without sending. The drain is counted in passes,
// never in wall time, so a descheduled runner cannot end it early: a pass is
// one update of every end and a 5 ms sleep. With balance, so sent and
// received counts can be compared, it runs until every live flow has
// received what it sent, or 400 passes; a flow still short after that lost
// datagrams, and posix_hk_require_accounted says where. Without balance it
// runs 50 passes: the counts before a reset never balance (a client counts
// payloads down before it knows its slot), and the epoch, not the drain,
// keeps a payload sent before the reset from counting after it.

static bool posix_hk_balanced( const std::vector<posix_hk_live_t> & live )
{
    for ( size_t i = 0; i < live.size(); i++ )
    {
        if ( live[i].received_up != live[i].sent_up || live[i].received_down != live[i].sent_down )
        {
            return false;
        }
    }
    return true;
}

// one drain pass: an update of the clients and of the server (each when asked),
// their payloads counted, and a 5 ms sleep

static void posix_hk_drain_pass( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, bool clients = true, bool server_side = true )
{
    const double now = rocketnet_platform_time();

    for ( size_t i = 0; clients && i < live.size(); i++ )
    {
        rocketnet_client_transport_update( live[i].client, now );

        const int num = rocketnet_client_transport_num_payloads( live[i].client );
        for ( int p = 0; p < num; p++ )
        {
            int bytes = 0;
            uint8_t * data = rocketnet_client_transport_payload( live[i].client, p, &bytes );
            if ( data && bytes == 32 && data[0] == 0xD0 && data[2] == live[i].epoch )
            {
                live[i].received_down++;
            }
        }
    }

    if ( server_side )
    {
        rocketnet_server_transport_update( server, now );

        const int num = rocketnet_server_transport_num_payloads( server );
        for ( int p = 0; p < num; p++ )
        {
            int slot = -1;
            int bytes = 0;
            uint8_t * data = rocketnet_server_transport_payload( server, p, &slot, &bytes );
            if ( !data || bytes != 32 || data[0] != 0x0U )
            {
                continue;
            }
            for ( size_t i = 0; i < live.size(); i++ )
            {
                if ( live[i].slot == slot && data[2] == live[i].epoch )
                {
                    live[i].received_up++;
                }
            }
        }

        rocketnet_server_transport_send_packets( server );
    }
    rocketnet_platform_sleep( 0.005 );
}

static void posix_hk_quiesce( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, bool balance )
{
    for ( int pass = 0; balance ? pass < 400 && !posix_hk_balanced( live ) : pass < 50; pass++ )
    {
        posix_hk_drain_pass( server, live );
    }
}

// Each transport counts every datagram it hands to its socket and every
// datagram its socket hands up, before any check (client and server stats,
// packets_sent and packets_received). Between a mark and a later read, a
// datagram one end sent that the other end never received was lost below
// the transports: refused by the sending kernel (SEND_FAILED) or dropped
// on the way. A payload short at the receiver is accounted for only by such
// a datagram; a payload short with every datagram received was lost inside
// a transport, and fails the case.

static void posix_hk_wire_read( struct rocketnet_server_transport_t * server, const posix_hk_live_t & live, uint64_t * up_sent, uint64_t * up_received,
                                uint64_t * down_sent, uint64_t * down_received )
{
    struct rocketnet_client_transport_stats_t client_stats;
    rocketnet_client_transport_stats( live.client, &client_stats );

    struct rocketnet_server_transport_client_stats_t server_stats;
    rocketnet_server_transport_client_stats( server, live.slot, &server_stats );

    *up_sent = client_stats.packets_sent;
    *up_received = server_stats.packets_received;
    *down_sent = server_stats.packets_sent;
    *down_received = client_stats.packets_received;
}

// The mark and the final read are taken on a settled wire, one direction at a
// time. Up: only the server is updated, so no client sends, and the up counts
// are read once three reads a pass apart are equal, so nothing in flight up
// arrived across two passes. Down: then only the clients are updated, so the
// server sends nothing, and the down counts are read the same way. A datagram
// in flight at the mark is counted sent before it and received after it, and
// so hides one datagram lost later: a payload short with no loss seen
// (2026-12-04, studio: up 79/80, no datagram lost up). Settling both ends at
// once waits for a gap in both keep-alive streams together, which a starved
// runner never gives (2026-12-04, mini-m5 under tsan and SIGSTOP: 10 of 10)

#define POSIX_HK_SETTLE_PASSES 400

static void posix_hk_wire_settle_direction( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, bool up, uint64_t * sent,
                                            uint64_t * received )
{
    std::vector<uint64_t> before( live.size() * 2 ), after( live.size() * 2 );
    for ( size_t i = 0; i < live.size(); i++ )
    {
        uint64_t up_sent, up_received, down_sent, down_received;
        posix_hk_wire_read( server, live[i], &up_sent, &up_received, &down_sent, &down_received );
        before[i * 2] = up ? up_sent : down_sent;
        before[i * 2 + 1] = up ? up_received : down_received;
    }
    int equal = 0;
    for ( int pass = 0; pass < POSIX_HK_SETTLE_PASSES && equal < 2; pass++ )
    {
        posix_hk_drain_pass( server, live, !up, up );
        for ( size_t i = 0; i < live.size(); i++ )
        {
            uint64_t up_sent, up_received, down_sent, down_received;
            posix_hk_wire_read( server, live[i], &up_sent, &up_received, &down_sent, &down_received );
            after[i * 2] = up ? up_sent : down_sent;
            after[i * 2 + 1] = up ? up_received : down_received;
        }
        equal = after == before ? equal + 1 : 0;
        before = after;
    }
    if ( equal < 2 )
    {
        printf( "  the wire did not settle %s (no send and no arrival across two drain passes) in %d passes\n", up ? "up" : "down",
                POSIX_HK_SETTLE_PASSES );
        fflush( stdout );
    }
    posix_hard_killed_require( equal == 2 );
    for ( size_t i = 0; i < live.size(); i++ )
    {
        sent[i] = before[i * 2];
        received[i] = before[i * 2 + 1];
    }
}

static void posix_hk_wire_settle( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live, std::vector<uint64_t> & up_sent,
                                  std::vector<uint64_t> & up_received, std::vector<uint64_t> & down_sent, std::vector<uint64_t> & down_received )
{
    up_sent.resize( live.size() );
    up_received.resize( live.size() );
    down_sent.resize( live.size() );
    down_received.resize( live.size() );
    posix_hk_wire_settle_direction( server, live, true, up_sent.data(), up_received.data() );
    posix_hk_wire_settle_direction( server, live, false, down_sent.data(), down_received.data() );
}

static void posix_hk_wire_mark( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live )
{
    std::vector<uint64_t> up_sent, up_received, down_sent, down_received;
    posix_hk_wire_settle( server, live, up_sent, up_received, down_sent, down_received );
    for ( size_t i = 0; i < live.size(); i++ )
    {
        live[i].wire_up_sent = up_sent[i];
        live[i].wire_up_received = up_received[i];
        live[i].wire_down_sent = down_sent[i];
        live[i].wire_down_received = down_received[i];
    }
}

static uint64_t posix_hk_wire_lost( uint64_t sent_before, uint64_t sent_after, uint64_t received_before, uint64_t received_after )
{
    const uint64_t sent = sent_after - sent_before;
    const uint64_t received = received_after - received_before;
    return sent > received ? sent - received : 0;
}

static void posix_hk_require_accounted( struct rocketnet_server_transport_t * server, std::vector<posix_hk_live_t> & live )
{
    std::vector<uint64_t> up_sent, up_received, down_sent, down_received;
    posix_hk_wire_settle( server, live, up_sent, up_received, down_sent, down_received );
    for ( size_t i = 0; i < live.size(); i++ )
    {
        const uint64_t lost_up = posix_hk_wire_lost( live[i].wire_up_sent, up_sent[i], live[i].wire_up_received, up_received[i] );
        const uint64_t lost_down = posix_hk_wire_lost( live[i].wire_down_sent, down_sent[i], live[i].wire_down_received, down_received[i] );

        if ( lost_up > 0 || lost_down > 0 )
        {
            printf( "  live client %d: datagrams lost below the transports: up %llu down %llu\n", (int) i, (unsigned long long) lost_up,
                    (unsigned long long) lost_down );
        }

        posix_hard_killed_require( live[i].sent_up > 0 && live[i].received_up <= live[i].sent_up );
        posix_hard_killed_require( live[i].sent_down > 0 && live[i].received_down <= live[i].sent_down );
        posix_hard_killed_require( live[i].sent_up - live[i].received_up <= lost_up );
        posix_hard_killed_require( live[i].sent_down - live[i].received_down <= lost_down );
    }
}

static std::string posix_hk_self_path()
{
    char buffer[4096];
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    uint32_t size = sizeof( buffer );
    if ( _NSGetExecutablePath( buffer, &size ) != 0 )
    {
        return std::string();
    }
    return std::string( buffer );
#else
    const ssize_t bytes = readlink( "/proc/self/exe", buffer, sizeof( buffer ) - 1 );
    if ( bytes <= 0 )
    {
        return std::string();
    }
    buffer[bytes] = '\0';
    return std::string( buffer );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
}

// ---------------------------------------------------------------------------
// the child client: a functional process in child mode, connected to the
// server named on its command line, exchanging traffic until it is killed.
// it never disconnects; it ends itself only if its parent is gone or after a
// minute, so a failed parent never leaves it running.

int rocketnet_posix_hard_killed_child_main( int argc, char ** argv )
{
    if ( argc < 4 )
    {
        return 2;
    }
    setvbuf( stdout, NULL, _IOLBF, 0 );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );
    if ( rocketnet_init( NULL, NULL, NULL ) != ROCKETNET_STATUS_OK )
    {
        return 1;
    }

    const pid_t parent = getppid();
#if defined( __linux__ ) && ROCKETNET_XDP
    int self_ns = -1;

    if ( argc >= 6 && strcmp( argv[4], "--xdp-far-netns" ) == 0 )
    {
        self_ns = open( "/proc/self/ns/net", O_RDONLY );

        const int far_ns = open( argv[5], O_RDONLY );
        if ( self_ns < 0 || far_ns < 0 || setns( far_ns, CLONE_NEWNET ) != 0 )
        {
            if ( self_ns >= 0 )
            {
                close( self_ns );
            }

            if ( far_ns >= 0 )
            {
                close( far_ns );
            }

            return 1;
        }

        close( far_ns );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    struct rocketnet_client_transport_t * client = posix_hk_client_create( argv[2], strtoull( argv[3], NULL, 10 ) );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( self_ns >= 0 )
    {
        if ( setns( self_ns, CLONE_NEWNET ) != 0 )
        {
            close( self_ns );
            return 1;
        }

        close( self_ns );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    const double start = rocketnet_platform_time();
    uint8_t payload[32];
    while ( rocketnet_platform_time() - start < 60.0 && getppid() == parent )
    {
        const double tick_start = rocketnet_platform_time();
        rocketnet_client_transport_update( client, tick_start );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            memset( payload, 0, sizeof( payload ) );
            payload[1] = 0xFF;
            rocketnet_client_transport_send_packet( client, payload, (int) sizeof( payload ) );
            rocketnet_client_transport_send_packets( client );
        }
        else if ( rocketnet_client_transport_state( client ) < ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
        {
            return 3;
        }

        posix_hk_sleep_rest_of_tick( tick_start );
    }

    return 0;
}

// ---------------------------------------------------------------------------

static void posix_hard_killed_client( const posix_hk_cell_t & cell )
{
    posix_hk_setenv( "ROCKETNET_CLIENT_TRANSPORT", cell.client );

#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        posix_hk_xdp_up( cell );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    struct rocketnet_server_transport_t * server = posix_hk_server_create( cell, 0, posix_hk_is_xdp( cell ) ? 4 : 8 );
    char server_address[128];
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        snprintf( server_address, sizeof( server_address ), "%s", posix_hk_xdp_address );
    }
    else
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    {
        posix_hk_server_address( cell, rocketnet_server_transport_port( server ), server_address, sizeof( server_address ) );
    }

    // the child first, so its slot is the only one connected when it lands

    const std::string self = posix_hk_self_path();
    posix_hard_killed_require( !self.empty() );

    char client_id_text[32];
    snprintf( client_id_text, sizeof( client_id_text ), "%llu", (unsigned long long) ( 0x6B000ULL + (uint64_t) getpid() * 16 ) );
    std::vector<char> arg0( self.begin(), self.end() );
    arg0.push_back( '\0' );

    char flag[] = POSIX_HK_CHILD_FLAG;
    char * child_argv[] = { arg0.data(), flag, server_address, client_id_text, NULL, NULL, NULL };

    // the far namespace is the parent case's own (tests/functional/xdp_test_net.h),
    // so its path goes to the child, which takes no network of its own

    std::vector<char> far_netns_path;
#if defined( __linux__ ) && ROCKETNET_XDP
    static char far_flag[] = "--xdp-far-netns";
    if ( posix_hk_is_xdp( cell ) )
    {
        const char * path = rocketnet_xdp_veth_netns_path();
        far_netns_path.assign( path, path + strlen( path ) + 1 );
        child_argv[4] = far_flag;
        child_argv[5] = far_netns_path.data();
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP

    pid_t child = 0;
    posix_hard_killed_require( posix_spawn( &child, self.c_str(), NULL, NULL, child_argv, environ ) == 0 );

    std::vector<posix_hk_live_t> none;
    int dead_slot = -1;
    const double child_start = rocketnet_platform_time();
    while ( dead_slot < 0 )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, none, false, NULL );
        for ( int slot = 0; slot < 8; slot++ )
        {
            if ( rocketnet_server_transport_is_client_connected( server, slot ) )
            {
                dead_slot = slot;
            }
        }

        if ( dead_slot < 0 && rocketnet_platform_time() - child_start > POSIX_HK_HANDSHAKE_SECONDS )
        {
            kill( child, SIGKILL );
            waitpid( child, NULL, 0 );
            posix_hard_killed_require( dead_slot >= 0 );
        }

        posix_hk_sleep_rest_of_tick( tick_start );
    }

    std::vector<posix_hk_live_t> live( 3 );

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hk_live_init( live[i], posix_hk_client_open( cell, server_address, 0x6C000ULL + (uint64_t) i ) );
    }

    posix_hk_connect_all( server, live, POSIX_HK_HANDSHAKE_SECONDS );
    posix_hard_killed_require( rocketnet_server_transport_num_connected_clients( server ) == 4 );

    // a second of steady traffic, then the hard kill: no disconnect packet

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 1.0 )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, live, true, NULL );
        posix_hk_sleep_rest_of_tick( tick_start );
    }

    posix_hard_killed_require( kill( child, SIGKILL ) == 0 );

    int status = 0;
    posix_hard_killed_require( waitpid( child, &status, 0 ) == child );
    posix_hard_killed_require( WIFSIGNALED( status ) && WTERMSIG( status ) == SIGKILL );

    const double killed_at = rocketnet_platform_time();

    uint64_t received_up_at_kill[3];
    uint64_t received_down_at_kill[3];

    for ( size_t i = 0; i < 3; i++ )
    {
        received_up_at_kill[i] = live[i].received_up;
        received_down_at_kill[i] = live[i].received_down;
    }

    // the server keeps sending to the dead slot until the normal timeout
    // frees it; the stack answers each send with ICMP port unreachable

    uint64_t sent_to_slot[ROCKETNET_MAX_CLIENTS];
    memset( sent_to_slot, 0, sizeof( sent_to_slot ) );

    double freed_at = 0.0;
    while ( freed_at == 0.0 )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, live, true, sent_to_slot );
        if ( !rocketnet_server_transport_is_client_connected( server, dead_slot ) )
        {
            freed_at = rocketnet_platform_time();
        }

        posix_hard_killed_require( tick_start - killed_at < ROCKETNET_FUNCTIONAL_CASE_TARGET_SECONDS );
        posix_hk_sleep_rest_of_tick( tick_start );
    }

    const double timeout_seen = freed_at - killed_at;
    double worst_gap = 0.0;

    for ( size_t i = 0; i < 3; i++ )
    {
        if ( live[i].max_gap_up > worst_gap )
        {
            worst_gap = live[i].max_gap_up;
        }

        if ( live[i].max_gap_down > worst_gap )
        {
            worst_gap = live[i].max_gap_down;
        }
    }

    printf( "posix_hard_killed_client server=%s family=%s client=%s: %llu sends to the dead slot, slot freed %.2fs after the kill, worst live receive gap %.1f ms (reference %.1f ms), pump %s\n",
            cell.server, cell.ipv6 ? "ipv6" : "ipv4", cell.client, (unsigned long long) sent_to_slot[dead_slot], timeout_seen,
            worst_gap * 1000.0, POSIX_HK_GAP_REFERENCE * 1000.0, posix_hk_server_pump( server, cell ) );
    for ( size_t i = 0; i < 3; i++ )
    {
        printf( "  live client %d slot %d: after kill up +%llu down +%llu, up gap %.1f ms down gap %.1f ms\n", (int) i, live[i].slot,
                (unsigned long long) ( live[i].received_up - received_up_at_kill[i] ),
                (unsigned long long) ( live[i].received_down - received_down_at_kill[i] ),
                live[i].max_gap_up * 1000.0, live[i].max_gap_down * 1000.0 );
    }

    posix_hard_killed_require( sent_to_slot[dead_slot] > 0 );

    // The slot must not free before the token's timeout. The server's silence
    // clock starts at its last receive from the child, before the kill, and
    // killed_at is read after waitpid returns, so scheduling delay makes
    // timeout_seen read short, never long: one second of margin for that.

    posix_hard_killed_require( timeout_seen >= (double) ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS - 1.0 );

    // Exact timeout boundaries are covered with simulated time in the unit tier

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hard_killed_require( rocketnet_client_transport_state( live[i].client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
        posix_hard_killed_require( live[i].received_up > received_up_at_kill[i] );
        posix_hard_killed_require( live[i].received_down > received_down_at_kill[i] );
    }

    posix_hk_require_server_io( server, cell );
    posix_hard_killed_require( rocketnet_server_transport_num_connected_clients( server ) == 3 );

    // a fifth client connects into the freed slot within its handshake time

    std::vector<posix_hk_live_t> fifth( 1 );
    posix_hk_live_init( fifth[0], posix_hk_client_open( cell, server_address, 0x6D000ULL ) );

    const double fifth_start = rocketnet_platform_time();

    posix_hk_connect_all( server, fifth, POSIX_HK_HANDSHAKE_SECONDS );
    printf( "  fifth client connected in %.2fs into slot %d\n", rocketnet_platform_time() - fifth_start, fifth[0].slot );
    posix_hard_killed_require( rocketnet_server_transport_num_connected_clients( server ) == 4 );

    posix_hk_client_disconnect_and_destroy( fifth[0].client );

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hk_client_disconnect_and_destroy( live[i].client );
    }
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        rocketnet_xdp_veth_note_server( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    posix_hk_server_stop_and_destroy( server );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        posix_hk_xdp_down( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
}

// a port no socket holds: bind one, close it. it is drawn below the
// ephemeral range (net.inet.ip.portrange.first, 49152 on macOS;
// net.ipv4.ip_local_port_range, 32768 by default on Linux), so a socket
// another case binds to port 0 is never granted it between this close and
// the bind posix_client_server_gone makes on it; an ephemeral port released
// here was, and the server's create then failed on a port in use.

static int posix_hk_closed_port( const posix_hk_cell_t & cell )
{
    const char * host = cell.ipv6 ? "[::1]" : "127.0.0.1";
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        host = posix_hk_xdp_far_host( cell.ipv6 );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    for ( int attempt = 0; attempt < 1000; attempt++ )
    {
        rocketnet_address_t address;
        rocketnet_address_parse( &address, host );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        address.port = (uint16_t) ( 20000 + arc4random_uniform( 20000 ) );
#else
        uint32_t draw = 0;
        posix_hard_killed_require( getrandom( &draw, sizeof( draw ), 0 ) == (ssize_t) sizeof( draw ) );
        address.port = (uint16_t) ( 20000 + draw % 12000 );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if defined( __linux__ ) && ROCKETNET_XDP
        int self_ns = -1;
        int far_ns = -1;

        if ( posix_hk_is_xdp( cell ) )
        {
            posix_hk_enter_far( &self_ns, &far_ns );
        }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
        struct rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, 65536, 65536, "portable" );
#if defined( __linux__ ) && ROCKETNET_XDP
        if ( posix_hk_is_xdp( cell ) )
        {
            posix_hk_leave_far( self_ns, far_ns );
        }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
        if ( !socket )
        {
            continue;
        }

        const int port = address.port;

        rocketnet_platform_socket_destroy( socket );
        return port;
    }

    posix_hard_killed_require( false );

    return 0;
}

// Whether another socket holds the cell's loopback port now: a probe bind on
// it, as posix_hk_closed_port makes, is refused. Plain socket cells only.

static bool posix_hk_port_held( const posix_hk_cell_t & cell, int port )
{
    char text[128];
    posix_hk_server_address( cell, port, text, sizeof( text ) );

    rocketnet_address_t address;
    posix_hard_killed_require( rocketnet_address_parse( &address, text ) );

    struct rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, 65536, 65536, "portable" );
    if ( !socket )
    {
        return true;
    }
    rocketnet_platform_socket_destroy( socket );
    return false;
}

// count datagrams to the closed port, sent from the server's own sockets:
// the one platform socket of portable, the shared and connected sockets of
// msgx, or the socket group of gso and io_uring, staged through the transport instance's own start, finish
// and send phase on this, the main thread, between the transport's calls

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
void * rocketnet_server_transport_io_name_for_testing( struct rocketnet_server_transport_t * server_transport );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

static void posix_hk_server_send_to( struct rocketnet_server_transport_t * server, const posix_hk_cell_t & cell, const rocketnet_address_t * to, const uint8_t * data, int bytes, int count )
{
    if ( posix_hk_server_has_socket( cell ) )
    {
        struct rocketnet_platform_socket_t * socket = rocketnet_server_transport_platform_socket_for_testing( server );

        for ( int i = 0; i < count; i++ )
        {
            rocketnet_platform_socket_send_packet( socket, to, data, bytes );
        }

        return;
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        struct rocketnet_server_socket_t * xdp = (struct rocketnet_server_socket_t *) rocketnet_server_transport_io_name_for_testing( server );
        posix_hard_killed_require( xdp );

        for ( int i = 0; i < count; i++ )
        {
            uint64_t packet_id = 0;
            uint8_t * frame = rocketnet_server_socket_start_packet_internal( xdp, NULL, 0, to, posix_hk_xdp_far_mac );
            posix_hard_killed_require( frame );
            memcpy( frame + ROCKETNET_FRAME_WIRE_OFFSET, data, (size_t) bytes );
            rocketnet_server_socket_finish_packet( xdp, packet_id, frame, bytes );
        }

        rocketnet_server_socket_send_packets( xdp );
        return;
    }
#endif // #if ROCKETNET_XDP
    void * instance = rocketnet_server_transport_io_name_for_testing( server );
    posix_hard_killed_require( instance );

    const bool gso = strcmp( cell.server, "gso" ) == 0;
    posix_hard_killed_require( gso || strcmp( cell.server, "io_uring" ) == 0 );

    for ( int i = 0; i < count; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = gso ? rocketnet_server_gso_start_packet( (struct rocketnet_server_gso_t *) instance, to, &packet_id )
                              : rocketnet_server_uring_start_packet( (struct rocketnet_server_uring_t *) instance, to, &packet_id );
        posix_hard_killed_require( frame );
        memcpy( frame + ROCKETNET_FRAME_WIRE_OFFSET, data, (size_t) bytes );

        if ( gso )
        {
            rocketnet_server_gso_finish_packet( (struct rocketnet_server_gso_t *) instance, packet_id, frame, bytes );
        }
        else
        {
            rocketnet_server_uring_finish_packet( (struct rocketnet_server_uring_t *) instance, packet_id, frame, bytes );
        }
    }

    if ( gso )
    {
        rocketnet_server_gso_send_packets( (struct rocketnet_server_gso_t *) instance );
    }
    else
    {
        rocketnet_server_uring_send_packets( (struct rocketnet_server_uring_t *) instance );
    }
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    struct rocketnet_server_msgx_t * msgx = (struct rocketnet_server_msgx_t *) rocketnet_server_transport_io_name_for_testing( server );
    posix_hard_killed_require( msgx && strcmp( cell.server, "msgx" ) == 0 );

    for ( int i = 0; i < count; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_msgx_start_packet( msgx, to, &packet_id );
        posix_hard_killed_require( frame );
        memcpy( frame + ROCKETNET_FRAME_WIRE_OFFSET, data, (size_t) bytes );
        rocketnet_server_msgx_finish_packet( msgx, packet_id, frame, bytes );
    }

    rocketnet_server_msgx_send_packets( msgx );
#else
    (void) to;
    (void) data;
    (void) bytes;
    (void) count;
    posix_hard_killed_require( false );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
}

static void posix_send_to_closed_port( const posix_hk_cell_t & cell )
{
    posix_hk_setenv( "ROCKETNET_CLIENT_TRANSPORT", cell.client );

#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        posix_hk_xdp_up( cell );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    struct rocketnet_server_transport_t * server = posix_hk_server_create( cell, 0, posix_hk_is_xdp( cell ) ? 4 : 8 );
    char server_address[128];
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        snprintf( server_address, sizeof( server_address ), "%s", posix_hk_xdp_address );
    }
    else
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    {
        posix_hk_server_address( cell, rocketnet_server_transport_port( server ), server_address, sizeof( server_address ) );
    }

    std::vector<posix_hk_live_t> live( 3 );

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hk_live_init( live[i], posix_hk_client_open( cell, server_address, 0x6E000ULL + (uint64_t) i ) );
    }

    posix_hk_connect_all( server, live, POSIX_HK_HANDSHAKE_SECONDS );

    // let the handshake's own traffic settle, then count from zero

    posix_hk_quiesce( server, live, false );

    for ( size_t i = 0; i < 3; i++ )
    {
        live[i].sent_up = live[i].received_up = live[i].sent_down = live[i].received_down = 0;
        live[i].last_up = live[i].last_down = 0.0;
        live[i].epoch++;
    }

    posix_hk_wire_mark( server, live );

    rocketnet_address_t closed;
    rocketnet_address_parse( &closed, cell.ipv6 ? "[::1]" : "127.0.0.1" );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        rocketnet_address_parse( &closed, posix_hk_xdp_far_host( cell.ipv6 ) );
        rocketnet_xdp_veth_copy_far_mac( posix_hk_xdp_far_mac );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    closed.port = (uint16_t) posix_hk_closed_port( cell );

    // 1000 datagrams to the closed port, 20 a tick, across 50 ticks of live
    // traffic, on the server's own sockets

    uint8_t junk[64];
    memset( junk, 0xAB, sizeof( junk ) );

    int sent_closed = 0;
    while ( sent_closed < 1000 )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_server_send_to( server, cell, &closed, junk, (int) sizeof( junk ), 20 );
        sent_closed += 20;
        posix_hk_tick( server, live, true, NULL );
        posix_hk_sleep_rest_of_tick( tick_start );
    }

    // receive progress on every flow, both ways, during the closed-port
    // datagrams and in the ticks after them: what the ICMP errors must not
    // stop. Exact counts are not required: loopback UDP on a loaded host
    // drops datagrams below the transports, and posix_hk_require_accounted
    // holds the transports to every datagram that did arrive.

    std::vector<uint64_t> up_during( 3 ), down_during( 3 );
    for ( size_t i = 0; i < 3; i++ )
    {
        up_during[i] = live[i].received_up;
        down_during[i] = live[i].received_down;
        posix_hard_killed_require( up_during[i] > 0 && down_during[i] > 0 );
    }

    for ( int t = 0; t < 30; t++ )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, live, true, NULL );
        posix_hk_sleep_rest_of_tick( tick_start );
    }

    posix_hk_quiesce( server, live, true );

    double worst_gap = 0.0;

    for ( size_t i = 0; i < 3; i++ )
    {
        if ( live[i].max_gap_up > worst_gap )
        {
            worst_gap = live[i].max_gap_up;
        }

        if ( live[i].max_gap_down > worst_gap )
        {
            worst_gap = live[i].max_gap_down;
        }
    }

    printf( "posix_send_to_closed_port server=%s family=%s client=%s: %d datagrams to closed port %d, worst live receive gap %.1f ms (reference %.1f ms), pump %s\n",
            cell.server, cell.ipv6 ? "ipv6" : "ipv4", cell.client, sent_closed, closed.port, worst_gap * 1000.0, POSIX_HK_GAP_REFERENCE * 1000.0,
            posix_hk_server_pump( server, cell ) );
    for ( size_t i = 0; i < 3; i++ )
    {
        printf( "  live client %d slot %d: up %llu/%llu down %llu/%llu\n", (int) i, live[i].slot,
                (unsigned long long) live[i].received_up, (unsigned long long) live[i].sent_up,
                (unsigned long long) live[i].received_down, (unsigned long long) live[i].sent_down );
    }

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hard_killed_require( rocketnet_client_transport_state( live[i].client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    }

    posix_hk_require_accounted( server, live );

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hard_killed_require( live[i].received_up > up_during[i] && live[i].received_down > down_during[i] );
    }

    posix_hard_killed_require( rocketnet_server_transport_num_connected_clients( server ) == 3 );
    posix_hk_require_server_io( server, cell );

    for ( size_t i = 0; i < 3; i++ )
    {
        posix_hk_client_disconnect_and_destroy( live[i].client );
    }
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        rocketnet_xdp_veth_note_server( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    posix_hk_server_stop_and_destroy( server );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        posix_hk_xdp_down( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
}

static void posix_client_server_gone( const posix_hk_cell_t & cell )
{
    posix_hk_setenv( "ROCKETNET_CLIENT_TRANSPORT", cell.client );

    int port = 0;
    char server_address[128] = {};
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        // the veth setup brings a server up; this case starts with none, so
        // that one goes at once and a fresh one comes up below

        posix_hk_xdp_up( cell );
        snprintf( server_address, sizeof( server_address ), "%s", posix_hk_xdp_address );

        struct rocketnet_server_transport_t * first = posix_hk_server_create( cell, 0, 4 );

        rocketnet_xdp_veth_note_server( NULL );
        posix_hk_server_stop_and_destroy( first );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP

    // The plain socket cells leave their port closed for a second and bind it
    // afterwards, so the port is nobody's in that second: another process on
    // the machine (a runner sharing it, a case binding a port it chose in the
    // same range) can bind it first, and the server's create is then refused.
    // A refusal whose port a probe bind finds held is that collision: the case
    // starts again on a new closed port, up to three times. A refusal on a
    // port the probe finds free is the server's own and fails the case, with
    // the library's reason printed.

    static const int kClosedPortTries = 3;

    std::vector<posix_hk_live_t> live( 1 );
    struct rocketnet_server_transport_t * server = NULL;

    for ( int attempt = 0; !server; attempt++ )
    {
        if ( !posix_hk_is_xdp( cell ) )
        {
            port = posix_hk_closed_port( cell );
            posix_hk_server_address( cell, port, server_address, sizeof( server_address ) );
        }

        // the client starts its handshake against a closed port: every
        // request it sends draws ICMP port unreachable

        posix_hk_live_init( live[0], posix_hk_client_open( cell, server_address, 0x6F000ULL ) );

        const double start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 1.0 )
        {
            rocketnet_client_transport_update( live[0].client, rocketnet_platform_time() );
            posix_hard_killed_require( rocketnet_client_transport_state( live[0].client ) > ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
            rocketnet_platform_sleep( POSIX_HK_TICK );
        }

        // the server comes up on that port; the client connects through the
        // same receive thread that took the errors

        int refused = ROCKETNET_STATUS_OK;

        server = posix_hk_server_create( cell, port, posix_hk_is_xdp( cell ) ? 4 : 8, posix_hk_is_xdp( cell ) ? NULL : &refused );
        if ( !server )
        {
            const bool held = posix_hk_port_held( cell, port );

            printf( "posix_client_server_gone server=%s family=%s client=%s: attempt %d of %d: port %d %s\n",
                    cell.server, cell.ipv6 ? "ipv6" : "ipv4", cell.client, attempt + 1, kClosedPortTries, port,
                    held ? "was taken by another socket while it stood closed" : "is free: the refusal is the server's own" );
            fflush( stdout );
            posix_hard_killed_require( held );
            posix_hard_killed_require( attempt + 1 < kClosedPortTries );
            posix_hk_client_disconnect_and_destroy( live[0].client );
        }
    }

    if ( posix_hk_is_xdp( cell ) )
    {
        port = rocketnet_server_transport_port( server );
    }

    const double server_start = rocketnet_platform_time();

    posix_hk_connect_all( server, live, POSIX_HK_HANDSHAKE_SECONDS );

    const double connected_in = rocketnet_platform_time() - server_start;

    for ( int t = 0; t < 30; t++ )
    {
        const double tick_start = rocketnet_platform_time();

        posix_hk_tick( server, live, true, NULL );
        posix_hk_sleep_rest_of_tick( tick_start );
    }

    printf( "posix_client_server_gone server=%s family=%s client=%s: port %d closed for 1.0s, connected %.2fs after the server came up, down %llu up %llu\n",
            cell.server, cell.ipv6 ? "ipv6" : "ipv4", cell.client, port, connected_in,
            (unsigned long long) live[0].received_down, (unsigned long long) live[0].received_up );
    posix_hard_killed_require( rocketnet_client_transport_state( live[0].client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    posix_hard_killed_require( live[0].received_down > 0 && live[0].received_up > 0 );
    posix_hk_require_server_io( server, cell );

    posix_hk_client_disconnect_and_destroy( live[0].client );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        rocketnet_xdp_veth_note_server( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    posix_hk_server_stop_and_destroy( server );
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( posix_hk_is_xdp( cell ) )
    {
        posix_hk_xdp_down( NULL );
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
}

#if defined( __linux__ ) && ROCKETNET_XDP
void rocketnet_posix_hk_run_xdp_cell( int kind, bool ipv6 )
{
    posix_hk_cell_t cell;
    cell.server = "xdp";
    cell.client = "portable";
    cell.ipv6 = ipv6;

    if ( kind == 0 )
    {
        posix_hard_killed_client( cell );
    }
    else if ( kind == 1 )
    {
        posix_send_to_closed_port( cell );
    }
    else
    {
        posix_client_server_gone( cell );
    }
}
#endif // #if defined( __linux__ ) && ROCKETNET_XDP

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// ---------------------------------------------------------------------------
// the receive seam: each errno injected into the next recvmsg_x (the msgx
// arm) and recvmsg (the portable arm) return; macOS only, since the seam is
// the msgx arm's and SO_NUMRCVPKT is Darwin's

#define POSIX_SEAM_PACKETS 10
#define POSIX_SEAM_BYTES 64
#define POSIX_SEAM_STRIDE 1500

static struct rocketnet_platform_socket_t * posix_seam_socket_with_queue( const char * pump )
{
    rocketnet_address_t address;
    rocketnet_address_parse( &address, "127.0.0.1" );

    struct rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, 1024 * 1024, 1024 * 1024, pump );
    posix_hard_killed_require( socket );
    posix_hard_killed_require( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

    uint8_t data[POSIX_SEAM_BYTES];

    // every datagram queued before the receive under test runs, in order:
    // counted in datagrams (SO_NUMRCVPKT), since a byte count can reach the
    // total while the last datagram is still in flight. Loopback is not
    // lossless on macOS: a datagram the loopback input queue drops under load
    // from other processes never arrives, and waiting longer cannot bring it
    // (the scheduled Nightly CI of 2026-11-12 waited out its 2 s here on a
    // loaded runner; that run did not record the count it reached, which
    // this loop now prints). So a queue that is short at 2 s is drained and built
    // again, at most three times, each attempt printing what it reached. A
    // count above the total (a straggler from an earlier attempt) fails by
    // name: the order the receive checks would no longer hold.

    bool full = false;
    for ( int attempt = 1; attempt <= 3 && !full; attempt++ )
    {
        for ( int i = 0; i < POSIX_SEAM_PACKETS; i++ )
        {
            memset( data, i, sizeof( data ) );
            rocketnet_platform_socket_send_packet( socket, &address, data, (int) sizeof( data ) );
        }

        const double start = rocketnet_platform_time();
        int queued = 0;
        for ( ;; )
        {
            socklen_t queued_bytes = sizeof( queued );
            posix_hard_killed_require( getsockopt( socket->handle, SOL_SOCKET, SO_NUMRCVPKT, &queued, &queued_bytes ) == 0 );
            posix_hard_killed_require( queued <= POSIX_SEAM_PACKETS );
            if ( queued == POSIX_SEAM_PACKETS )
            {
                full = true;
                break;
            }
            if ( rocketnet_platform_time() - start >= 2.0 )
            {
                break;
            }
            rocketnet_platform_sleep( 0.001 );
        }

        if ( !full )
        {
            printf( "posix_seam_socket_with_queue pump=%s: attempt %d queued %d of %d datagrams in 2 s; draining and sending again\n", pump, attempt,
                    queued, POSIX_SEAM_PACKETS );
            uint8_t drain[POSIX_SEAM_STRIDE];
            while ( recv( socket->handle, drain, sizeof( drain ), 0 ) >= 0 )
            {
            }
        }
    }

    posix_hard_killed_require( full );

    return socket;
}

static int posix_seam_warnings = 0;

static void posix_seam_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) length;

    if ( level == ROCKETNET_LOG_LEVEL_WARN && strstr( message, "msgx pump pauses" ) != NULL )
    {
        posix_seam_warnings++;
    }
}

static void posix_seam_receive_errno( int error, const char * pump )
{
    struct rocketnet_platform_socket_t * socket = posix_seam_socket_with_queue( pump );

    rocketnet_address_t from[32];
    int bytes[32];
    static uint8_t data[32 * POSIX_SEAM_STRIDE];

    rocketnet_platform_inject_receive_errno_for_testing( error );

    int received = rocketnet_platform_socket_receive_packets( socket, from, data, POSIX_SEAM_STRIDE, bytes, 32 );

    // the arm consumed the injection: nothing is left pending

    rocketnet_platform_inject_receive_errno_for_testing( 0 );

    int total = received;

    if ( error == EAGAIN )
    {
        // EAGAIN is the drain's end: this call delivers nothing, never
        // pauses, and the next call delivers every queued datagram

        posix_hard_killed_require( received == 0 );
        total = rocketnet_platform_socket_receive_packets( socket, from, data, POSIX_SEAM_STRIDE, bytes, 32 );
    }

    printf( "posix_receive_seam errno=%d (%s) pump=%s: first call %d of %d, total %d, pump after %s\n", error, strerror( error ), pump,
            received, POSIX_SEAM_PACKETS, total, rocketnet_platform_socket_pump( socket ) );

    posix_hard_killed_require( total == POSIX_SEAM_PACKETS );
    for ( int i = 0; i < total; i++ )
    {
        posix_hard_killed_require( bytes[i] == POSIX_SEAM_BYTES );
        posix_hard_killed_require( data[(size_t) i * POSIX_SEAM_STRIDE] == (uint8_t) i );
    }

    posix_hard_killed_require( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

static void posix_seam_weather( int error )
{
    posix_seam_receive_errno( error, "msgx" );
    posix_seam_receive_errno( error, "portable" );
}

static void posix_seam_unknown_errno_pauses_msgx()
{
    // a genuinely unknown errno still pauses msgx: the call finishes on the
    // per-packet loop without losing a datagram, the pump reads portable
    // until the pause expires, and the pause logs once

    rocketnet_log_level( ROCKETNET_LOG_LEVEL_WARN );
    rocketnet_log_function( posix_seam_log, NULL );

    struct rocketnet_platform_socket_t * socket = posix_seam_socket_with_queue( "msgx" );
    rocketnet_address_t from[32];
    int bytes[32];
    static uint8_t data[32 * POSIX_SEAM_STRIDE];

    rocketnet_platform_inject_receive_errno_for_testing( EPROTOTYPE );

    const int received = rocketnet_platform_socket_receive_packets( socket, from, data, POSIX_SEAM_STRIDE, bytes, 32 );

    printf( "posix_receive_seam errno=%d (%s) pump=msgx: received %d of %d, pump after %s, pause warnings %d\n", EPROTOTYPE, strerror( EPROTOTYPE ),
            received, POSIX_SEAM_PACKETS, rocketnet_platform_socket_pump( socket ), posix_seam_warnings );
    posix_hard_killed_require( received == POSIX_SEAM_PACKETS );
    posix_hard_killed_require( strcmp( rocketnet_platform_socket_pump( socket ), "portable" ) == 0 );
    posix_hard_killed_require( posix_seam_warnings == 1 );

    // while paused the batch arm is not called: another receive runs the
    // per-packet loop and logs no second pause

    uint8_t one[POSIX_SEAM_BYTES];
    memset( one, 0x5A, sizeof( one ) );

    rocketnet_address_t self;
    rocketnet_address_parse( &self, "127.0.0.1" );
    self.port = from[0].port;
    rocketnet_platform_socket_send_packet( socket, &self, one, (int) sizeof( one ) );

    int got = 0;
    const double start = rocketnet_platform_time();
    while ( got == 0 && rocketnet_platform_time() - start < 2.0 )
    {
        got = rocketnet_platform_socket_receive_packets( socket, from, data, POSIX_SEAM_STRIDE, bytes, 32 );
    }

    posix_hard_killed_require( got == 1 );
    posix_hard_killed_require( posix_seam_warnings == 1 );

    rocketnet_platform_socket_destroy( socket );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// ---------------------------------------------------------------------------
// the case table: three case kinds per cell, then the seam cases (macOS)

static const char * posix_hk_kinds[] = { "test_posix_hard_killed_client", "test_posix_send_to_closed_port", "test_posix_client_server_gone" };

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

static const char * posix_hk_server_names[] = { "portable", "msgx" };
static const char * posix_hk_client_names[] = { "portable", "msgx" };

struct posix_seam_case_t
{
    const char * name;
    int error;
};

static const posix_seam_case_t posix_seam_cases[] = {
    { "test_posix_receive_seam_econnrefused", ECONNREFUSED },
    { "test_posix_receive_seam_ehostunreach", EHOSTUNREACH },
    { "test_posix_receive_seam_enetunreach", ENETUNREACH },
    { "test_posix_receive_seam_ehostdown", EHOSTDOWN },
    { "test_posix_receive_seam_enetdown", ENETDOWN },
    { "test_posix_receive_seam_enobufs", ENOBUFS },
    { "test_posix_receive_seam_eagain", EAGAIN },
    { "test_posix_receive_seam_eintr", EINTR },
    { "test_posix_receive_seam_unknown_errno_pauses_msgx", 0 },
};

#define POSIX_HK_NUM_SEAM_CASES ( (int) ( sizeof(posix_seam_cases) / sizeof(posix_seam_cases[0]) ) )

#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// io_uring last, so the cells before it keep their indexes where the kernel
// refuses the ring and the io_uring cells are not registered

static const char * posix_hk_server_names[] = { "portable", "gso", "io_uring" };
static const char * posix_hk_client_names[] = { "portable" };

#define POSIX_HK_NUM_SEAM_CASES 0

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#define POSIX_HK_MAX_SERVERS ( (int) ( sizeof(posix_hk_server_names) / sizeof(posix_hk_server_names[0]) ) )
#define POSIX_HK_NUM_CLIENTS ( (int) ( sizeof(posix_hk_client_names) / sizeof(posix_hk_client_names[0]) ) )
#define POSIX_HK_MAX_CELL_CASES ( 3 * POSIX_HK_MAX_SERVERS * 2 * POSIX_HK_NUM_CLIENTS )

// the server transports registered on this host: every name, except
// io_uring where rocketnet_server_uring_available() is false

static int posix_hk_num_servers()
{
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    static int count = -1;
    if ( count < 0 )
    {
        count = rocketnet_server_uring_available() ? POSIX_HK_MAX_SERVERS : POSIX_HK_MAX_SERVERS - 1;
    }

    return count;
#else
    return POSIX_HK_MAX_SERVERS;
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
}

static int posix_hk_num_cell_cases()
{
    return 3 * posix_hk_num_servers() * 2 * POSIX_HK_NUM_CLIENTS;
}

static char posix_hk_names[POSIX_HK_MAX_CELL_CASES][96];

static void posix_hk_cell_of( int index, int * kind, posix_hk_cell_t * cell )
{
    // index = ( ( kind * servers + server ) * 2 + family ) * clients + client

    const int servers = posix_hk_num_servers();
    const int client = index % POSIX_HK_NUM_CLIENTS;
    const int family = ( index / POSIX_HK_NUM_CLIENTS ) % 2;
    const int server = ( index / ( 2 * POSIX_HK_NUM_CLIENTS ) ) % servers;
    *kind = index / ( 2 * POSIX_HK_NUM_CLIENTS * servers );
    cell->server = posix_hk_server_names[server];
    cell->ipv6 = family == 1;
    cell->client = posix_hk_client_names[client];
}

int rocketnet_posix_hard_killed_client_test_count()
{
    return posix_hk_num_cell_cases() + POSIX_HK_NUM_SEAM_CASES;
}

const char * rocketnet_posix_hard_killed_client_test_name( int index )
{
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    if ( index >= posix_hk_num_cell_cases() )
    {
        return posix_seam_cases[index - posix_hk_num_cell_cases()].name;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    int kind = 0;
    posix_hk_cell_t cell;
    posix_hk_cell_of( index, &kind, &cell );
    snprintf( posix_hk_names[index], sizeof( posix_hk_names[index] ), "%s_%s_%s_client_%s", posix_hk_kinds[kind], cell.server, cell.ipv6 ? "ipv6" : "ipv4", cell.client );
    return posix_hk_names[index];
}

void rocketnet_posix_hard_killed_client_test_run( int index )
{
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    if ( index >= posix_hk_num_cell_cases() )
    {
        const posix_seam_case_t & seam = posix_seam_cases[index - posix_hk_num_cell_cases()];
        if ( seam.error == 0 )
        {
            posix_seam_unknown_errno_pauses_msgx();
        }
        else
        {
            posix_seam_weather( seam.error );
        }

        return;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    int kind = 0;
    posix_hk_cell_t cell;
    posix_hk_cell_of( index, &kind, &cell );
    if ( kind == 0 )
    {
        posix_hard_killed_client( cell );
    }
    else if ( kind == 1 )
    {
        posix_send_to_closed_port( cell );
    }
    else
    {
        posix_client_server_gone( cell );
    }
}

#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

int rocketnet_posix_hard_killed_child_main( int, char ** )
{
    return 2;
}

int rocketnet_posix_hard_killed_client_test_count()
{
    return 0;
}

const char * rocketnet_posix_hard_killed_client_test_name( int )
{
    return "";
}

void rocketnet_posix_hard_killed_client_test_run( int )
{
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
