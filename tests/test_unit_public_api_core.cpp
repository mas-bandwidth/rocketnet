/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Public API cases for create and the address and lifecycle getters
// (sdk/rocketnet.h):
//
//   * test_public_server_create_refuses_split_ports: with both addresses the
//     two share one port, so create refuses an IPv4 and an IPv6 address on
//     different ports with INVALID_ADDRESS, and accepts the same port or one
//     address alone;
//   * test_public_server_ipv6_address_reads_the_running_address: a running
//     server that serves IPv6 writes "[::1]:port" for its bound port, and
//     one that does not serves no IPv6 address;
//   * test_public_null_lifecycle_and_simulator_calls_count_misuse: a NULL
//     object to rocketnet_client_disconnected, rocketnet_server_stopped and,
//     in a development build, the two network simulator calls counts one
//     misuse, fires one assert and returns false or does nothing.
//
// The loopback transport carries packets in memory; callers provide every
// time, and no case sleeps or opens a socket.

#include "unit_shutdown.h"
#include "test_unit_registry.h"
#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_internal.h"
#include "../sdk/rocketnet_connect_token.h"
#include "loopback_hub.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define check rocketnet_unit_check

static void api_core_server_config( rocketnet_server_config_t * config )
{
    uint8_t seed[32];
    for ( int i = 0; i < 32; i++ )
    {
        seed[i] = (uint8_t) ( 0xC0 ^ i );
    }

    check( rocketnet_server_default_config( config ) == ROCKETNET_STATUS_OK );
    config->protocol_id = 0xA91C0BE5C0FFEE01ULL;
    config->max_clients = 1;
    memcpy( config->server_key, seed, sizeof( config->server_key ) );
    const uint8_t filter[ROCKETNET_PACKET_FILTER_BYTES] = { 0x24, 0x68, 0xAC, 0xE0 };
    memcpy( config->packet_filter, filter, sizeof( filter ) );
    config->transport = "loopback";
    config->loopback_hub = rocketnet_test_loopback_hub();
}

// --- create refuses an IPv4 and an IPv6 address on different ports ---------------

static void test_public_server_create_refuses_split_ports()
{
    rocketnet_server_config_t config;
    api_core_server_config( &config );

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:40000", "[::1]:40001", &config, &status );
    check( server == NULL );
    check( status == ROCKETNET_STATUS_INVALID_ADDRESS );

    status = ROCKETNET_STATUS_OK;
    server = rocketnet_server_create( NULL, "127.0.0.1:40001", "[::1]:40000", &config, &status );
    check( server == NULL );
    check( status == ROCKETNET_STATUS_INVALID_ADDRESS );

    const char * accepted[][2] = {
        { "127.0.0.1:40000", "[::1]:40000" },
        { "127.0.0.1:40000", NULL },
        { NULL, "[::1]:40001" },
    };

    for ( int i = 0; i < (int) ( sizeof( accepted ) / sizeof( accepted[0] ) ); i++ )
    {
        status = ROCKETNET_STATUS_INVALID_ADDRESS;
        server = rocketnet_server_create( NULL, accepted[i][0], accepted[i][1], &config, &status );
        check( server != NULL );
        check( status == ROCKETNET_STATUS_OK );
        rocketnet_server_destroy( server );
    }
}

REGISTER_UNIT_TEST( test_public_server_create_refuses_split_ports );

// --- the IPv6 address of a running server -----------------------------------------

static void api_core_check_ipv6_address( rocketnet_server_t * server )
{
    char address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char expected[ROCKETNET_MAX_ADDRESS_STRING_BYTES];

    // stopped: no address, and the buffer is emptied

    memset( address, 'x', sizeof( address ) );
    check( !rocketnet_server_ipv6_address( server, address, sizeof( address ) ) );
    check( address[0] == '\0' );

    check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );

    const uint16_t port = rocketnet_server_port( server );
    check( port != 0 );
    snprintf( expected, sizeof( expected ), "[::1]:%d", (int) port );

    memset( address, 'x', sizeof( address ) );
    check( rocketnet_server_ipv6_address( server, address, sizeof( address ) ) );
    check( strcmp( address, expected ) == 0 );

    // exactly the string and its terminator fits; one byte fewer is refused
    // and leaves an empty string

    const size_t needed = strlen( expected ) + 1;
    check( rocketnet_server_ipv6_address( server, address, needed ) );
    check( strcmp( address, expected ) == 0 );
    check( !rocketnet_server_ipv6_address( server, address, needed - 1 ) );
    check( address[0] == '\0' );

    rn_test_server_stop_and_destroy( server );
}

