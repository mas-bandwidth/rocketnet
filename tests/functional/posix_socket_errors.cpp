/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    Socket weather on every POSIX transport cell. A raw sender on loopback
    drives the receive error arms of a live server or client transport with
    an oversize datagram, runts, a seeded storm of random garbage and
    zero-length datagrams interleaved with valid traffic; each cell proves the
    valid traffic arrives exactly, each prefilter counter moves by the exact
    count, the pump the socket chose is the pump it keeps, and the connection
    lives. The test-only send seam then makes a socket's sends report ENOBUFS
    and EAGAIN, and a real loopback burst at the smallest send buffer that
    carries a datagram prices the send path: sent equals received plus the
    drops the senders counted.
*/

#include "../native_shutdown.h"
#include "rocketnet_internal.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_platform.h"
#include "rocketnet_address.h"
#include "rocketnet_constants.h"
#include "rocketnet_counters.h"
#include "rocketnet_protocol.h"
#include "rocketnet_wire.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../kernel_drops.h"

// defined in tests/functional/harness.inc: the connect token timestamp from the clock that judges it
uint64_t rocketnet_functional_token_timestamp( uint64_t token_epoch_unix_seconds, double time );

#if ROCKETNET_DEV && ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <atomic>

#if defined( __linux__ )
#include "rocketnet_server_gso.h"
#include "rocketnet_server_uring.h"
#include "reserved_port.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#endif // #if defined( __linux__ )

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#include "rocketnet_server_msgx.h"
#include "rocketnet_receive_prefilter.h"
#include "reserved_port.h"
#include <poll.h>
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// darwin declares IPV6_DONTFRAG only under __APPLE_USE_RFC_3542, which the
// platform layer defines for itself; the option number is the RFC 3542 one
#if defined( __APPLE__ ) && !defined( IPV6_DONTFRAG )
#define IPV6_DONTFRAG 62
#endif // #if defined( __APPLE__ ) && !defined( IPV6_DONTFRAG )

static void posix_check_impl( bool condition, const char * text, const char * file, int line )
{
    if ( condition )
    {
        return;
    }
    printf( "check failed: ( %s ), file %s, line %d\n", text, file, line );
    fflush( stdout );
    exit( 1 );
}

#define posix_check( condition ) posix_check_impl( (condition), #condition, __FILE__, __LINE__ )

// receive the `count` datagrams of sends[] through the socket's batch receive,
// each matched by its bytes and each exactly once (a datagram that matches none,
// or one already seen, fails). Loopback can drop one (tests/kernel_drops.h):
// what is still missing at the deadline is sent again through the batch send
// only when the kernel counted that many receive drops; otherwise the loss is
// the socket layer's and the case fails. Returns the count received.

#define POSIX_RECEIVE_EACH_MAX 128

static int posix_receive_each( rocketnet_platform_socket_t * socket, struct rocketnet_loss_gate_t * gate, const struct rocketnet_platform_send_t * sends, int count )
{
    posix_check( count > 0 && count <= POSIX_RECEIVE_EACH_MAX );

    bool arrived[POSIX_RECEIVE_EACH_MAX];
    memset( arrived, 0, sizeof( arrived ) );

    static uint8_t data[8 * ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from[8];
    int bytes[8];

    int received = 0;
    double wait = 5.0;
    double start = rocketnet_platform_time();
    while ( received < count )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: received %d of %d\n", gate->name, received, count );
            fflush( stdout );
            posix_check( rocketnet_loss_gate_resend( gate, count - received ) );

            struct rocketnet_platform_send_t missing[POSIX_RECEIVE_EACH_MAX];
            int num_missing = 0;
            for ( int i = 0; i < count; i++ )
            {
                if ( !arrived[i] )
                {
                    missing[num_missing++] = sends[i];
                }
            }

            rocketnet_platform_socket_send_packets( socket, missing, num_missing );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        const int got = rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, 8 );
        if ( got == 0 )
        {
            rocketnet_platform_sleep( 0.0005 );
            continue;
        }

        for ( int g = 0; g < got; g++ )
        {
            const uint8_t * packet = data + (size_t) g * ROCKETNET_RECEIVE_CEILING;
            int match = -1;
            for ( int i = 0; i < count; i++ )
            {
                if ( bytes[g] == sends[i].packet_bytes && memcmp( packet, sends[i].packet_data, (size_t) bytes[g] ) == 0 )
                {
                    match = i;
                    break;
                }
            }
            posix_check( match >= 0 );
            posix_check( !arrived[match] );
            arrived[match] = true;
            received++;
        }
    }

    return received;
}


// ---------------------------------------------------
// the Linux native server transports (gso, io_uring) own their sockets, so no
// platform socket appears for them. Each counts its size drops in its own
// RECEIVE_DROPPED_SIZE: io_uring's size pass drops below the smallest packet
// a server reads and the server reads those drops into PREFILTER_TOO_SHORT
// and PREFILTER_TOO_LARGE through the builtin transport's receive_drops hook;
// gso drops only below a prefilter header or above the ceiling (with a
// filter set, in its prefilter call) and folds them into the same rows, and
// PACKETS_RECEIVED, through its own drop tally, as main would
// (sdk/rocketnet_driver_builtin.cpp)

void * rocketnet_server_transport_io_name_for_testing( struct rocketnet_server_transport_t * server_transport );

// the portable server transport sends on its own TX worker
// (sdk/rocketnet_driver_builtin.cpp): send_packets copies the update into a
// bank and returns before any send call is made

bool rocketnet_portable_tx_test_drained( void * transport );

// forcing the gso plain tiers: every following gso create probes neither
// UDP_SEGMENT nor UDP_GRO, and each pair proves it got the plain tiers

#if defined( __linux__ )
static int posix_gso_forced_plain = 0;

static void posix_force_gso_plain( int on )
{
    rocketnet_server_gso_test_force_create_flags( on ? ( ROCKETNET_SERVER_GSO_DISABLE_SEGMENT | ROCKETNET_SERVER_GSO_DISABLE_GRO ) : 0 );
    posix_gso_forced_plain = on;
}
#endif // #if defined(__linux__)

#define POSIX_NATIVE_NONE   0
#define POSIX_NATIVE_GSO    1
#define POSIX_NATIVE_URING  2
#define POSIX_NATIVE_MSGX   3   // macOS: the msgx server owns a shared socket and one per client

static int posix_native_kind( const char * server_transport_io )
{
#if defined( __linux__ )
    if ( strcmp( server_transport_io, "gso" ) == 0 )
    {
        return POSIX_NATIVE_GSO;
    }
    if ( strcmp( server_transport_io, "io_uring" ) == 0 )
    {
        return POSIX_NATIVE_URING;
    }
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    if ( strcmp( server_transport_io, "msgx" ) == 0 )
    {
        return POSIX_NATIVE_MSGX;
    }
#else
    (void) server_transport_io;
#endif // #if defined( __linux__ )
    return POSIX_NATIVE_NONE;
}

static uint64_t posix_native_counter( int kind, void * transport, int gso_index, int uring_index )
{
#if defined( __linux__ )
    if ( kind == POSIX_NATIVE_GSO )
    {
        uint64_t counters[ROCKETNET_NUM_COUNTERS];
        rocketnet_server_gso_counters( (struct rocketnet_server_gso_t *) transport, counters );
        return counters[gso_index];
    }

    if ( kind == POSIX_NATIVE_URING )
    {
        uint64_t counters[ROCKETNET_NUM_COUNTERS];
        rocketnet_server_uring_counters( (struct rocketnet_server_uring_t *) transport, counters );
        return counters[uring_index];
    }
#else
    (void) transport;
    (void) gso_index;
    (void) uring_index;
#endif // #if defined( __linux__ )
    (void) kind;

    return 0;
}

static uint64_t posix_native_dropped_size( int kind, void * transport )
{
#if defined( __linux__ )
    return posix_native_counter( kind, transport, ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SIZE, ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SIZE );
#else
    return posix_native_counter( kind, transport, 0, 0 );
#endif // #if defined( __linux__ )
}

// ---------------------------------------------------
// the socket a create made: the registry diff across the call

#define POSIX_MAX_SOCKETS 256

static int posix_list_sockets( rocketnet_platform_socket_t ** sockets )
{
    return rocketnet_platform_sockets_for_testing( sockets, POSIX_MAX_SOCKETS );
}

static rocketnet_platform_socket_t * posix_new_socket( rocketnet_platform_socket_t ** before, int num_before )
{
    rocketnet_platform_socket_t * after[POSIX_MAX_SOCKETS];
    const int num_after = posix_list_sockets( after );
    rocketnet_platform_socket_t * found = NULL;
    for ( int i = 0; i < num_after; i++ )
    {
        bool old = false;

        for ( int j = 0; j < num_before; j++ )
        {
            old = old || before[j] == after[i];
        }

        if ( !old )
        {
            posix_check( found == NULL );
            found = after[i];
        }
    }

    posix_check( found != NULL );
    return found;
}

static uint64_t posix_next_random( uint64_t * state )
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static socklen_t posix_sockaddr( int ipv6, uint16_t port, struct sockaddr_storage * storage )
{
    memset( storage, 0, sizeof( *storage ) );

    if ( ipv6 )
    {
        struct sockaddr_in6 * address = (struct sockaddr_in6 *) storage;
        address->sin6_family = AF_INET6;
        address->sin6_port = htons( port );
        address->sin6_addr = in6addr_loopback;
        return sizeof( struct sockaddr_in6 );
    }

    struct sockaddr_in * address = (struct sockaddr_in *) storage;
    address->sin_family = AF_INET;
    address->sin_port = htons( port );
    address->sin_addr.s_addr = htonl( INADDR_LOOPBACK );

    return sizeof( struct sockaddr_in );
}

static int posix_open_raw_sender( int ipv6 )
{
    int s = socket( ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( s >= 0 );

    // an oversize datagram needs a send buffer above it (the darwin default
    // is net.inet.udp.maxdgram, 9216 bytes)

    int bytes = 256 * 1024;
    posix_check( setsockopt( s, SOL_SOCKET, SO_SNDBUF, &bytes, sizeof( bytes ) ) == 0 );
    return s;
}

static void posix_set_dont_fragment( int s, int ipv6, int value )
{
    if ( ipv6 )
    {
#if defined( IPV6_DONTFRAG )
        setsockopt( s, IPPROTO_IPV6, IPV6_DONTFRAG, &value, sizeof( value ) );
#endif // #if defined( IPV6_DONTFRAG )
    }
    else
    {
#if defined( IP_DONTFRAG )
        setsockopt( s, IPPROTO_IP, IP_DONTFRAG, &value, sizeof( value ) );
#endif // #if defined( IP_DONTFRAG )
    }
#if defined( __linux__ )
    int mode = value ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
    setsockopt( s, ipv6 ? IPPROTO_IPV6 : IPPROTO_IP, ipv6 ? IPV6_MTU_DISCOVER : IP_MTU_DISCOVER, &mode, sizeof( mode ) );
#endif // #if defined( __linux__ )
}

static uint16_t posix_local_port( rocketnet_platform_socket_t * socket )
{
    struct sockaddr_storage storage;
    socklen_t bytes = sizeof( storage );
    posix_check( getsockname( socket->handle, (struct sockaddr *) &storage, &bytes ) == 0 );
    if ( storage.ss_family == AF_INET6 )
    {
        return ntohs( ( (struct sockaddr_in6 *) &storage )->sin6_port );
    }
    return ntohs( ( (struct sockaddr_in *) &storage )->sin_port );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
// datagrams queued on a socket and not yet read: darwin counts them
// (SO_NUMRCVPKT, zero-length ones included). Only the darwin create case
// below asks.
static int posix_queued_datagrams( rocketnet_platform_socket_t * socket )
{
    int count = 0;
    socklen_t bytes = sizeof( count );
    posix_check( getsockopt( socket->handle, SOL_SOCKET, SO_NUMRCVPKT, &count, &bytes ) == 0 );
    return count;
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// ---------------------------------------------------
// a connected pair on one cell

struct posix_pair_t
{
    struct rocketnet_server_transport_t * server;
    struct rocketnet_client_transport_t * client;
    rocketnet_platform_socket_t * server_socket;
    rocketnet_platform_socket_t * client_socket;
    const char * server_pump;
    const char * client_pump;
    int ipv6;
    int client_index;
    int native;             // POSIX_NATIVE_*: the server transport owns its sockets
    void * transport;          // the native server transport instance
};

static void posix_pair_update( struct posix_pair_t * pair )
{
    rocketnet_client_transport_send_packets( pair->client );
    rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
    rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
    rocketnet_server_transport_send_packets( pair->server );
}

static void posix_pair_check_connected( struct posix_pair_t * pair )
{
    posix_check( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    posix_check( rocketnet_server_transport_num_connected_clients( pair->server ) == 1 );
    if ( pair->server_socket )
    {
        posix_check( strcmp( rocketnet_platform_socket_pump( pair->server_socket ), pair->server_pump ) == 0 );
    }

    posix_check( strcmp( rocketnet_platform_socket_pump( pair->client_socket ), pair->client_pump ) == 0 );
}

static void posix_pair_create( struct posix_pair_t * pair, int ipv6, const char * server_transport_io, const char * client_transport_io,
                               const char * server_pump, const char * client_pump )
{
    memset( pair, 0, sizeof( *pair ) );
    pair->ipv6 = ipv6;
    pair->server_pump = server_pump;
    pair->client_pump = client_pump;

    // each cell names the transports it tests, so a transport pin in the
    // environment (ROCKETNET_SERVER_TRANSPORT, ROCKETNET_CLIENT_TRANSPORT)
    // is lifted for the two creates below and restored after them, as
    // posix_cell_begin (tests/functional/posix_lifecycle_stress.cpp) does.
    // under a pin the transport order grants the pinned transport, and a gso or io_uring
    // cell casts pair->transport to its own transport type
    // (posix_native_counter and posix_linux_uring_fail_sends, both in this file)

    char saved_server_transport[64] = "";
    char saved_client_transport[64] = "";
    const char * pinned_server = getenv( "ROCKETNET_SERVER_TRANSPORT" );
    const char * pinned_client = getenv( "ROCKETNET_CLIENT_TRANSPORT" );
    const bool server_pinned = pinned_server != NULL;
    const bool client_pinned = pinned_client != NULL;
    if ( server_pinned )
    {
        snprintf( saved_server_transport, sizeof( saved_server_transport ), "%s", pinned_server );
    }

    if ( client_pinned )
    {
        snprintf( saved_client_transport, sizeof( saved_client_transport ), "%s", pinned_client );
    }

    unsetenv( "ROCKETNET_SERVER_TRANSPORT" );
    unsetenv( "ROCKETNET_CLIENT_TRANSPORT" );

    rocketnet_platform_socket_t * before[POSIX_MAX_SOCKETS];

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", server_transport_io );

    int num_before = posix_list_sockets( before );

    pair->server = rocketnet_server_transport_create( NULL, ipv6 ? "[::1]" : "127.0.0.1", &server_config );
    posix_check( pair->server != NULL );

    if ( strcmp( server_transport_io, "auto" ) != 0 )
    {
        posix_check( strcmp( rocketnet_server_transport_io_name( pair->server ), server_transport_io ) == 0 );
    }

    pair->native = posix_native_kind( server_transport_io );
    if ( pair->native != POSIX_NATIVE_NONE )
    {
        pair->transport = rocketnet_server_transport_io_name_for_testing( pair->server );
    }
    else
    {
        pair->server_socket = posix_new_socket( before, num_before );
    }
#if defined( __linux__ )
    if ( pair->native == POSIX_NATIVE_GSO && posix_gso_forced_plain )
    {
        posix_check( ( rocketnet_server_gso_features( (struct rocketnet_server_gso_t *) pair->transport ) &
                       ( ROCKETNET_SERVER_GSO_FEATURE_SEGMENT | ROCKETNET_SERVER_GSO_FEATURE_GRO ) ) == 0 );
    }
#endif // #if defined( __linux__ )

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), ipv6 ? "[::1]:%d" : "127.0.0.1:%d", rocketnet_server_transport_port( pair->server ) );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];

    posix_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(),
                                                     rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, 1000.0 ),
                                                     token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", client_transport_io );

    num_before = posix_list_sockets( before );
    pair->client = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
    posix_check( pair->client != NULL );
    pair->client_socket = posix_new_socket( before, num_before );

    if ( server_pinned )
    {
        setenv( "ROCKETNET_SERVER_TRANSPORT", saved_server_transport, 1 );
    }

    if ( client_pinned )
    {
        setenv( "ROCKETNET_CLIENT_TRANSPORT", saved_client_transport, 1 );
    }

    const double start = rocketnet_platform_time();
    const double deadline = start + 10.0;
    int connect_updates = 0;
    while ( rocketnet_platform_time() < deadline )
    {
        posix_pair_update( pair );
        connect_updates++;
        if ( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( pair->server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    pair->client_index = rocketnet_client_transport_client_index( pair->client );
    if ( pair->client_index < 0 )
    {
        printf( "connect did not complete: ipv%d server=%s client=%s client state %d, server connected %d, %d updates in %.3f s\n",
                ipv6 ? 6 : 4, server_transport_io, client_transport_io, (int) rocketnet_client_transport_state( pair->client ),
                rocketnet_server_transport_num_connected_clients( pair->server ), connect_updates, rocketnet_platform_time() - start );
        fflush( stdout );
    }

    posix_check( pair->client_index >= 0 );
    posix_pair_check_connected( pair );
}

static void posix_pair_destroy( struct posix_pair_t * pair )
{
    rn_native_client_transport_stop_and_destroy( pair->client );
    rn_native_server_transport_stop_and_destroy( pair->server );
}

// ---------------------------------------------------
// receive weather

#define POSIX_WEATHER_GARBAGE       1000
#define POSIX_WEATHER_ROUNDS        20
#define POSIX_WEATHER_ZEROS         8       // zero-length datagrams per round, interleaved
#define POSIX_WEATHER_CHUNK         16      // datagrams sent before they must all be counted (16 x 1500 bytes: far inside any receive buffer)
#define POSIX_WEATHER_CHUNK_WAIT    2.0     // seconds a chunk may take to be counted before what is missing is sent again
#define POSIX_WEATHER_RESENDS       3       // resends of one chunk before the case fails
#define POSIX_WEATHER_VALID_BYTES   100

struct posix_expect_t
{
    uint64_t too_short;
    uint64_t too_large;
    uint64_t wrong_epoch;
    uint64_t wrong_value;
    uint64_t transport_size;   // a native transport's size pass: outside [its floor, receive ceiling] (posix_expect_count)
};

static int posix_weather_native = POSIX_NATIVE_NONE;
static const char * posix_weather_note = "";
static void * posix_weather_transport = NULL;

static void posix_classify( const uint8_t * data, int bytes, struct posix_expect_t * expect )
{
    if ( bytes < ROCKETNET_PREFILTER_BYTES )
    {
        expect->too_short++;
    }
    else if ( bytes > ROCKETNET_RECEIVE_CEILING )
    {
        expect->too_large++;
    }
    else if ( data[1] != ROCKETNET_FILTER_EPOCH_UNKEYED )
    {
        expect->wrong_epoch++;
    }
    else
    {
        expect->wrong_value++;
    }
}

static void posix_expect_count( const uint8_t * data, int bytes, struct posix_expect_t * expect );

static void posix_send_datagram( int sender, const struct sockaddr_storage * to, socklen_t to_bytes, const uint8_t * data, int bytes,
                                 struct posix_expect_t * expect )
{
    const ssize_t sent = sendto( sender, data, (size_t) bytes, 0, (const struct sockaddr *) to, to_bytes );
    if ( sent != bytes )
    {
        printf( "raw send of %d bytes answered %d (%s)\n", bytes, (int) sent, strerror( errno ) );
    }

    posix_check( sent == bytes );
    if ( !expect )
    {
        return;
    }
    posix_expect_count( data, bytes, expect );
}

// what one datagram of these bytes adds to the receiver's counters, the
// receiver's own classification (posix_classify) and the native size pass

static void posix_expect_count( const uint8_t * data, int bytes, struct posix_expect_t * expect )
{
#if defined( __linux__ )
    // a zero-length datagram: the portable pump skips it uncounted; the gso
    // worker and the io_uring receive count it in their size pass

    if ( bytes == 0 && posix_weather_native == POSIX_NATIVE_NONE )
    {
        return;
    }

    // the size pass's floor: io_uring drops below the smallest packet a
    // server reads; gso only below a prefilter header, and hands a datagram
    // that holds one but is shorter than a packet to its prefilter, which
    // classifies it as posix_classify does (RN-1 t10 rule 2)

    const int native_floor = posix_weather_native == POSIX_NATIVE_GSO ? ROCKETNET_PREFILTER_BYTES : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES;

    if ( posix_weather_native != POSIX_NATIVE_NONE && ( bytes < native_floor || bytes > ROCKETNET_RECEIVE_CEILING ) )
    {
        // one drop, read two ways: the transport's own size counter, and the
        // transport's prefilter size counter it maps to, so an oversize
        // datagram reads PREFILTER_TOO_LARGE here as it does on portable

        expect->transport_size++;

        if ( bytes > ROCKETNET_RECEIVE_CEILING )
        {
            expect->too_large++;
        }
        else
        {
            expect->too_short++;
        }

        return;
    }
#endif // #if defined( __linux__ )
    if ( bytes == 0 && posix_weather_native == POSIX_NATIVE_MSGX )
    {
        // the msgx receive worker runs the prefilter on every datagram it
        // reads, a zero-length one included: too short, counted
        expect->too_short++;
        return;
    }

    if ( bytes > 0 )
    {
        posix_classify( data, bytes, expect );
    }
}

static void posix_counters_read( const struct rocketnet_counters_t * counters, struct posix_expect_t * out )
{
    out->too_short = counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_SHORT];
    out->too_large = counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE];
    out->wrong_epoch = counters->values[ROCKETNET_COUNTER_PREFILTER_WRONG_EPOCH];
    out->wrong_value = counters->values[ROCKETNET_COUNTER_PREFILTER_WRONG_VALUE];
    out->transport_size = posix_native_dropped_size( posix_weather_native, posix_weather_transport );
}

static bool posix_expect_equal( const struct posix_expect_t * a, const struct posix_expect_t * b )
{
    return a->too_short == b->too_short && a->too_large == b->too_large && a->wrong_epoch == b->wrong_epoch && a->wrong_value == b->wrong_value &&
           a->transport_size == b->transport_size;
}

static void posix_valid_payload( int index, uint8_t * payload )
{
    payload[0] = (uint8_t) index;
    payload[1] = (uint8_t) ~index;

    for ( int i = 2; i < POSIX_WEATHER_VALID_BYTES; i++ )
    {
        payload[i] = (uint8_t) ( index * 37 + i );
    }
}

static bool posix_valid_matches( int index, const uint8_t * payload, int bytes )
{
    uint8_t expected[POSIX_WEATHER_VALID_BYTES];
    posix_valid_payload( index, expected );
    return bytes == POSIX_WEATHER_VALID_BYTES && memcmp( payload, expected, POSIX_WEATHER_VALID_BYTES ) == 0;
}

// the counters are read through the call each time: the server folds its
// transport's own drop counts in on that call (sdk/rocketnet_server_transport.cpp)

static const struct rocketnet_counters_t * posix_pair_counters( struct posix_pair_t * pair, int at_server )
{
    return at_server ? rocketnet_server_transport_counters( pair->server ) : rocketnet_client_transport_counters( pair->client );
}

// at_server: the raw sender is an outside socket aimed at the server
// transport, and the client sends the valid traffic. otherwise the weather
// comes from the server's own socket (the one address the client listens to)
// and the server sends the valid traffic.

static void posix_weather_cell( int ipv6, int at_server, const char * server_transport_io, const char * client_transport_io,
                                const char * server_pump, const char * client_pump )
{
    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, server_transport_io, client_transport_io, server_pump, client_pump );
    posix_weather_native = at_server ? pair.native : POSIX_NATIVE_NONE;
    posix_weather_transport = at_server ? pair.transport : NULL;

    int sender;
    bool own_sender = false;
    struct sockaddr_storage to;
    socklen_t to_bytes;

    if ( at_server )
    {
        sender = posix_open_raw_sender( ipv6 );
        own_sender = true;
        to_bytes = posix_sockaddr( ipv6, (uint16_t) rocketnet_server_transport_port( pair.server ), &to );
    }
    else
    {
        sender = pair.server_socket->handle;
        to_bytes = posix_sockaddr( ipv6, posix_local_port( pair.client_socket ), &to );
    }

    struct posix_expect_t expect;
    posix_counters_read( posix_pair_counters( &pair, at_server ), &expect );

    static uint8_t buffer[65507];
    uint64_t random_state = UINT64_C( 0x9e3779b97f4a7c15 ) ^ (uint64_t) ( ipv6 * 2 + at_server );
    int garbage_sent = 0;
    int valid_sent = 0;
    int valid_seen = 0;

    // Loopback does not promise delivery: macOS drops a datagram when a
    // burst overruns the receiving socket or the loopback input queue, more
    // so on a loaded runner (Nightly CI 43263328293: a round's 50 storm
    // datagrams and its valid payload never counted in 5 s). The counts here
    // are exact, so a loss cannot be waited out. The storm goes in chunks of
    // POSIX_WEATHER_CHUNK, and each chunk is kept until its datagrams are
    // counted. What a chunk is still short of after POSIX_WEATHER_CHUNK_WAIT
    // seconds is sent again from the chunk's own datagrams, class by class
    // (every datagram of one class moves the counters the same way), at most
    // POSIX_WEATHER_RESENDS times, each resend printed. The valid payload is
    // sent again the same way. A datagram that was only late and arrives
    // after its resend overshoots its class, and that fails by name: no
    // count may exceed what was sent.

    static uint8_t chunk_data[POSIX_WEATHER_CHUNK][65507];
    int chunk_bytes[POSIX_WEATHER_CHUNK];
    struct posix_expect_t chunk_class[POSIX_WEATHER_CHUNK];
    int chunk_count = 0;
    int resends = 0;
    int round = 0;

    // one update; every valid payload that arrived is checked and counted

    auto pump = [&]()
    {
        posix_pair_update( &pair );

        if ( at_server )
        {
            const int num_payloads = rocketnet_server_transport_num_payloads( pair.server );
            for ( int i = 0; i < num_payloads; i++ )
            {
                int client_index = -1;
                int payload_bytes = 0;
                uint8_t * payload = rocketnet_server_transport_payload( pair.server, i, &client_index, &payload_bytes );
                posix_check( client_index == pair.client_index );
                posix_check( valid_seen < valid_sent );
                posix_check( posix_valid_matches( valid_seen, payload, payload_bytes ) );
                valid_seen++;
            }
        }
        else
        {
            const int num_payloads = rocketnet_client_transport_num_payloads( pair.client );
            for ( int i = 0; i < num_payloads; i++ )
            {
                int payload_bytes = 0;
                uint8_t * payload = rocketnet_client_transport_payload( pair.client, i, &payload_bytes );

                posix_check( valid_seen < valid_sent );
                posix_check( posix_valid_matches( valid_seen, payload, payload_bytes ) );
                valid_seen++;
            }
        }
    };

    auto send_valid = [&]( int index )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = at_server ? rocketnet_client_transport_start_packet( pair.client, POSIX_WEATHER_VALID_BYTES, &context )
                                    : rocketnet_server_transport_start_packet( pair.server, pair.client_index, POSIX_WEATHER_VALID_BYTES, &context );
        posix_check( frame != NULL );
        posix_valid_payload( index, frame );

        if ( at_server )
        {
            posix_check( rocketnet_client_transport_finish_packet( pair.client, &context, POSIX_WEATHER_VALID_BYTES ) > 0 );
            rocketnet_client_transport_send_packets( pair.client );
        }
        else
        {
            posix_check( rocketnet_server_transport_finish_packet( pair.server, &context, POSIX_WEATHER_VALID_BYTES ) > 0 );
            rocketnet_server_transport_send_packets( pair.server );
        }
    };

    auto send_kept = [&]( int i )
    {
        // the oversize datagram is above the loopback MTU with dont-fragment
        // set; lifted for that send only
        if ( chunk_bytes[i] > 1500 )
        {
            posix_set_dont_fragment( sender, ipv6, 0 );
        }
        posix_send_datagram( sender, &to, to_bytes, chunk_data[i], chunk_bytes[i], NULL );
        if ( chunk_bytes[i] > 1500 )
        {
            posix_set_dont_fragment( sender, ipv6, 1 );
        }
    };

    // send a datagram and keep it in the chunk (counted into expect)

    auto send_and_keep = [&]( const uint8_t * data, int bytes, bool counted )
    {
        posix_check( chunk_count < POSIX_WEATHER_CHUNK );
        const int i = chunk_count++;
        memcpy( chunk_data[i], data, (size_t) bytes );
        chunk_bytes[i] = bytes;
        memset( &chunk_class[i], 0, sizeof( chunk_class[i] ) );
        if ( counted )
        {
            posix_expect_count( data, bytes, &chunk_class[i] );
        }
        send_kept( i );
        expect.too_short += chunk_class[i].too_short;
        expect.too_large += chunk_class[i].too_large;
        expect.wrong_epoch += chunk_class[i].wrong_epoch;
        expect.wrong_value += chunk_class[i].wrong_value;
        expect.transport_size += chunk_class[i].transport_size;
    };

    auto print_short = [&]( const char * what, int updates, const struct posix_expect_t * now )
    {
        printf( "round %d %s after %d updates: too_short %llu/%llu too_large %llu/%llu wrong_epoch %llu/%llu wrong_value %llu/%llu transport_size %llu/%llu valid %d/%d\n",
                round, what, updates, (unsigned long long) now->too_short, (unsigned long long) expect.too_short,
                (unsigned long long) now->too_large, (unsigned long long) expect.too_large, (unsigned long long) now->wrong_epoch,
                (unsigned long long) expect.wrong_epoch, (unsigned long long) now->wrong_value, (unsigned long long) expect.wrong_value,
                (unsigned long long) now->transport_size, (unsigned long long) expect.transport_size, valid_seen, valid_sent );
    };

    // wait until the counters reach expect (and, with all_valid, every valid
    // payload has arrived); resend what is missing, bounded; then forget the chunk

    auto settle = [&]( bool all_valid )
    {
        for ( int attempt = 0;; attempt++ )
        {
            const double deadline = rocketnet_platform_time() + POSIX_WEATHER_CHUNK_WAIT;
            int updates = 0;
            struct posix_expect_t now;
            for ( ;; )
            {
                pump();
                updates++;
                posix_counters_read( posix_pair_counters( &pair, at_server ), &now );

                const bool over = now.too_short > expect.too_short || now.too_large > expect.too_large || now.wrong_epoch > expect.wrong_epoch ||
                                  now.wrong_value > expect.wrong_value || now.transport_size > expect.transport_size;
                if ( over )
                {
                    print_short( "counted more than was sent", updates, &now );
                    posix_check( !over );
                }

                if ( posix_expect_equal( &now, &expect ) && ( !all_valid || valid_seen == valid_sent ) )
                {
                    chunk_count = 0;
                    return;
                }

                if ( rocketnet_platform_time() >= deadline )
                {
                    break;
                }

                rocketnet_platform_sleep( 0.001 );
            }

            print_short( "still short", updates, &now );
            const bool may_resend = attempt < POSIX_WEATHER_RESENDS;
            posix_check( may_resend );
            resends++;

            // the deficit, class by class, filled from the chunk's own datagrams

            struct posix_expect_t deficit;
            deficit.too_short = expect.too_short - now.too_short;
            deficit.too_large = expect.too_large - now.too_large;
            deficit.wrong_epoch = expect.wrong_epoch - now.wrong_epoch;
            deficit.wrong_value = expect.wrong_value - now.wrong_value;
            deficit.transport_size = expect.transport_size - now.transport_size;
            int resent = 0;
            for ( int i = chunk_count - 1; i >= 0; i-- )
            {
                const struct posix_expect_t * c = &chunk_class[i];
                const bool counted = c->too_short || c->too_large || c->wrong_epoch || c->wrong_value || c->transport_size;
                if ( counted && c->too_short <= deficit.too_short && c->too_large <= deficit.too_large && c->wrong_epoch <= deficit.wrong_epoch &&
                     c->wrong_value <= deficit.wrong_value && c->transport_size <= deficit.transport_size )
                {
                    send_kept( i );
                    deficit.too_short -= c->too_short;
                    deficit.too_large -= c->too_large;
                    deficit.wrong_epoch -= c->wrong_epoch;
                    deficit.wrong_value -= c->wrong_value;
                    deficit.transport_size -= c->transport_size;
                    resent++;
                }
            }
            const bool covered = deficit.too_short == 0 && deficit.too_large == 0 && deficit.wrong_epoch == 0 && deficit.wrong_value == 0 && deficit.transport_size == 0;
            posix_check( covered );

            int valid_resent = 0;
            if ( all_valid )
            {
                for ( int index = valid_seen; index < valid_sent; index++ )
                {
                    send_valid( index );
                    valid_resent++;
                }
            }

            printf( "round %d resend %d of %d: %d storm datagrams and %d valid payloads sent again\n", round, attempt + 1, POSIX_WEATHER_RESENDS, resent,
                    valid_resent );
        }
    };

    for ( round = 0; round < POSIX_WEATHER_ROUNDS; round++ )
    {
        // the valid traffic for this round leaves first, through the
        // transport, so its datagram is in flight while the weather lands

        send_valid( valid_sent );
        valid_sent++;

        // the first round carries the oversize datagram and the two runts

        if ( round == 0 )
        {
            for ( int i = 0; i < 65507; i++ )
            {
                buffer[i] = (uint8_t) ( 0x11 + i );
            }

            send_and_keep( buffer, 65507, true );
            buffer[0] = 0x40;
            send_and_keep( buffer, 1, true );
            send_and_keep( buffer, ROCKETNET_PREFILTER_BYTES - 1, true );
            settle( false );
        }

        // the seeded storm, a zero-length datagram between every few. Every
        // receiver drains on its own thread (the server transports' receive
        // workers, the client's I/O thread): every datagram behind every
        // zero-length one is read within the chunk's wait, where a drain
        // that stopped at a zero-length datagram would stall.

        const int garbage_this_round = POSIX_WEATHER_GARBAGE / POSIX_WEATHER_ROUNDS;
        for ( int g = 0; g < garbage_this_round; g++ )
        {
            if ( g % ( garbage_this_round / POSIX_WEATHER_ZEROS ) == 0 )
            {
                if ( chunk_count == POSIX_WEATHER_CHUNK )
                {
                    settle( false );
                }
                send_and_keep( buffer, 0, posix_weather_native != POSIX_NATIVE_NONE );
            }

            const int bytes = (int) ( posix_next_random( &random_state ) % 1500 ) + 1;
            for ( int i = 0; i < bytes; i++ )
            {
                buffer[i] = (uint8_t) posix_next_random( &random_state );
            }

            if ( chunk_count == POSIX_WEATHER_CHUNK )
            {
                settle( false );
            }
            send_and_keep( buffer, bytes, true );
            garbage_sent++;
        }

        settle( true );
        posix_pair_check_connected( &pair );
    }

    if ( resends > 0 )
    {
        printf( "  %d resends: loopback lost datagrams this run\n", resends );
    }

    // a few quiet updates: nothing more moves, nothing more arrives

    for ( int i = 0; i < 10; i++ )
    {
        posix_pair_update( &pair );
        posix_check( rocketnet_server_transport_num_payloads( pair.server ) == 0 );
        posix_check( rocketnet_client_transport_num_payloads( pair.client ) == 0 );
        rocketnet_platform_sleep( 0.001 );
    }

    struct posix_expect_t final_counts;
    posix_counters_read( posix_pair_counters( &pair, at_server ), &final_counts );
    posix_check( posix_expect_equal( &final_counts, &expect ) );
    posix_check( garbage_sent == POSIX_WEATHER_GARBAGE );
    posix_check( valid_seen == POSIX_WEATHER_ROUNDS );
    posix_pair_check_connected( &pair );

    printf( "  %s %s server=%s%s client=%s: pump %s/%s too_short %llu too_large %llu wrong_epoch %llu wrong_value %llu transport_size %llu valid %d\n",
            at_server ? "server-cell" : "client-cell", ipv6 ? "ipv6" : "ipv4", server_transport_io, posix_weather_note, client_transport_io,
            pair.server_pump ? pair.server_pump : server_transport_io, pair.client_pump,
            (unsigned long long) expect.too_short, (unsigned long long) expect.too_large,
            (unsigned long long) expect.wrong_epoch, (unsigned long long) expect.wrong_value,
            (unsigned long long) expect.transport_size, valid_seen );
    fflush( stdout );

    if ( own_sender )
    {
        close( sender );
    }

    posix_weather_native = POSIX_NATIVE_NONE;
    posix_weather_transport = NULL;
    posix_pair_destroy( &pair );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
