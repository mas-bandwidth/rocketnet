/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The published development server key of sdk/rocketnet.h,
// ROCKETNET_DEV_SERVER_KEY. The public macro is byte for byte the library's
// own copy, its key id is the development key id every build holds, a server
// configured with it starts in a development build, and both public minters
// (rocketnet_create_connect_token given the key, and
// rocketnet_create_dev_connect_token) seal tokens under it that open under
// it and carry its id. Development builds only: a production header compiles
// the macro out. No socket, no clock.

#include "unit_shutdown.h"
#include "test_unit_registry.h"
#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_connect_token.h"
#include "../sdk/rocketnet_base64.h"
#include "loopback_hub.h"

#include <string.h>

#define check rocketnet_unit_check

#if ROCKETNET_DEV

// a token string minted under the development key: it decodes to a whole
// token whose key id is the development key id and whose seal opens under
// the development key to the client id it was minted for

static void public_dev_keys_check_token( const char * token_string, uint64_t client_id )
{
    check( strlen( token_string ) == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    check( rocketnet_base64_decode_data( token_string, token, sizeof( token ) ) == ROCKETNET_CONNECT_TOKEN_BYTES );
    check( memcmp( token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_dev_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );

    struct rocketnet_connect_token_private_t opened;
    memset( &opened, 0, sizeof( opened ) );
    check( rocketnet_open_connect_token( &opened, token, rocketnet_dev_server_key ) == 1 );
    check( opened.client_id == client_id );
}

static void test_public_dev_keys_match_the_library()
{
    static const uint8_t dev_key[ROCKETNET_SERVER_KEY_BYTES] = ROCKETNET_DEV_SERVER_KEY;

    check( memcmp( dev_key, rocketnet_dev_server_key, sizeof( dev_key ) ) == 0 );

    uint8_t key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( key_id, dev_key );
    check( memcmp( key_id, rocketnet_dev_server_key_id, sizeof( key_id ) ) == 0 );
    check( rocketnet_server_key_id_is_dev( key_id ) );

    // a server configured with the development key starts in a development build

    rocketnet_quiet( 1 );

    rocketnet_server_config_t config;
    check( rocketnet_server_default_config( &config ) == ROCKETNET_STATUS_OK );
    config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    config.max_clients = 1;
    memcpy( config.server_key, dev_key, sizeof( dev_key ) );
    config.transport = "loopback";
    config.loopback_hub = rocketnet_test_loopback_hub();
    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, NULL );
    check( server != NULL );
    check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );
    rn_test_server_stop_and_destroy( server );

    // the public minter takes the development key as a backend would

    rocketnet_connect_token_config_t token_config;
    check( rocketnet_connect_token_default_config( &token_config ) == ROCKETNET_STATUS_OK );
    memcpy( token_config.server_key, dev_key, sizeof( dev_key ) );
    token_config.server_address_ipv4 = "127.0.0.1:40000";
    token_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    token_config.client_id = 1;
    token_config.unix_timestamp = 1000;
    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    check( rocketnet_create_connect_token( &token_config, token ) == ROCKETNET_STATUS_OK );
    public_dev_keys_check_token( token, 1 );

    // and the development minter seals under the same key, with no key argument

    char dev_token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    check( rocketnet_create_dev_connect_token( "127.0.0.1:40000", NULL, 30, 10, 2, ROCKETNET_DEV_PROTOCOL_ID, 1000, NULL, dev_token ) == ROCKETNET_STATUS_OK );
    public_dev_keys_check_token( dev_token, 2 );
}

REGISTER_UNIT_TEST( test_public_dev_keys_match_the_library );

#endif // #if ROCKETNET_DEV
