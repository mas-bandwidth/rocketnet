/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Each endpoint resolves its configuration once, at create: the defaults, the
// caller's struct, then the environment, every field, before validation and
// before memory is sized. Start and connect use that one resolved config and
// never read the environment again.
//
//   - a variable changed between create and start or connect has no effect on
//     the started endpoint: a 1-client server started after
//     ROCKETNET_SERVER_MAX_CLIENTS=2 still admits one client, and a client
//     connected after ROCKETNET_CLIENT_PACKET_FILTER changed still uses the
//     filter it was created with
//   - a variable set before create is validated at create: an invalid
//     ROCKETNET_CLIENT_TRANSPORT is refused by create, not by connect
//
// Not here: that a production build (ROCKETNET_DEV=0) accepts a private
// packet filter set only through ROCKETNET_SERVER_PACKET_FILTER or
// ROCKETNET_CLIENT_PACKET_FILTER, and refuses the published test filter set
// only through the environment, needs the real environment and runs in the
// functional test_platform_primitives.
//
// Every case runs in memory on the loopback transport with step-driven
// clients: no socket, no thread, and time from 1000.0 as an argument.

#include "unit_shutdown.h"
#include "test_unit_registry.h"
#if ROCKETNET_DEV
#include "test_env_source.h"
#endif // #if ROCKETNET_DEV
#include "portable_crt.h"
#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_base64.h"
#include "../sdk/rocketnet_config.h"
#include "../sdk/rocketnet_connect_token.h"
#include "../sdk/rocketnet_layers.h"
#include "../sdk/rocketnet_message_object.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "loopback_hub.h"
#include "token_string.h"

#define check rocketnet_unit_check
#if ROCKETNET_DEV
#define RESOLVE_ONCE_PROTOCOL 0x2E50C0FFEE0A11CEULL

static void resolve_once_setenv( const char * name, const char * value ) { check( rocketnet_test_env_setenv( name, value, 1 ) == 0 ); }
static void resolve_once_unsetenv( const char * name ) { check( rocketnet_test_env_unsetenv( name ) == 0 ); }

static const uint8_t resolve_once_filter_a[ROCKETNET_PACKET_FILTER_BYTES] = { 0x5A, 0x5A, 0x5A, 0x5A };
static const uint8_t resolve_once_filter_b[ROCKETNET_PACKET_FILTER_BYTES] = { 0x6B, 0x6B, 0x6B, 0x6B };

static void resolve_once_filter_text( const uint8_t * filter, char * text, size_t text_bytes )
{
    check( rocketnet_base64_encode_data( filter, ROCKETNET_PACKET_FILTER_BYTES, text, text_bytes ) > 0 );
}

struct resolve_once_identity_t
{
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
};

static void resolve_once_identity( resolve_once_identity_t * identity )
{
    uint8_t seed[32];
    for ( int i = 0; i < 32; i++ )
    {
        seed[i] = (uint8_t) ( 0x3C ^ i );
    }
    rn_test_server_key_from_seed( seed, identity->server_key );
}

static void resolve_once_server_config( rocketnet_server_config_t * config, const resolve_once_identity_t * identity, int max_clients )
{
    check( rocketnet_server_default_config( config ) == ROCKETNET_STATUS_OK );
    config->protocol_id = RESOLVE_ONCE_PROTOCOL;
    config->max_clients = max_clients;
    memcpy( config->server_key, identity->server_key, sizeof( config->server_key ) );
    config->transport = "loopback";
    config->loopback_hub = rocketnet_test_loopback_hub();
}

// a token for client_id sealed to the running server's own key