static const char * posix_msgx_pump()
{
    return "msgx";
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
#include <signal.h>
#include <pthread.h>

// A real kernel EPIPE must be counted as a failed datagram, never delivered
// to the embedding application's SIGPIPE handler. Block only this test
// thread's signal while checking both send paths, without changing the
// process-wide signal disposition or substituting the errno seam.
void rocketnet_test_darwin_send_epipe_no_signal()
{
    sigset_t blocked, previous, pending;
    sigemptyset( &blocked );
    sigaddset( &blocked, SIGPIPE );
    posix_check( pthread_sigmask( SIG_BLOCK, &blocked, &previous ) == 0 );
    posix_check( sigpending( &pending ) == 0 );
    posix_check( !sigismember( &pending, SIGPIPE ) );

    for ( int ipv6 = 0; ipv6 < 2; ++ipv6 )
    {
        for ( int batch = 0; batch < 2; ++batch )
        {
            rocketnet_address_t address;
            posix_check( rocketnet_address_parse( &address, ipv6 ? "[::1]:0" : "127.0.0.1:0" ) );
            rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump(
                NULL, &address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 65536, 65536,
                batch ? "msgx" : "portable" );
            posix_check( socket != NULL );
            posix_check( strcmp( rocketnet_platform_socket_pump( socket ), batch ? "msgx" : "portable" ) == 0 );
            posix_check( rocketnet_platform_socket_connect( socket, &address ) );
            posix_check( shutdown( socket->handle, SHUT_WR ) == 0 );

            const uint8_t data = 42;

            if ( batch )
            {
                const rocketnet_platform_send_t send = { &address, &data, 1 };
                rocketnet_platform_socket_send_packets( socket, &send, 1 );
            }
            else
            {
                rocketnet_platform_socket_send_packet( socket, &address, &data, 1 );
            }

            posix_check( socket->send_failures > 0 );
            posix_check( sigpending( &pending ) == 0 );
            posix_check( !sigismember( &pending, SIGPIPE ) );
            printf( "  ipv%d %s: EPIPE counted, no SIGPIPE\n", ipv6 ? 6 : 4, batch ? "msgx" : "portable" );
            rocketnet_platform_socket_destroy( socket );
        }
    }

    posix_check( pthread_sigmask( SIG_SETMASK, &previous, NULL ) == 0 );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS

void rocketnet_test_posix_server_receive_weather()
{
    // the server cells: portable, msgx, and msgx forced portable

    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_weather_cell( ipv6, 1, "portable", "portable", "portable", "portable" );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        posix_weather_cell( ipv6, 1, "msgx", "portable", NULL, "portable" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if defined( __linux__ )
        // gso, then gso forced to its plain tiers (no UDP_SEGMENT, no
        // UDP_GRO), then io_uring when this kernel offers it

        posix_weather_cell( ipv6, 1, "gso", "portable", NULL, "portable" );
        posix_force_gso_plain( 1 );
        posix_weather_note = " (plain)";
        posix_weather_cell( ipv6, 1, "gso", "portable", NULL, "portable" );
        posix_weather_note = "";
        posix_force_gso_plain( 0 );

        if ( rocketnet_server_uring_available() )
        {
            posix_weather_cell( ipv6, 1, "io_uring", "portable", NULL, "portable" );
        }
        else
        {
            printf( "  server-cell %s server=io_uring: not offered by this kernel\n", ipv6 ? "ipv6" : "ipv4" );
            fflush( stdout );
        }
#endif // #if defined( __linux__ )
    }
}

void rocketnet_test_posix_client_receive_weather()
{
    // the client cells: portable and msgx

    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_weather_cell( ipv6, 0, "portable", "portable", "portable", "portable" );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        posix_weather_cell( ipv6, 0, "portable", "msgx", "portable", posix_msgx_pump() );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    }
}

// ---------------------------------------------------
// the client trusts only the server (TRANSPORT.md t11): the client socket is
// connected to the server, so the kernel drops a datagram from any other
// source before the transport reads it. a stranger on loopback sends first;
// then the server's own socket sends a runt, counted PREFILTER_TOO_SHORT.
// once the runt is counted every earlier datagram was drained, and none of
// the stranger's reached the client: CLIENT_RECEIVE_FOREIGN_SOURCE stays 0.
// on an unconnected socket each would count CLIENT_RECEIVE_FOREIGN_SOURCE.

#define POSIX_FOREIGN_DATAGRAMS 16

static void posix_client_drops_foreign_cell( int ipv6, const char * client_transport_io, const char * client_pump )
{
    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, "portable", client_transport_io, "portable", client_pump );
    posix_check( pair.client_socket->connected );

    const struct rocketnet_counters_t * counters = rocketnet_client_transport_counters( pair.client );
    const uint64_t foreign_before = counters->values[ROCKETNET_COUNTER_CLIENT_RECEIVE_FOREIGN_SOURCE];
    const uint64_t too_short_before = counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_SHORT];

    struct sockaddr_storage to;
    const socklen_t to_bytes = posix_sockaddr( ipv6, posix_local_port( pair.client_socket ), &to );

    const int stranger = posix_open_raw_sender( ipv6 );
    uint8_t buffer[100];
    memset( buffer, 0x5a, sizeof( buffer ) );
    for ( int i = 0; i < POSIX_FOREIGN_DATAGRAMS; i++ )
    {
        posix_send_datagram( stranger, &to, to_bytes, buffer, (int) sizeof( buffer ), NULL );
    }

    buffer[0] = 0x40;
    posix_send_datagram( pair.server_socket->handle, &to, to_bytes, buffer, 1, NULL );

    const double deadline = rocketnet_platform_time() + 5.0;

    while ( rocketnet_client_transport_counters( pair.client )->values[ROCKETNET_COUNTER_PREFILTER_TOO_SHORT] == too_short_before )
    {
        posix_check( rocketnet_platform_time() < deadline );
        posix_pair_update( &pair );
        rocketnet_platform_sleep( 0.001 );
    }

    counters = rocketnet_client_transport_counters( pair.client );

    const uint64_t foreign = counters->values[ROCKETNET_COUNTER_CLIENT_RECEIVE_FOREIGN_SOURCE] - foreign_before;

    printf( "  ipv%d client=%s: foreign source %llu of %d sent, server runt counted\n",
            ipv6 ? 6 : 4, client_transport_io, (unsigned long long) foreign, POSIX_FOREIGN_DATAGRAMS );
    fflush( stdout );
    posix_check( foreign == 0 );
    posix_check( counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_SHORT] - too_short_before == 1 );
    posix_pair_check_connected( &pair );

    close( stranger );
    posix_pair_destroy( &pair );
}

void rocketnet_test_posix_client_drops_foreign_sources()
{
    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_client_drops_foreign_cell( ipv6, "portable", "portable" );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        posix_client_drops_foreign_cell( ipv6, "msgx", posix_msgx_pump() );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    }
}

// ---------------------------------------------------
// the create seam: a datagram queued on the just-bound socket before the
// first batch call is delivered by that call, never consumed by a create
// probe. the hook runs between bind and the pump decision.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

void rocketnet_platform_set_create_receive_hook( void ( *hook )( int handle ) );

static const char posix_create_probe_message[] = "queued before the first receive";

static void posix_create_probe_hook( int handle )
{
    struct sockaddr_storage storage;
    socklen_t bytes = sizeof( storage );
    posix_check( getsockname( handle, (struct sockaddr *) &storage, &bytes ) == 0 );

    const int sender = socket( storage.ss_family, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( sender >= 0 );
    const ssize_t sent = sendto( sender, posix_create_probe_message, sizeof( posix_create_probe_message ) - 1, 0,
                                 (struct sockaddr *) &storage, bytes );
    posix_check( sent == (ssize_t) ( sizeof( posix_create_probe_message ) - 1 ) );
    close( sender );

    // Establish the regression's precondition before create resumes: a
    // successful send alone does not prove the receive queue has the packet.

    const double deadline = rocketnet_platform_time() + 5.0;

    for ( ;; )
    {
        int queued = 0;
        socklen_t queued_bytes = sizeof( queued );
        posix_check( getsockopt( handle, SOL_SOCKET, SO_NUMRCVPKT, &queued, &queued_bytes ) == 0 );
        if ( queued == 1 )
        {
            break;
        }
        posix_check( rocketnet_platform_time() < deadline );
        rocketnet_platform_sleep( 0.0002 );
    }
}

static void posix_create_keeps_queued_datagram( int ipv6 )
{
    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" );

    rocketnet_platform_set_create_receive_hook( posix_create_probe_hook );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                                       ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE, "msgx" );
    rocketnet_platform_set_create_receive_hook( NULL );
    posix_check( socket != NULL );

    // create read nothing: the datagram the hook queued is still waiting, and
    // the first batch call below is what takes it and decides the pump

    posix_check( posix_queued_datagrams( socket ) == 1 );

    uint8_t data[8][ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from[8];
    int bytes[8];
    int received = 0;
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( received == 0 && rocketnet_platform_time() < deadline )
    {
        received = rocketnet_platform_socket_receive_packets( socket, from, &data[0][0], ROCKETNET_RECEIVE_CEILING, bytes, 8 );
        if ( received == 0 )
        {
            rocketnet_platform_sleep( 0.0005 );
        }
    }

    posix_check( received == 1 );
    posix_check( bytes[0] == (int) ( sizeof( posix_create_probe_message ) - 1 ) );
    posix_check( memcmp( data[0], posix_create_probe_message, sizeof( posix_create_probe_message ) - 1 ) == 0 );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), "msgx" ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// ---------------------------------------------------
// the send seam at the platform: exact counts on each pump

static void posix_send_seam_socket( int ipv6, const char * pump )
{
    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                                       ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE, pump );
    posix_check( socket != NULL );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

    rocketnet_address_t to;
    rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" );
    to.port = bind_address.port;

    uint8_t packets[8][64];
    struct rocketnet_platform_send_t sends[8];

    for ( int i = 0; i < 8; i++ )
    {
        for ( int j = 0; j < 64; j++ )
        {
            packets[i][j] = (uint8_t) ( i * 7 + j );
        }

        sends[i].to = &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = 64;
    }

    static uint8_t data[8 * ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from[8];
    int bytes[8];

    const int errors[2] = { ENOBUFS, EAGAIN };

    for ( int e = 0; e < 2; e++ )
    {
        // a batch whose every send call fails: all eight are dropped and
        // counted, the pump stays as it was, nothing arrives. portable
        // counts eight refused sends; msgx counts the refused chunk once
        // and the eight refused sends of its replay apart

        const bool batch = strcmp( pump, "msgx" ) == 0;
        const uint64_t before = rocketnet_platform_socket_send_failures( socket );
        const uint64_t replay_before = rocketnet_platform_socket_send_replay_failures( socket );

        rocketnet_platform_socket_fail_next_sends( socket, 64, errors[e] );
        rocketnet_platform_socket_send_packets( socket, sends, 8 );
        rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );

        const uint64_t failed = batch ? 1 : 8;
        const uint64_t replay_failed = batch ? 8 : 0;
        posix_check( rocketnet_platform_socket_send_failures( socket ) - before == failed );
        posix_check( rocketnet_platform_socket_send_replay_failures( socket ) - replay_before == replay_failed );
        posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );
        rocketnet_platform_sleep( 0.01 );
        posix_check( rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, 8 ) == 0 );

        // the next batch goes: all eight arrive, each once, nothing more is
        // counted (posix_receive_each: a loopback loss the kernel counted is
        // sent again; any other loss fails)

        struct rocketnet_loss_gate_t gate;
        rocketnet_loss_gate_begin( &gate, "posix_send_seam_socket" );

        rocketnet_platform_socket_send_packets( socket, sends, 8 );
        posix_check( rocketnet_platform_socket_send_failures( socket ) - before == failed );
        posix_check( rocketnet_platform_socket_send_replay_failures( socket ) - replay_before == replay_failed );

        posix_check( posix_receive_each( socket, &gate, sends, 8 ) == 8 );
        rocketnet_platform_sleep( 0.01 );
        posix_check( rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, 8 ) == 0 );

        posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );
    }

    rocketnet_platform_socket_destroy( socket );
}

