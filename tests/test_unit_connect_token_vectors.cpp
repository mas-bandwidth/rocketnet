/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// test_unit_connect_token_vectors.cpp -- byte-stable 312-byte connect token
// vectors, server key derivations and key ids in
// standard/vectors/connect_token_v3.json, the known answers every other
// implementation of the backend's minting is checked against byte for byte.
//
// The inputs and the generator live in tools/connect_token_vectors/main.cpp,
// compiled here without its main, so the check and the tool that writes the
// file mint from one source. The committed file is compiled into ./bin/test
// at build time (cmake/EmbedTestFixtures.cmake) and read from memory: no case
// reads or writes a file, reads a clock or opens a socket. The file is
// regenerated only by running the tool, ./bin/connect_token_vectors
// standard/vectors/connect_token_v3.json.

#include "test_unit_registry.h"

#include "rocketnet_connect_token.h"
#include "rocketnet_base64.h"
#include "rocketnet_test_vectors.h"
#include "wycheproof.h"                 // rocketnet_test_fixture, the embedded fixture lookup

// Match the header to the sodium implementation linked into the SDK.
#if defined( ROCKETNET_USE_SYSTEM_SODIUM )
#include <sodium.h>
#else
#include "../sodium/sodium.h"
#endif // #if defined( ROCKETNET_USE_SYSTEM_SODIUM )

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

// the vector inputs, ctv_mint and ctv_generate_json
#define ROCKETNET_CONNECT_TOKEN_VECTORS_NO_MAIN
#include "../tools/connect_token_vectors/main.cpp"

static int ctv_unhex_digit( char c )
{
    if ( c >= '0' && c <= '9' )
    {
        return c - '0';
    }
    if ( c >= 'a' && c <= 'f' )
    {
        return c - 'a' + 10;
    }

    return -1;
}

// strict lower-case hex of exactly count bytes; 1 on success

static int ctv_unhex( const std::string & text, uint8_t * bytes, int count )
{
    if ( (int) text.size() != count * 2 )
    {
        return 0;
    }

    for ( int i = 0; i < count; i++ )
    {
        int hi = ctv_unhex_digit( text[(size_t) ( 2 * i )] );
        int lo = ctv_unhex_digit( text[(size_t) ( 2 * i + 1 )] );
        if ( hi < 0 || lo < 0 )
        {
            return 0;
        }
        bytes[i] = (uint8_t) ( ( hi << 4 ) | lo );
    }

    return 1;
}

static uint64_t ctv_unhex_uint( const std::string & text, int count )
{
    uint8_t bytes[8];
    rocketnet_unit_check( count <= 8 );
    rocketnet_unit_check( ctv_unhex( text, bytes, count ) );

    uint64_t value = 0;
    for ( int i = 0; i < count; i++ )
    {
        value = ( value << 8 ) | bytes[i];
    }

    return value;
}

// the committed standard/vectors/connect_token_v3.json, compiled into this binary
// at build time (cmake/EmbedTestFixtures.cmake); 1 when it is there

static int ctv_read_embedded( std::string & out )
{
    out.clear();

    size_t bytes = 0;
    const unsigned char * data = rocketnet_test_fixture( "standard/vectors/connect_token_v3.json", &bytes );
    if ( !data )
    {
        return 0;
    }
    out.assign( reinterpret_cast<const char *>( data ), bytes );

    return 1;
}

// every string value of "key" in the file, in order of appearance

static std::vector<std::string> ctv_values( const std::string & text, const char * key )
{
    std::vector<std::string> values;
    std::string needle = std::string( "\"" ) + key + "\": \"";
    size_t at = 0;
    while ( ( at = text.find( needle, at ) ) != std::string::npos )
    {
        at += needle.size();

        size_t end = text.find( '"', at );
        rocketnet_unit_check( end != std::string::npos );
        values.push_back( text.substr( at, end - at ) );
        at = end + 1;
    }

    return values;
}

