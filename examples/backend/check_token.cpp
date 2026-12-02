/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    backend_check_token: the C library's own token checks, run on one token
    a backend minted. Reads the base64 token from stdin and processes it as a
    server does, in the standard's order (TRANSPORT.md t6.4): decode, check
    the version and the zero pad, check the server key id is the id of the
    supplied server key (or of the development server key when omitted), and
    open the sealed private block under that key, which proves the token was
    minted under it and that no public field changed. Then checks the fields
    against the expected values on the command line:

        backend_check_token <client id> <protocol id> [server key base64] < token.txt

    The backend must mint for the server whose key is supplied: derived from
    its master key and the server id, the key `keygen derive <server-id>`
    prints for the same master key, or the development server key when the
    backend runs with no master key. tools/run_backend_examples.py runs it on
    a token from each backend. This is a functional test of the backends: it
    uses the library's internal headers, which a game never includes.
*/

#include "rocketnet.h"
#include "rocketnet_base64.h"
#include "rocketnet_connect_token.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK( condition ) do { if ( !( condition ) ) { printf( "FAIL: %s\n", #condition ); return 1; } } while ( 0 )

int main( int argc, char ** argv )
{
    if ( argc != 3 && argc != 4 )
    {
        printf( "usage: backend_check_token <client id> <protocol id> [server key base64] < token.txt\n" );
        return 1;
    }

    const uint64_t expected_client_id = strtoull( argv[1], NULL, 0 );
    const uint64_t expected_protocol_id = strtoull( argv[2], NULL, 0 );

    char text[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES + 2];
    CHECK( fgets( text, sizeof( text ), stdin ) != NULL );
    text[strcspn( text, "\r\n" )] = '\0';
    CHECK( strlen( text ) == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    CHECK( rocketnet_base64_decode_data( text, token, sizeof( token ) ) == ROCKETNET_CONNECT_TOKEN_BYTES );

    // one byte of room, so a longer key decodes past ROCKETNET_SERVER_KEY_BYTES and is refused

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES + 1];
    if ( argc == 4 )
    {
        CHECK( rocketnet_base64_decode_data( argv[3], server_key, sizeof( server_key ) ) == ROCKETNET_SERVER_KEY_BYTES );
    }
    else
    {
#if ROCKETNET_DEV
        memcpy( server_key, rocketnet_dev_server_key, ROCKETNET_SERVER_KEY_BYTES );
#else // #if ROCKETNET_DEV
        printf( "FAIL: a production build has no development server key: supply the server key\n" );
        return 1;
#endif // #if ROCKETNET_DEV
    }

    uint8_t server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( server_key_id, server_key );

    struct rocketnet_connect_token_t parts;
    rocketnet_read_connect_token( &parts, token );

    struct rocketnet_connect_data_t token_fields;
    rocketnet_read_connect_data( &token_fields, parts.connect_data );
    CHECK( token_fields.version == ROCKETNET_WIRE_VERSION );
    CHECK( token_fields.address_flags != 0 && ( token_fields.address_flags & ~( ROCKETNET_ADDRESS_FLAG_IPV4 | ROCKETNET_ADDRESS_FLAG_IPV6 ) ) == 0 );
    CHECK( rocketnet_connect_data_pad_is_zero( parts.connect_data ) );
    CHECK( token_fields.protocol_id == expected_protocol_id );
    CHECK( token_fields.expire_timestamp > token_fields.create_timestamp );
    CHECK( token_fields.timeout_seconds > 0 );
    CHECK( memcmp( token_fields.server_key_id, server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );

    struct rocketnet_connect_token_private_t private_fields;
    CHECK( rocketnet_open_connect_token( &private_fields, parts.connect_data, server_key ) );
    CHECK( private_fields.client_id == expected_client_id );
    CHECK( memcmp( private_fields.client_to_server_key, parts.client_to_server_key, ROCKETNET_KEY_BYTES ) == 0 );
    CHECK( memcmp( private_fields.server_to_client_key, parts.server_to_client_key, ROCKETNET_KEY_BYTES ) == 0 );

    // the public client's pre-send checks take it too

    CHECK( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_config_t config;
    CHECK( rocketnet_client_default_config( &config ) == ROCKETNET_STATUS_OK );
    config.transport = "portable";

    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &config, NULL );
    CHECK( client != NULL );

    const enum rocketnet_status_t connect_status = rocketnet_client_connect( client, text );

    rocketnet_client_disconnect( client );

    const double shutdown_deadline = rocketnet_time() + 10.0;
    while ( !rocketnet_client_disconnected( client ) && rocketnet_time() < shutdown_deadline )
    {
        // A generous failure watchdog, not a performance threshold. The
        // portable client normally owns an asynchronous worker, while update
        // also completes an explicitly step-driven client.

        rocketnet_client_update( client, 1000.0 );
        rocketnet_sleep( 0.001 );
    }

    if ( !rocketnet_client_disconnected( client ) )
    {
        printf( "FAIL: client shutdown did not complete\n" );
        return 1;
    }

    rocketnet_client_destroy( client );

    const enum rocketnet_status_t term_status = rocketnet_term();

    CHECK( connect_status == ROCKETNET_STATUS_OK );
    CHECK( term_status == ROCKETNET_STATUS_OK );

    printf( "token for client %llx, protocol id 0x%llx, address flags %d, expires %llu s after create, timeout %d s\n",
            (unsigned long long) private_fields.client_id, (unsigned long long) token_fields.protocol_id, token_fields.address_flags,
            (unsigned long long) ( token_fields.expire_timestamp - token_fields.create_timestamp ), token_fields.timeout_seconds );
    printf( "PASS\n" );

    return 0;
}