// a connected socket hands back an ICMP error an earlier datagram drew from
// its next send call, which sends nothing and clears it (the seam plays that
// call): the message goes again once, arrives, and nothing is counted. Two
// back to back drop that one message, counted once, and the rest arrive. On
// macOS the batch send is sendmsg_x on the msgx pump: no pending errno pauses
// it, and its resend gives no message a third try. The client's sockets are
// the connected ones; here the socket is connected to its own loopback
// address, so what it sends it receives.

static void posix_connected_send_pending_icmp( int ipv6, const char * pump, int error )
{
    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" ) );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                                       ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE, pump );
    posix_check( socket != NULL );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" ) );
    to.port = bind_address.port;
    posix_check( rocketnet_platform_socket_connect( socket, &to ) );

    uint8_t packets[8][64];
    struct rocketnet_platform_send_t sends[8];
    for ( int i = 0; i < 8; i++ )
    {
        memset( packets[i], 0x40 + i, sizeof( packets[i] ) );
        sends[i].to = &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = (int) sizeof( packets[i] );
    }

    static uint8_t data[8 * ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from[8];
    int bytes[8];

    // 0: the per-packet send; 1: the batch send (linux sendmmsg, macOS
    // send_packets on the pump); 2: the batch progress send (linux)
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    const int calls = 3;
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    const int calls = 2;
#else
    const int calls = 1;
#endif
    for ( int call = 0; call < calls; call++ )
    {
        const int count = call == 0 ? 1 : 8;

        for ( int pending = 1; pending <= 2; pending++ )
        {
            const uint64_t before = rocketnet_platform_socket_send_failures( socket );

            // the loss gate's window opens before the sends: its evidence is
            // what this process's sockets sent and lost after the begin, so a
            // begin after the sends would never cover a datagram they lost
            struct rocketnet_loss_gate_t gate;
            rocketnet_loss_gate_begin( &gate, "posix_connected_send_pending_icmp" );

            rocketnet_platform_socket_fail_next_sends( socket, pending, error );
            int consumed = count;
            if ( call == 0 )
            {
                rocketnet_platform_socket_send_packet( socket, sends[0].to, sends[0].packet_data, sends[0].packet_bytes );
            }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            else if ( call == 1 )
            {
                rocketnet_platform_socket_send_packets_mmsg( socket, sends, count );
            }
            else
            {
                consumed = rocketnet_platform_socket_send_packets_mmsg_progress( socket, sends, count );
            }
#elif ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
            else
            {
                rocketnet_platform_socket_send_packets( socket, sends, count );
            }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );

            // one pending error: all arrive, none counted. Two: the first
            // message is dropped, counted once, and the rest arrive. The
            // pump is the one the socket opened with

            const uint64_t failed = rocketnet_platform_socket_send_failures( socket ) - before;
            const int lost = pending == 2 ? 1 : 0;
            printf( "  ipv%d %s connected send %d, %d pending %s: consumed %d of %d, counted %llu, pump %s\n", ipv6 ? 6 : 4, pump, call, pending,
                    strerror( error ), consumed, count, (unsigned long long) failed, rocketnet_platform_socket_pump( socket ) );
            fflush( stdout );
            posix_check( consumed == count );
            posix_check( failed == (uint64_t) lost );
            posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

            if ( count - lost > 0 )
            {
                posix_check( posix_receive_each( socket, &gate, sends + lost, count - lost ) == count - lost );
            }
            rocketnet_platform_sleep( 0.01 );
            posix_check( rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, 8 ) == 0 );
        }
    }

    rocketnet_platform_socket_destroy( socket );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// the real thing on loopback: a socket connected to a port no socket holds
// draws an ICMP port unreachable from its sends, and the kernel queues it on
// the socket as ECONNREFUSED (poll reports it without clearing it: POLLERR on
// Linux, readable on macOS, so the case waits for it rather than for time).
// The next send call consumes it: that call sends its datagram again and
// nothing is counted, on the per-packet send and on the batch send (sendmmsg
// on Linux, sendmsg_x on the macOS msgx pump, which stays batched).

static int posix_connected_send_to_closed_port( int ipv6, const char * pump )
{
    // a port below the ephemeral range that no socket binds (reserved_port.h):
    // a port 0 bind released here could be handed to a case running beside
    // this one, which would then receive these datagrams

    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" ) );
    to.port = rocketnet_test_reserved_port( ROCKETNET_TEST_PORT_CLOSED_SEND );
    posix_check( to.port != 0 );

    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" ) );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                                       ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE, pump );
    posix_check( socket != NULL );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );
    posix_check( rocketnet_platform_socket_connect( socket, &to ) );

    uint8_t packets[8][64];
    struct rocketnet_platform_send_t sends[8];
    for ( int i = 0; i < 8; i++ )
    {
        memset( packets[i], 0x60 + i, sizeof( packets[i] ) );
        sends[i].to = &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = (int) sizeof( packets[i] );
    }

    int checked = 0;
    for ( int call = 0; call < 2; call++ )
    {
        // the first datagram draws the ICMP; wait until the socket holds it.
        // The kernel rate-limits these (measured on macOS: a datagram sent
        // within about 100 ms of the last ICMP draws none), so the datagram
        // goes again every 250 ms until one is queued, for up to 5 s

        struct pollfd pending;
        pending.fd = socket->handle;
        pending.events = POLLIN;
        pending.revents = 0;
        int ready = 0;
        for ( int wait = 0; wait < 20 && ready == 0; wait++ )
        {
            rocketnet_platform_socket_send_packet( socket, &to, packets[0], (int) sizeof( packets[0] ) );
            ready = poll( &pending, 1, 250 );
            posix_check( ready >= 0 );
        }
        if ( ready == 0 )
        {
            // the host sent no ICMP (a kernel's global ICMP rate limit, shared
            // with every case running beside this one, can hold it back): this
            // round says so and stops; the case fails if no round was checked
            printf( "  ipv%d %s connected send %d to a closed port: no ICMP queued in 5 s, round not checked\n", ipv6 ? 6 : 4, pump, call );
            fflush( stdout );
            continue;
        }
        posix_check( ( pending.revents & ( POLLERR | POLLIN ) ) != 0 );

        const uint64_t before = rocketnet_platform_socket_send_failures( socket );
        if ( call == 0 )
        {
            rocketnet_platform_socket_send_packet( socket, &to, packets[1], (int) sizeof( packets[1] ) );
        }
        else
        {
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            rocketnet_platform_socket_send_packets_mmsg( socket, sends, 8 );
#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            rocketnet_platform_socket_send_packets( socket, sends, 8 );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
        }
        const uint64_t failed = rocketnet_platform_socket_send_failures( socket ) - before;
        printf( "  ipv%d %s connected send %d to a closed port, ECONNREFUSED pending: counted %llu, pump %s\n", ipv6 ? 6 : 4, pump, call,
                (unsigned long long) failed, rocketnet_platform_socket_pump( socket ) );
        fflush( stdout );
        posix_check( failed == 0 );
        posix_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );
        checked++;

        // the datagrams just sent draw ICMPs of their own: let each arrive and
        // read past it, so the next round starts from a clean socket

        rocketnet_platform_sleep( 0.01 );
        rocketnet_address_t from;
        uint8_t data[64];
        posix_check( rocketnet_platform_socket_receive_packet( socket, &from, data, (int) sizeof( data ) ) == 0 );
    }

    rocketnet_platform_socket_destroy( socket );
    return checked;
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
static void test_mmsg_progress_retries_original_suffix( int ipv6, int error, int prefix, bool holes );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

void rocketnet_test_posix_platform_send_seam()
{
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    int closed_port_checked = 0;
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_send_seam_socket( ipv6, "portable" );
        posix_connected_send_pending_icmp( ipv6, "portable", ECONNREFUSED );
        posix_connected_send_pending_icmp( ipv6, "portable", ENOPROTOOPT );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        closed_port_checked += posix_connected_send_to_closed_port( ipv6, "portable" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        // the msgx pump: sendmsg_x is the batch send, and a forged parameter
        // problem (ENOPROTOOPT) must not pause it
        posix_connected_send_pending_icmp( ipv6, "msgx", ECONNREFUSED );
        posix_connected_send_pending_icmp( ipv6, "msgx", ENOPROTOOPT );
        closed_port_checked += posix_connected_send_to_closed_port( ipv6, "msgx" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
        test_mmsg_progress_retries_original_suffix( ipv6, EAGAIN, 2, true );
        test_mmsg_progress_retries_original_suffix( ipv6, ENOBUFS, 65, false );
        test_mmsg_progress_retries_original_suffix( ipv6, EHOSTUNREACH, 2, true );
        test_mmsg_progress_retries_original_suffix( ipv6, EINTR, 2, false );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        posix_create_keeps_queued_datagram( ipv6 );
        posix_send_seam_socket( ipv6, "msgx" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    // a round with no ICMP is skipped, never a whole case: one checked round
    // at least, or the real-socket half proved nothing
    posix_check( closed_port_checked > 0 );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
}

// ---------------------------------------------------
// the send seam under a live transport: a server whose sends fail with
// ENOBUFS, then EAGAIN, keeps its pump and its connection. Linux portable
// retains its bank; the other pumps count their drops. Traffic resumes.

// the portable and msgx servers' send calls happen on their TX worker after
// send_packets returns, so an injected failure covers an update only if it
// is held until the worker has sent every bank that update published

static void posix_server_sends_drained( struct posix_pair_t * pair )
{
    const char * name = rocketnet_server_transport_io_name( pair->server );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    const bool portable_instance = strcmp( name, "portable" ) == 0;
#else
    const bool portable_instance = strcmp( name, "portable" ) == 0 || strcmp( name, "msgx" ) == 0;
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    if ( !portable_instance )
    {
        return;
    }

    void * transport = rocketnet_server_transport_io_name_for_testing( pair->server );
    bool drained = rocketnet_portable_tx_test_drained( transport );
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( !drained && rocketnet_platform_time() < deadline )
    {
        rocketnet_platform_sleep( 0.0005 );
        drained = rocketnet_portable_tx_test_drained( transport );
    }

    posix_check( drained );
}

static void posix_wait_for_send_refusal( rocketnet_platform_socket_t * socket, int armed )
{
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( rocketnet_platform_socket_send_failures_remaining_for_testing( socket ) == armed && rocketnet_platform_time() < deadline )
    {
        rocketnet_platform_sleep( 0.0005 );
    }
    posix_check( rocketnet_platform_socket_send_failures_remaining_for_testing( socket ) < armed );
}

#define POSIX_SEAM_RESUME_UPDATES 5000

static void posix_transport_send_seam_cell( int ipv6, const char * server_transport_io, const char * server_pump )
{
    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, server_transport_io, "portable", server_pump, "portable" );

    const int errors[2] = { ENOBUFS, EAGAIN };
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    const bool retains = strcmp( server_pump, "portable" ) == 0;
#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    const bool retains = false;
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    int tag = 0;

    for ( int e = 0; e < 2; e++ )
    {
        // nothing an earlier update sent may meet the injected failure

        posix_server_sends_drained( &pair );

        const uint64_t failures_before = rocketnet_platform_socket_send_failures( pair.server_socket );
        const uint64_t replay_failures_before = rocketnet_platform_socket_send_replay_failures( pair.server_socket );
        const uint64_t transport_failed_before = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED];

        // Every send call initially fails. Linux portable retains these
        // eight records; the other pumps keep their existing drop contract.

        for ( int i = 0; i < 8; i++ )
        {
            struct rocketnet_packet_context_t context;
            uint8_t * frame = rocketnet_server_transport_start_packet( pair.server, pair.client_index, 16, &context );
            posix_check( frame != NULL );
            memset( frame, 0xdd, 16 );
            frame[1] = (uint8_t) i;
            posix_check( rocketnet_server_transport_finish_packet( pair.server, &context, 16 ) > 0 );
        }

        const int armed = retains ? 1000000 : 1000;
        rocketnet_platform_socket_fail_next_sends( pair.server_socket, armed, errors[e] );
        rocketnet_server_transport_send_packets( pair.server );
        if ( retains )
        {
            posix_wait_for_send_refusal( pair.server_socket, armed );
            void * transport = rocketnet_server_transport_io_name_for_testing( pair.server );
            posix_check( !rocketnet_portable_tx_test_drained( transport ) );
            posix_check( rocketnet_platform_socket_send_failures( pair.server_socket ) == failures_before );
        }
        else
        {
            posix_server_sends_drained( &pair );
        }
        rocketnet_platform_socket_fail_next_sends( pair.server_socket, 0, 0 );
        posix_server_sends_drained( &pair );

        // portable counts each refused send; msgx counts each refused chunk
        // once and the refused sends of its replay apart, so the replay
        // carries the eight payloads there

        const uint64_t dropped = rocketnet_platform_socket_send_failures( pair.server_socket ) - failures_before;
        const uint64_t replay_dropped = rocketnet_platform_socket_send_replay_failures( pair.server_socket ) - replay_failures_before;

        if ( retains )
        {
            posix_check( dropped == 0 );
            posix_check( replay_dropped == 0 );
        }
        else if ( strcmp( server_pump, "msgx" ) == 0 )
        {
            posix_check( dropped >= 1 );
            posix_check( replay_dropped >= 8 );
            posix_check( replay_dropped >= dropped );
        }
        else
        {
            posix_check( dropped >= 8 );
            posix_check( replay_dropped == 0 );
        }

        const uint64_t transport_failed = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED];
        posix_check( transport_failed - transport_failed_before == dropped );
        posix_check( strcmp( rocketnet_platform_socket_pump( pair.server_socket ), server_pump ) == 0 );

        if ( retains )
        {
            // Clearing the refusal sends each held record once, without a
            // fresh producer submission or a drop charged to SEND_FAILED.
            bool seen[8] = {};
            int arrived = 0;
            const double deadline = rocketnet_platform_time() + 5.0;
            while ( arrived < 8 && rocketnet_platform_time() < deadline )
            {
                posix_pair_update( &pair );
                const int num_payloads = rocketnet_client_transport_num_payloads( pair.client );
                for ( int k = 0; k < num_payloads; k++ )
                {
                    int payload_bytes = 0;
                    uint8_t * payload = rocketnet_client_transport_payload( pair.client, k, &payload_bytes );
                    posix_check( payload_bytes == 16 && payload[0] == 0xdd );
                    const int index = payload[1];
                    posix_check( index < 8 && !seen[index] );
                    for ( int j = 2; j < 16; j++ )
                    {
                        posix_check( payload[j] == 0xdd );
                    }
                    seen[index] = true;
                    arrived++;
                }
                rocketnet_platform_sleep( 0.001 );
            }
            posix_check( arrived == 8 );
        }
        else
        {
            // None of the terminally dropped payloads arrives.
            for ( int i = 0; i < 20; i++ )
            {
                rocketnet_client_transport_update( pair.client, rocketnet_platform_time() );

                const int num_payloads = rocketnet_client_transport_num_payloads( pair.client );
                for ( int k = 0; k < num_payloads; k++ )
                {
                    int payload_bytes = 0;
                    uint8_t * payload = rocketnet_client_transport_payload( pair.client, k, &payload_bytes );
                    posix_check( !( payload_bytes == 16 && payload[0] == 0xdd ) );
                }

                rocketnet_platform_sleep( 0.001 );
            }
        }

        // the next update's traffic goes: eight tagged payloads arrive whole

        struct rocketnet_loss_gate_t gate;
        rocketnet_loss_gate_begin( &gate, "posix_transport_send_seam" );
        for ( int i = 0; i < 8; i++ )
        {
            struct rocketnet_packet_context_t context;
            uint8_t * frame = rocketnet_server_transport_start_packet( pair.server, pair.client_index, 16, &context );
            posix_check( frame != NULL );
            memset( frame, 0x5a, 16 );
            frame[0] = (uint8_t) ( tag + i );
            posix_check( rocketnet_server_transport_finish_packet( pair.server, &context, 16 ) > 0 );
        }

        rocketnet_server_transport_send_packets( pair.server );
        posix_check( rocketnet_platform_socket_send_failures( pair.server_socket ) - failures_before == dropped );
        posix_check( rocketnet_platform_socket_send_replay_failures( pair.server_socket ) - replay_failures_before == replay_dropped );

        // Loopback does not promise delivery (tests/kernel_drops.h): each
        // payload arrives whole, once and in order, and one missing at the
        // end is lost only when the kernel counted it. The wait is counted in
        // updates, never in wall time, so a descheduled runner cannot end it
        // early (2026-12-03, studio nightly start, tsan msgx~portable: EAGAIN
        // arrived short of 8; mini-m5 under background QoS, 2026-12-04, 1 of 10)

        int arrived = 0;
        int next = 0;
        for ( int pass = 0; next < 8 && pass < POSIX_SEAM_RESUME_UPDATES; pass++ )
        {
            posix_pair_update( &pair );

            const int num_payloads = rocketnet_client_transport_num_payloads( pair.client );
            for ( int k = 0; k < num_payloads; k++ )
            {
                int payload_bytes = 0;
                uint8_t * payload = rocketnet_client_transport_payload( pair.client, k, &payload_bytes );
                posix_check( payload_bytes == 16 );
                const int index = (int) (uint8_t) ( payload[0] - (uint8_t) tag );
                posix_check( index >= next && index < 8 );
                posix_check( payload[1] == 0x5a );
                next = index + 1;
                arrived++;
            }

            rocketnet_platform_sleep( 0.001 );
        }

        if ( arrived < 8 )
        {
            const uint64_t kernel_lost = rocketnet_loss_gate_drops( &gate );
            printf( "  seam %s %s server=%s: resumed %d/8 after %d updates, the kernel counted %llu lost\n", errors[e] == ENOBUFS ? "ENOBUFS" : "EAGAIN",
                    ipv6 ? "ipv6" : "ipv4", server_transport_io, arrived, POSIX_SEAM_RESUME_UPDATES, (unsigned long long) kernel_lost );
            fflush( stdout );
            posix_check( arrived > 0 );
            posix_check( (uint64_t) ( 8 - arrived ) <= kernel_lost );
        }
        tag += 8;
        posix_pair_check_connected( &pair );

        printf( "  seam %s %s server=%s: %s, dropped and counted %llu, replay refusals %llu, transport SEND_FAILED +%llu, pump %s, resumed %d/8\n",
                errors[e] == ENOBUFS ? "ENOBUFS" : "EAGAIN", ipv6 ? "ipv6" : "ipv4", server_transport_io,
                retains ? "held 8/8 delivered once" : "terminal refusal",
                (unsigned long long) dropped, (unsigned long long) replay_dropped, (unsigned long long) ( transport_failed - transport_failed_before ),
                rocketnet_platform_socket_pump( pair.server_socket ), arrived );
        fflush( stdout );
    }

    posix_pair_destroy( &pair );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

static void posix_transport_stop_drains_refused_bank( int ipv6, int error )
{
    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, "portable", "portable", "portable", "portable" );
    posix_server_sends_drained( &pair );
    const uint64_t before = rocketnet_platform_socket_send_failures( pair.server_socket );
    const uint64_t counter_before = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED];

    for ( int i = 0; i < 8; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_server_transport_start_packet( pair.server, pair.client_index, 16, &context );
        posix_check( frame != NULL );
        memset( frame, 0xdd, 16 );
        posix_check( rocketnet_server_transport_finish_packet( pair.server, &context, 16 ) > 0 );
    }

    const int armed = 1000000;
    rocketnet_platform_socket_fail_next_sends( pair.server_socket, armed, error );
    rocketnet_server_transport_send_packets( pair.server );
    posix_wait_for_send_refusal( pair.server_socket, armed );
    void * transport = rocketnet_server_transport_io_name_for_testing( pair.server );
    posix_check( !rocketnet_portable_tx_test_drained( transport ) );
    posix_check( rocketnet_platform_socket_send_failures( pair.server_socket ) == before );

    // The fault remains armed through stop. Its early shutdown notification
    // must terminally drain the retained eight before send_idle can complete.
    rocketnet_server_transport_stop( pair.server );
    rn_native_server_transport_wait_stopped( pair.server );
    posix_check( rocketnet_portable_tx_test_drained( transport ) );
    const uint64_t dropped = rocketnet_platform_socket_send_failures( pair.server_socket ) - before;
    const uint64_t counter = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED] - counter_before;
    printf( "  ipv%d portable stop errno=%d: dropped=%llu counter=%llu, stopped with refusal still armed\n",
            ipv6 ? 6 : 4, error, (unsigned long long) dropped, (unsigned long long) counter );
    fflush( stdout );
    posix_check( rocketnet_platform_socket_send_failures_remaining_for_testing( pair.server_socket ) > 0 );
    posix_check( dropped == 8 );
    posix_check( counter == dropped );
    rocketnet_platform_socket_fail_next_sends( pair.server_socket, 0, 0 );
    posix_pair_destroy( &pair );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

// test_msgx_send_replay_refusals_counted_apart: a refused sendmsg_x chunk
// counts once in send_failures, whatever its replay does, and each refusal
// of its per-packet replay counts in send_replay_failures. the first
// injected refusal hits the sendmsg_x chunk, the next N the N replayed sends.
// then a refused chunk whose replay sends every message: the chunk still
// counts once, the replay counts nothing, and all N messages arrive.