struct ctv_file_vector_t
{
    std::string server_id;
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    uint8_t server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    uint8_t token_nonce[ROCKETNET_TOKEN_NONCE_BYTES];
    uint64_t client_id;
    uint64_t protocol_id;
    uint64_t create_timestamp;
    uint64_t expire_timestamp;
    int32_t timeout_seconds;
    uint8_t address_flags;
    uint8_t ipv4_address[6];
    uint8_t ipv6_address[18];
    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    uint8_t client_to_server_key[32];
    uint8_t server_to_client_key[32];
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
};

// the text after the first occurrence of section_key, so the derivations and
// the vectors, which share field names, are read apart

static std::string ctv_section( const std::string & text, const char * section_key )
{
    size_t at = text.find( std::string( "\"" ) + section_key + "\": [" );
    rocketnet_unit_check( at != std::string::npos );
    return text.substr( at );
}

static std::vector<ctv_file_vector_t> ctv_load()
{
    std::string text;
    rocketnet_unit_check( ctv_read_embedded( text ) );
    text = ctv_section( text, "vectors" );

    std::vector<std::string> server_id = ctv_values( text, "server_id" );
    std::vector<std::string> server_key = ctv_values( text, "server_key" );
    std::vector<std::string> server_key_id = ctv_values( text, "server_key_id" );
    std::vector<std::string> nonce = ctv_values( text, "token_nonce" );
    std::vector<std::string> client_id = ctv_values( text, "client_id" );
    std::vector<std::string> protocol_id = ctv_values( text, "protocol_id" );
    std::vector<std::string> create = ctv_values( text, "create_timestamp" );
    std::vector<std::string> expire = ctv_values( text, "expire_timestamp" );
    std::vector<std::string> timeout = ctv_values( text, "timeout_seconds" );
    std::vector<std::string> flags = ctv_values( text, "address_flags" );
    std::vector<std::string> ipv4 = ctv_values( text, "ipv4_address" );
    std::vector<std::string> ipv6 = ctv_values( text, "ipv6_address" );
    std::vector<std::string> user_data = ctv_values( text, "user_data" );
    std::vector<std::string> c2s = ctv_values( text, "client_to_server_key" );
    std::vector<std::string> s2c = ctv_values( text, "server_to_client_key" );
    std::vector<std::string> token = ctv_values( text, "token" );

    size_t count = token.size();
    rocketnet_unit_check( count >= 4 );
    rocketnet_unit_check( server_id.size() == count && server_key.size() == count && server_key_id.size() == count );
    rocketnet_unit_check( nonce.size() == count && client_id.size() == count && protocol_id.size() == count );
    rocketnet_unit_check( create.size() == count && expire.size() == count && timeout.size() == count );
    rocketnet_unit_check( flags.size() == count && ipv4.size() == count && ipv6.size() == count );
    rocketnet_unit_check( user_data.size() == count && c2s.size() == count && s2c.size() == count );

    std::vector<ctv_file_vector_t> vectors( count );

    for ( size_t i = 0; i < count; i++ )
    {
        ctv_file_vector_t & v = vectors[i];
        v.server_id = server_id[i];
        rocketnet_unit_check( ctv_unhex( server_key[i], v.server_key, ROCKETNET_SERVER_KEY_BYTES ) );
        rocketnet_unit_check( ctv_unhex( server_key_id[i], v.server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) );
        rocketnet_unit_check( ctv_unhex( nonce[i], v.token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) );
        v.client_id = ctv_unhex_uint( client_id[i], 8 );
        v.protocol_id = ctv_unhex_uint( protocol_id[i], 8 );
        v.create_timestamp = ctv_unhex_uint( create[i], 8 );
        v.expire_timestamp = ctv_unhex_uint( expire[i], 8 );
        v.timeout_seconds = (int32_t) (uint32_t) ctv_unhex_uint( timeout[i], 4 );
        v.address_flags = (uint8_t) ctv_unhex_uint( flags[i], 1 );
        rocketnet_unit_check( ctv_unhex( ipv4[i], v.ipv4_address, 6 ) );
        rocketnet_unit_check( ctv_unhex( ipv6[i], v.ipv6_address, 18 ) );
        rocketnet_unit_check( ctv_unhex( user_data[i], v.user_data, ROCKETNET_USER_DATA_BYTES ) );
        rocketnet_unit_check( ctv_unhex( c2s[i], v.client_to_server_key, 32 ) );
        rocketnet_unit_check( ctv_unhex( s2c[i], v.server_to_client_key, 32 ) );
        rocketnet_unit_check( ctv_unhex( token[i], v.token, ROCKETNET_CONNECT_TOKEN_BYTES ) );
    }

    return vectors;
}