static void resolve_once_token( const rocketnet_server_t * server, const resolve_once_identity_t * identity, uint64_t client_id, char * token_string )
{

    char address[64];
    snprintf( address, sizeof( address ), "127.0.0.1:%u", (unsigned) rocketnet_server_port( server ) );

    const char * addresses[] = { address };
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    check( rocketnet_write_production_connect_token( identity->server_key, RESOLVE_ONCE_PROTOCOL, addresses, 1, client_id, 1000, 1ULL << 40, 300, NULL,
                                                     token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );
    check( rocketnet_base64_encode_data( token, sizeof( token ), token_string, ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES ) == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );
}

static double resolve_once_now = 1000.0;
static double resolve_once_clock( void * ) { return resolve_once_now; }

static void resolve_once_client_config( rocketnet_client_config_t * config )
{
    check( rocketnet_client_default_config( config ) == ROCKETNET_STATUS_OK );
    config->transport = "loopback";
    config->loopback_hub = rocketnet_test_loopback_hub();
    config->step_driven = true;
    config->time_callback = resolve_once_clock;
}

static void resolve_once_pump( rocketnet_server_t * server, rocketnet_client_t * const * clients, int num_clients, int steps )
{
    for ( int step = 0; step < steps; step++ )
    {
        for ( int i = 0; i < num_clients; i++ )
        {
            rocketnet_client_update( clients[i], resolve_once_now );
            rocketnet_client_send_packets( clients[i] );
        }

        rocketnet_server_update( server, resolve_once_now );
        rocketnet_server_send_packets( server );
        resolve_once_now += 0.01;
    }
}

// A 1-client server is created; ROCKETNET_SERVER_MAX_CLIENTS=2 is set before
// start. The started server is the one create sized: one slot, so the second
// client is denied and never connects.

static void test_config_server_env_changed_after_create_has_no_effect()
{
    rocketnet_quiet( 1 );

    resolve_once_identity_t identity;
    resolve_once_identity( &identity );
    resolve_once_unsetenv( "ROCKETNET_SERVER_MAX_CLIENTS" );

    rocketnet_server_config_t server_config;
    resolve_once_server_config( &server_config, &identity, 1 );

    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    check( server != NULL );
    check( rocketnet_server_max_clients( server ) == 1 );

    resolve_once_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "2" );
    check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );
    check( rocketnet_server_max_clients( server ) == 1 );

    rocketnet_client_t * clients[2] = { NULL, NULL };

    for ( int i = 0; i < 2; i++ )
    {
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        resolve_once_token( server, &identity, 0x1000 + (uint64_t) i, token );

        rocketnet_client_config_t client_config;
        resolve_once_client_config( &client_config );
        clients[i] = rocketnet_client_create( NULL, &client_config, NULL );
        check( clients[i] != NULL );
        check( rocketnet_client_connect( clients[i], token ) == ROCKETNET_STATUS_OK );

        int connected_at = -1;
        for ( int step = 0; step < 400 && connected_at < 0; step++ )
        {
            resolve_once_pump( server, clients, i + 1, 1 );
            if ( rocketnet_client_state( clients[i] ) == ROCKETNET_CLIENT_STATE_CONNECTED || rocketnet_client_state( clients[i] ) < 0 )
            {
                connected_at = step;
            }
        }
    }

    resolve_once_pump( server, clients, 2, 50 );

    check( rocketnet_client_state( clients[0] ) == ROCKETNET_CLIENT_STATE_CONNECTED );
    check( rocketnet_client_state( clients[1] ) != ROCKETNET_CLIENT_STATE_CONNECTED );

    struct rocketnet_server_stats_t stats;
    rocketnet_server_stats( server, &stats );
    check( stats.connections_accepted == 1 );
    check( stats.connections_denied_full >= 1 );

    resolve_once_unsetenv( "ROCKETNET_SERVER_MAX_CLIENTS" );
    for ( int i = 0; i < 2; i++ )
    {
        rn_test_client_stop_and_destroy( clients[i] );
    }
    rn_test_server_stop_and_destroy( server );
    rocketnet_quiet( 0 );
}
REGISTER_UNIT_TEST( test_config_server_env_changed_after_create_has_no_effect );

// The internal message server create (rocketnet_message_server_create) hands
// its config to a transport that applies the environment itself. The message
// object is sized from the same count: with max_clients 2 in the struct and
// ROCKETNET_SERVER_MAX_CLIENTS=4, the object has 4 connections, one for each
// slot the transport admits.