static void test_msgx_send_replay_refusals_counted_apart( int ipv6 )
{
    const int num_packets = 8;

    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" ) );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                                       ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE, "msgx" );
    posix_check( socket != NULL );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), "msgx" ) == 0 );

    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" ) );
    to.port = bind_address.port;

    uint8_t packets[num_packets][64];
    struct rocketnet_platform_send_t sends[num_packets];

    for ( int i = 0; i < num_packets; i++ )
    {
        memset( packets[i], i + 1, sizeof( packets[i] ) );
        sends[i].to = &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = (int) sizeof( packets[i] );
    }

    const uint64_t failures_before = rocketnet_platform_socket_send_failures( socket );
    const uint64_t replay_failures_before = rocketnet_platform_socket_send_replay_failures( socket );

    rocketnet_platform_socket_fail_next_sends( socket, 1 + num_packets, ENOBUFS );
    rocketnet_platform_socket_send_packets( socket, sends, num_packets );
    rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );

    const uint64_t failures = rocketnet_platform_socket_send_failures( socket ) - failures_before;
    const uint64_t replay_failures = rocketnet_platform_socket_send_replay_failures( socket ) - replay_failures_before;
    printf( "  ipv%d msgx: chunk refusals %llu, replay refusals %llu\n", ipv6 ? 6 : 4, (unsigned long long) failures, (unsigned long long) replay_failures );
    fflush( stdout );
    posix_check( failures == 1 );
    posix_check( replay_failures == (uint64_t) num_packets );
    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), "msgx" ) == 0 );

    static uint8_t data[num_packets * ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from[num_packets];
    int bytes[num_packets];

    rocketnet_platform_sleep( 0.01 );
    posix_check( rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, num_packets ) == 0 );

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_msgx_send_replay_refusals_counted_apart" );

    rocketnet_platform_socket_fail_next_sends( socket, 1, ENOBUFS );
    rocketnet_platform_socket_send_packets( socket, sends, num_packets );
    rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );

    const uint64_t sent_failures = rocketnet_platform_socket_send_failures( socket ) - failures_before - failures;
    const uint64_t sent_replay_failures = rocketnet_platform_socket_send_replay_failures( socket ) - replay_failures_before - replay_failures;
    printf( "  ipv%d msgx, replay sent: chunk refusals %llu, replay refusals %llu\n", ipv6 ? 6 : 4, (unsigned long long) sent_failures, (unsigned long long) sent_replay_failures );
    fflush( stdout );
    posix_check( sent_failures == 1 );
    posix_check( sent_replay_failures == 0 );

    // every datagram of the replay arrives, each once (posix_receive_each: a
    // loopback loss the kernel counted is sent again; any other loss fails)

    posix_check( posix_receive_each( socket, &gate, sends, num_packets ) == num_packets );
    rocketnet_platform_sleep( 0.01 );
    posix_check( rocketnet_platform_socket_receive_packets( socket, from, data, ROCKETNET_RECEIVE_CEILING, bytes, num_packets ) == 0 );

    posix_check( strcmp( rocketnet_platform_socket_pump( socket ), "msgx" ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

// test_mmsg_full_socket_logs_its_errno: a sendmmsg refused with EAGAIN drops
// the unsent tail and logs one line per entry with the refusal's own errno.
// The log sink sets errno to EBADF on every line, as a sink's own I/O can, so
// a loop that reread errno after logging would name the wrong error from the
// second entry on.

static std::atomic<int> posix_mmsg_lines( 0 );
static std::atomic<int> posix_mmsg_lines_eagain( 0 );

static void posix_mmsg_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) level;
    (void) length;

    if ( strstr( message, "sendmmsg (" ) != NULL )
    {
        posix_mmsg_lines++;
        // the library names the error from its own table, by this platform's
        // number and the name ("failed: errno 11 EAGAIN" on Linux), never
        // with strerror, which allocates on glibc

        char named[48];
        snprintf( named, sizeof( named ), "failed: errno %d EAGAIN", EAGAIN );
        if ( strstr( message, named ) != NULL )
        {
            posix_mmsg_lines_eagain++;
        }
    }

    errno = EBADF;
}

static void test_mmsg_full_socket_logs_its_errno( int ipv6 )
{
    const int num_packets = 4;

    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" ) );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                             ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    posix_check( socket != NULL );

    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" ) );
    to.port = bind_address.port;

    uint8_t packets[num_packets][64];
    struct rocketnet_platform_send_t sends[num_packets];
    for ( int i = 0; i < num_packets; i++ )
    {
        memset( packets[i], i + 1, sizeof( packets[i] ) );
        sends[i].to = &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = (int) sizeof( packets[i] );
    }

    const enum rocketnet_log_level_t level = rocketnet_log_level_current();
    posix_mmsg_lines = 0;
    posix_mmsg_lines_eagain = 0;
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_DEBUG );
    rocketnet_log_function( posix_mmsg_log, NULL );

    const uint64_t failures_before = rocketnet_platform_socket_send_failures( socket );
    rocketnet_platform_socket_fail_next_sends( socket, 1, EAGAIN );
    rocketnet_platform_socket_send_packets_mmsg( socket, sends, num_packets );
    rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );
    const uint64_t failures = rocketnet_platform_socket_send_failures( socket ) - failures_before;

    rocketnet_log_function( NULL, NULL );
    rocketnet_log_level( level );

    printf( "  ipv%d mmsg: %d lines, %d name EAGAIN, %llu failures\n", ipv6 ? 6 : 4, posix_mmsg_lines.load(), posix_mmsg_lines_eagain.load(), (unsigned long long) failures );
    fflush( stdout );
    posix_check( failures == (uint64_t) num_packets );
    posix_check( posix_mmsg_lines == num_packets );
    posix_check( posix_mmsg_lines_eagain == num_packets );

    rocketnet_platform_socket_destroy( socket );
}

// The progress caller retries only the suffix its consumed count names.
// Every accepted prefix goes through the kernel; injected refusal cannot
// manufacture delivery. Invalid holes test that retries log each just once.

struct posix_mmsg_progress_log_t
{
    std::atomic<int> failures;
    std::atomic<int> matching_errno;
    std::atomic<int> invalid;
    int error;
};

static void posix_mmsg_progress_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) level;
    (void) length;
    posix_mmsg_progress_log_t * log = (posix_mmsg_progress_log_t *) context;
    if ( strstr( message, "sendmmsg (" ) != NULL )
    {
        log->failures++;
        const char * diagnostic = strstr( message, "failed: errno " );
        int logged_error = 0;
        if ( diagnostic && sscanf( diagnostic, "failed: errno %d", &logged_error ) == 1 && logged_error == log->error )
        {
            log->matching_errno++;
        }
    }
    if ( strstr( message, "invalid address. could not send packet" ) != NULL )
    {
        log->invalid++;
    }
    errno = EBADF;
}

static void test_mmsg_progress_retries_original_suffix( int ipv6, int error, int prefix, bool holes )
{
    const int max_packets = 70;
    const int num_packets = prefix > 64 ? max_packets : 8;
    const bool transient = error == EAGAIN || error == EWOULDBLOCK || error == ENOBUFS;
    const bool terminal = !transient && error != EINTR;

    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, ipv6 ? "::1" : "127.0.0.1" ) );
    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                             ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    posix_check( socket != NULL );

    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, ipv6 ? "::1" : "127.0.0.1" ) );
    to.port = bind_address.port;
    rocketnet_address_t invalid = {};
    uint8_t packets[max_packets][64];
    struct rocketnet_platform_send_t sends[max_packets];
    bool refused_address[max_packets] = {};
    int invalid_count = 0;
    int accepted_before = 0;
    int refusal_index = -1;
    for ( int i = 0; i < num_packets; i++ )
    {
        refused_address[i] = holes && ( i == 0 || i == 3 || i == 6 );
        invalid_count += refused_address[i];
        if ( !refused_address[i] )
        {
            if ( accepted_before == prefix )
            {
                refusal_index = i;
            }
            accepted_before++;
        }
        memset( packets[i], i + 1, sizeof( packets[i] ) );
        sends[i].to = refused_address[i] ? &invalid : &to;
        sends[i].packet_data = packets[i];
        sends[i].packet_bytes = (int) sizeof( packets[i] );
    }
    posix_check( refusal_index >= 0 );

    posix_mmsg_progress_log_t log;
    log.failures = 0;
    log.matching_errno = 0;
    log.invalid = 0;
    log.error = error;
    const enum rocketnet_log_level_t level = rocketnet_log_level_current();
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_DEBUG );
    rocketnet_log_function( posix_mmsg_progress_log, &log );
    const uint64_t failures_before = rocketnet_platform_socket_send_failures( socket );

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_mmsg_progress_retries_original_suffix" );

    rocketnet_platform_socket_fail_mmsg_after_packets( socket, prefix, error );
    const int first = rocketnet_platform_socket_send_packets_mmsg_progress( socket, sends, num_packets );
    const int invalid_after_first = log.invalid;
    int consumed = first;
    int second = 0;
    int invalid_after_second = invalid_after_first;
    if ( transient )
    {
        // A second full-socket result makes no progress and must not consume
        // or log any invalid entry still behind the first valid unsent one.
        rocketnet_platform_socket_fail_next_sends( socket, 1, error );
        second = rocketnet_platform_socket_send_packets_mmsg_progress( socket, sends + consumed, num_packets - consumed );
        consumed += second;
        invalid_after_second = log.invalid;
        rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );
        consumed += rocketnet_platform_socket_send_packets_mmsg_progress( socket, sends + consumed, num_packets - consumed );
    }
    rocketnet_platform_socket_fail_next_sends( socket, 0, 0 );
    const uint64_t failures = rocketnet_platform_socket_send_failures( socket ) - failures_before;
    rocketnet_log_function( NULL, NULL );
    rocketnet_log_level( level );

    const int expected = num_packets - invalid_count - ( terminal ? 1 : 0 );
    bool seen[max_packets] = {};
    int received = 0;

    // loopback can drop one (tests/kernel_drops.h): a datagram still missing at
    // the deadline is sent again, through the plain batch send, only when the
    // kernel counted that many receive drops; a loss the kernel did not count
    // is the mmsg path's and fails here, before the progress bookkeeping

    double wait = 5.0;
    double start = rocketnet_platform_time();
    while ( received < expected )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "  ipv%d mmsg progress errno=%d prefix=%d holes=%d: received %d of %d at the deadline\n", ipv6 ? 6 : 4, error, prefix, holes ? 1 : 0,
                    received, expected );
            fflush( stdout );
            posix_check( rocketnet_loss_gate_resend( &gate, expected - received ) );
            struct rocketnet_platform_send_t missing[max_packets];
            int num_missing = 0;
            for ( int i = 0; i < num_packets; i++ )
            {
                if ( !seen[i] && !refused_address[i] && !( terminal && i == refusal_index ) )
                {
                    missing[num_missing++] = sends[i];
                }
            }
            rocketnet_platform_socket_send_packets( socket, missing, num_missing );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        rocketnet_address_t from;
        uint8_t data[64];
        const int bytes = rocketnet_platform_socket_receive_packet( socket, &from, data, sizeof( data ) );
        if ( bytes == 0 )
        {
            rocketnet_platform_sleep( 0.0005 );
            continue;
        }
        posix_check( bytes == (int) sizeof( data ) );
        const int index = data[0] - 1;
        posix_check( index >= 0 && index < num_packets );
        posix_check( !refused_address[index] && !( terminal && index == refusal_index ) );
        posix_check( !seen[index] );
        posix_check( memcmp( data, packets[index], sizeof( data ) ) == 0 );
        seen[index] = true;
        received++;
    }

    printf( "  ipv%d mmsg progress errno=%d prefix=%d holes=%d: received=%d/%d consumed=%d first=%d second=%d failures=%llu invalid=%d\n",
            ipv6 ? 6 : 4, error, prefix, holes ? 1 : 0, received, expected, consumed, first, second,
            (unsigned long long) failures, log.invalid.load() );
    fflush( stdout );
    // Delivery is checked before progress bookkeeping: dropping the suffix
    // while reporting it consumed must fail the actual receive oracle.
    posix_check( received == expected );
    for ( int i = 0; i < num_packets; i++ )
    {
        posix_check( seen[i] == ( !refused_address[i] && !( terminal && i == refusal_index ) ) );
    }
    rocketnet_platform_sleep( 0.01 );
    rocketnet_address_t from;
    uint8_t extra[64];
    posix_check( rocketnet_platform_socket_receive_packet( socket, &from, extra, sizeof( extra ) ) == 0 );

    posix_check( consumed == num_packets );
    posix_check( failures == ( terminal ? 1u : 0u ) );
    posix_check( log.failures == ( terminal ? 1 : 0 ) );
    posix_check( log.matching_errno == ( terminal ? 1 : 0 ) );
    posix_check( log.invalid == invalid_count );
    if ( transient )
    {
        posix_check( first == refusal_index );
        posix_check( second == 0 );
        int preceding_invalid = 0;
        for ( int i = 0; i < refusal_index; i++ )
        {
            preceding_invalid += refused_address[i];
        }
        posix_check( invalid_after_first == preceding_invalid );
        posix_check( invalid_after_second == preceding_invalid );
    }
    rocketnet_platform_socket_destroy( socket );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
// the msgx server owns its sockets (a shared one and one connected socket per
// client), so its send seam is the transport's own: each injected errno meets
// the next send calls on the TX workers. A full socket (ENOBUFS, EAGAIN) or
// a signal (EINTR) keeps the bank and sends it whole once the socket takes
// it; an ICMP report on the connected socket (ECONNREFUSED, host or network
// unreachable or down) sends the run again once; ENOTCONN reports the client's socket dead and
// sends the run on the shared socket; any other errno drops the run counted
// in SEND_FAILED. Every case ends with the connection up and traffic flowing.

typedef uint64_t rocketnet_server_msgx_stats_t::*posix_msgx_stat_t;

static uint64_t posix_msgx_stat( struct posix_pair_t * pair, posix_msgx_stat_t field )
{
    struct rocketnet_server_msgx_stats_t stats;
    rocketnet_server_msgx_stats( (struct rocketnet_server_msgx_t *) pair->transport, &stats );
    return stats.*field;
}

static void posix_msgx_wait_send_idle( struct posix_pair_t * pair )
{
    struct rocketnet_server_msgx_t * msgx = (struct rocketnet_server_msgx_t *) pair->transport;
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( !rocketnet_server_msgx_send_idle( msgx ) && rocketnet_platform_time() < deadline )
    {
        rocketnet_server_transport_send_packets( pair->server );
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_send_idle( msgx ) );
}

static void posix_msgx_stage_tagged( struct posix_pair_t * pair )
{
    for ( int i = 0; i < 8; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * payload = rocketnet_server_transport_start_packet( pair->server, pair->client_index, 16, &context );
        posix_check( payload != NULL );
        memset( payload, 0xdd, 16 );
        payload[1] = (uint8_t) i;
        posix_check( rocketnet_server_transport_finish_packet( pair->server, &context, 16 ) > 0 );
    }
}

// the client's tagged payloads within the time limit: returns how many of
// the eight arrived, each at most once
static int posix_msgx_tagged_arrivals( struct posix_pair_t * pair, double seconds )
{
    bool seen[8] = {};
    int arrived = 0;
    const double deadline = rocketnet_platform_time() + seconds;
    while ( arrived < 8 && rocketnet_platform_time() < deadline )
    {
        posix_pair_update( pair );
        const int num_payloads = rocketnet_client_transport_num_payloads( pair->client );
        for ( int k = 0; k < num_payloads; k++ )
        {
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_client_transport_payload( pair->client, k, &payload_bytes );
            if ( payload_bytes != 16 || payload[0] != 0xdd )
            {
                continue;
            }
            const int index = payload[1];
            posix_check( index < 8 && !seen[index] );
            for ( int j = 2; j < 16; j++ )
            {
                posix_check( payload[j] == 0xdd );
            }
            seen[index] = true;
            arrived++;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    return arrived;
}

static void posix_msgx_send_seam_cell( int ipv6 )
{
    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, "msgx", "portable", NULL, "portable" );
    posix_check( pair.native == POSIX_NATIVE_MSGX );

    // the replay walk opened the client's connected socket
    struct rocketnet_server_msgx_t * msgx = (struct rocketnet_server_msgx_t *) pair.transport;
    const double open_deadline = rocketnet_platform_time() + 5.0;
    while ( rocketnet_server_msgx_test_sockets_open( msgx ) != 1 && rocketnet_platform_time() < open_deadline )
    {
        posix_pair_update( &pair );
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_test_sockets_open( msgx ) == 1 );

    struct posix_msgx_seam_t
    {
        int error;
        int count;
        bool delivered;
        posix_msgx_stat_t counter; // the stat the errno moves, or nullptr
    };

    const struct posix_msgx_seam_t seams[] = {
        { ENOBUFS, 3, true, nullptr },
        { EAGAIN, 3, true, nullptr },
        { EINTR, 3, true, nullptr },
        { ECONNREFUSED, 1, true, &rocketnet_server_msgx_stats_t::send_refused },
        // an ICMP report of the client's host or network on its connected
        // socket (review E5): sent again once, as ECONNREFUSED, and dropped
        // counted only when it stays
        { EHOSTUNREACH, 1, true, &rocketnet_server_msgx_stats_t::send_refused },
        { ENETUNREACH, 1, true, &rocketnet_server_msgx_stats_t::send_refused },
        { EHOSTUNREACH, 1000, false, &rocketnet_server_msgx_stats_t::send_refused },
        { EBADF, 1000, false, &rocketnet_server_msgx_stats_t::send_dropped },
        { ENOTCONN, 1, true, &rocketnet_server_msgx_stats_t::socket_dead },
    };

    for ( size_t s = 0; s < sizeof( seams ) / sizeof( seams[0] ); s++ )
    {
        const struct posix_msgx_seam_t * seam = &seams[s];

        posix_pair_update( &pair );
        posix_msgx_wait_send_idle( &pair );

        const uint64_t dropped_before = posix_msgx_stat( &pair, &rocketnet_server_msgx_stats_t::send_dropped );
        const uint64_t counter_before = seam->counter ? posix_msgx_stat( &pair, seam->counter ) : 0;
        const uint64_t failed_before = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED];

        rocketnet_server_msgx_test_fail_sends( msgx, seam->count, seam->error );
        posix_msgx_stage_tagged( &pair );
        rocketnet_server_transport_send_packets( pair.server );

        int arrived = 0;
        if ( seam->delivered )
        {
            arrived = posix_msgx_tagged_arrivals( &pair, 5.0 );
        }
        posix_msgx_wait_send_idle( &pair );
        rocketnet_server_msgx_test_fail_sends( msgx, 0, 0 );
        if ( !seam->delivered )
        {
            arrived = posix_msgx_tagged_arrivals( &pair, 0.05 );
        }

        const uint64_t dropped = posix_msgx_stat( &pair, &rocketnet_server_msgx_stats_t::send_dropped ) - dropped_before;
        const uint64_t moved = seam->counter ? posix_msgx_stat( &pair, seam->counter ) - counter_before : 0;
        const uint64_t failed = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED] - failed_before;

        printf( "  msgx send seam ipv%d errno=%d (%s) x%d: arrived %d/8, dropped %llu, counter +%llu, SEND_FAILED +%llu\n", ipv6 ? 6 : 4,
                seam->error, strerror( seam->error ), seam->count, arrived, (unsigned long long) dropped, (unsigned long long) moved,
                (unsigned long long) failed );
        fflush( stdout );

        posix_check( failed == dropped );
        if ( seam->delivered )
        {
            posix_check( arrived == 8 );
            posix_check( dropped == 0 );
        }
        else
        {
            posix_check( arrived == 0 );
            posix_check( dropped == 8 );
        }
        if ( seam->counter )
        {
            posix_check( moved >= 1 );
        }

        // the next update's traffic goes whole
        posix_msgx_stage_tagged( &pair );
        rocketnet_server_transport_send_packets( pair.server );
        posix_check( posix_msgx_tagged_arrivals( &pair, 5.0 ) == 8 );
        posix_pair_check_connected( &pair );
    }

    // the dead socket was retired: the client is served on the shared socket
    // until its cooldown ends, then its socket opens again
    posix_check( posix_msgx_stat( &pair, &rocketnet_server_msgx_stats_t::sockets_retired_dead ) >= 1 );

    // a socket that stays full through stop: the worker retries a bounded
    // number of times after shutdown begins, then drops the tail counted,
    // and the server stops with the refusal still armed

    posix_pair_update( &pair );
    posix_msgx_wait_send_idle( &pair );
    const uint64_t dropped_before = posix_msgx_stat( &pair, &rocketnet_server_msgx_stats_t::send_dropped );
    const uint64_t failed_before = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED];
    rocketnet_server_msgx_test_fail_sends( msgx, 1000000, ENOBUFS );
    posix_msgx_stage_tagged( &pair );
    rocketnet_server_transport_send_packets( pair.server );
    rocketnet_server_transport_stop( pair.server );
    rn_native_server_transport_wait_stopped( pair.server );
    const uint64_t dropped = posix_msgx_stat( &pair, &rocketnet_server_msgx_stats_t::send_dropped ) - dropped_before;
    const uint64_t failed = rocketnet_server_transport_counters( pair.server )->values[ROCKETNET_COUNTER_SEND_FAILED] - failed_before;
    printf( "  msgx stop ipv%d errno=ENOBUFS: dropped %llu, SEND_FAILED +%llu, stopped with the refusal armed\n", ipv6 ? 6 : 4,
            (unsigned long long) dropped, (unsigned long long) failed );
    fflush( stdout );
    posix_check( rocketnet_server_msgx_send_idle( msgx ) );
    posix_check( dropped == 8 );
    posix_check( failed == dropped );
    rocketnet_server_msgx_test_fail_sends( msgx, 0, 0 );

    posix_pair_destroy( &pair );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
// A client's connected socket that the server retires (the client left or
// moved) still receives that client's datagrams until the close: the poller
// forgot it, so no worker reads them. They are counted when the socket is
// closed (RECEIVE_DROP_RETIRED), never lost unnamed. Real sockets: the
// server's transport directly, one plain UDP socket as the client.

void rocketnet_test_posix_msgx_retired_socket_counted()
{
    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );
    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];
    memset( packet_filter, 0x5a, sizeof( packet_filter ) );
    int status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_msgx_t * msgx = rocketnet_server_msgx_create( NULL, &bind_address, 2, 8, packet_filter, &status );
    posix_check( msgx != NULL );

    const int client = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( client >= 0 );
    struct sockaddr_in local;
    memset( &local, 0, sizeof( local ) );
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    posix_check( bind( client, (const struct sockaddr *) &local, sizeof( local ) ) == 0 );
    socklen_t local_bytes = sizeof( local );
    posix_check( getsockname( client, (struct sockaddr *) &local, &local_bytes ) == 0 );
    rocketnet_address_t client_address;
    posix_check( rocketnet_address_parse( &client_address, "127.0.0.1:0" ) );
    client_address.port = ntohs( local.sin_port );

    struct sockaddr_in server_address;
    memset( &server_address, 0, sizeof( server_address ) );
    server_address.sin_family = AF_INET;
    server_address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    server_address.sin_port = htons( bind_address.port );

    // the replay walk opens the client's connected socket
    const double open_deadline = rocketnet_platform_time() + 5.0;
    while ( rocketnet_server_msgx_test_sockets_open( msgx ) != 1 && rocketnet_platform_time() < open_deadline )
    {
        rocketnet_server_msgx_mark( msgx, &client_address );
        rocketnet_server_msgx_commit( msgx );
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_test_sockets_open( msgx ) == 1 );

    // the client leaves: its socket is retired, not yet closed
    posix_check( rocketnet_server_msgx_forget( msgx, &client_address ) );

    // its datagrams meet the retired socket
    const int num_datagrams = 5;
    uint8_t datagram[64];
    memset( datagram, 0x42, sizeof( datagram ) );
    for ( int i = 0; i < num_datagrams; i++ )
    {
        posix_check( sendto( client, datagram, sizeof( datagram ), 0, (const struct sockaddr *) &server_address, sizeof( server_address ) ) ==
                     (ssize_t) sizeof( datagram ) );
    }

    // loopback input is queued and drained on its own thread, so a fixed sleep
    // can close the socket before they land (a loaded host did). A barrier:
    // one more datagram from the same client to a plain socket, sent after
    // them on the same loopback queue; once it is read, they have landed.
    const int barrier = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( barrier >= 0 );
    struct sockaddr_in barrier_address;
    memset( &barrier_address, 0, sizeof( barrier_address ) );
    barrier_address.sin_family = AF_INET;
    barrier_address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    posix_check( bind( barrier, (const struct sockaddr *) &barrier_address, sizeof( barrier_address ) ) == 0 );
    socklen_t barrier_bytes = sizeof( barrier_address );
    posix_check( getsockname( barrier, (struct sockaddr *) &barrier_address, &barrier_bytes ) == 0 );
    struct timeval barrier_wait = { 5, 0 };
    posix_check( setsockopt( barrier, SOL_SOCKET, SO_RCVTIMEO, &barrier_wait, sizeof( barrier_wait ) ) == 0 );
    posix_check( sendto( client, datagram, 1, 0, (const struct sockaddr *) &barrier_address, sizeof( barrier_address ) ) == 1 );
    uint8_t barrier_byte = 0;
    posix_check( recv( barrier, &barrier_byte, sizeof( barrier_byte ), 0 ) == 1 );
    close( barrier );

    // the sweep closes the retired socket once every worker is past it: wait
    // for the close itself (the open count fell at the retire)
    struct rocketnet_server_msgx_stats_t stats;
    rocketnet_server_msgx_stats( msgx, &stats );
    const double close_deadline = rocketnet_platform_time() + 5.0;
    while ( stats.sockets_closed == 0 && rocketnet_platform_time() < close_deadline )
    {
        rocketnet_server_msgx_commit( msgx );
        rocketnet_platform_sleep( 0.001 );
        rocketnet_server_msgx_stats( msgx, &stats );
    }
    posix_check( stats.sockets_closed == 1 );
    posix_check( rocketnet_server_msgx_test_sockets_open( msgx ) == 0 );

    uint64_t totals[ROCKETNET_RECEIVE_NUM_DROPS];
    memset( totals, 0, sizeof( totals ) );
    rocketnet_server_msgx_receive_drop_totals( msgx, totals );
    printf( "  msgx retired socket: %d datagrams sent, RECEIVE_DROP_RETIRED %llu\n", num_datagrams,
            (unsigned long long) totals[ROCKETNET_RECEIVE_DROP_RETIRED] );
    fflush( stdout );
    posix_check( totals[ROCKETNET_RECEIVE_DROP_RETIRED] == (uint64_t) num_datagrams );

    // none of them reached main
    rocketnet_server_msgx_receive_packets( msgx );
    posix_check( rocketnet_server_msgx_process_packets( msgx )->num_packets == 0 );

    close( client );
    rocketnet_server_msgx_stop( msgx );
    const double stop_deadline = rocketnet_platform_time() + 5.0;
    while ( !rocketnet_server_msgx_stopped( msgx ) && rocketnet_platform_time() < stop_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_stopped( msgx ) );
    rocketnet_server_msgx_destroy( msgx );
}

