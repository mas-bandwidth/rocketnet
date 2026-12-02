/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// test_unit_derive_server_key.cpp -- the public server key derivation in
// sdk/rocketnet.h (TRANSPORT.md t6.6 form 1), checked against the vendored
// library and the production token writer. Every master key and server id a
// case uses is fixed, and every token field it chooses is fixed: no case reads
// a clock, opens a socket or touches anything outside the process, and no case
// prints key material. The one draw from the crypto source is the production
// writer's own: it seals each token with fresh token keys and nonce, as every
// production token is sealed, and the round trip opens what it sealed.

#include "test_unit_registry.h"

#include "rocketnet_connect_token.h"
#include "rocketnet_internal.h"

#include <stdint.h>
#include <string.h>

#if defined( ROCKETNET_USE_SYSTEM_SODIUM )
#include <sodium.h>
#else
#include "../sodium/sodium.h"
#endif // #if defined( ROCKETNET_USE_SYSTEM_SODIUM )

static void derive_master_fill( uint8_t * master_key, uint8_t basis )
{
    for ( int i = 0; i < ROCKETNET_MASTER_KEY_BYTES; i++ )
    {
        master_key[i] = (uint8_t) ( basis + i * 13 + 7 );
    }
}

static const uint8_t derive_server_id_a[] = { 's', 'e', 'r', 'v', 'e', 'r', '-', 'a' };
static const uint8_t derive_server_id_b[] = { 's', 'e', 'r', 'v', 'e', 'r', '-', 'b' };

static const uint64_t derive_protocol_id = 0x1122334455667788ULL;
static const uint64_t derive_client_id = 0x0123456789abcdefULL;
static const uint64_t derive_create_timestamp = 1756166400ULL;
static const uint64_t derive_expire_timestamp = 1756166700ULL;
static const int32_t derive_timeout_seconds = 10;

static const char * const derive_addresses[] = {
    "203.0.113.10:40000",
};

// a token minted under a derived key names that key's id and opens under it,
// and only under it: the key derived for another server id does not open it

void test_derive_server_key_round_trip()
{
    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES];
    derive_master_fill( master_key, 0x21 );

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t other_server_key[ROCKETNET_SERVER_KEY_BYTES];
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, derive_server_id_a, (int) sizeof( derive_server_id_a ), server_key ) == ROCKETNET_STATUS_OK );
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, derive_server_id_b, (int) sizeof( derive_server_id_b ), other_server_key ) == ROCKETNET_STATUS_OK );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_unit_check( rocketnet_write_production_connect_token( server_key, derive_protocol_id, derive_addresses, 1,
                                                                    derive_client_id, derive_create_timestamp,
                                                                    derive_expire_timestamp, derive_timeout_seconds,
                                                                    NULL, token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    struct rocketnet_connect_token_t parsed;
    rocketnet_read_connect_token( &parsed, token );

    struct rocketnet_connect_data_t fields;
    rocketnet_read_connect_data( &fields, parsed.connect_data );
    uint8_t server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( server_key_id, server_key );
    rocketnet_unit_check( memcmp( fields.server_key_id, server_key_id, sizeof( server_key_id ) ) == 0 );
    rocketnet_unit_check( fields.protocol_id == derive_protocol_id );

    struct rocketnet_connect_token_private_t opened;
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, parsed.connect_data, server_key ) == 1 );
    rocketnet_unit_check( opened.client_id == derive_client_id );
    rocketnet_unit_check( memcmp( opened.client_to_server_key, parsed.client_to_server_key, ROCKETNET_KEY_BYTES ) == 0 );
    rocketnet_unit_check( memcmp( opened.server_to_client_key, parsed.server_to_client_key, ROCKETNET_KEY_BYTES ) == 0 );

    struct rocketnet_connect_token_private_t not_opened;
    rocketnet_unit_check( rocketnet_open_connect_token( &not_opened, parsed.connect_data, other_server_key ) == 0 );

    sodium_memzero( master_key, sizeof( master_key ) );
    sodium_memzero( server_key, sizeof( server_key ) );
    sodium_memzero( other_server_key, sizeof( other_server_key ) );
    sodium_memzero( &opened, sizeof( opened ) );
}

// the same master key and server id give the same key; another server id or
// another master key gives another