// the standard's formulas computed here with the primitives directly, not
// through the SDK functions the vectors are minted with (t6.6)

static void ctv_independent_derive( const uint8_t * master_key, const std::string & server_id, uint8_t * server_key )
{
    std::vector<uint8_t> message( 8 + server_id.size() );
    memcpy( &message[0], "RKTNSKEY", 8 );
    memcpy( &message[8], server_id.data(), server_id.size() );
    rocketnet_unit_check( crypto_generichash( server_key, 32, &message[0], message.size(), master_key, 32 ) == 0 );
}

static void ctv_independent_key_id( const uint8_t * server_key, uint8_t * server_key_id )
{
    uint8_t message[8 + 32];
    memcpy( message, "RKTNKYID", 8 );
    memcpy( message + 8, server_key, 32 );

    uint8_t hash[32];
    rocketnet_unit_check( crypto_generichash( hash, 32, message, sizeof( message ), NULL, 0 ) == 0 );
    memcpy( server_key_id, hash, 8 );
}

// ---------------------------------------------------------------------------
// the cases

// the file is exactly what the inputs mint. the committed copy is compiled
// into this binary and compared in memory; nothing here writes it. the file
// is rewritten only by the tool, ./bin/connect_token_vectors, from the same
// generator (tools/connect_token_vectors/main.cpp)

static void test_vectors_regenerate_byte_identical()
{
    std::string generated;
    std::string generated_again;
    rocketnet_unit_check( ctv_generate_json( generated ) );
    rocketnet_unit_check( ctv_generate_json( generated_again ) );
    rocketnet_unit_check( generated == generated_again );

    std::string existing;
    int existed = ctv_read_embedded( existing );
    rocketnet_unit_check( existed );
    rocketnet_unit_check( existing == generated );
}

// every derivation in the file: the master key is the published test master
// key, and each server id derives the stated key and key id both through the
// SDK and by the standard's formula computed here

