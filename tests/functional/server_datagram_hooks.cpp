/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// rocketnet_server_set_datagram_hooks over real sockets: an io_uring server
// behind a small relay on the same machine. Two clients connect to the relay.
// The first one's packets cross between relay and server in bundles, several to
// a datagram, under an address that only the relay and the hooks know; the
// second one's cross as they are, from a socket of the relay's own. Both must
// play as if there were no relay, the server must see the first client at its
// made up address, and no packet for that address may leave by the transport.
//
// Linux gives every address in 127.0.0.0/8 to the loopback interface, so the
// relay and the server share one port on two addresses. Real sockets and real
// time: a functional test.

#include "rocketnet.h"
#include "rocketnet_platform.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <mutex>
#include <vector>

#define hooks_check( condition )                                                                      \
    do                                                                                                \
    {                                                                                                 \
        if ( !( condition ) )                                                                         \
        {                                                                                             \
            printf( "check failed: ( %s ), file %s, line %d\n", #condition, __FILE__, __LINE__ );    \
            fflush( stdout );                                                                         \
            exit( 1 );                                                                                \
        }                                                                                             \
    } while ( 0 )

#define HOOKS_PROTOCOL       0x686f6f6b73000001ULL
#define HOOKS_CLIENTS        2
#define HOOKS_MESSAGES       200
#define HOOKS_BUNDLE_BYTES   8000
#define HOOKS_FRONT          0x7F000002u // 127.0.0.2: the relay, where clients connect
#define HOOKS_BACK           0x7F000003u // 127.0.0.3: the relay's bundles
#define HOOKS_PLAIN          0x7F000004u // 127.0.0.4: the relay, for the second client
#define HOOKS_MADE_UP        0x7F400001u // 127.64.0.1: the first client, as the server knows it

// a non-blocking UDP socket on ip, and its port

static int hooks_socket( uint32_t ip, uint16_t * port )
{
    const int s = socket( AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, IPPROTO_UDP );
    hooks_check( s >= 0 );
    struct sockaddr_in at;
    memset( &at, 0, sizeof( at ) );
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl( ip );
    hooks_check( bind( s, (const struct sockaddr *) &at, sizeof( at ) ) == 0 );
    socklen_t bytes = sizeof( at );
    hooks_check( getsockname( s, (struct sockaddr *) &at, &bytes ) == 0 );
    *port = ntohs( at.sin_port );
    return s;
}

static void hooks_send( int s, uint32_t ip, uint16_t port, const uint8_t * data, size_t bytes )
{
    struct sockaddr_in to;
    memset( &to, 0, sizeof( to ) );
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl( ip );
    to.sin_port = htons( port );
    hooks_check( sendto( s, data, bytes, 0, (const struct sockaddr *) &to, sizeof( to ) ) == (ssize_t) bytes );
}

// the next datagram, or 0 bytes for none

static int hooks_receive( int s, uint8_t * data, size_t capacity, uint32_t * ip, uint16_t * port )
{
    struct sockaddr_in from;
    socklen_t from_bytes = sizeof( from );
    const ssize_t bytes = recvfrom( s, data, capacity, 0, (struct sockaddr *) &from, &from_bytes );
    if ( bytes <= 0 )
    {
        hooks_check( bytes == 0 || errno == EAGAIN || errno == EWOULDBLOCK );
        return 0;
    }

    *ip = ntohl( from.sin_addr.s_addr );
    *port = ntohs( from.sin_port );
    return (int) bytes;
}

// a bundle is packets back to back, each behind its length in two bytes

static void hooks_add( std::vector<uint8_t> & bundle, const uint8_t * data, int bytes )
{
    bundle.push_back( (uint8_t) ( bytes & 0xFF ) );
    bundle.push_back( (uint8_t) ( bytes >> 8 ) );
    bundle.insert( bundle.end(), data, data + bytes );
}

template <typename Each> static void hooks_each( const uint8_t * bundle, int bytes, const Each & each )
{
    int at = 0;
    while ( at + 2 <= bytes )
    {
        const int length = bundle[at] | bundle[at + 1] << 8;
        at += 2;
        hooks_check( length <= bytes - at );
        each( bundle + at, length );
        at += length;
    }
}

struct hooks_carrier_t
{
    int socket;
    uint16_t back_port;
    uint16_t made_up_port;
    std::mutex mutex;
    std::vector<uint8_t> bundle;
    std::atomic<int> taken{ 0 };
    std::atomic<int> left{ 0 };
    std::atomic<int> bundles_out{ 0 };
    std::atomic<int> bundles_in{ 0 };
    std::atomic<int> packets_in{ 0 };
};

static void hooks_leave( hooks_carrier_t * carrier )
{
    if ( !carrier->bundle.empty() )
    {
        hooks_send( carrier->socket, HOOKS_BACK, carrier->back_port, carrier->bundle.data(), carrier->bundle.size() );
        carrier->bundle.clear();
        carrier->bundles_out++;
    }
}

static bool hooks_on_send( void * context, uint32_t ipv4, uint16_t port, const uint8_t * data, int bytes )
{
    hooks_carrier_t * carrier = (hooks_carrier_t *) context;
    if ( ipv4 != HOOKS_MADE_UP )
    {
        carrier->left++;
        return false;
    }

    hooks_check( port == carrier->made_up_port );
    std::lock_guard<std::mutex> lock( carrier->mutex );
    if ( carrier->bundle.size() + (size_t) bytes + 2 > HOOKS_BUNDLE_BYTES )
    {
        hooks_leave( carrier );
    }
    hooks_add( carrier->bundle, data, bytes );
    carrier->taken++;
    return true;
}

static void hooks_on_flush( void * context )
{
    hooks_carrier_t * carrier = (hooks_carrier_t *) context;
    std::lock_guard<std::mutex> lock( carrier->mutex );
    hooks_leave( carrier );
}

static bool hooks_on_receive( void * context, uint32_t ipv4, uint16_t port, const uint8_t * data, int bytes, rocketnet_datagram_emit_function_t emit, void * emit_context )
{
    hooks_carrier_t * carrier = (hooks_carrier_t *) context;
    if ( ipv4 != HOOKS_BACK || port != carrier->back_port )
    {
        return false;
    }

    carrier->bundles_in++;
    hooks_each( data, bytes, [&]( const uint8_t * packet, int packet_bytes )
                {
                    carrier->packets_in++;
                    emit( emit_context, HOOKS_MADE_UP, carrier->made_up_port, packet, packet_bytes ); } );
    return true;
}

static void hooks_server_config( struct rocketnet_server_config_t * config, const uint8_t * server_key, const char * transport )
{
    hooks_check( rocketnet_server_default_config( config ) == ROCKETNET_STATUS_OK );
    memcpy( config->server_key, server_key, sizeof( config->server_key ) );
    config->protocol_id = HOOKS_PROTOCOL;
    config->max_clients = HOOKS_CLIENTS;
    memcpy( config->packet_filter, "hook", 4 );
    config->transport = transport;
    config->bind_ipv4_address = "127.0.0.1";
}

static void hooks_server_stop( struct rocketnet_server_t * server, double time )
{
    rocketnet_server_stop( server );
    while ( !rocketnet_server_stopped( server ) )
    {
        time += 0.01;
        rocketnet_server_update( server, time );
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_server_destroy( server );
}

void rocketnet_test_server_datagram_hooks_io_uring()
{
    hooks_carrier_t carrier;
    uint16_t front_port = 0, plain_port = 0, unused_port = 0;
    const int front = hooks_socket( HOOKS_FRONT, &front_port );
    const int back = hooks_socket( HOOKS_BACK, &carrier.back_port );
    const int plain = hooks_socket( HOOKS_PLAIN, &plain_port );
    carrier.socket = hooks_socket( 0x7F000001u, &unused_port );
    const int made_up = hooks_socket( HOOKS_MADE_UP, &carrier.made_up_port );       // to hear what the transport sends there: nothing
    char made_up_address[64];
    snprintf( made_up_address, sizeof( made_up_address ), "127.64.0.1:%u", (unsigned) carrier.made_up_port );

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    hooks_check( rocketnet_generate_key( server_key ) == ROCKETNET_STATUS_OK );
    char relay_address[64];
    snprintf( relay_address, sizeof( relay_address ), "127.0.0.2:%u", (unsigned) front_port );

    struct rocketnet_server_config_t config;
    hooks_server_config( &config, server_key, "io_uring" );
    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, relay_address, NULL, &config, &status );
    hooks_check( server != NULL && status == ROCKETNET_STATUS_OK );

    struct rocketnet_server_datagram_hooks_t hooks = { &carrier, hooks_on_send, hooks_on_flush, hooks_on_receive };
    const int hooks_bytes = (int) sizeof( hooks );

    // refused before the start, with a size that cannot hold it and with a
    // function missing; taken once on a running server

    hooks_check( !rocketnet_server_set_datagram_hooks( server, &hooks, hooks_bytes ) );
    hooks_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );
    hooks_check( rocketnet_server_port( server ) == front_port );
    hooks_check( !rocketnet_server_set_datagram_hooks( server, &hooks, hooks_bytes - 1 ) );
    struct rocketnet_server_datagram_hooks_t unfinished = hooks;
    unfinished.flush = NULL;
    hooks_check( !rocketnet_server_set_datagram_hooks( server, &unfinished, hooks_bytes ) );
    hooks_check( rocketnet_server_set_datagram_hooks( server, &hooks, hooks_bytes ) );
    hooks_check( !rocketnet_server_set_datagram_hooks( server, &hooks, hooks_bytes ) );
    memset( &hooks, 0, sizeof( hooks ) );                              // the server has its own copy

    struct rocketnet_client_t * clients[HOOKS_CLIENTS];
    for ( int c = 0; c < HOOKS_CLIENTS; c++ )
    {
        struct rocketnet_connect_token_config_t token_config;
        hooks_check( rocketnet_connect_token_default_config( &token_config ) == ROCKETNET_STATUS_OK );
        memcpy( token_config.server_key, server_key, sizeof( token_config.server_key ) );
        token_config.server_address_ipv4 = relay_address;
        token_config.client_id = 100 + (uint64_t) c;
        token_config.protocol_id = HOOKS_PROTOCOL;
        token_config.expire_seconds = 60;
        token_config.timeout_seconds = 20;
        token_config.unix_timestamp = (uint64_t) time( NULL );
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        hooks_check( rocketnet_create_connect_token( &token_config, token ) == ROCKETNET_STATUS_OK );

        struct rocketnet_client_config_t client_config;
        hooks_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK );
        memcpy( client_config.packet_filter, "hook", 4 );
        clients[c] = rocketnet_client_create( NULL, &client_config, &status );
        hooks_check( clients[c] != NULL && status == ROCKETNET_STATUS_OK );
        hooks_check( rocketnet_client_connect( clients[c], token ) == ROCKETNET_STATUS_OK );
    }

    // the relay knows a client by its first datagram: the first to speak is bundled

    uint32_t client_ip[HOOKS_CLIENTS] = {};
    uint16_t client_port[HOOKS_CLIENTS] = {};
    int known = 0, bundled_id = -1;
    int up_sent[HOOKS_CLIENTS] = {}, down_sent[HOOKS_CLIENTS] = {}, up_received[HOOKS_CLIENTS] = {}, down_received[HOOKS_CLIENTS] = {};

    static uint8_t buffer[65536];
    double now = 1000.0;
    const double deadline = rocketnet_platform_time() + 60.0;
    for ( bool done = false; !done; )
    {
        hooks_check( rocketnet_platform_time() < deadline );
        now += 0.01;

        for ( int c = 0; c < HOOKS_CLIENTS; c++ )
        {
            rocketnet_client_update( clients[c], now );
            const struct rocketnet_message_batch_t * batch = NULL;
            while ( ( batch = rocketnet_client_receive_messages( clients[c] ) ) != NULL )
            {
                for ( int i = 0; i < batch->num_messages; i++ )
                {
                    hooks_check( batch->bytes[i] == 600 && batch->data[i][0] == (uint8_t) down_received[c] && batch->data[i][599] == (uint8_t) c );
                    down_received[c]++;
                }
            }
            for ( int m = 0; m < 3 && rocketnet_client_state( clients[c] ) == ROCKETNET_CLIENT_STATE_CONNECTED && up_sent[c] < HOOKS_MESSAGES; m++ )
            {
                uint8_t * p = rocketnet_client_start_message( clients[c], 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 500 );
                if ( !p )
                {
                    break;
                }
                memset( p, up_sent[c], 500 );
                hooks_check( rocketnet_client_finish_message( clients[c], 500 ) != 0 );
                up_sent[c]++;
            }
            rocketnet_client_send_packets( clients[c] );
        }

        // the relay, up: what the first client sent is one bundle

        std::vector<uint8_t> bundle;
        uint32_t ip = 0;
        uint16_t port = 0;
        int bytes = 0;
        while ( ( bytes = hooks_receive( front, buffer, sizeof( buffer ), &ip, &port ) ) > 0 )
        {
            int c = 0;
            while ( c < known && client_port[c] != port )
            {
                c++;
            }
            if ( c == known )
            {
                hooks_check( known < HOOKS_CLIENTS );
                client_ip[known] = ip;
                client_port[known++] = port;
            }
            if ( c == 0 )
            {
                hooks_add( bundle, buffer, bytes );
            }
            else
            {
                hooks_send( plain, 0x7F000001u, front_port, buffer, (size_t) bytes );
            }
        }
        if ( !bundle.empty() )
        {
            hooks_send( back, 0x7F000001u, front_port, bundle.data(), bundle.size() );
        }

        // and down

        while ( ( bytes = hooks_receive( back, buffer, sizeof( buffer ), &ip, &port ) ) > 0 )
        {
            hooks_check( port == unused_port );                        // only the hook's own socket sends here
            hooks_each( buffer, bytes, [&]( const uint8_t * packet, int packet_bytes )
                        { hooks_send( front, client_ip[0], client_port[0], packet, (size_t) packet_bytes ); } );
        }
        while ( ( bytes = hooks_receive( plain, buffer, sizeof( buffer ), &ip, &port ) ) > 0 )
        {
            hooks_check( port == front_port && known == HOOKS_CLIENTS );
            hooks_send( front, client_ip[1], client_port[1], buffer, (size_t) bytes );
        }

        rocketnet_server_update( server, now );
        const struct rocketnet_message_batch_t * batch = NULL;
        while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
        {
            for ( int i = 0; i < batch->num_messages; i++ )
            {
                const int c = (int) ( rocketnet_server_client_id( server, batch->client_index[i] ) - 100 );
                hooks_check( c >= 0 && c < HOOKS_CLIENTS && batch->bytes[i] == 500 && batch->data[i][0] == (uint8_t) up_received[c] );
                up_received[c]++;
            }
        }
        for ( int slot = 0; slot < HOOKS_CLIENTS; slot++ )
        {
            if ( !rocketnet_server_client_connected( server, slot ) )
            {
                continue;
            }
            const int c = (int) ( rocketnet_server_client_id( server, slot ) - 100 );
            char address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
            rocketnet_server_client_address( server, slot, address, sizeof( address ) );
            if ( strcmp( address, made_up_address ) == 0 )
            {
                bundled_id = c;
            }
            for ( int m = 0; m < 3 && down_sent[c] < HOOKS_MESSAGES; m++ )
            {
                uint8_t * p = rocketnet_server_start_message( server, (uint64_t) slot, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 600 );
                if ( !p )
                {
                    break;
                }
                memset( p, down_sent[c], 600 );
                p[599] = (uint8_t) c;
                hooks_check( rocketnet_server_finish_message( server, 600 ) != 0 );
                down_sent[c]++;
            }
        }
        rocketnet_server_send_packets( server );

        done = true;
        for ( int c = 0; c < HOOKS_CLIENTS; c++ )
        {
            done = done && up_received[c] == HOOKS_MESSAGES && down_received[c] == HOOKS_MESSAGES;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    printf( "  %d packets out in %d bundles, %d in from %d, %d left to the transport\n", carrier.taken.load(), carrier.bundles_out.load(),
            carrier.packets_in.load(), carrier.bundles_in.load(), carrier.left.load() );
    fflush( stdout );

    hooks_check( bundled_id >= 0 );
    hooks_check( carrier.taken > carrier.bundles_out && carrier.bundles_out > 0 );
    hooks_check( carrier.packets_in > 0 && carrier.bundles_in > 0 );
    hooks_check( carrier.left > 0 );
    uint32_t stray_ip = 0;
    uint16_t stray_port = 0;
    hooks_check( hooks_receive( made_up, buffer, sizeof( buffer ), &stray_ip, &stray_port ) == 0 );

    for ( int c = 0; c < HOOKS_CLIENTS; c++ )
    {
        rocketnet_client_disconnect( clients[c] );
        while ( !rocketnet_client_disconnected( clients[c] ) )
        {
            now += 0.01;
            rocketnet_client_update( clients[c], now );
            rocketnet_platform_sleep( 0.001 );
        }
        rocketnet_client_destroy( clients[c] );
    }
    hooks_server_stop( server, now );
    close( front );
    close( back );
    close( plain );
    close( made_up );
    close( carrier.socket );
}

// every other transport says no

void rocketnet_test_server_datagram_hooks_refused_portable()
{
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    hooks_check( rocketnet_generate_key( server_key ) == ROCKETNET_STATUS_OK );
    struct rocketnet_server_config_t config;
    hooks_server_config( &config, server_key, "portable" );
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, NULL );
    hooks_check( server != NULL );
    hooks_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );
    hooks_carrier_t carrier;
    const struct rocketnet_server_datagram_hooks_t hooks = { &carrier, hooks_on_send, hooks_on_flush, hooks_on_receive };
    hooks_check( !rocketnet_server_set_datagram_hooks( server, &hooks, (int) sizeof( hooks ) ) );
    hooks_server_stop( server, 1000.0 );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