static void test_config_message_server_internal_create_sizes_from_env()
{
    struct rocketnet_server_transport_config_t transport_config;
    rocketnet_server_transport_default_config( &transport_config );
    transport_config.protocol_id = RESOLVE_ONCE_PROTOCOL;
    transport_config.max_clients = 2;
    snprintf( transport_config.transport, sizeof( transport_config.transport ), "%s", "loopback" );
    transport_config.loopback_hub = rocketnet_test_loopback_hub();
    memset( transport_config.packet_filter, 0x5A, sizeof( transport_config.packet_filter ) );
    resolve_once_identity_t identity;
    resolve_once_identity( &identity );
    memcpy( transport_config.server_key, identity.server_key, sizeof( transport_config.server_key ) );

    resolve_once_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "4" );
    rocketnet_message_server_t * server = rocketnet_message_server_create( NULL, "127.0.0.1:0", &transport_config, NULL, NULL, 0, 0 );
    resolve_once_unsetenv( "ROCKETNET_SERVER_MAX_CLIENTS" );

    check( server != NULL );
    check( server->object.num_connections == 4 );

    rn_test_message_server_stop_and_destroy( server );
}
REGISTER_UNIT_TEST( test_config_message_server_internal_create_sizes_from_env );

// Both endpoints take filter A from the environment at create; the client's
// variable then changes to filter B before connect. The client connects with
// the filter it was created with, A, and reaches the server.

static void test_config_client_env_changed_after_create_has_no_effect()
{
    rocketnet_quiet( 1 );

    resolve_once_identity_t identity;
    resolve_once_identity( &identity );

    char filter_a[16];
    char filter_b[16];
    resolve_once_filter_text( resolve_once_filter_a, filter_a, sizeof( filter_a ) );
    resolve_once_filter_text( resolve_once_filter_b, filter_b, sizeof( filter_b ) );
    resolve_once_setenv( "ROCKETNET_SERVER_PACKET_FILTER", filter_a );
    resolve_once_setenv( "ROCKETNET_CLIENT_PACKET_FILTER", filter_a );

    rocketnet_server_config_t server_config;
    resolve_once_server_config( &server_config, &identity, 1 );

    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    check( server != NULL );
    check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );

    rocketnet_client_config_t client_config;
    resolve_once_client_config( &client_config );

    rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, NULL );
    check( client != NULL );

    resolve_once_setenv( "ROCKETNET_CLIENT_PACKET_FILTER", filter_b );

    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    resolve_once_token( server, &identity, 0x2000, token );
    check( rocketnet_client_connect( client, token ) == ROCKETNET_STATUS_OK );
    for ( int step = 0; step < 400 && rocketnet_client_state( client ) != ROCKETNET_CLIENT_STATE_CONNECTED; step++ )
    {
        resolve_once_pump( server, &client, 1, 1 );
    }
    check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED );
    check( rocketnet_server_client_connected( server, 0 ) != 0 );

    resolve_once_unsetenv( "ROCKETNET_SERVER_PACKET_FILTER" );
    resolve_once_unsetenv( "ROCKETNET_CLIENT_PACKET_FILTER" );
    rn_test_client_stop_and_destroy( client );
    rn_test_server_stop_and_destroy( server );
    rocketnet_quiet( 0 );
}
REGISTER_UNIT_TEST( test_config_client_env_changed_after_create_has_no_effect );

// An invalid transport list set only through the environment is refused at
// create, as the same list in the struct is, never first at connect.

static void test_config_client_env_transport_refused_at_create()
{
    rocketnet_quiet( 1 );
    resolve_once_setenv( "ROCKETNET_CLIENT_TRANSPORT", "no-such-transport" );

    rocketnet_client_config_t config;
    check( rocketnet_client_default_config( &config ) == ROCKETNET_STATUS_OK );
    config.transport = "loopback";
    config.loopback_hub = rocketnet_test_loopback_hub();

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    rocketnet_client_t * client = rocketnet_client_create( NULL, &config, &status );
    check( client == NULL );
    check( status == ROCKETNET_STATUS_INVALID_TRANSPORT_LIST );
    if ( client )
    {
        rocketnet_client_destroy( client );
    }
    resolve_once_unsetenv( "ROCKETNET_CLIENT_TRANSPORT" );
    rocketnet_quiet( 0 );
}
REGISTER_UNIT_TEST( test_config_client_env_transport_refused_at_create );

#endif // #if ROCKETNET_DEV

// Production environment filter acceptance/refusal runs in
// test_platform_primitives against ordinary native workers.

// Auto expands to the availability list, and the transport order holds only
// ROCKETNET_MAX_TRANSPORT_CANDIDATES of them. An availability list with more
// auto-eligible transports than that must be refused loudly in a release
// build, not written past candidates: the count is bounded by a real check,
// not by an assert that NDEBUG removes. Capture the assert where it is
// compiled in, and check the refusal in every build.
static int config_transport_order_max_assertions;