// A dual-stack server (bound to the IPv6 wildcard) opens a connected socket for an IPv4 client
// and for an IPv6 client on its own port: its shared socket sets
// SO_REUSEADDR and SO_REUSEPORT after its bind, the client sockets before
// theirs. The open count is read, so a client socket that failed to open and
// fell back to the shared socket is red, and so is a create that fails (every
// macOS host the suite runs on has IPv6 loopback). Real sockets: the server's transport directly, no datagram sent.

void rocketnet_test_posix_msgx_dual_stack_client_sockets_open()
{
    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, "[::]:0" ) );
    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];
    memset( packet_filter, 0x5a, sizeof( packet_filter ) );
    int status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_msgx_t * msgx = rocketnet_server_msgx_create( NULL, &bind_address, 2, 8, packet_filter, &status );
    if ( !msgx )
    {
        printf( "  msgx dual-stack create failed: %s\n", rocketnet_status_name( (enum rocketnet_status_t) status ) );
        fflush( stdout );
    }
    posix_check( msgx );

    rocketnet_address_t clients[2];
    posix_check( rocketnet_address_parse( &clients[0], "127.0.0.1:40001" ) );
    posix_check( rocketnet_address_parse( &clients[1], "[::1]:40002" ) );
    for ( int i = 0; i < 2; i++ )
    {
        const double open_deadline = rocketnet_platform_time() + 5.0;
        while ( rocketnet_server_msgx_test_sockets_open( msgx ) != i + 1 && rocketnet_platform_time() < open_deadline )
        {
            rocketnet_server_msgx_mark( msgx, &clients[i] );
            rocketnet_server_msgx_commit( msgx );
            rocketnet_platform_sleep( 0.001 );
        }
        posix_check( rocketnet_server_msgx_test_sockets_open( msgx ) == i + 1 );
    }
    struct rocketnet_server_msgx_stats_t stats;
    rocketnet_server_msgx_stats( msgx, &stats );
    posix_check( stats.socket_open_failed == 0 );

    rocketnet_server_msgx_stop( msgx );
    const double stop_deadline = rocketnet_platform_time() + 5.0;
    while ( !rocketnet_server_msgx_stopped( msgx ) && rocketnet_platform_time() < stop_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_stopped( msgx ) );
    rocketnet_server_msgx_destroy( msgx );
}

// A finish the transport refuses loses that packet, and is counted into
// SEND_FAILED as the gso transport counts its own
// (rocketnet_server_gso_send_finish_refused): a pointer that names no slot of
// the producer bank, and a finish after stop (R69, Emma's C-16 item 2). Read
// by value through rocketnet_server_msgx_send_failures, which the server
// folds into SEND_FAILED. No datagram is sent.
void rocketnet_test_posix_msgx_finish_refused_counted()
{
    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );
    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];
    memset( packet_filter, 0x5a, sizeof( packet_filter ) );
    int status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_msgx_t * msgx = rocketnet_server_msgx_create( NULL, &bind_address, 2, 8, packet_filter, &status );
    posix_check( msgx != NULL );
    rocketnet_address_t to;
    posix_check( rocketnet_address_parse( &to, "127.0.0.1:40003" ) );
    posix_check( rocketnet_server_msgx_send_failures( msgx ) == 0 );

    // a pointer between two slots: refused, the slot keeps nothing, counted
    uint64_t packet_id = 0;
    uint8_t * packet = rocketnet_server_msgx_start_packet( msgx, &to, &packet_id );
    posix_check( packet != NULL );
    rocketnet_server_msgx_finish_packet( msgx, packet_id, packet + 1, ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES );
    posix_check( rocketnet_server_msgx_send_failures( msgx ) == 1 );
    rocketnet_server_msgx_abort_packet( msgx, packet_id, packet );
    posix_check( rocketnet_server_msgx_send_failures( msgx ) == 1 );

    // a packet started before stop and finished after it: refused, counted
    packet = rocketnet_server_msgx_start_packet( msgx, &to, &packet_id );
    posix_check( packet != NULL );
    rocketnet_server_msgx_stop( msgx );
    rocketnet_server_msgx_finish_packet( msgx, packet_id, packet, ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES );
    posix_check( rocketnet_server_msgx_send_failures( msgx ) == 2 );

    const double stop_deadline = rocketnet_platform_time() + 5.0;
    while ( !rocketnet_server_msgx_stopped( msgx ) && rocketnet_platform_time() < stop_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_stopped( msgx ) );
    posix_check( rocketnet_server_msgx_send_failures( msgx ) == 2 );
    rocketnet_server_msgx_destroy( msgx );
}

// The shared socket's receive buffer at the most clients (review E4b, found
// in review by Emma): the request (rocketnet_server_receive_buffer_request,
// 25,000,000 at 1000 clients) is past Darwin's limit, which refuses an
// over-limit SO_RCVBUF with ENOBUFS instead of clamping it. One setsockopt
// of the request, as the transport made before the fix, leaves the socket at
// the kernel's default; the transport now walks down by halves to what the
// kernel grants. Real sockets: one plain UDP socket shows the refusal, then
// the server's transport directly, no datagram sent.

void rocketnet_test_posix_msgx_shared_receive_buffer_granted()
{
    const int max_clients = ROCKETNET_MAX_CLIENTS;
    const int request = rocketnet_server_transport_receive_buffer_request( "msgx", max_clients, false );

    // what one setsockopt of the request does on this host
    const int plain = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( plain >= 0 );
    int size = request;
    const int set = setsockopt( plain, SOL_SOCKET, SO_RCVBUF, &size, sizeof( size ) );
    const int set_error = set == 0 ? 0 : errno;
    int plain_granted = 0;
    socklen_t length = sizeof( plain_granted );
    posix_check( getsockopt( plain, SOL_SOCKET, SO_RCVBUF, &plain_granted, &length ) == 0 );
    close( plain );

    // what the halving walk is granted on this host, on a second plain
    // socket: the request, then halves until the kernel takes one. The
    // expectation is this host's grant, not a fixed size, so a host with a
    // low kern.ipc.maxsockbuf checks the same walk against its own limit
    const int control = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( control >= 0 );
    int halved = request;
    while ( halved > 1 && setsockopt( control, SOL_SOCKET, SO_RCVBUF, &halved, sizeof( halved ) ) != 0 )
    {
        halved /= 2;
    }
    int control_granted = 0;
    length = sizeof( control_granted );
    posix_check( getsockopt( control, SOL_SOCKET, SO_RCVBUF, &control_granted, &length ) == 0 );
    close( control );

    rocketnet_address_t bind_address;
    posix_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );
    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];
    memset( packet_filter, 0x5a, sizeof( packet_filter ) );
    int status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_msgx_t * msgx = rocketnet_server_msgx_create( NULL, &bind_address, 2, max_clients, packet_filter, &status );
    posix_check( msgx != NULL );

    struct rocketnet_server_msgx_stats_t stats;
    rocketnet_server_msgx_stats( msgx, &stats );
    printf( "  msgx shared SO_RCVBUF at %d clients: requested %d; one setsockopt %s (%s), left at %d; the halving walk on a plain socket "
            "took %d, granted %d; the transport was granted %llu\n",
            max_clients, request, set == 0 ? "took it" : "refused", set == 0 ? "-" : strerror( set_error ), plain_granted, halved,
            control_granted, (unsigned long long) stats.shared_receive_buffer );
    fflush( stdout );

    // granted what the kernel allows: at least what the same walk is granted
    // on a plain socket of this host (the whole request where it fits)
    posix_check( stats.shared_receive_buffer > 0 );
    posix_check( stats.shared_receive_buffer >= (uint64_t) control_granted );
    if ( set != 0 && control_granted > plain_granted )
    {
        // a refused request leaves the default; the walk does better than
        // that wherever this host grants more than the default
        posix_check( stats.shared_receive_buffer > (uint64_t) plain_granted );
    }

    rocketnet_server_msgx_stop( msgx );
    const double stop_deadline = rocketnet_platform_time() + 5.0;
    while ( !rocketnet_server_msgx_stopped( msgx ) && rocketnet_platform_time() < stop_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    posix_check( rocketnet_server_msgx_stopped( msgx ) );
    rocketnet_server_msgx_destroy( msgx );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

void rocketnet_test_posix_transport_send_seam()
{
    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_transport_send_seam_cell( ipv6, "portable", "portable" );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
        test_msgx_send_replay_refusals_counted_apart( ipv6 );
        posix_msgx_send_seam_cell( ipv6 );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
        test_mmsg_full_socket_logs_its_errno( ipv6 );
        posix_transport_stop_drains_refused_bank( ipv6, EAGAIN );
        posix_transport_stop_drains_refused_bank( ipv6, ENOBUFS );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    }
}

// ---------------------------------------------------
// a real burst: 64 senders, 512 packets of 1200 bytes each in one batch
// call, each sender at the smallest send buffer that carries one datagram

#define POSIX_BURST_SENDERS     64
#define POSIX_BURST_PACKETS     512
#define POSIX_BURST_BYTES       1200

struct posix_burst_drain_t
{
    rocketnet_platform_socket_t * socket;
    std::atomic<bool> stop;
    std::atomic<bool> running;
    std::atomic<uint64_t> received;
    uint64_t duplicates;
    bool seen[POSIX_BURST_SENDERS][POSIX_BURST_PACKETS];
};

static void posix_burst_take( struct posix_burst_drain_t * drain, const uint8_t * data, const int * bytes, int count )
{
    for ( int i = 0; i < count; i++ )
    {
        const uint8_t * packet = data + (size_t) i * POSIX_BURST_BYTES;

        posix_check( bytes[i] == POSIX_BURST_BYTES );

        uint32_t sender = 0;
        uint32_t sequence = 0;
        memcpy( &sender, packet, sizeof( sender ) );
        memcpy( &sequence, packet + sizeof( sender ), sizeof( sequence ) );
        if ( sender == 0xffffffffu )
        {
            continue;   // a send-buffer probe
        }
        posix_check( sender < POSIX_BURST_SENDERS );
        posix_check( sequence < POSIX_BURST_PACKETS );
        if ( drain->seen[sender][sequence] )
        {
            drain->duplicates++;
            continue;
        }

        drain->seen[sender][sequence] = true;
        drain->received++;
    }
}

static void posix_burst_drain_thread( rocketnet_platform_thread_t *, void * context )
{
    struct posix_burst_drain_t * drain = (struct posix_burst_drain_t *) context;
    static uint8_t data[64 * POSIX_BURST_BYTES];
    static rocketnet_address_t from[64];
    static int bytes[64];
    drain->running = true;
    while ( !drain->stop )
    {
        const int count = rocketnet_platform_socket_receive_packets( drain->socket, from, data, POSIX_BURST_BYTES, bytes, 64 );
        if ( count == 0 )
        {
            rocketnet_platform_sleep( 0.0002 );
            continue;
        }

        posix_burst_take( drain, data, bytes, count );
    }
}

void rocketnet_test_posix_send_burst()
{
    rocketnet_address_t server_bind;
    rocketnet_address_parse( &server_bind, "127.0.0.1" );
    rocketnet_platform_socket_t * server = rocketnet_platform_socket_create( NULL, &server_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0,
                                                                             ROCKETNET_SOCKET_SEND_BUFFER_SIZE, 8 * 1024 * 1024 );
    posix_check( server != NULL );

    rocketnet_address_t destination;
    rocketnet_address_parse( &destination, "127.0.0.1" );
    destination.port = server_bind.port;

    static uint8_t packet[POSIX_BURST_PACKETS][POSIX_BURST_BYTES];

    // the smallest send buffer that carries one datagram: a smaller one
    // refuses every send outright (EMSGSIZE), which prices nothing

    int send_buffer = 0;
    for ( int candidate = POSIX_BURST_BYTES; candidate <= 64 * 1024 && send_buffer == 0; candidate += 64 )
    {
        rocketnet_address_t probe_bind;
        rocketnet_address_parse( &probe_bind, "127.0.0.1" );

        rocketnet_platform_socket_t * probe = rocketnet_platform_socket_create( NULL, &probe_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, candidate, 4096 );
        posix_check( probe != NULL );
        memset( packet[0], 0xff, POSIX_BURST_BYTES );

        const uint64_t before = rocketnet_platform_socket_send_failures( probe );

        rocketnet_platform_socket_send_packet( probe, &destination, packet[0], POSIX_BURST_BYTES );
        if ( rocketnet_platform_socket_send_failures( probe ) == before )
        {
            send_buffer = candidate;
        }

        rocketnet_platform_socket_destroy( probe );
    }

    posix_check( send_buffer > 0 );

    // drain the probes before the burst starts

    {
        static uint8_t data[64 * POSIX_BURST_BYTES];
        rocketnet_address_t from[64];
        int bytes[64];

        rocketnet_platform_sleep( 0.01 );
        while ( rocketnet_platform_socket_receive_packets( server, from, data, POSIX_BURST_BYTES, bytes, 64 ) > 0 )
        {
        }
    }

    static struct posix_burst_drain_t drain;
    drain.socket = server;
    drain.stop = false;
    drain.running = false;
    drain.received = 0;
    drain.duplicates = 0;
    memset( drain.seen, 0, sizeof( drain.seen ) );

    rocketnet_platform_thread_t * thread = rocketnet_platform_thread_create( NULL, posix_burst_drain_thread, &drain );
    posix_check( thread != NULL );
    while ( !drain.running )
    {
        rocketnet_platform_sleep( 0.0005 );
    }

    static struct rocketnet_platform_send_t sends[POSIX_BURST_PACKETS];
    uint64_t drops = 0;
    uint64_t kernel_lost = 0;
    const char * pump = NULL;

    for ( uint32_t sender_index = 0; sender_index < POSIX_BURST_SENDERS; sender_index++ )
    {
        // the kernel's own count of what it lost of this sender's burst, read
        // while the sender is still open (tests/kernel_drops.h: on macOS this
        // process's sent-not-received backed by lo0's drops, on Linux this
        // process's sockets' drops): loopback does not promise delivery
        static struct rocketnet_loss_gate_t gate;
        rocketnet_loss_gate_begin( &gate, "posix_send_burst" );

        rocketnet_address_t sender_bind;
        rocketnet_address_parse( &sender_bind, "127.0.0.1" );

        rocketnet_platform_socket_t * sender = rocketnet_platform_socket_create( NULL, &sender_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, send_buffer, 4096 );
        posix_check( sender != NULL );
        pump = rocketnet_platform_socket_pump( sender );

        for ( uint32_t sequence = 0; sequence < POSIX_BURST_PACKETS; sequence++ )
        {
            uint8_t * bytes = packet[sequence];
            memcpy( bytes, &sender_index, sizeof( sender_index ) );
            memcpy( bytes + sizeof( sender_index ), &sequence, sizeof( sequence ) );
            for ( int i = (int) ( sizeof( sender_index ) + sizeof( sequence ) ); i < POSIX_BURST_BYTES; i++ )
            {
                bytes[i] = (uint8_t) ( sender_index + sequence + (uint32_t) i );
            }

            sends[sequence].to = &destination;
            sends[sequence].packet_data = bytes;
            sends[sequence].packet_bytes = POSIX_BURST_BYTES;
        }

        rocketnet_platform_socket_send_packets( sender, sends, POSIX_BURST_PACKETS );
        drops += rocketnet_platform_socket_send_failures( sender );
        posix_check( strcmp( rocketnet_platform_socket_pump( sender ), pump ) == 0 );

        // the receiver catches up between senders: receive-queue overflow is
        // loss the send path cannot see, and this case prices the send path

        const uint64_t expected = (uint64_t) ( sender_index + 1 ) * POSIX_BURST_PACKETS - drops - kernel_lost;
        const double catch_up = rocketnet_platform_time() + 2.0;
        while ( drain.received < expected && rocketnet_platform_time() < catch_up )
        {
            rocketnet_platform_sleep( 0.0005 );
        }
        if ( drain.received < expected )
        {
            kernel_lost += rocketnet_loss_gate_drops( &gate );
        }
        rocketnet_platform_socket_destroy( sender );
    }

    rocketnet_platform_sleep( 0.05 );
    drain.stop = true;
    rocketnet_platform_thread_join( thread );
    rocketnet_platform_thread_destroy( thread );

    {
        static uint8_t data[64 * POSIX_BURST_BYTES];
        rocketnet_address_t from[64];
        int bytes[64];

        for ( ;; )
        {
            const int count = rocketnet_platform_socket_receive_packets( server, from, data, POSIX_BURST_BYTES, bytes, 64 );
            if ( count == 0 )
            {
                break;
            }
            posix_burst_take( &drain, data, bytes, count );
        }
    }

    const uint64_t sent = (uint64_t) POSIX_BURST_SENDERS * POSIX_BURST_PACKETS;

    printf( "  burst: pump %s send_buffer %d sent %llu received %llu counted_drops %llu duplicates %llu kernel_lost %llu: %s\n",
            pump, send_buffer, (unsigned long long) sent, (unsigned long long) drain.received.load(),
            (unsigned long long) drops, (unsigned long long) drain.duplicates, (unsigned long long) kernel_lost,
            drops > 0 ? "the kernel refused sends (ENOBUFS or EAGAIN)" : "no send was refused at this load" );
    fflush( stdout );

    // every datagram arrived, was counted refused, or the kernel counted it
    // lost on the way; one the library sent that none of these account for
    // was lost in the send path, uncounted
    posix_check( drain.received + drops <= sent );
    posix_check( sent - drain.received - drops <= kernel_lost );

    rocketnet_platform_socket_destroy( server );
}

#if defined( __linux__ )

// ---------------------------------------------------
// the Linux native transport seams under a live transport. each case injects a
// failure the kernel reports, then proves the slot or frame came back, the
// counter moved, the connection lives and traffic resumes.

// eight tagged client payloads arrive at the server whole and in order