void test_derive_server_key_is_deterministic()
{
    uint8_t master_a[ROCKETNET_MASTER_KEY_BYTES];
    uint8_t master_b[ROCKETNET_MASTER_KEY_BYTES];
    derive_master_fill( master_a, 0x31 );
    derive_master_fill( master_b, 0x91 );

    uint8_t key_a[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t key_b[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t key_c[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t key_d[ROCKETNET_SERVER_KEY_BYTES];

    rocketnet_unit_check( rocketnet_derive_server_key( master_a, derive_server_id_a, (int) sizeof( derive_server_id_a ), key_a ) == ROCKETNET_STATUS_OK );
    rocketnet_unit_check( rocketnet_derive_server_key( master_a, derive_server_id_a, (int) sizeof( derive_server_id_a ), key_b ) == ROCKETNET_STATUS_OK );
    rocketnet_unit_check( rocketnet_derive_server_key( master_a, derive_server_id_b, (int) sizeof( derive_server_id_b ), key_c ) == ROCKETNET_STATUS_OK );
    rocketnet_unit_check( rocketnet_derive_server_key( master_b, derive_server_id_a, (int) sizeof( derive_server_id_a ), key_d ) == ROCKETNET_STATUS_OK );

    rocketnet_unit_check( memcmp( key_a, key_b, ROCKETNET_SERVER_KEY_BYTES ) == 0 );
    rocketnet_unit_check( memcmp( key_a, key_c, ROCKETNET_SERVER_KEY_BYTES ) != 0 );
    rocketnet_unit_check( memcmp( key_a, key_d, ROCKETNET_SERVER_KEY_BYTES ) != 0 );

    sodium_memzero( master_a, sizeof( master_a ) );
    sodium_memzero( master_b, sizeof( master_b ) );
    sodium_memzero( key_a, sizeof( key_a ) );
    sodium_memzero( key_b, sizeof( key_b ) );
    sodium_memzero( key_c, sizeof( key_c ) );
    sodium_memzero( key_d, sizeof( key_d ) );
}

// t6.6 form 1: BLAKE2b-256 keyed by the master key over "RKTNSKEY" then the
// server id, computed here through the vendored library directly, for the
// shortest and the longest server id

void test_derive_server_key_matches_the_library()
{
    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES];
    derive_master_fill( master_key, 0x51 );

    uint8_t long_server_id[ROCKETNET_SERVER_ID_MAX_BYTES];
    for ( int i = 0; i < ROCKETNET_SERVER_ID_MAX_BYTES; i++ )
    {
        long_server_id[i] = (uint8_t) ( 0x80 + i );
    }

    const uint8_t * server_ids[2] = { derive_server_id_a, long_server_id };
    const int server_id_bytes[2] = { 1, ROCKETNET_SERVER_ID_MAX_BYTES };

    for ( int i = 0; i < 2; i++ )
    {
        uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
        rocketnet_unit_check( rocketnet_derive_server_key( master_key, server_ids[i], server_id_bytes[i], server_key ) == ROCKETNET_STATUS_OK );

        static const uint8_t label[8] = { 'R', 'K', 'T', 'N', 'S', 'K', 'E', 'Y' };
        uint8_t message[sizeof( label ) + ROCKETNET_SERVER_ID_MAX_BYTES];
        memcpy( message, label, sizeof( label ) );
        memcpy( message + sizeof( label ), server_ids[i], (size_t) server_id_bytes[i] );

        uint8_t library_key[ROCKETNET_SERVER_KEY_BYTES];
        rocketnet_unit_check( crypto_generichash( library_key, sizeof( library_key ), message, sizeof( label ) + (size_t) server_id_bytes[i],
                                                  master_key, sizeof( master_key ) ) == 0 );

        rocketnet_unit_check( memcmp( server_key, library_key, ROCKETNET_SERVER_KEY_BYTES ) == 0 );

        sodium_memzero( server_key, sizeof( server_key ) );
        sodium_memzero( library_key, sizeof( library_key ) );
    }

    sodium_memzero( master_key, sizeof( master_key ) );
}

// a NULL argument is API misuse: the guard records it and fires rocketnet_assert, which traps in a build with asserts on.
// The refusal is what this case checks, so the assert goes to a counting hook for its span (the misuse pattern of
// test_unit_counter_classes.cpp and test_unit_public_not_released_counters.cpp) and the default is restored after.
// A server id of no bytes or of more than ROCKETNET_SERVER_ID_MAX_BYTES is refused too. No refusal writes the key.
static int derive_server_key_asserts;

static void derive_server_key_assert_hook( const char *, const char *, const char *, int )
{
    derive_server_key_asserts++;
}

void test_derive_server_key_refusals()
{
    void ( *saved_assert )( const char *, const char *, const char *, int ) = rn_assert_function;
    rocketnet_assert_function( derive_server_key_assert_hook );
    derive_server_key_asserts = 0;

    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES];
    derive_master_fill( master_key, 0x61 );

    uint8_t long_server_id[ROCKETNET_SERVER_ID_MAX_BYTES + 1];
    memset( long_server_id, 0x42, sizeof( long_server_id ) );

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t reference[ROCKETNET_SERVER_KEY_BYTES];
    memset( reference, 0xa5, sizeof( reference ) );

    memcpy( server_key, reference, sizeof( server_key ) );
    rocketnet_unit_check( rocketnet_derive_server_key( NULL, derive_server_id_a, (int) sizeof( derive_server_id_a ), server_key ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_unit_check( memcmp( server_key, reference, sizeof( server_key ) ) == 0 );

    memcpy( server_key, reference, sizeof( server_key ) );
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, NULL, (int) sizeof( derive_server_id_a ), server_key ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_unit_check( memcmp( server_key, reference, sizeof( server_key ) ) == 0 );

    rocketnet_unit_check( rocketnet_derive_server_key( master_key, derive_server_id_a, (int) sizeof( derive_server_id_a ), NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT );

#if ROCKETNET_ASSERTS
    rocketnet_unit_check( derive_server_key_asserts == 3 );
#endif // #if ROCKETNET_ASSERTS
    rocketnet_assert_function( saved_assert );

    memcpy( server_key, reference, sizeof( server_key ) );
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, derive_server_id_a, 0, server_key ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_unit_check( memcmp( server_key, reference, sizeof( server_key ) ) == 0 );

    memcpy( server_key, reference, sizeof( server_key ) );
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, derive_server_id_a, -1, server_key ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_unit_check( memcmp( server_key, reference, sizeof( server_key ) ) == 0 );

    memcpy( server_key, reference, sizeof( server_key ) );
    rocketnet_unit_check( rocketnet_derive_server_key( master_key, long_server_id, ROCKETNET_SERVER_ID_MAX_BYTES + 1, server_key ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_unit_check( memcmp( server_key, reference, sizeof( server_key ) ) == 0 );

    sodium_memzero( master_key, sizeof( master_key ) );
}

REGISTER_UNIT_TEST( test_derive_server_key_round_trip );
REGISTER_UNIT_TEST( test_derive_server_key_is_deterministic );
REGISTER_UNIT_TEST( test_derive_server_key_matches_the_library );
REGISTER_UNIT_TEST( test_derive_server_key_refusals );