static void config_transport_order_max_assert_hook( const char *, const char *, const char *, int )
{
    config_transport_order_max_assertions++;
}

static void test_config_transport_order_auto_refuses_more_than_max_candidates()
{
    rocketnet_quiet( 1 );

    const int num_available = ROCKETNET_MAX_TRANSPORT_CANDIDATES + 1;
    int available[ROCKETNET_MAX_TRANSPORT_CANDIDATES + 1];
    for ( int i = 0; i < num_available; i++ )
    {
        available[i] = ROCKETNET_TRANSPORT_PORTABLE;
    }
    check( !rocketnet_transport_pin_only( ROCKETNET_TRANSPORT_PORTABLE, true ) );
    check( !rocketnet_transport_pin_only( ROCKETNET_TRANSPORT_PORTABLE, false ) );

    // a by-value sibling so a write past candidates is visible: parse clears
    // only the transport order, and every canary byte must survive it

    struct
    {
        struct rocketnet_transport_order_t transport_order;
        uint8_t canary[32];
    } guarded;

    const char * const values[2] = { "auto", NULL };
    config_transport_order_max_assertions = 0;
    rocketnet_assert_function( config_transport_order_max_assert_hook );

    for ( int v = 0; v < 2; v++ )
    {
        for ( int server = 0; server < 2; server++ )
        {
            memset( &guarded, 0xA5, sizeof( guarded ) );
#if ROCKETNET_ASSERTS
            const int assertions_before_parse = config_transport_order_max_assertions;
#endif // #if ROCKETNET_ASSERTS
            check( !rocketnet_transport_order_parse( values[v], available, num_available, &guarded.transport_order, server != 0 ) );
#if ROCKETNET_ASSERTS
            check( config_transport_order_max_assertions == assertions_before_parse + 1 );
#endif // #if ROCKETNET_ASSERTS
            check( guarded.transport_order.num_candidates >= 0 );
            check( guarded.transport_order.num_candidates <= ROCKETNET_MAX_TRANSPORT_CANDIDATES );
            for ( int i = 0; i < guarded.transport_order.num_candidates; i++ )
            {
                check( guarded.transport_order.candidates[i] == ROCKETNET_TRANSPORT_PORTABLE );
            }
            for ( size_t i = 0; i < sizeof( guarded.canary ); i++ )
            {
                check( guarded.canary[i] == 0xA5 );
            }
        }
    }

    rocketnet_assert_function( NULL );
#if ROCKETNET_ASSERTS
    // two values times two roles; each parse checks the same refusal once

    check( config_transport_order_max_assertions == 4 );
#endif // #if ROCKETNET_ASSERTS
    rocketnet_quiet( 0 );
}
REGISTER_UNIT_TEST( test_config_transport_order_auto_refuses_more_than_max_candidates );

// "auto" is the whole value with spaces and tabs trimmed from both ends, so
// "\tauto \t" is auto; a value that only starts like it ("autx", "aut") is a
// transport list naming an unknown transport, and refused (planted: the
// trailing trim tests the wrong character and "auto\t" is refused; and,
// apart, the comparison covers three letters and "autx" is taken as auto).

static void test_config_transport_order_auto_is_the_whole_trimmed_value()
{
    rocketnet_quiet( 1 );

    const int available[1] = { ROCKETNET_TRANSPORT_PORTABLE };
    struct rocketnet_transport_order_t transport_order;
    for ( int server = 0; server < 2; server++ )
    {
        const char * const autos[3] = { "auto\t", "\tauto \t", "auto " };
        for ( int i = 0; i < 3; i++ )
        {
            check( rocketnet_transport_order_parse( autos[i], available, 1, &transport_order, server != 0 ) );
            check( transport_order.num_candidates == 1 && transport_order.candidates[0] == ROCKETNET_TRANSPORT_PORTABLE );
        }

        const char * const others[3] = { "autx", "aut", "autoo" };
        for ( int i = 0; i < 3; i++ )
        {
            check( !rocketnet_transport_order_parse( others[i], available, 1, &transport_order, server != 0 ) );
        }
    }

    rocketnet_quiet( 0 );
}
REGISTER_UNIT_TEST( test_config_transport_order_auto_is_the_whole_trimmed_value );