static void posix_linux_client_traffic_resumes( struct posix_pair_t * pair, int tag )
{
    for ( int i = 0; i < 8; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_client_transport_start_packet( pair->client, 16, &context );
        posix_check( frame != NULL );
        memset( frame, 0x5a, 16 );
        frame[0] = (uint8_t) ( tag + i );
        posix_check( rocketnet_client_transport_finish_packet( pair->client, &context, 16 ) > 0 );
    }

    rocketnet_client_transport_send_packets( pair->client );

    int arrived = 0;
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( arrived < 8 && rocketnet_platform_time() < deadline )
    {
        posix_pair_update( pair );

        const int num_payloads = rocketnet_server_transport_num_payloads( pair->server );
        for ( int k = 0; k < num_payloads; k++ )
        {
            int client_index = -1;
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_server_transport_payload( pair->server, k, &client_index, &payload_bytes );
            posix_check( client_index == pair->client_index );
            posix_check( payload_bytes == 16 );
            posix_check( payload[0] == (uint8_t) ( tag + arrived ) );
            posix_check( payload[1] == 0x5a );
            arrived++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    if ( arrived != 8 )
    {
        printf( "client traffic short: %d/8 arrived\n", arrived );
    }

    posix_check( arrived == 8 );
}

// eight tagged server payloads arrive at the client whole and in order

static void posix_linux_server_traffic_resumes( struct posix_pair_t * pair, int tag )
{
    for ( int i = 0; i < 8; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_server_transport_start_packet( pair->server, pair->client_index, 16, &context );
        posix_check( frame != NULL );
        memset( frame, 0x5a, 16 );
        frame[0] = (uint8_t) ( tag + i );
        posix_check( rocketnet_server_transport_finish_packet( pair->server, &context, 16 ) > 0 );
    }

    rocketnet_server_transport_send_packets( pair->server );

    int arrived = 0;
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( arrived < 8 && rocketnet_platform_time() < deadline )
    {
        posix_pair_update( pair );

        const int num_payloads = rocketnet_client_transport_num_payloads( pair->client );
        for ( int k = 0; k < num_payloads; k++ )
        {
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_client_transport_payload( pair->client, k, &payload_bytes );
            posix_check( payload_bytes == 16 );
            posix_check( payload[0] == (uint8_t) ( tag + arrived ) );
            posix_check( payload[1] == 0x5a );
            arrived++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    if ( arrived != 8 )
    {
        printf( "server traffic short: %d/8 arrived\n", arrived );
    }

    posix_check( arrived == 8 );
}

// the failing flush runs on its own thread under a bounded wait: a transport
// that leaked a slot or frame and waited on it forever fails a check here,
// with the counters printed, instead of hanging the case

struct posix_linux_flush_t
{
    struct rocketnet_server_transport_t * server;
    std::atomic<int> done{ 0 };
};

static void posix_linux_flush_thread( rocketnet_platform_thread_t *, void * context )
{
    struct posix_linux_flush_t * flush = (struct posix_linux_flush_t *) context;
    rocketnet_server_transport_send_packets( flush->server );
    flush->done.store( 1 );
}

static void posix_linux_bounded_flush( struct posix_pair_t * pair, int gso_dropped, int uring_dropped )
{
    struct posix_linux_flush_t flush;
    flush.server = pair->server;

    rocketnet_platform_thread_t * thread = rocketnet_platform_thread_create( NULL, posix_linux_flush_thread, &flush );
    posix_check( thread != NULL );

    const double deadline = rocketnet_platform_time() + 5.0;
    while ( flush.done.load() == 0 && rocketnet_platform_time() < deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }

    if ( flush.done.load() == 0 )
    {
        printf( "failing flush did not return within 5 seconds: dropped %llu so far, a slot or frame never came back\n",
                (unsigned long long) posix_native_counter( pair->native, pair->transport, gso_dropped, uring_dropped ) );
    }
    posix_check( flush.done.load() == 1 );
    rocketnet_platform_thread_join( thread );
    rocketnet_platform_thread_destroy( thread );
}

// the native server's send path holds no work: nothing staged, nothing
// published and untaken, nothing in flight. The gso transport sends on its TX
// worker and counts a bank's sends and drops before it returns the bank; the
// io_uring transport counts each send when its CQE is reaped. Either way the
// send counters are final only once this answers true.

static bool posix_linux_send_idle( struct posix_pair_t * pair )
{
    if ( pair->native == POSIX_NATIVE_GSO )
    {
        return rocketnet_server_gso_test_send_idle( (struct rocketnet_server_gso_t *) pair->transport );
    }
    if ( pair->native == POSIX_NATIVE_URING )
    {
        return rocketnet_server_uring_test_send_idle( (struct rocketnet_server_uring_t *) pair->transport );
    }

    return true;
}

// bring the server's send path to quiescence through the ordinary send
// boundary: the transport's send_packets re-runs the gso and io_uring flush
// even with no new commit (sdk/rocketnet_server_transport.cpp), so a gso bank
// retained on a contended or full handoff is published, and io_uring sends
// owed their CQEs are reaped and the index reset. Nothing new is staged while
// the path settles.

static void posix_linux_wait_send_idle( struct posix_pair_t * pair, const char * what )
{
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( !posix_linux_send_idle( pair ) && rocketnet_platform_time() < deadline )
    {
        rocketnet_server_transport_send_packets( pair->server );
        rocketnet_platform_sleep( 0.001 );
    }

    if ( !posix_linux_send_idle( pair ) )
    {
        printf( "%s: the server send path did not go idle within 5 seconds\n", what );
    }

    posix_check( posix_linux_send_idle( pair ) );
}

// a flush whose every send fails: eight payloads staged, none sent, each
// dropped one counted, and none of them reaches the client

static void posix_linux_dropped_flush( struct posix_pair_t * pair, void ( *fail )( struct posix_pair_t *, int ), uint64_t * dropped_out,
                                       uint64_t * transport_failed_out )
{
    const int gso_sent = ROCKETNET_COUNTER_GSO_PACKETS_SENT;
    const int gso_dropped = ROCKETNET_COUNTER_GSO_SEND_DROPPED;
    const int uring_sent = ROCKETNET_COUNTER_URING_PACKETS_SENT;
    const int uring_dropped = ROCKETNET_COUNTER_URING_SEND_DROPPED;

    // drain the update's own sends, and every earlier flush's (the previous
    // cell's traffic can reach the client before the gso worker has counted
    // it), so the counters read below are final and the failing flush holds
    // only ours

    posix_pair_update( pair );
    posix_linux_wait_send_idle( pair, "before the failing flush" );

    const uint64_t sent_before = posix_native_counter( pair->native, pair->transport, gso_sent, uring_sent );
    const uint64_t dropped_before = posix_native_counter( pair->native, pair->transport, gso_dropped, uring_dropped );
    const uint64_t transport_failed_before = rocketnet_server_transport_counters( pair->server )->values[ROCKETNET_COUNTER_SEND_FAILED];

    // the failure is armed before anything is staged: every send from here
    // until the path is idle again fails, and only ours are staged

    fail( pair, 1000 );

    for ( int i = 0; i < 8; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_server_transport_start_packet( pair->server, pair->client_index, 16, &context );
        posix_check( frame != NULL );
        memset( frame, 0xdd, 16 );
        posix_check( rocketnet_server_transport_finish_packet( pair->server, &context, 16 ) > 0 );
    }

    posix_linux_bounded_flush( pair, gso_dropped, uring_dropped );

    // hold the injected failure until the flushed bank is published, taken
    // and dropped, and the path is idle again

    posix_linux_wait_send_idle( pair, "after the failing flush" );
    fail( pair, 0 );

    const uint64_t sent = posix_native_counter( pair->native, pair->transport, gso_sent, uring_sent ) - sent_before;
    const uint64_t dropped = posix_native_counter( pair->native, pair->transport, gso_dropped, uring_dropped ) - dropped_before;
    if ( sent != 0 || dropped < 8 )
    {
        printf( "failing flush: sent %llu dropped %llu\n", (unsigned long long) sent, (unsigned long long) dropped );
    }

    posix_check( sent == 0 );
    posix_check( dropped >= 8 );
    *dropped_out = dropped;

    // the transport's SEND_FAILED reads the transport's own send drops (its
    // send_failures operation, sdk/rocketnet_server_transport.cpp), so it moves by exactly the dropped count

    const uint64_t transport_failed = rocketnet_server_transport_counters( pair->server )->values[ROCKETNET_COUNTER_SEND_FAILED] - transport_failed_before;
    if ( transport_failed != dropped )
    {
        printf( "failing flush: transport dropped %llu, transport SEND_FAILED +%llu\n", (unsigned long long) dropped, (unsigned long long) transport_failed );
    }

    posix_check( transport_failed == dropped );
    *transport_failed_out = transport_failed;

    for ( int i = 0; i < 20; i++ )
    {
        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );

        const int num_payloads = rocketnet_client_transport_num_payloads( pair->client );
        for ( int k = 0; k < num_payloads; k++ )
        {
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_client_transport_payload( pair->client, k, &payload_bytes );
            posix_check( !( payload_bytes == 16 && payload[0] == 0xdd ) );
        }

        rocketnet_platform_sleep( 0.001 );
    }
}

static int posix_linux_fail_error = 0;

static void posix_linux_gso_fail_sends( struct posix_pair_t * pair, int count )
{
    rocketnet_server_gso_test_fail_sends( (struct rocketnet_server_gso_t *) pair->transport, count, posix_linux_fail_error );
}

static void posix_linux_uring_fail_sends( struct posix_pair_t * pair, int count )
{
    rocketnet_server_uring_test_fail_sends( (struct rocketnet_server_uring_t *) pair->transport, count );
}

// a flush on a full socket: the next refusals sendmmsg calls answer -1 with
// the full-socket errno, and the eight payloads staged behind them are kept,
// not dropped. Each update wakes the TX worker to try again; once the socket
// takes them they reach the client in order, and neither the gso drop count
// nor the transport's SEND_FAILED moved (proofs/tla/RNGsoHandoff.tla SentOrHeld)

static void posix_linux_gso_full_socket_flush( struct posix_pair_t * pair, int error, int tag )
{
    const int refusals = 16;

    posix_pair_update( pair );
    posix_linux_wait_send_idle( pair, "before the full-socket flush" );

    const uint64_t sent_before = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_PACKETS_SENT, 0 );
    const uint64_t dropped_before = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_SEND_DROPPED, 0 );
    const uint64_t syscalls_before = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_SEND_SYSCALLS, 0 );
    const uint64_t transport_failed_before = rocketnet_server_transport_counters( pair->server )->values[ROCKETNET_COUNTER_SEND_FAILED];

    rocketnet_server_gso_test_fail_sends( (struct rocketnet_server_gso_t *) pair->transport, refusals, error );
    posix_linux_server_traffic_resumes( pair, tag );
    posix_linux_wait_send_idle( pair, "after the full-socket flush" );

    const uint64_t sent = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_PACKETS_SENT, 0 ) - sent_before;
    const uint64_t dropped = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_SEND_DROPPED, 0 ) - dropped_before;
    const uint64_t syscalls = posix_native_counter( pair->native, pair->transport, ROCKETNET_COUNTER_GSO_SEND_SYSCALLS, 0 ) - syscalls_before;
    const uint64_t transport_failed = rocketnet_server_transport_counters( pair->server )->values[ROCKETNET_COUNTER_SEND_FAILED] - transport_failed_before;
    if ( dropped != 0 || transport_failed != 0 || sent < 8 || syscalls < (uint64_t) refusals + 1 )
    {
        printf( "full-socket flush: sent %llu dropped %llu syscalls %llu transport SEND_FAILED +%llu\n", (unsigned long long) sent,
                (unsigned long long) dropped, (unsigned long long) syscalls, (unsigned long long) transport_failed );
    }

    posix_check( dropped == 0 );
    posix_check( transport_failed == 0 );
    posix_check( sent >= 8 );
    posix_check( syscalls >= (uint64_t) refusals + 1 );
}

static void posix_linux_gso_send_cell( int ipv6, int plain )
{
    posix_force_gso_plain( plain );

    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, "gso", "portable", NULL, "portable" );
    posix_force_gso_plain( 0 );

    // a refusal for the destination drops and counts each refused message

    posix_linux_fail_error = EHOSTUNREACH;
    uint64_t dropped = 0;
    uint64_t transport_failed = 0;
    posix_linux_dropped_flush( &pair, posix_linux_gso_fail_sends, &dropped, &transport_failed );
    posix_linux_server_traffic_resumes( &pair, 0 );
    posix_pair_check_connected( &pair );
    printf( "  gso%s sendmmsg EHOSTUNREACH %s: dropped and counted %llu, transport SEND_FAILED +%llu, pump kept, resumed 8/8\n", plain ? " (plain)" : "",
            ipv6 ? "ipv6" : "ipv4", (unsigned long long) dropped, (unsigned long long) transport_failed );
    fflush( stdout );

    // a full socket drops nothing: the payloads wait and arrive in order

    const int errors[3] = { ENOBUFS, EAGAIN, EINTR };
    const char * names[3] = { "ENOBUFS", "EAGAIN", "EINTR" };
    int tag = 8;

    for ( int e = 0; e < 3; e++ )
    {
        posix_linux_gso_full_socket_flush( &pair, errors[e], tag );
        tag += 8;
        posix_linux_server_traffic_resumes( &pair, tag );
        tag += 8;
        posix_pair_check_connected( &pair );
        printf( "  gso%s sendmmsg %s %s: kept, none dropped, arrived 8/8 in order, resumed 8/8\n", plain ? " (plain)" : "", names[e],
                ipv6 ? "ipv6" : "ipv4" );
        fflush( stdout );
    }

    posix_pair_destroy( &pair );
}

void rocketnet_test_linux_gso_sendmmsg_errors()
{
    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_linux_gso_send_cell( ipv6, 0 );
        posix_linux_gso_send_cell( ipv6, 1 );
    }
}

static void posix_linux_gso_receive_cell( int ipv6, int plain )
{
    posix_force_gso_plain( plain );

    struct posix_pair_t pair;
    posix_pair_create( &pair, ipv6, "gso", "portable", NULL, "portable" );
    posix_force_gso_plain( 0 );

    // the workers' next 64 recvmmsg calls answer -1 with EIO. each failed
    // call is counted as a receive syscall and a receive error, the worker
    // goes back to poll and tries again, and the datagrams behind the
    // failures are read once the seam runs out

    posix_pair_update( &pair );

    const uint64_t syscalls_before = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_SYSCALLS, 0 );
    const uint64_t errors_before = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_ERRORS, 0 );
    const uint64_t received_before = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED, 0 );

    rocketnet_server_gso_test_fail_receives( (struct rocketnet_server_gso_t *) pair.transport, 64, EIO );
    posix_linux_client_traffic_resumes( &pair, 0 );

    // a worker folds its counts into the transport only when the main thread
    // flips its buffer, so the failed calls show within a few updates

    uint64_t syscalls = 0;
    uint64_t errors = 0;
    const double deadline = rocketnet_platform_time() + 5.0;
    while ( rocketnet_platform_time() < deadline )
    {
        syscalls = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_SYSCALLS, 0 ) - syscalls_before;
        errors = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_ERRORS, 0 ) - errors_before;
        if ( syscalls >= 64 && errors >= 64 )
        {
            break;
        }
        posix_pair_update( &pair );
        rocketnet_platform_sleep( 0.001 );
    }

    const uint64_t received = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED, 0 ) - received_before;

    if ( errors != 64 )
    {
        printf( "gso recvmmsg EIO: receive errors +%llu, want +64\n", (unsigned long long) errors );
    }

    posix_check( syscalls >= 64 );
    posix_check( errors == 64 );
    posix_check( received >= 8 );
    posix_pair_check_connected( &pair );

    // and again with the seam spent: nothing is left behind, and no more
    // errors are counted

    posix_linux_client_traffic_resumes( &pair, 8 );
    posix_pair_check_connected( &pair );
    posix_check( posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_ERRORS, 0 ) - errors_before == 64 );

    // the next 64 recvmmsg calls answer -1 with EINTR: each is retried at
    // once and counted as a receive syscall, never as a receive error, and
    // the datagrams behind them are read

    const uint64_t eintr_syscalls_before = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_SYSCALLS, 0 );
    const uint64_t eintr_received_before = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED, 0 );

    rocketnet_server_gso_test_fail_receives( (struct rocketnet_server_gso_t *) pair.transport, 64, EINTR );
    posix_linux_client_traffic_resumes( &pair, 16 );
    posix_pair_check_connected( &pair );

    uint64_t eintr_syscalls = 0;
    const double eintr_deadline = rocketnet_platform_time() + 5.0;
    while ( rocketnet_platform_time() < eintr_deadline )
    {
        eintr_syscalls = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_SYSCALLS, 0 ) - eintr_syscalls_before;
        if ( eintr_syscalls >= 64 )
        {
            break;
        }
        posix_pair_update( &pair );
        rocketnet_platform_sleep( 0.001 );
    }

    const uint64_t eintr_received = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED, 0 ) - eintr_received_before;
    const uint64_t eintr_errors = posix_native_counter( pair.native, pair.transport, ROCKETNET_COUNTER_GSO_RECEIVE_ERRORS, 0 ) - errors_before - 64;
    if ( eintr_errors != 0 )
    {
        printf( "gso recvmmsg EINTR: receive errors +%llu, want +0\n", (unsigned long long) eintr_errors );
    }

    posix_check( eintr_syscalls >= 64 );
    posix_check( eintr_errors == 0 );
    posix_check( eintr_received >= 8 );

    printf( "  gso%s recvmmsg EINTR %s: 64 interrupted calls retried, receive errors +0, packets received +%llu\n",
            plain ? " (plain)" : "", ipv6 ? "ipv6" : "ipv4", (unsigned long long) eintr_received );

    printf( "  gso%s recvmmsg EIO %s: 64 failed calls, receive errors +%llu, receive syscalls +%llu, packets received +%llu, resumed 8/8 twice\n",
            plain ? " (plain)" : "", ipv6 ? "ipv6" : "ipv4", (unsigned long long) errors, (unsigned long long) syscalls, (unsigned long long) received );
    fflush( stdout );
    posix_pair_destroy( &pair );
}

void rocketnet_test_linux_gso_recvmmsg_errors()
{
    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        posix_linux_gso_receive_cell( ipv6, 0 );
        posix_linux_gso_receive_cell( ipv6, 1 );
    }
}

void rocketnet_test_linux_uring_receive_cqe_errors()
{
    // registered under rocketnet_server_uring_available: reaching here with
    // no io_uring is a failure, never a pass

    posix_check( rocketnet_server_uring_available() );

    const int errors[3] = { -EFAULT, -ECONNREFUSED, -EINVAL };
    const char * names[3] = { "EFAULT", "ECONNREFUSED", "EINVAL" };

    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        struct posix_pair_t pair;
        posix_pair_create( &pair, ipv6, "io_uring", "portable", NULL, "portable" );

        struct rocketnet_server_uring_t * uring = (struct rocketnet_server_uring_t *) pair.transport;
        const int queues = rocketnet_server_uring_num_queues( uring );

        int tag = 0;

        for ( int e = 0; e < 3; e++ )
        {
            posix_pair_update( &pair );

            const uint64_t rearms_before = posix_native_counter( pair.native, uring, 0, ROCKETNET_COUNTER_URING_RECEIVE_REARMS );
            const uint64_t no_buffers_before = posix_native_counter( pair.native, uring, 0, ROCKETNET_COUNTER_URING_RECEIVE_NO_BUFFERS );

            // every queue's multishot ends with this error, as a failed
            // kernel receive ends it

            for ( int q = 0; q < queues; q++ )
            {
                rocketnet_server_uring_test_fail_receive( uring, q, errors[e] );
            }

            uint64_t rearms = 0;
            const double deadline = rocketnet_platform_time() + 5.0;
            while ( rocketnet_platform_time() < deadline )
            {
                posix_pair_update( &pair );
                rearms = posix_native_counter( pair.native, uring, 0, ROCKETNET_COUNTER_URING_RECEIVE_REARMS ) - rearms_before;
                if ( rearms >= (uint64_t) queues )
                {
                    break;
                }
                rocketnet_platform_sleep( 0.001 );
            }

            if ( rearms != (uint64_t) queues )
            {
                printf( "io_uring %s: %llu of %d queues re-armed\n", names[e], (unsigned long long) rearms, queues );
            }

            posix_check( rearms == (uint64_t) queues );
            posix_check( posix_native_counter( pair.native, uring, 0, ROCKETNET_COUNTER_URING_RECEIVE_NO_BUFFERS ) == no_buffers_before );

            posix_linux_client_traffic_resumes( &pair, tag );
            tag += 8;
            posix_pair_check_connected( &pair );

            printf( "  io_uring recv CQE %s %s: %d queues re-armed (rearms +%llu, no_buffers +0), resumed 8/8\n",
                    names[e], ipv6 ? "ipv6" : "ipv4", queues, (unsigned long long) rearms );
            fflush( stdout );
        }

        posix_pair_destroy( &pair );
    }
}

void rocketnet_test_linux_uring_send_cqe_errors()
{
    // registered under rocketnet_server_uring_available: reaching here with
    // no io_uring is a failure, never a pass

    posix_check( rocketnet_server_uring_available() );

    for ( int ipv6 = 0; ipv6 < 2; ipv6++ )
    {
        struct posix_pair_t pair;
        posix_pair_create( &pair, ipv6, "io_uring", "portable", NULL, "portable" );

        int tag = 0;

        for ( int pass = 0; pass < 2; pass++ )
        {
            // every send SQE of this flush goes to the kernel with no
            // destination and completes with an error: each one counted,
            // the flush returns (every slot reaped), and the next flush
            // starts from an empty staging

            uint64_t dropped = 0;
            uint64_t transport_failed = 0;
            posix_linux_dropped_flush( &pair, posix_linux_uring_fail_sends, &dropped, &transport_failed );
            posix_linux_server_traffic_resumes( &pair, tag );
            tag += 8;
            posix_pair_check_connected( &pair );

            printf( "  io_uring send CQE error %s pass %d: dropped and counted %llu, transport SEND_FAILED +%llu, slots reaped, resumed 8/8\n",
                    ipv6 ? "ipv6" : "ipv4", pass, (unsigned long long) dropped, (unsigned long long) transport_failed );
            fflush( stdout );
        }

        posix_pair_destroy( &pair );
    }
}

// ---------------------------------------------------
// an explicit port another socket already holds. The portable transport's
// bind refuses it with EADDRINUSE; the gso and io_uring transports bind their
// first queue before it sets SO_REUSEPORT (rocketnet_server_udp_open, which
// both call), so they refuse it the same way rather
// than joining the holder's reuseport group and sharing its datagrams. The
// server's own later queues still join: a create of two queues on an
// explicit free port binds both, and every datagram sent to it arrives.
// Two holders: a second server instance of the same transport, and a plain
// socket with SO_REUSEPORT set, the most permissive holder a bind can meet.

#define POSIX_PORT_SENDERS      64
#define POSIX_PORT_ROUNDS        4
#define POSIX_PORT_DATAGRAMS    ( POSIX_PORT_SENDERS * POSIX_PORT_ROUNDS )
#define POSIX_PORT_BYTES       100

static std::atomic<int> posix_port_bind_refusals( 0 );

static void posix_port_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) level;
    (void) length;

    if ( strstr( message, "failed to bind socket" ) != NULL && strstr( message, "EADDRINUSE" ) != NULL )
    {
        posix_port_bind_refusals++;
    }
}

// a free port for an explicit bind, from below the ephemeral range
// (reserved_port.h): a port 0 bind released before the server binds it could
// go to a case running in parallel in the gap, and the server's refusal would
// then be counted as the refusal under test
static uint16_t posix_port_free( int slot )
{
    const uint16_t port = rocketnet_test_reserved_port( slot );
    posix_check( port != 0 );
    return port;
}

static void * posix_port_server_create( int kind, uint16_t port )
{
    rocketnet_address_t address;
    char text[64];
    snprintf( text, sizeof( text ), "127.0.0.1:%d", (int) port );
    posix_check( rocketnet_address_parse( &address, text ) );

    if ( kind == POSIX_NATIVE_GSO )
    {
        struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
        if ( gso )
        {
#if ROCKETNET_DEV
            posix_check( rocketnet_server_gso_num_queues( gso ) == 2 );
#endif // #if ROCKETNET_DEV
        }

        return gso;
    }

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    if ( uring )
    {
        posix_check( rocketnet_server_uring_num_queues( uring ) == 2 );
    }

    return uring;
}

