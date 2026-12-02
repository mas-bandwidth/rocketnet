/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

/* Keep this a C translation unit: client.c and soak.c need these symbols
   from a C++ library. No clock, sockets, randomness or library startup. */
#include "rocketnet_connect_token.h"
#include <stdio.h>
#include <string.h>

#define CHECK( condition ) do { if (!(condition)) { fprintf(stderr, "internal C linkage: %s at %d\n", #condition, __LINE__); return 1; } } while (0)

int main( void )
{
    struct rocketnet_connect_token_private_t input = { 0 };
    struct rocketnet_connect_token_private_t output = { 0 };
    uint8_t private_bytes[ROCKETNET_PRIVATE_BLOCK_BYTES];
    input.client_id = 42;
    input.client_to_server_key[0] = 7;
    input.server_to_client_key[ROCKETNET_KEY_BYTES - 1] = 9;
    input.user_data[ROCKETNET_USER_DATA_BYTES - 1] = 123;
    rocketnet_write_connect_token_private( &input, private_bytes );
    rocketnet_read_connect_token_private( &output, private_bytes );
    CHECK( output.client_id == input.client_id );
    CHECK( memcmp( output.client_to_server_key, input.client_to_server_key, sizeof( input.client_to_server_key ) ) == 0 );
    CHECK( memcmp( output.server_to_client_key, input.server_to_client_key, sizeof( input.server_to_client_key ) ) == 0 );
    CHECK( memcmp( output.user_data, input.user_data, sizeof( input.user_data ) ) == 0 );

    struct rocketnet_connect_data_t fields_input = { 0 };
    struct rocketnet_connect_data_t fields_output = { 0 };
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    fields_input.version = ROCKETNET_WIRE_VERSION;
    fields_input.create_timestamp = 1000;
    fields_input.expire_timestamp = 1030;
    fields_input.token_nonce[ROCKETNET_TOKEN_NONCE_BYTES - 1] = 5;
    rocketnet_server_key_id( fields_input.server_key_id, rocketnet_dev_server_key );
    rocketnet_write_connect_data( &fields_input, connect_data );
    rocketnet_read_connect_data( &fields_output, connect_data );
    CHECK( fields_output.version == ROCKETNET_WIRE_VERSION );
    CHECK( fields_output.create_timestamp == 1000 );
    CHECK( fields_output.expire_timestamp == 1030 );
    CHECK( fields_output.token_nonce[ROCKETNET_TOKEN_NONCE_BYTES - 1] == 5 );
    CHECK( rocketnet_connect_data_pad_is_zero( connect_data ) );
    CHECK( memcmp( fields_output.server_key_id, rocketnet_dev_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    CHECK( rocketnet_server_key_id_is_dev( fields_output.server_key_id ) );

    // the tools' binary writer rejects an invalid address before crypto work.
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    CHECK( rocketnet_write_test_connect_token( "invalid", 42, 1000, token, sizeof( token ) ) == ROCKETNET_STATUS_INVALID_ADDRESS );
    puts( "internal C linkage passed" );

    return 0;
}