static void test_derivations_match_the_formula()
{
    std::string text;
    rocketnet_unit_check( ctv_read_embedded( text ) );

    std::vector<std::string> master = ctv_values( text, "master_key" );
    rocketnet_unit_check( master.size() == 1 );
    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES];
    rocketnet_unit_check( ctv_unhex( master[0], master_key, ROCKETNET_MASTER_KEY_BYTES ) );
    rocketnet_unit_check( memcmp( master_key, rocketnet_test_master_key, ROCKETNET_MASTER_KEY_BYTES ) == 0 );

    std::string derivations = ctv_section( text, "derivations" );
    derivations = derivations.substr( 0, derivations.find( "\"vectors\": [" ) );
    std::vector<std::string> server_id = ctv_values( derivations, "server_id" );
    std::vector<std::string> server_key = ctv_values( derivations, "server_key" );
    std::vector<std::string> server_key_id = ctv_values( derivations, "server_key_id" );
    rocketnet_unit_check( (int) server_id.size() == ctv_server_id_count );
    rocketnet_unit_check( server_key.size() == server_id.size() && server_key_id.size() == server_id.size() );

    bool saw_shortest = false, saw_longest = false;

    for ( size_t i = 0; i < server_id.size(); i++ )
    {
        saw_shortest = saw_shortest || server_id[i].size() == 1;
        saw_longest = saw_longest || server_id[i].size() == ROCKETNET_SERVER_ID_MAX_BYTES;

        uint8_t stated_key[32], stated_id[8];
        rocketnet_unit_check( ctv_unhex( server_key[i], stated_key, 32 ) );
        rocketnet_unit_check( ctv_unhex( server_key_id[i], stated_id, 8 ) );

        uint8_t sdk_key[32], sdk_id[8];
        rocketnet_unit_check( rocketnet_derive_server_key( master_key, (const uint8_t *) server_id[i].data(),
                                                           (int) server_id[i].size(), sdk_key ) == ROCKETNET_STATUS_OK );
        rocketnet_server_key_id( sdk_id, sdk_key );

        uint8_t formula_key[32], formula_id[8];
        ctv_independent_derive( master_key, server_id[i], formula_key );
        ctv_independent_key_id( formula_key, formula_id );

        rocketnet_unit_check( memcmp( stated_key, sdk_key, 32 ) == 0 );
        rocketnet_unit_check( memcmp( stated_key, formula_key, 32 ) == 0 );
        rocketnet_unit_check( memcmp( stated_id, sdk_id, 8 ) == 0 );
        rocketnet_unit_check( memcmp( stated_id, formula_id, 8 ) == 0 );

        // two server ids never share a key or a key id here

        for ( size_t j = 0; j < i; j++ )
        {
            rocketnet_unit_check( server_key[i] != server_key[j] );
            rocketnet_unit_check( server_key_id[i] != server_key_id[j] );
        }
    }

    rocketnet_unit_check( saw_shortest && saw_longest );
}

// every vector in the file: its server key is the development key or the
// derivation of its server id, its key id is that key's, the token carries
// that id and the stated nonce, the seal opens under the key, and every field
// read back out of the token equals the field the file states

static void test_each_vector_opens()
{
    std::vector<ctv_file_vector_t> vectors = ctv_load();
    rocketnet_unit_check( (int) vectors.size() == ctv_input_count );

    bool saw_dev = false, saw_derived = false;

    for ( size_t i = 0; i < vectors.size(); i++ )
    {
        const ctv_file_vector_t & v = vectors[i];

        uint8_t expected_key[32];
        if ( v.server_id.empty() )
        {
            saw_dev = true;
            memcpy( expected_key, rocketnet_test_server_key, 32 );
        }
        else
        {
            saw_derived = true;
            ctv_independent_derive( rocketnet_test_master_key, v.server_id, expected_key );
        }
        rocketnet_unit_check( memcmp( v.server_key, expected_key, 32 ) == 0 );

        uint8_t expected_id[8];
        ctv_independent_key_id( v.server_key, expected_id );
        rocketnet_unit_check( memcmp( v.server_key_id, expected_id, 8 ) == 0 );
        rocketnet_unit_check( rocketnet_server_key_id_is_dev( v.server_key_id ) == v.server_id.empty() );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, v.token );

        struct rocketnet_connect_data_t token_fields;
        rocketnet_read_connect_data( &token_fields, token.connect_data );
        rocketnet_unit_check( token_fields.version == ROCKETNET_WIRE_VERSION );
        rocketnet_unit_check( token_fields.protocol_id == v.protocol_id );
        rocketnet_unit_check( token_fields.create_timestamp == v.create_timestamp );
        rocketnet_unit_check( token_fields.expire_timestamp == v.expire_timestamp );
        rocketnet_unit_check( token_fields.timeout_seconds == v.timeout_seconds );
        rocketnet_unit_check( token_fields.address_flags == v.address_flags );
        rocketnet_unit_check( memcmp( token_fields.ipv4_address, v.ipv4_address, 6 ) == 0 );
        rocketnet_unit_check( memcmp( token_fields.ipv6_address, v.ipv6_address, 18 ) == 0 );
        rocketnet_unit_check( memcmp( token_fields.server_key_id, v.server_key_id, 8 ) == 0 );
        rocketnet_unit_check( memcmp( token_fields.token_nonce, v.token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) == 0 );
        rocketnet_unit_check( rocketnet_connect_data_pad_is_zero( token.connect_data ) );

        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, token.connect_data, v.server_key ) == 1 );
        rocketnet_unit_check( private_fields.client_id == v.client_id );
        rocketnet_unit_check( memcmp( private_fields.client_to_server_key, v.client_to_server_key, 32 ) == 0 );
        rocketnet_unit_check( memcmp( private_fields.server_to_client_key, v.server_to_client_key, 32 ) == 0 );
        rocketnet_unit_check( memcmp( private_fields.user_data, v.user_data, ROCKETNET_USER_DATA_BYTES ) == 0 );

        // the clear token keys follow the connect data and end the token

        rocketnet_unit_check( memcmp( token.client_to_server_key, v.client_to_server_key, 32 ) == 0 );
        rocketnet_unit_check( memcmp( token.server_to_client_key, v.server_to_client_key, 32 ) == 0 );
        rocketnet_unit_check( ROCKETNET_CONNECT_DATA_BYTES + 2 * ROCKETNET_KEY_BYTES == ROCKETNET_CONNECT_TOKEN_BYTES );

        // NEGATIVE: under the other test key the seal does not open

        rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, token.connect_data, rocketnet_test_other_server_key ) == 0 );
    }

    rocketnet_unit_check( saw_dev && saw_derived );
}