static void test_public_server_ipv6_address_reads_the_running_address()
{
    rocketnet_quiet( 1 );

    rocketnet_server_config_t config;
    api_core_server_config( &config );

    rocketnet_server_t * ipv6_only = rocketnet_server_create( NULL, NULL, "[::1]:0", &config, NULL );
    check( ipv6_only != NULL );
    api_core_check_ipv6_address( ipv6_only );

    rocketnet_server_t * both = rocketnet_server_create( NULL, "127.0.0.1:0", "[::1]:0", &config, NULL );
    check( both != NULL );
    api_core_check_ipv6_address( both );

    // a server that serves IPv4 only has no IPv6 address

    rocketnet_server_t * ipv4_only = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, NULL );
    check( ipv4_only != NULL );
    check( rocketnet_server_start( ipv4_only ) == ROCKETNET_STATUS_OK );
    char address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    memset( address, 'x', sizeof( address ) );
    check( !rocketnet_server_ipv6_address( ipv4_only, address, sizeof( address ) ) );
    check( address[0] == '\0' );
    rn_test_server_stop_and_destroy( ipv4_only );

    rocketnet_quiet( 0 );
}

REGISTER_UNIT_TEST( test_public_server_ipv6_address_reads_the_running_address );

// --- NULL objects to the lifecycle polls and the network simulators ----------------

static int api_core_asserts = 0;

static void api_core_count_assert( const char * condition, const char * function, const char * file, int line )
{
    (void) condition;
    (void) function;
    (void) file;
    (void) line;
    api_core_asserts++;
}

// a build with asserts compiled out (ROCKETNET_ASSERTS 0) still counts the
// misuse and refuses; a build with them fires exactly one
#if ROCKETNET_ASSERTS
#define API_CORE_ASSERTS_FIRED 1
#else // #if ROCKETNET_ASSERTS
#define API_CORE_ASSERTS_FIRED 0
#endif // #if ROCKETNET_ASSERTS

#define API_CORE_ONE_MISUSE( call )                                       \
    do                                                                    \
    {                                                                     \
        const uint64_t misuse_before = rocketnet_api_misuse_count();      \
        const int asserts_before = api_core_asserts;                      \
        call;                                                             \
        check( rocketnet_api_misuse_count() == misuse_before + 1 );       \
        check( api_core_asserts == asserts_before + API_CORE_ASSERTS_FIRED ); \
    } while ( 0 )

static void test_public_null_lifecycle_and_simulator_calls_count_misuse()
{
    rocketnet_quiet( 1 );
    rocketnet_assert_function( api_core_count_assert );

    API_CORE_ONE_MISUSE( check( !rocketnet_client_disconnected( NULL ) ) );
    API_CORE_ONE_MISUSE( check( !rocketnet_server_stopped( NULL ) ) );
#if ROCKETNET_DEV
    API_CORE_ONE_MISUSE( rocketnet_client_network_simulator( NULL, 0, 0, 0, 0 ) );
    API_CORE_ONE_MISUSE( rocketnet_server_network_simulator( NULL, 0, 0, 0, 0 ) );
#endif // #if ROCKETNET_DEV

    rocketnet_assert_function( NULL );
    rocketnet_quiet( 0 );
}

REGISTER_UNIT_TEST( test_public_null_lifecycle_and_simulator_calls_count_misuse );

#if ROCKETNET_DEV

// The network simulators take latency and jitter of 0 .. 60000 ms and loss and
// duplicate of 0 .. 100 percent, both ends included: every value in range is
// taken with no misuse, and one step outside either end of each is refused
// as one misuse (planted: the jitter's lower bound tests jitter > 0, and a
// jitter of 10 ms is refused while -1 is taken).

static void test_public_simulator_ranges_take_both_ends_and_refuse_outside()
{
    rocketnet_quiet( 1 );
    rocketnet_assert_function( api_core_count_assert );

    rocketnet_server_config_t config;
    api_core_server_config( &config );
    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, NULL );
    check( server != NULL );

    const int taken[][4] = { { 0, 0, 0, 0 }, { 60000, 60000, 100, 100 }, { 0, 10, 0, 0 }, { 10, 0, 0, 0 }, { 0, 0, 10, 10 } };
    for ( size_t i = 0; i < sizeof( taken ) / sizeof( taken[0] ); i++ )
    {
        const uint64_t misuse_before = rocketnet_api_misuse_count();
        rocketnet_server_network_simulator( server, taken[i][0], taken[i][1], taken[i][2], taken[i][3] );
        check( rocketnet_api_misuse_count() == misuse_before );
    }

    const int refused[][4] = { { -1, 0, 0, 0 }, { 60001, 0, 0, 0 }, { 0, -1, 0, 0 }, { 0, 60001, 0, 0 },
                               { 0, 0, -1, 0 }, { 0, 0, 101, 0 }, { 0, 0, 0, -1 }, { 0, 0, 0, 101 } };
    for ( size_t i = 0; i < sizeof( refused ) / sizeof( refused[0] ); i++ )
    {
        // a value out of range is a misuse counted, never an assert: the
        // call is well formed
        const uint64_t misuse_before = rocketnet_api_misuse_count();
        const int asserts_before = api_core_asserts;
        rocketnet_server_network_simulator( server, refused[i][0], refused[i][1], refused[i][2], refused[i][3] );
        check( rocketnet_api_misuse_count() == misuse_before + 1 );
        check( api_core_asserts == asserts_before );
    }

    rocketnet_server_destroy( server );
    rocketnet_assert_function( NULL );
    rocketnet_quiet( 0 );
}

REGISTER_UNIT_TEST( test_public_simulator_ranges_take_both_ends_and_refuse_outside );

#endif // #if ROCKETNET_DEV