static void posix_port_server_destroy( int kind, void * server )
{
    if ( kind == POSIX_NATIVE_GSO )
    {
        rn_native_backend_stop_and_destroy( (struct rocketnet_server_gso_t *) server, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
    }
    else
    {
        rn_native_backend_stop_and_destroy( (struct rocketnet_server_uring_t *) server, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
    }
}

static int posix_port_server_drain( int kind, void * server )
{
    struct rocketnet_server_socket_process_packets_t * packets;

    if ( kind == POSIX_NATIVE_GSO )
    {
        rocketnet_server_gso_receive_packets( (struct rocketnet_server_gso_t *) server );
        packets = rocketnet_server_gso_process_packets( (struct rocketnet_server_gso_t *) server );
    }
    else
    {
        rocketnet_server_uring_receive_packets( (struct rocketnet_server_uring_t *) server );
        packets = rocketnet_server_uring_process_packets( (struct rocketnet_server_uring_t *) server );
    }

    for ( int i = 0; i < packets->num_packets; i++ )
    {
        posix_check( packets->packet_bytes[i] == POSIX_PORT_BYTES );
    }

    return packets->num_packets;
}

static int posix_port_socket_drain( int s )
{
    if ( s < 0 )
    {
        return 0;
    }

    int received = 0;
    uint8_t data[2048];
    while ( recv( s, data, sizeof( data ), MSG_DONTWAIT ) == POSIX_PORT_BYTES )
    {
        received++;
    }

    return received;
}

// sends POSIX_PORT_DATAGRAMS datagrams to the port from POSIX_PORT_SENDERS
// source ports, so a reuseport group's hash spreads them, and counts where
// they arrive: the server, a second server (or NULL), a holding socket (or -1)

static void posix_port_send_and_count( int kind, uint16_t port, void * server, void * other_server, int other_socket,
                                       int * at_server, int * at_other_server, int * at_other_socket )
{
    int senders[POSIX_PORT_SENDERS];

    for ( int i = 0; i < POSIX_PORT_SENDERS; i++ )
    {
        senders[i] = posix_open_raw_sender( 0 );
    }

    struct sockaddr_storage to;
    const socklen_t to_bytes = posix_sockaddr( 0, port, &to );
    uint8_t payload[POSIX_PORT_BYTES];
    memset( payload, 0x5A, sizeof( payload ) );

    *at_server = 0;
    *at_other_server = 0;
    *at_other_socket = 0;

    for ( int round = 0; round < POSIX_PORT_ROUNDS; round++ )
    {
        for ( int i = 0; i < POSIX_PORT_SENDERS; i++ )
        {
            posix_check( sendto( senders[i], payload, sizeof( payload ), 0, (struct sockaddr *) &to, to_bytes ) == (ssize_t) sizeof( payload ) );
        }

        // drain between rounds so no receive queue fills on loopback

        *at_server += posix_port_server_drain( kind, server );

        if ( other_server )
        {
            *at_other_server += posix_port_server_drain( kind, other_server );
        }

        *at_other_socket += posix_port_socket_drain( other_socket );
    }

    const double deadline = rocketnet_platform_time() + 5.0;
    while ( *at_server + *at_other_server + *at_other_socket < POSIX_PORT_DATAGRAMS && rocketnet_platform_time() < deadline )
    {
        *at_server += posix_port_server_drain( kind, server );

        if ( other_server )
        {
            *at_other_server += posix_port_server_drain( kind, other_server );
        }

        *at_other_socket += posix_port_socket_drain( other_socket );
        rocketnet_platform_sleep( 0.001 );
    }

    for ( int i = 0; i < POSIX_PORT_SENDERS; i++ )
    {
        close( senders[i] );
    }
}

static void posix_port_refused( int kind )
{
    const char * name = kind == POSIX_NATIVE_GSO ? "gso" : "io_uring";

    rocketnet_log_function( posix_port_log, NULL );

    // the server's own queues: two queues bind an explicit free port, and
    // every datagram sent to it arrives at that server

    const uint16_t port = posix_port_free( kind == POSIX_NATIVE_GSO ? ROCKETNET_TEST_PORT_GSO_EXPLICIT : ROCKETNET_TEST_PORT_URING_EXPLICIT );
    void * server = posix_port_server_create( kind, port );
    posix_check( server != NULL );

    int at_server = 0, at_other_server = 0, at_other_socket = 0;
    posix_port_send_and_count( kind, port, server, NULL, -1, &at_server, &at_other_server, &at_other_socket );
    printf( "  %s: 2 queues bound explicit port %d, %d/%d datagrams arrived\n", name, (int) port, at_server, POSIX_PORT_DATAGRAMS );
    fflush( stdout );
    posix_check( at_server == POSIX_PORT_DATAGRAMS );

    // a second server instance on the same port

    const int refusals_before = posix_port_bind_refusals.load();
    void * second = posix_port_server_create( kind, port );
    if ( second != NULL )
    {
        posix_port_send_and_count( kind, port, server, second, -1, &at_server, &at_other_server, &at_other_socket );
        printf( "  %s: a second server instance on port %d was created: of %d datagrams the first server read %d, the second %d\n",
                name, (int) port, POSIX_PORT_DATAGRAMS, at_server, at_other_server );
        fflush( stdout );
        posix_port_server_destroy( kind, second );
    }

    posix_check( second == NULL );
    posix_check( posix_port_bind_refusals.load() == refusals_before + 1 );

    // the first server keeps every datagram

    posix_port_send_and_count( kind, port, server, NULL, -1, &at_server, &at_other_server, &at_other_socket );
    posix_check( at_server == POSIX_PORT_DATAGRAMS );
    printf( "  %s: a second server instance on port %d refused (EADDRINUSE logged), the first still read %d/%d\n",
            name, (int) port, at_server, POSIX_PORT_DATAGRAMS );
    fflush( stdout );
    posix_port_server_destroy( kind, server );

    // a plain socket with SO_REUSEPORT holds the port

    const uint16_t held_port = posix_port_free( kind == POSIX_NATIVE_GSO ? ROCKETNET_TEST_PORT_GSO_HELD : ROCKETNET_TEST_PORT_URING_HELD );
    int holder = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( holder >= 0 );

    int one = 1;
    posix_check( setsockopt( holder, SOL_SOCKET, SO_REUSEPORT, &one, sizeof( one ) ) == 0 );

    struct sockaddr_storage held;
    const socklen_t held_bytes = posix_sockaddr( 0, held_port, &held );
    posix_check( bind( holder, (struct sockaddr *) &held, held_bytes ) == 0 );

    const int refusals_before_holder = posix_port_bind_refusals.load();
    void * joined = posix_port_server_create( kind, held_port );
    if ( joined != NULL )
    {
        posix_port_send_and_count( kind, held_port, joined, NULL, holder, &at_server, &at_other_server, &at_other_socket );
        printf( "  %s: a server on port %d held by an SO_REUSEPORT socket was created: of %d datagrams the server read %d, the holding socket %d\n",
                name, (int) held_port, POSIX_PORT_DATAGRAMS, at_server, at_other_socket );
        fflush( stdout );
        posix_port_server_destroy( kind, joined );
    }

    posix_check( joined == NULL );
    posix_check( posix_port_bind_refusals.load() == refusals_before_holder + 1 );
    printf( "  %s: a server on port %d held by an SO_REUSEPORT socket refused (EADDRINUSE logged)\n", name, (int) held_port );
    fflush( stdout );
    close( holder );

    rocketnet_log_function( NULL, NULL );
}

void rocketnet_test_linux_gso_refuses_explicit_port_in_use()
{
    posix_port_refused( POSIX_NATIVE_GSO );
}

void rocketnet_test_linux_uring_refuses_explicit_port_in_use()
{
    if ( !rocketnet_server_uring_available() )
    {
        printf( "  io_uring not offered by this kernel (built without liburing or refused by the kernel): the case has no cell here\n" );
        return;
    }

    posix_port_refused( POSIX_NATIVE_URING );
}

// ---------------------------------------------------
// every socket a gso or io_uring server opens is close-on-exec, so a child
// process never holds a socket of the reuseport group, and has both
// don't-fragment options the platform socket gets
// (rocketnet_platform_socket_apply_dont_fragment): a dual-stack IPv6 socket
// carries the IPv4 option too, for its v4-mapped traffic

#define POSIX_HYGIENE_MAX_FDS 1024

static bool posix_hygiene_udp_socket( int fd )
{
    struct stat info;
    if ( fstat( fd, &info ) != 0 || !S_ISSOCK( info.st_mode ) )
    {
        return false;
    }

    int type = 0;
    socklen_t type_bytes = sizeof( type );
    return getsockopt( fd, SOL_SOCKET, SO_TYPE, &type, &type_bytes ) == 0 && type == SOCK_DGRAM;
}

static void posix_native_socket_hygiene( int kind, int ipv6 )
{
    const char * name = kind == POSIX_NATIVE_GSO ? "gso" : "io_uring";

    bool before[POSIX_HYGIENE_MAX_FDS];
    for ( int fd = 0; fd < POSIX_HYGIENE_MAX_FDS; fd++ )
    {
        before[fd] = posix_hygiene_udp_socket( fd );
    }

    rocketnet_address_t address;
    posix_check( rocketnet_address_parse( &address, ipv6 ? "[::1]:0" : "127.0.0.1:0" ) );

    void * server;
    if ( kind == POSIX_NATIVE_GSO )
    {
        server = rocketnet_server_gso_create( NULL, &address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
    }
    else
    {
        server = rocketnet_server_uring_create( NULL, &address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    }

    posix_check( server != NULL );

    int checked = 0;
    for ( int fd = 0; fd < POSIX_HYGIENE_MAX_FDS; fd++ )
    {
        if ( before[fd] || !posix_hygiene_udp_socket( fd ) )
        {
            continue;
        }

        const int flags = fcntl( fd, F_GETFD );
        posix_check( flags >= 0 && ( flags & FD_CLOEXEC ) != 0 );

        int pmtud = -1;
        socklen_t pmtud_bytes = sizeof( pmtud );
        posix_check( getsockopt( fd, IPPROTO_IP, IP_MTU_DISCOVER, &pmtud, &pmtud_bytes ) == 0 );
        posix_check( pmtud == IP_PMTUDISC_PROBE );

        if ( ipv6 )
        {
            int pmtud6 = -1;
            socklen_t pmtud6_bytes = sizeof( pmtud6 );
            posix_check( getsockopt( fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, &pmtud6, &pmtud6_bytes ) == 0 );
            posix_check( pmtud6 == IPV6_PMTUDISC_PROBE );
        }

        checked++;
    }

    printf( "  %s ipv%d: %d server sockets close-on-exec with both don't-fragment options\n", name, ipv6 ? 6 : 4, checked );
    fflush( stdout );
    posix_check( checked == 2 );

    posix_port_server_destroy( kind, server );
}

void rocketnet_test_linux_gso_socket_hygiene()
{
    posix_native_socket_hygiene( POSIX_NATIVE_GSO, 0 );
    posix_native_socket_hygiene( POSIX_NATIVE_GSO, 1 );
}

void rocketnet_test_linux_uring_socket_hygiene()
{
    posix_native_socket_hygiene( POSIX_NATIVE_URING, 0 );
    posix_native_socket_hygiene( POSIX_NATIVE_URING, 1 );
}

// ---------------------------------------------------
// the xdp server cell. A veth pair at MTU 1500: the near end in this network
// namespace, where the server runs pinned to the xdp transport, and the far end
// in its own namespace, where the client and the raw sender run. Every
// refusal is the kernel filter's, so the counters are the XDP_KERNEL ones:
// runts and zero-length datagrams are too small, the storm dies on its epoch
// or its filter value, and the oversize datagram crosses the link as IP
// fragments: the first, which carries the UDP header to the server's port,
// the program drops counted in DROPPED_FIRST_FRAGMENT, and every other one
// passes to the kernel stack counted in PASSED_FRAGMENT, before any epoch or
// filter check; the kernel never reassembles the datagram without its first
// fragment. A fragmented datagram to another port passes whole to a kernel
// UDP socket bound on that port in this namespace, every fragment counted in
// PASSED_FRAGMENT. Root inside a
// virtme-ng guest only (TRANSPORTS.md has the vng line); anywhere else not in
// the suite (rocketnet_test_linux_xdp_weather_runs_here). Everything it makes is removed on every exit path.

#if ROCKETNET_XDP

#include "rocketnet_server_socket.h"
#include <fcntl.h>

// the xdp transport's staging entry with its queue and destination MAC named
// (sdk/rocketnet_server_socket_linux.cpp)
uint8_t * rocketnet_server_socket_start_packet_internal( struct rocketnet_server_socket_t * server_socket, uint64_t * packet_id, int queue, const rocketnet_address_t * to, const uint8_t * destination_mac );
#include <sched.h>
#include <sys/vfs.h>

#include "xdp_test_net.h"

// the pair's names and addresses are the case's own (tests/functional/xdp_test_net.h)
static struct rocketnet_xdp_test_net_t posix_xdp_net;

#define POSIX_XDP_PORT          40412
#define POSIX_XDP_OTHER_PORT    40413
#define POSIX_XDP_OTHER_BYTES   4000    // larger than the MTU: fragmented
#define POSIX_XDP_MTU           1500

static struct rocketnet_server_transport_t * posix_xdp_server = NULL;
static struct rocketnet_client_transport_t * posix_xdp_client = NULL;
static bool posix_xdp_made = false;

static void posix_xdp_teardown()
{
    if ( posix_xdp_client )
    {
        rn_native_client_transport_stop_and_destroy( posix_xdp_client );
        posix_xdp_client = NULL;
    }

    if ( posix_xdp_server )
    {
        rn_native_server_transport_stop_and_destroy( posix_xdp_server );
        posix_xdp_server = NULL;
    }

    if ( posix_xdp_made )
    {
        char command[256];
        snprintf( command, sizeof( command ), "ip netns del %s 2>/dev/null; ip link del %s 2>/dev/null", posix_xdp_net.netns, posix_xdp_net.near_name );
        if ( system( command ) != 0 )
        {
            // already gone
        }

        posix_xdp_made = false;
    }

    rocketnet_server_socket_forbid_commit();
}

static void posix_xdp_run( const char * command )
{
    const int result = system( command );
    if ( result != 0 )
    {
        printf( "command failed (%d): %s\n", result, command );
    }

    posix_check( result == 0 );
}

static bool posix_xdp_inside_virtme()
{
    FILE * file = fopen( "/proc/cmdline", "r" );
    if ( !file )
    {
        return false;
    }

    char line[4096];
    const bool read = fgets( line, sizeof( line ), file ) != NULL;

    fclose( file );

    return read && strstr( line, "virtme" ) != NULL;
}

// the far namespace's count of fragments its stack made: IPv4 FragCreates
// from /proc/net/snmp, IPv6 Ip6FragCreates from /proc/net/snmp6

static uint64_t posix_xdp_frag_creates( int ipv6 )
{
    char command[128];
    snprintf( command, sizeof( command ), "ip netns exec %s cat /proc/net/snmp%s", posix_xdp_net.netns, ipv6 ? "6" : "" );
    FILE * file = popen( command, "r" );
    posix_check( file != NULL );

    char line[4096];
    char names[4096] = "";
    uint64_t value = 0;
    bool found = false;
    while ( fgets( line, sizeof( line ), file ) )
    {
        if ( ipv6 )
        {
            char name[128];

            unsigned long long number = 0;
            if ( sscanf( line, "%127s %llu", name, &number ) == 2 && strcmp( name, "Ip6FragCreates" ) == 0 )
            {
                value = number;
                found = true;
            }
        }
        else if ( strncmp( line, "Ip: ", 4 ) == 0 )
        {
            if ( names[0] == '\0' )
            {
                snprintf( names, sizeof( names ), "%s", line );
                continue;
            }

            // the values line: the column FragCreates names in the header

            int column = -1;
            int index = 0;
            char * save = NULL;
            for ( char * token = strtok_r( names, " \n", &save ); token; token = strtok_r( NULL, " \n", &save ), index++ )
            {
                if ( strcmp( token, "FragCreates" ) == 0 )
                {
                    column = index;
                }
            }

            index = 0;
            save = NULL;
            for ( char * token = strtok_r( line, " \n", &save ); token; token = strtok_r( NULL, " \n", &save ), index++ )
            {
                if ( index == column )
                {
                    value = strtoull( token, NULL, 10 );
                    found = true;
                }
            }
        }
    }

    pclose( file );
    posix_check( found );

    return value;
}

struct posix_xdp_expect_t
{
    uint64_t too_small;
    uint64_t too_large;
    uint64_t wrong_epoch;
    uint64_t wrong_filter;
    uint64_t invalid_type;
    uint64_t fragment;
    uint64_t first_fragment;
};

static void posix_xdp_read( struct rocketnet_server_transport_t * server, struct posix_xdp_expect_t * out )
{
    const struct rocketnet_counters_t * counters = rocketnet_server_transport_counters( server );
    out->too_small = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_SMALL );
    out->too_large = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_LARGE );
    out->wrong_epoch = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_EPOCH );
    out->wrong_filter = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_FILTER );
    out->invalid_type = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_INVALID_TYPE );
    out->fragment = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_PASSED_FRAGMENT );
    out->first_fragment = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_FIRST_FRAGMENT );
}

static bool posix_xdp_equal( const struct posix_xdp_expect_t * a, const struct posix_xdp_expect_t * b )
{
    return a->too_small == b->too_small && a->too_large == b->too_large && a->wrong_epoch == b->wrong_epoch &&
           a->wrong_filter == b->wrong_filter && a->invalid_type == b->invalid_type && a->fragment == b->fragment &&
           a->first_fragment == b->first_fragment;
}

static void posix_xdp_print( const char * what, const struct posix_xdp_expect_t * now, const struct posix_xdp_expect_t * want )
{
    printf( "%s: too_small %llu/%llu too_large %llu/%llu wrong_epoch %llu/%llu wrong_filter %llu/%llu invalid_type %llu/%llu fragment %llu/%llu first_fragment %llu/%llu\n", what,
            (unsigned long long) now->too_small, (unsigned long long) want->too_small,
            (unsigned long long) now->too_large, (unsigned long long) want->too_large,
            (unsigned long long) now->wrong_epoch, (unsigned long long) want->wrong_epoch,
            (unsigned long long) now->wrong_filter, (unsigned long long) want->wrong_filter,
            (unsigned long long) now->invalid_type, (unsigned long long) want->invalid_type,
            (unsigned long long) now->fragment, (unsigned long long) want->fragment,
            (unsigned long long) now->first_fragment, (unsigned long long) want->first_fragment );
    fflush( stdout );
}

static void posix_xdp_add( struct posix_xdp_expect_t * to, const struct posix_xdp_expect_t * adds )
{
    to->too_small += adds->too_small;
    to->too_large += adds->too_large;
    to->wrong_epoch += adds->wrong_epoch;
    to->wrong_filter += adds->wrong_filter;
    to->invalid_type += adds->invalid_type;
    to->fragment += adds->fragment;
    to->first_fragment += adds->first_fragment;
}

// from -= takes; every field of takes is at most the same field of from

static void posix_xdp_sub( struct posix_xdp_expect_t * from, const struct posix_xdp_expect_t * takes )
{
    from->too_small -= takes->too_small;
    from->too_large -= takes->too_large;
    from->wrong_epoch -= takes->wrong_epoch;
    from->wrong_filter -= takes->wrong_filter;
    from->invalid_type -= takes->invalid_type;
    from->fragment -= takes->fragment;
    from->first_fragment -= takes->first_fragment;
}

static bool posix_xdp_fits( const struct posix_xdp_expect_t * a, const struct posix_xdp_expect_t * within )
{
    return a->too_small <= within->too_small && a->too_large <= within->too_large && a->wrong_epoch <= within->wrong_epoch &&
           a->wrong_filter <= within->wrong_filter && a->invalid_type <= within->invalid_type && a->fragment <= within->fragment &&
           a->first_fragment <= within->first_fragment;
}

static bool posix_xdp_over( const struct posix_xdp_expect_t * now, const struct posix_xdp_expect_t * want )
{
    return !posix_xdp_fits( now, want );
}

static uint64_t posix_xdp_total( const struct posix_xdp_expect_t * a )
{
    return a->too_small + a->too_large + a->wrong_epoch + a->wrong_filter + a->invalid_type + a->fragment + a->first_fragment;
}

// the far veth's transmit drops, read in the far namespace: a frame the far
// end cannot hand to the near end's ring is dropped in its transmit and
// counted in its tx_dropped, before the XDP program sees it. Measured in the
// virtme-ng guest (kernel 7.0, 2026-11-12): bursts of up to 20000 datagrams,
// with a 32 MiB send buffer and with threaded NAPI on the other CPU, lost
// none (the sender is held back instead), so this counter's exactness could
// not be measured: it has never moved. A loss it does not count fails the
// case as before; it counts the client's frames too, so it can over-permit a
// resend, and the class-by-class fill and the over-count check still hold.

static uint64_t posix_xdp_veth_drops()
{
    char command[1024];
    snprintf( command, sizeof( command ), "ip netns exec %s cat /sys/class/net/%s/statistics/tx_dropped", posix_xdp_net.netns, posix_xdp_net.far_name );
    FILE * file = popen( command, "r" );
    posix_check( file != NULL );

    unsigned long long value = 0;
    const bool read = fscanf( file, "%llu", &value ) == 1;

    pclose( file );
    posix_check( read );

    return (uint64_t) value;
}

// the kernel filter's verdict on one whole datagram, in the program's order

static void posix_xdp_classify( const uint8_t * data, int bytes, struct posix_xdp_expect_t * expect )
{
    if ( bytes < ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES )
    {
        expect->too_small++;
    }
    else if ( bytes > ROCKETNET_RECEIVE_CEILING )
    {
        expect->too_large++;
    }
    else if ( data[1] != ROCKETNET_FILTER_EPOCH_UNKEYED )
    {
        expect->wrong_epoch++;
    }
    else
    {
        expect->wrong_filter++;
    }
}

static void posix_xdp_update( struct rocketnet_server_transport_t * server, struct rocketnet_client_transport_t * client )
{
    rocketnet_client_transport_send_packets( client );
    rocketnet_client_transport_update( client, rocketnet_platform_time() );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    rocketnet_server_transport_send_packets( server );
}

void rocketnet_functional_require_xdp_case( const char * fixture );