// the deterministic seal is XChaCha20-Poly1305-IETF exactly: libsodium's own
// decrypt opens it under the server key with connect data bytes 0 to 71 as
// associated data, a by-hand encrypt of the private block is the sealed block
// byte for byte, the same inputs mint the same token twice, and outside the
// nonce and the sealed block it is the production writer's token exactly

static void test_deterministic_seal_matches_libsodium()
{
    for ( int v = 0; v < ctv_input_count; v++ )
    {
        const struct ctv_input_t * input = &ctv_inputs[v];

        uint8_t token_a[ROCKETNET_CONNECT_TOKEN_BYTES];
        uint8_t token_b[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_unit_check( ctv_mint( input, token_a ) == 1 );
        rocketnet_unit_check( ctv_mint( input, token_b ) == 1 );
        rocketnet_unit_check( memcmp( token_a, token_b, ROCKETNET_CONNECT_TOKEN_BYTES ) == 0 );

        uint8_t server_key[32];
        rocketnet_unit_check( ctv_server_key( input, server_key ) );

        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        ctv_fields( input, &token_fields, &private_fields );

        uint8_t expected_private_block[ROCKETNET_PRIVATE_BLOCK_BYTES];
        rocketnet_write_connect_token_private( &private_fields, expected_private_block );

        const uint8_t * nonce = token_a + ROCKETNET_CONNECT_DATA_OFFSET_NONCE;
        const uint8_t * sealed = token_a + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK;
        rocketnet_unit_check( memcmp( nonce, input->token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) == 0 );

        uint8_t opened[ROCKETNET_PRIVATE_BLOCK_BYTES];
        unsigned long long opened_bytes = 0;
        rocketnet_unit_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL,
                                                                          sealed, ROCKETNET_SEALED_BLOCK_BYTES,
                                                                          token_a, ROCKETNET_TOKEN_AD_BYTES,
                                                                          nonce, server_key ) == 0 );
        rocketnet_unit_check( opened_bytes == ROCKETNET_PRIVATE_BLOCK_BYTES );
        rocketnet_unit_check( memcmp( opened, expected_private_block, ROCKETNET_PRIVATE_BLOCK_BYTES ) == 0 );

        uint8_t resealed[ROCKETNET_SEALED_BLOCK_BYTES];
        unsigned long long resealed_bytes = 0;
        rocketnet_unit_check( crypto_aead_xchacha20poly1305_ietf_encrypt( resealed, &resealed_bytes,
                                                                          expected_private_block, ROCKETNET_PRIVATE_BLOCK_BYTES,
                                                                          token_a, ROCKETNET_TOKEN_AD_BYTES,
                                                                          NULL, input->token_nonce, server_key ) == 0 );
        rocketnet_unit_check( resealed_bytes == ROCKETNET_SEALED_BLOCK_BYTES );
        rocketnet_unit_check( memcmp( resealed, sealed, ROCKETNET_SEALED_BLOCK_BYTES ) == 0 );

        // the production writer's token differs only in the nonce it draws
        // and the sealed block under it

        uint8_t token_random[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_unit_check( rocketnet_write_connect_token( &token_fields, &private_fields, server_key, token_random ) == 1 );

        rocketnet_unit_check( memcmp( token_random, token_a, ROCKETNET_CONNECT_DATA_OFFSET_NONCE ) == 0 );
        rocketnet_unit_check( memcmp( token_random + ROCKETNET_CONNECT_DATA_BYTES, token_a + ROCKETNET_CONNECT_DATA_BYTES,
                                      ROCKETNET_CONNECT_TOKEN_BYTES - ROCKETNET_CONNECT_DATA_BYTES ) == 0 );
        rocketnet_unit_check( memcmp( token_random + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, nonce, ROCKETNET_TOKEN_NONCE_BYTES ) != 0 );

        struct rocketnet_connect_token_private_t random_opened;
        rocketnet_unit_check( rocketnet_open_connect_token( &random_opened, token_random, server_key ) == 1 );
        rocketnet_unit_check( memcmp( &random_opened, &private_fields, sizeof( random_opened ) ) == 0 );

        sodium_memzero( server_key, sizeof( server_key ) );
    }
}