static void posix_xdp_weather( int ipv6 )
{
    const char * case_name = ipv6 ? "test_xdp_transport_linux_receive_weather_ipv6" : "test_xdp_transport_linux_receive_weather_ipv4";

    atexit( posix_xdp_teardown );

    struct statfs bpffs;
    if ( statfs( "/sys/fs/bpf", &bpffs ) != 0 || (uint64_t) bpffs.f_type != (uint64_t) 0xcafe4a11 )
    {
        posix_xdp_run( "mount -t bpf bpf /sys/fs/bpf" );
    }

    char reason[512];
    if ( !rocketnet_xdp_test_net_take( case_name, &posix_xdp_net, reason, sizeof( reason ) ) )
    {
        printf( "%s\n", reason );
        fflush( stdout );
        const bool test_network_taken = false;
        posix_check( test_network_taken );
    }

    const struct rocketnet_xdp_test_net_t & net = posix_xdp_net;
    rocketnet_functional_require_xdp_case( net.netns );

    char command[1024];
    snprintf( command, sizeof( command ), "ip netns del %s 2>/dev/null; ip link del %s 2>/dev/null", net.netns, net.near_name );
    if ( system( command ) != 0 )
    {
        // nothing left from an earlier run
    }

    posix_xdp_made = true;
    snprintf( command, sizeof( command ), "ip netns add %s", net.netns );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "ip link add %s mtu 1500 type veth peer name %s mtu 1500", net.near_name, net.far_name );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "ip link set %s netns %s", net.far_name, net.netns );
    posix_xdp_run( command );

    if ( ipv6 )
    {
        snprintf( command, sizeof( command ), "sysctl -qw net.ipv6.conf.%s.addr_gen_mode=1", net.near_name );
        posix_xdp_run( command );
        snprintf( command, sizeof( command ), "ip netns exec %s sysctl -qw net.ipv6.conf.%s.addr_gen_mode=1", net.netns, net.far_name );
        posix_xdp_run( command );
        snprintf( command, sizeof( command ), "ip addr add %s/64 dev %s nodad", net.near6, net.near_name );
        posix_xdp_run( command );
        snprintf( command, sizeof( command ), "ip -n %s addr add %s/64 dev %s nodad", net.netns, net.far6, net.far_name );
        posix_xdp_run( command );
    }
    else
    {
        snprintf( command, sizeof( command ), "ip addr add %s/24 dev %s", net.near4, net.near_name );
        posix_xdp_run( command );
        snprintf( command, sizeof( command ), "ip -n %s addr add %s/24 dev %s", net.netns, net.far4, net.far_name );
        posix_xdp_run( command );
    }

    snprintf( command, sizeof( command ), "ip link set %s up", net.near_name );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "echo 2 > /sys/class/net/%s/napi_defer_hard_irqs", net.near_name );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "echo 200000 > /sys/class/net/%s/gro_flush_timeout", net.near_name );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "ip -n %s link set lo up", net.netns );
    posix_xdp_run( command );
    snprintf( command, sizeof( command ), "ip -n %s link set %s up", net.netns, net.far_name );
    posix_xdp_run( command );

    const char * server_host = ipv6 ? net.near6 : net.near4;
    char server_address[128];
    snprintf( server_address, sizeof( server_address ), ipv6 ? "[%s]:%d" : "%s:%d", server_host, POSIX_XDP_PORT );

    // the server: pinned to xdp, one queue, on the near end

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    server_config.num_xdp_threads = 1;
    server_config.num_os_cpus = 1;
    snprintf( server_config.transport, sizeof( server_config.transport ), "xdp" );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, server_address, &server_config );
    posix_xdp_server = server;
    if ( !server || strcmp( rocketnet_server_transport_io_name( server ), "xdp" ) != 0 )
    {
        printf( "%s: the server did not start on the xdp transport (%s)\n", case_name, server ? rocketnet_server_transport_io_name( server ) : "create refused" );
    }

    posix_check( server != NULL );
    posix_check( strcmp( rocketnet_server_transport_io_name( server ), "xdp" ) == 0 );

    // a kernel UDP socket on another port of the near end, in this
    // namespace: the fragmented datagram to it must arrive whole

    const int other_receiver = socket( ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    posix_check( other_receiver >= 0 );
    {
        struct sockaddr_storage bind_to;
        memset( &bind_to, 0, sizeof( bind_to ) );

        socklen_t bind_bytes;

        if ( ipv6 )
        {
            struct sockaddr_in6 * address = (struct sockaddr_in6 *) &bind_to;
            address->sin6_family = AF_INET6;
            address->sin6_port = htons( POSIX_XDP_OTHER_PORT );
            posix_check( inet_pton( AF_INET6, server_host, &address->sin6_addr ) == 1 );
            bind_bytes = sizeof( struct sockaddr_in6 );
        }
        else
        {
            struct sockaddr_in * address = (struct sockaddr_in *) &bind_to;
            address->sin_family = AF_INET;
            address->sin_port = htons( POSIX_XDP_OTHER_PORT );
            posix_check( inet_pton( AF_INET, server_host, &address->sin_addr ) == 1 );
            bind_bytes = sizeof( struct sockaddr_in );
        }

        posix_check( bind( other_receiver, (struct sockaddr *) &bind_to, bind_bytes ) == 0 );
        posix_check( fcntl( other_receiver, F_SETFL, fcntl( other_receiver, F_GETFL ) | O_NONBLOCK ) == 0 );
    }

    // the client and the raw sender: their sockets opened in the far
    // namespace

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];

    posix_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(),
                                                     rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, 1000.0 ),
                                                     token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "portable" );

    const int self_ns = open( "/proc/self/ns/net", O_RDONLY );
    const int far_ns = open( posix_xdp_net.netns_path, O_RDONLY );
    posix_check( self_ns >= 0 && far_ns >= 0 );
    posix_check( setns( far_ns, CLONE_NEWNET ) == 0 );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
    const int sender = posix_open_raw_sender( ipv6 );

    posix_check( setns( self_ns, CLONE_NEWNET ) == 0 );
    close( self_ns );
    close( far_ns );
    posix_xdp_client = client;
    posix_check( client != NULL );

    const double connect_deadline = rocketnet_platform_time() + 10.0;
    while ( rocketnet_platform_time() < connect_deadline )
    {
        posix_xdp_update( server, client );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    posix_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    posix_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    const int client_index = rocketnet_client_transport_client_index( client );
    posix_check( client_index >= 0 );

    struct sockaddr_storage to;
    memset( &to, 0, sizeof( to ) );

    socklen_t to_bytes;

    if ( ipv6 )
    {
        struct sockaddr_in6 * address = (struct sockaddr_in6 *) &to;
        address->sin6_family = AF_INET6;
        address->sin6_port = htons( POSIX_XDP_PORT );
        posix_check( inet_pton( AF_INET6, server_host, &address->sin6_addr ) == 1 );
        to_bytes = sizeof( struct sockaddr_in6 );
    }
    else
    {
        struct sockaddr_in * address = (struct sockaddr_in *) &to;
        address->sin_family = AF_INET;
        address->sin_port = htons( POSIX_XDP_PORT );
        posix_check( inet_pton( AF_INET, server_host, &address->sin_addr ) == 1 );
        to_bytes = sizeof( struct sockaddr_in );
    }

    struct sockaddr_storage to_other = to;

    if ( ipv6 )
    {
        ( (struct sockaddr_in6 *) &to_other )->sin6_port = htons( POSIX_XDP_OTHER_PORT );
    }
    else
    {
        ( (struct sockaddr_in *) &to_other )->sin_port = htons( POSIX_XDP_OTHER_PORT );
    }

    // the largest datagram this link carries whole, and the fragments the
    // oversize datagram makes: the IP payload (UDP header and data) in
    // pieces of the largest multiple of 8 that fits after the IP header
    // (and, for IPv6, the 8-byte fragment header)

    const int max_whole = POSIX_XDP_MTU - ( ipv6 ? 40 : 20 ) - 8;
    const int piece = ( ( POSIX_XDP_MTU - ( ipv6 ? 40 + 8 : 20 ) ) / 8 ) * 8;
    const int oversize = 65507;
    const uint64_t expect_fragments = (uint64_t) ( ( oversize + 8 + piece - 1 ) / piece );
    const uint64_t expect_other_fragments = (uint64_t) ( ( POSIX_XDP_OTHER_BYTES + 8 + piece - 1 ) / piece );
    posix_check( expect_other_fragments > 1 );

    struct posix_xdp_expect_t expect;
    posix_xdp_read( server, &expect );

    const struct posix_xdp_expect_t start = expect;

    static uint8_t buffer[65507];
    uint64_t random_state = UINT64_C( 0x9e3779b97f4a7c15 ) ^ (uint64_t) ( ipv6 * 2 + 1 ) ^ UINT64_C( 0x5844 );
    int garbage_sent = 0;
    int valid_sent = 0;
    int valid_seen = 0;
    uint64_t frag_creates = 0;
    uint64_t other_frag_creates = 0;
    static uint8_t other_sent[POSIX_XDP_OTHER_BYTES];
    static uint8_t other_received[POSIX_XDP_OTHER_BYTES + 1];
    int other_received_bytes = -1;
    bool other_in_flight = false;

    // The veth does not promise delivery either: a frame the far end cannot
    // hand to the near end's ring is dropped before the XDP program sees it,
    // and the counts here are exact, so a loss cannot be waited out. The
    // weather form (posix_weather_cell): the storm goes in chunks of
    // POSIX_WEATHER_CHUNK, each kept until its datagrams are counted; what a
    // chunk is still short of after POSIX_WEATHER_CHUNK_WAIT seconds is sent
    // again from the chunk's own datagrams, class by class, at most
    // POSIX_WEATHER_RESENDS times, each resend printed, and the valid payload
    // the same way. Here the XDP program is the library's, so a resend must
    // not hide a count the library lost: it is permitted only when the far
    // veth's own transmit-drop counter (posix_xdp_veth_drops) rose by at least
    // the frames missing since the case began, less what earlier resends used.
    // A count above what was sent fails by name, and a deficit that is not
    // whole datagrams of the chunk (a lost fragment of a fragmented datagram)
    // fails by name too.

    static uint8_t chunk_data[POSIX_WEATHER_CHUNK][65507];
    int chunk_bytes[POSIX_WEATHER_CHUNK];
    const struct sockaddr_storage * chunk_to[POSIX_WEATHER_CHUNK];
    bool chunk_fragmented[POSIX_WEATHER_CHUNK];
    struct posix_xdp_expect_t chunk_class[POSIX_WEATHER_CHUNK];
    int chunk_count = 0;
    int resends = 0;
    int round = 0;
    const uint64_t veth_drops_start = posix_xdp_veth_drops();
    uint64_t veth_drops_used = 0;

    // one update; every valid payload that arrived is checked and counted, and
    // the other port's socket is read once its datagram is in flight

    auto pump = [&]()
    {
        posix_xdp_update( server, client );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client = -1;
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client, &payload_bytes );
            posix_check( payload_client == client_index );
            posix_check( valid_seen < valid_sent );
            posix_check( posix_valid_matches( valid_seen, payload, payload_bytes ) );
            valid_seen++;
        }

        if ( other_in_flight && other_received_bytes < 0 )
        {
            const ssize_t got = recv( other_receiver, other_received, sizeof( other_received ), 0 );
            if ( got >= 0 )
            {
                other_received_bytes = (int) got;
            }
        }
    };

    auto send_valid = [&]( int index )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_client_transport_start_packet( client, POSIX_WEATHER_VALID_BYTES, &context );
        posix_check( frame != NULL );
        posix_valid_payload( index, frame );
        posix_check( rocketnet_client_transport_finish_packet( client, &context, POSIX_WEATHER_VALID_BYTES ) > 0 );
        rocketnet_client_transport_send_packets( client );
    };

    auto send_kept = [&]( int i )
    {
        // a datagram above the veth MTU leaves with dont-fragment lifted, for
        // that send only
        if ( chunk_fragmented[i] )
        {
            posix_set_dont_fragment( sender, ipv6, 0 );
        }
        posix_send_datagram( sender, chunk_to[i], to_bytes, chunk_data[i], chunk_bytes[i], NULL );
        if ( chunk_fragmented[i] )
        {
            posix_set_dont_fragment( sender, ipv6, 1 );
        }
    };

    // send a datagram and keep it in the chunk; what it adds to the kernel
    // filter's counters goes into expect

    auto send_and_keep = [&]( const uint8_t * data, int bytes, const struct sockaddr_storage * where, bool fragmented,
                              const struct posix_xdp_expect_t * adds )
    {
        posix_check( chunk_count < POSIX_WEATHER_CHUNK );
        const int i = chunk_count++;
        memcpy( chunk_data[i], data, (size_t) bytes );
        chunk_bytes[i] = bytes;
        chunk_to[i] = where;
        chunk_fragmented[i] = fragmented;
        chunk_class[i] = *adds;
        send_kept( i );
        posix_xdp_add( &expect, adds );
    };

    // wait until the counters reach expect (and, with all_valid, every valid
    // payload has arrived; and the other port's datagram, once sent); resend
    // what is missing when the far veth counted its loss, bounded; then forget
    // the chunk

    auto settle = [&]( bool all_valid )
    {
        for ( int attempt = 0;; attempt++ )
        {
            const double deadline = rocketnet_platform_time() + POSIX_WEATHER_CHUNK_WAIT;
            struct posix_xdp_expect_t now;
            for ( ;; )
            {
                pump();
                posix_xdp_read( server, &now );

                if ( posix_xdp_over( &now, &expect ) )
                {
                    char what[96];
                    snprintf( what, sizeof( what ), "%s: round %d counted more than was sent", case_name, round );
                    posix_xdp_print( what, &now, &expect );
                    posix_check( !posix_xdp_over( &now, &expect ) );
                }

                if ( posix_xdp_equal( &now, &expect ) && ( !all_valid || valid_seen == valid_sent ) && ( !other_in_flight || other_received_bytes >= 0 ) )
                {
                    chunk_count = 0;
                    return;
                }

                if ( rocketnet_platform_time() >= deadline )
                {
                    break;
                }

                rocketnet_platform_sleep( 0.001 );
            }

            char what[128];
            snprintf( what, sizeof( what ), "%s: round %d still short (valid %d/%d, other port %d bytes)", case_name, round, valid_seen, valid_sent,
                      other_received_bytes );
            posix_xdp_print( what, &now, &expect );

            // the frames missing, and the far veth's word on them

            struct posix_xdp_expect_t deficit = expect;
            posix_xdp_sub( &deficit, &now );
            const int valid_missing = all_valid ? valid_sent - valid_seen : 0;
            const uint64_t missing = posix_xdp_total( &deficit ) + (uint64_t) valid_missing;
            if ( missing == 0 )
            {
                // every frame reached the filter and was counted: what is
                // missing is the other port's datagram, lost after the filter
                // passed its fragments (the near stack's reassembly), which no
                // resend from here can fill without counting its fragments twice
                printf( "%s: round %d: every frame was counted at the filter, but the other port's socket has not read its datagram: lost after the filter, in the near stack's reassembly, not on the veth\n",
                        case_name, round );
                fflush( stdout );
            }
            posix_check( missing > 0 );

            const uint64_t veth_now = posix_xdp_veth_drops();
            const uint64_t drops = veth_now >= veth_drops_start ? veth_now - veth_drops_start : 0;
            const uint64_t unused = drops >= veth_drops_used ? drops - veth_drops_used : 0;
            if ( unused < missing )
            {
                printf( "%s: round %d: %llu frames missing at the deadline, and the far veth counted %llu transmit drops since the case began (%llu used by earlier resends): the loss is not the veth's\n",
                        case_name, round, (unsigned long long) missing, (unsigned long long) drops, (unsigned long long) veth_drops_used );
                fflush( stdout );
            }
            posix_check( unused >= missing );

            if ( attempt >= POSIX_WEATHER_RESENDS )
            {
                printf( "%s: round %d: %llu frames still missing after %d resends (far veth transmit drops %llu since the case began)\n", case_name, round,
                        (unsigned long long) missing, POSIX_WEATHER_RESENDS, (unsigned long long) drops );
                fflush( stdout );
            }
            posix_check( attempt < POSIX_WEATHER_RESENDS );
            veth_drops_used += missing;
            resends++;

            // the deficit, class by class, filled from the chunk's own
            // datagrams: one is sent again only when everything it adds fits
            // what is still missing

            int resent = 0;
            for ( int i = chunk_count - 1; i >= 0; i-- )
            {
                const struct posix_xdp_expect_t * c = &chunk_class[i];
                if ( posix_xdp_total( c ) > 0 && posix_xdp_fits( c, &deficit ) )
                {
                    send_kept( i );
                    posix_xdp_sub( &deficit, c );
                    resent++;
                }
            }

            if ( posix_xdp_total( &deficit ) != 0 )
            {
                struct posix_xdp_expect_t nothing;
                memset( &nothing, 0, sizeof( nothing ) );
                posix_xdp_print( "the deficit left (left/0) is not whole datagrams of the chunk", &deficit, &nothing );
            }
            posix_check( posix_xdp_total( &deficit ) == 0 );

            int valid_resent = 0;
            if ( all_valid )
            {
                for ( int index = valid_seen; index < valid_sent; index++ )
                {
                    send_valid( index );
                    valid_resent++;
                }
            }

            printf( "%s: round %d resend %d of %d: %llu frames missing, the far veth counted %llu transmit drops: %d storm datagrams and %d valid payloads sent again\n",
                    case_name, round, attempt + 1, POSIX_WEATHER_RESENDS, (unsigned long long) missing, (unsigned long long) drops, resent, valid_resent );
            fflush( stdout );
        }
    };


    for ( round = 0; round < POSIX_WEATHER_ROUNDS; round++ )
    {
        // the valid traffic for this round leaves first, through the
        // transport, so its datagram is in flight while the weather lands

        send_valid( valid_sent );
        valid_sent++;

        if ( round == 0 )
        {
            // the oversize datagram to the server's port: its first
            // fragment drops counted DROPPED_FIRST_FRAGMENT, the other N-1
            // pass counted PASSED_FRAGMENT, and nothing reaches the server

            for ( int i = 0; i < oversize; i++ )
            {
                buffer[i] = (uint8_t) ( 0x11 + i );
            }

            struct posix_xdp_expect_t adds;
            memset( &adds, 0, sizeof( adds ) );
            adds.first_fragment = 1;
            adds.fragment = expect_fragments - 1;

            const uint64_t creates_before = posix_xdp_frag_creates( ipv6 );
            send_and_keep( buffer, oversize, &to, true, &adds );
            frag_creates = posix_xdp_frag_creates( ipv6 ) - creates_before;

            // a fragmented datagram to another port: every fragment passes
            // counted PASSED_FRAGMENT, none is dropped, and the kernel
            // reassembles it for the socket bound there

            for ( int i = 0; i < POSIX_XDP_OTHER_BYTES; i++ )
            {
                other_sent[i] = (uint8_t) ( 0xa5 ^ ( i * 7 ) ^ ( i >> 8 ) );
            }

            memset( &adds, 0, sizeof( adds ) );
            adds.fragment = expect_other_fragments;

            const uint64_t other_creates_before = posix_xdp_frag_creates( ipv6 );
            send_and_keep( other_sent, POSIX_XDP_OTHER_BYTES, &to_other, true, &adds );
            other_frag_creates = posix_xdp_frag_creates( ipv6 ) - other_creates_before;
            other_in_flight = true;

            memset( &adds, 0, sizeof( adds ) );
            adds.too_small = 1;
            buffer[0] = 0x40;
            send_and_keep( buffer, 1, &to, false, &adds );
            send_and_keep( buffer, ROCKETNET_PREFILTER_BYTES - 1, &to, false, &adds );
            settle( false );
        }

        // the seeded storm, a zero-length datagram between every few

        const int garbage_this_round = POSIX_WEATHER_GARBAGE / POSIX_WEATHER_ROUNDS;
        for ( int g = 0; g < garbage_this_round; g++ )
        {
            if ( g % ( garbage_this_round / POSIX_WEATHER_ZEROS ) == 0 )
            {
                if ( chunk_count == POSIX_WEATHER_CHUNK )
                {
                    settle( false );
                }

                struct posix_xdp_expect_t adds;
                memset( &adds, 0, sizeof( adds ) );
                adds.too_small = 1;
                send_and_keep( buffer, 0, &to, false, &adds );
            }

            const int bytes = (int) ( posix_next_random( &random_state ) % (uint64_t) max_whole ) + 1;
            for ( int i = 0; i < bytes; i++ )
            {
                buffer[i] = (uint8_t) posix_next_random( &random_state );
            }

            if ( chunk_count == POSIX_WEATHER_CHUNK )
            {
                settle( false );
            }

            struct posix_xdp_expect_t adds;
            memset( &adds, 0, sizeof( adds ) );
            posix_xdp_classify( buffer, bytes, &adds );
            send_and_keep( buffer, bytes, &to, false, &adds );
            garbage_sent++;
        }

        settle( true );

        posix_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
        posix_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );
    }

    if ( resends > 0 )
    {
        printf( "  %d resends: the far veth dropped frames this run\n", resends );
        fflush( stdout );
    }

    // a few quiet updates: nothing more moves, nothing more arrives

    for ( int i = 0; i < 10; i++ )
    {
        posix_xdp_update( server, client );
        posix_check( rocketnet_server_transport_num_payloads( server ) == 0 );
        rocketnet_platform_sleep( 0.001 );
    }

    struct posix_xdp_expect_t final_counts;
    posix_xdp_read( server, &final_counts );
    if ( !posix_xdp_equal( &final_counts, &expect ) )
    {
        posix_xdp_print( "final", &final_counts, &expect );
    }

    posix_check( posix_xdp_equal( &final_counts, &expect ) );

    // the receive ceiling is the send budget, 1452 bytes for both families
    // (c613a6a8): IPv4 garbage runs to a whole 1472-byte datagram, so its
    // sizes above the ceiling count too_large; IPv6 garbage stops at it

    if ( max_whole > ROCKETNET_RECEIVE_CEILING )
    {
        posix_check( final_counts.too_large > start.too_large );
    }
    else
    {
        posix_check( final_counts.too_large == start.too_large );
    }

    posix_check( final_counts.invalid_type == start.invalid_type );

    if ( frag_creates != expect_fragments )
    {
        printf( "%s: the far stack made %llu fragments, the case expects %llu\n", case_name, (unsigned long long) frag_creates, (unsigned long long) expect_fragments );
    }

    posix_check( frag_creates == expect_fragments );

    if ( other_frag_creates != expect_other_fragments )
    {
        printf( "%s: the far stack made %llu fragments to the other port, the case expects %llu\n", case_name, (unsigned long long) other_frag_creates, (unsigned long long) expect_other_fragments );
    }

    posix_check( other_frag_creates == expect_other_fragments );
    posix_check( final_counts.first_fragment - start.first_fragment == 1 );
    posix_check( final_counts.fragment - start.fragment == ( expect_fragments - 1 ) + expect_other_fragments );

    if ( other_received_bytes != POSIX_XDP_OTHER_BYTES )
    {
        printf( "%s: the other port's socket read %d bytes, want %d\n", case_name, other_received_bytes, POSIX_XDP_OTHER_BYTES );
    }

    posix_check( other_received_bytes == POSIX_XDP_OTHER_BYTES );
    posix_check( memcmp( other_received, other_sent, POSIX_XDP_OTHER_BYTES ) == 0 );
    {
        // exactly one datagram reached the other port

        const ssize_t more = recv( other_receiver, other_received, sizeof( other_received ), 0 );
        posix_check( more < 0 );
    }
    posix_check( garbage_sent == POSIX_WEATHER_GARBAGE );
    posix_check( valid_seen == POSIX_WEATHER_ROUNDS );

    // a send the xdp frame codec refuses to build (a destination of the
    // family this server does not serve) is dropped and counted in the
    // queue's send_refused_build (sdk/rocketnet_server_socket_linux.cpp), and
    // the transport's SEND_FAILED reads it through the xdp send_failures
    // operation: it moves by exactly that one datagram

    uint64_t xdp_send_failed = 0;

    {
        struct rocketnet_server_socket_t * xdp = (struct rocketnet_server_socket_t *) rocketnet_server_transport_io_name_for_testing( server );
        posix_check( xdp != NULL );

        const uint64_t failed_before = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_SEND_FAILED];
        rocketnet_address_t other_family;
        char other_family_text[64];
        snprintf( other_family_text, sizeof( other_family_text ), ipv6 ? "%s:%d" : "[%s]:%d", ipv6 ? posix_xdp_net.far4 : posix_xdp_net.far6, POSIX_XDP_PORT );
        posix_check( rocketnet_address_parse( &other_family, other_family_text ) );

        static const uint8_t other_mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
        uint8_t * frame = rocketnet_server_socket_start_packet_internal( xdp, NULL, 0, &other_family, other_mac );
        posix_check( frame != NULL );
        memset( frame + ROCKETNET_FRAME_WIRE_OFFSET, 0x77, 64 );
        rocketnet_server_socket_finish_packet( xdp, 0, frame, 64 );
        rocketnet_server_socket_send_packets( xdp );

        // send_packets hands the staged frame to the xdp worker only when it
        // takes the queue's send_mutex and finds a spare buffer; otherwise the
        // frame stays staged and the next call hands it over. Call it again
        // while waiting, as a server's every tick does: a frame that is
        // never handed over still leaves SEND_FAILED at 0, and the case red

        const double deadline = rocketnet_platform_time() + 5.0;
        while ( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_SEND_FAILED] == failed_before && rocketnet_platform_time() < deadline )
        {
            rocketnet_platform_sleep( 0.001 );
            rocketnet_server_socket_send_packets( xdp );
        }

        xdp_send_failed = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_SEND_FAILED] - failed_before;
        if ( xdp_send_failed != 1 )
        {
            printf( "%s: a refused xdp send moved SEND_FAILED by %llu, want 1\n", case_name, (unsigned long long) xdp_send_failed );
        }

        posix_check( xdp_send_failed == 1 );
    }

    printf( "  server-cell %s server=xdp client=portable: veth mtu %d, oversize %d bytes to our port as N=%llu fragments (far stack made %llu): first_fragment +%llu; %d bytes to port %d as %llu fragments (far stack made %llu), delivered whole %d bytes byte-exact; fragment +%llu (want N-1+%llu = %llu) too_small +%llu too_large +%llu wrong_epoch +%llu wrong_filter +%llu invalid_type +%llu valid %d/%d connected, refused send SEND_FAILED +%llu\n",
            ipv6 ? "ipv6" : "ipv4", POSIX_XDP_MTU, oversize, (unsigned long long) expect_fragments, (unsigned long long) frag_creates,
            (unsigned long long) ( final_counts.first_fragment - start.first_fragment ),
            POSIX_XDP_OTHER_BYTES, POSIX_XDP_OTHER_PORT, (unsigned long long) expect_other_fragments, (unsigned long long) other_frag_creates,
            other_received_bytes,
            (unsigned long long) ( final_counts.fragment - start.fragment ),
            (unsigned long long) expect_other_fragments, (unsigned long long) ( expect_fragments - 1 + expect_other_fragments ),
            (unsigned long long) ( final_counts.too_small - start.too_small ),
            (unsigned long long) ( final_counts.too_large - start.too_large ),
            (unsigned long long) ( final_counts.wrong_epoch - start.wrong_epoch ),
            (unsigned long long) ( final_counts.wrong_filter - start.wrong_filter ),
            (unsigned long long) ( final_counts.invalid_type - start.invalid_type ), valid_seen, POSIX_WEATHER_ROUNDS,
            (unsigned long long) xdp_send_failed );
    fflush( stdout );

    close( sender );
    close( other_receiver );
    posix_xdp_teardown();
}

// the cases make a namespace and a veth pair and attach XDP, so they run
// only as root inside a virtme-ng guest

bool rocketnet_test_linux_xdp_weather_runs_here()
{
    return geteuid() == 0 && posix_xdp_inside_virtme();
}

void rocketnet_test_linux_xdp_receive_weather_ipv4()
{
    posix_xdp_weather( 0 );
}

void rocketnet_test_linux_xdp_receive_weather_ipv6()
{
    posix_xdp_weather( 1 );
}

#endif // #if ROCKETNET_XDP

#endif // #if defined(__linux__)

#endif // #if ROCKETNET_DEV && ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