// one flipped bit anywhere in the connect data (the associated data, the
// nonce or the sealed block) is refused by the open; so is the right token
// under any other key

static void test_tampered_vector_refused()
{
    std::vector<ctv_file_vector_t> vectors = ctv_load();
    rocketnet_unit_check( vectors.size() >= 4 );

    for ( size_t i = 0; i < vectors.size(); i++ )
    {
        const ctv_file_vector_t & v = vectors[i];

        uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
        struct rocketnet_connect_token_private_t private_fields;

        memcpy( token, v.token, sizeof( token ) );
        rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, token, v.server_key ) == 1 );

        for ( int b = 0; b < ROCKETNET_CONNECT_DATA_BYTES; b++ )
        {
            memcpy( token, v.token, sizeof( token ) );
            token[b] ^= 0x01;
            rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, token, v.server_key ) == 0 );
        }

        // every other vector's key, one key bit flipped

        uint8_t key[32];
        for ( size_t j = 0; j < vectors.size(); j++ )
        {
            if ( memcmp( vectors[j].server_key, v.server_key, 32 ) != 0 )
            {
                rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, v.token, vectors[j].server_key ) == 0 );
            }
        }
        memcpy( key, v.server_key, 32 );
        key[31] ^= 0x80;
        rocketnet_unit_check( rocketnet_open_connect_token( &private_fields, v.token, key ) == 0 );
    }
}

REGISTER_UNIT_TEST( test_vectors_regenerate_byte_identical );
REGISTER_UNIT_TEST( test_derivations_match_the_formula );
REGISTER_UNIT_TEST( test_each_vector_opens );
REGISTER_UNIT_TEST( test_deterministic_seal_matches_libsodium );
REGISTER_UNIT_TEST( test_tampered_vector_refused );
