/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// test_unit_standard_connect_token.cpp -- the vector twins of RN-1 t6
// (standard/TRANSPORT.md, Connect token), regenerated through the
// implementation. The frozen token and its identifier are the sdk's shipped
// constants; the three negative vectors are minted with the published test
// server keys and fixed token nonces, so their bytes are stable and a
// conforming server must refuse each for the reason its vector names; the
// server key derivation and key id vectors are the t6.6 formulas.

#include "test_unit_standard.h"

#include "rocketnet_connect_token.h"
#include "rocketnet_test_vectors.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_server_protocol.h"
#include "rocketnet_encryption_map.h"
#include "rocketnet_client_slots.h"
#include "rocketnet_token_tables.h"
#include "rocketnet_protocol.h"
#include "rocketnet_address.h"
#include "rocketnet_read_write.h"
#include "rocketnet_counters.h"
#include "rocketnet_layers.h"

#if defined( ROCKETNET_USE_SYSTEM_SODIUM )
#include <sodium.h>
#else
#include "../sodium/sodium.h"
#endif // #if defined( ROCKETNET_USE_SYSTEM_SODIUM )

static void rn_test_fill_signed( struct rocketnet_connect_data_t * sf )
{
    memset( sf, 0, sizeof( *sf ) );
    sf->version = ROCKETNET_WIRE_VERSION;
    sf->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    sf->create_timestamp = ROCKETNET_TEST_CREATE_TS;
    sf->expire_timestamp = ROCKETNET_TEST_EXPIRE_TS;
    sf->timeout_seconds = ROCKETNET_TEST_TIMEOUT;
    sf->address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    sf->ipv4_address[0] = 127;
    sf->ipv4_address[1] = 0;
    sf->ipv4_address[2] = 0;
    sf->ipv4_address[3] = 1;
    sf->ipv4_address[4] = 0x40;
    sf->ipv4_address[5] = 0x9c;
    memcpy( sf->server_key_id, rocketnet_test_server_key_id, 8 );
}

static void rn_test_fill_private( struct rocketnet_connect_token_private_t * pf )
{
    memset( pf, 0, sizeof( *pf ) );
    pf->client_id = ROCKETNET_TEST_CLIENT_ID;
    memcpy( pf->client_to_server_key, rocketnet_test_token_c2s_key, 32 );
    memcpy( pf->server_to_client_key, rocketnet_test_token_s2c_key, 32 );
}

// the seal of t6.1 by hand, independent of the sdk's writer: the connect data
// as written, then XChaCha20-Poly1305-IETF of the private block under key
// with the token nonce at bytes 72 to 95 and bytes 0 to 71 as associated
// data, then the clear keys. pad_index >= 0 sets that byte of the zero pad
// before sealing, so the seal covers it and a refusal is the pad's alone.
static void rn_test_seal_by_hand( uint8_t * token, const struct rocketnet_connect_data_t * sf,
                                  const struct rocketnet_connect_token_private_t * pf,
                                  const uint8_t * key, int pad_index )
{
    rocketnet_write_connect_data( sf, token );
    if ( pad_index >= 0 )
    {
        token[ROCKETNET_CONNECT_DATA_OFFSET_PAD + pad_index] = 0x01;
    }

    uint8_t private_block[ROCKETNET_PRIVATE_BLOCK_BYTES];
    rocketnet_write_connect_token_private( pf, private_block );

    unsigned long long sealed_bytes = 0;
    rocketnet_unit_check( crypto_aead_xchacha20poly1305_ietf_encrypt( token + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK, &sealed_bytes,
                                                                      private_block, ROCKETNET_PRIVATE_BLOCK_BYTES,
                                                                      token, ROCKETNET_TOKEN_AD_BYTES, NULL,
                                                                      token + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, key ) == 0 );
    rocketnet_unit_check( sealed_bytes == ROCKETNET_SEALED_BLOCK_BYTES );
    sodium_memzero( private_block, sizeof( private_block ) );

    memcpy( token + ROCKETNET_CONNECT_DATA_BYTES, pf->client_to_server_key, ROCKETNET_KEY_BYTES );
    memcpy( token + ROCKETNET_CONNECT_DATA_BYTES + ROCKETNET_KEY_BYTES, pf->server_to_client_key, ROCKETNET_KEY_BYTES );
}

// the three negative vectors' tokens. bad address flags and the tampered
// public field are sealed under the development key, the wrong server key
// under rocketnet_test_other_server_key with that key's own id; each with
// its own fixed nonce
static void rn_test_negative_token( const char * id, uint8_t * token )
{
    struct rocketnet_connect_data_t sf;
    struct rocketnet_connect_token_private_t pf;
    rn_test_fill_signed( &sf );
    rn_test_fill_private( &pf );

    const uint8_t * key = rocketnet_test_server_key;

    if ( strcmp( id, "t6.bad-address-flags" ) == 0 )
    {
        sf.address_flags = 0x05;
        memcpy( sf.token_nonce, rocketnet_test_token_vector_nonce[1], ROCKETNET_TOKEN_NONCE_BYTES );
    }
    else if ( strcmp( id, "t6.wrong-server-key" ) == 0 )
    {
        key = rocketnet_test_other_server_key;
        rocketnet_server_key_id( sf.server_key_id, key );
        memcpy( sf.token_nonce, rocketnet_test_token_vector_nonce[2], ROCKETNET_TOKEN_NONCE_BYTES );
    }
    else
    {
        rocketnet_unit_check( strcmp( id, "t6.tampered-public-field" ) == 0 );
        memcpy( sf.token_nonce, rocketnet_test_token_vector_nonce[3], ROCKETNET_TOKEN_NONCE_BYTES );
    }

    rn_test_seal_by_hand( token, &sf, &pf, key, -1 );

    if ( strcmp( id, "t6.tampered-public-field" ) == 0 )
    {
        // the expire timestamp raised by one after sealing

        uint8_t * p = token + ROCKETNET_CONNECT_DATA_OFFSET_EXPIRE;
        rocketnet_write_uint64( &p, ROCKETNET_TEST_EXPIRE_TS + 1 );
    }
}

static const rn_standard_vector_t standard_connect_token_table[] = {
    RN_STANDARD_VECTOR( "t6.frozen-token", "9cbc3717887766554433221100f9ac68000000002cfaac68000000000a00000001cb00710a409c00000000000000000000000000000000000000000000000000e7fcffd463bff925303132333435363738393a3b3c3d3e3f4041424344454647d5424d637456175ed2a9402e1de5add916c6d4829e33be581f0a56a1fe04e720e2d4125bd65cbecbeb95d8591b9219695a118475dd2eb8af36109b3d1ed56647b7ce6b9cf3bb4850d0ca705235c855a67fd745313a5560e17b5734e80c20ac7daa81082ace36fc18f263822fdd09801b3f19aa62a321246a6e177d9a3cc94e49e577cd7267d207fbc98a0456cdbea69be44771a2747afd8b0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0" ),
    RN_STANDARD_VECTOR( "t6.token-identifier", "d4cb5ac5a51e3c62313e9b64781dd0da" ),
    RN_STANDARD_VECTOR( "t6.bad-address-flags", "9cbc3717887766554433221100f9ac68000000002cfaac68000000000a000000057f000001409c00000000000000000000000000000000000000000000000000e7fcffd463bff925707172737475767778797a7b7c7d7e7f8081828384858687d6ffafc402710baa40b39b19207d72dd4a0d77bdcb78451c8d0fd497f424b16797edf13b82d9c0d2ac54a93ff5fc22c0cd7412e68a87d0497d24eb71a6c275d04090e63fcb1aadda9348c157f4df0c6e6bebefe9c849326088b918dc14fa195150c92a95e15e9ea72aa843d9cb0f6951796dea9bbc948ff006e167432077c8a148371dc7de74d4ed173b06e887e4a49669be59c981f8b9480102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0" ),
    RN_STANDARD_VECTOR( "t6.wrong-server-key", "9cbc3717887766554433221100f9ac68000000002cfaac68000000000a000000017f000001409c00000000000000000000000000000000000000000000000000fcc32bf183e0e12f909192939495969798999a9b9c9d9e9fa0a1a2a3a4a5a6a78fac5510fe3a10e66a00d27b072e7e51d883873089287fd06f5c0edb9861762f24a3d368183506a95a672f2e9cb5d1402a42f6e1c70a6d5713c7e39fde1e2db67d3209bc72a5804c5957cc083d1110baa5598b64e5f3ed4fdeafaed9f4af8d5843f173f0a8dd0108b4711d607131ec07b19874a2744aa7abef1b1758e9b94f507d788358a31f1c2e8a48dea4b7403a2fadbb12167b06b2c60102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0" ),
    RN_STANDARD_VECTOR( "t6.tampered-public-field", "9cbc3717887766554433221100f9ac68000000002dfaac68000000000a000000017f000001409c00000000000000000000000000000000000000000000000000e7fcffd463bff925b0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0c1c2c3c4c5c6c7e45322eeebbac5b9113dfcd786126ac81244c5c4c6f5a3b56145c0dd71bfb83953b6aa9896ced36306a8b88c837c8e5ad25bf3bb1b507d60fc2d0f84caa83ab5b3afd3442237683092b76212767394eef1a6a46f3c855241f4e9eab67090e7d45149a7566d8e7b4f2ab72a67f3fc2373ab02ba46d672ccc4ae3b0adf2e7163ea608cdf600a6d8adcd8908b39ae7eaa2aaf3abfb72e0b2ec40102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0" ),
    RN_STANDARD_VECTOR( "t6.server-key-derivation", "2af7ec26ef27d6b26990b9572ac1afca515a6692b0e95f3f6f2173821bc993c5" ),
    RN_STANDARD_VECTOR( "t6.server-key-id", "e7fcffd463bff925" ),
};

static int standard_connect_token_generate( const char * id, uint8_t * out, int capacity )
{
    if ( strcmp( id, "t6.frozen-token" ) == 0 )
    {
        if ( capacity < ROCKETNET_CONNECT_TOKEN_BYTES )
        {
            return -1;
        }
        memcpy( out, rocketnet_test_frozen_token, ROCKETNET_CONNECT_TOKEN_BYTES );
        return ROCKETNET_CONNECT_TOKEN_BYTES;
    }

    if ( strcmp( id, "t6.token-identifier" ) == 0 )
    {
        if ( capacity < ROCKETNET_TOKEN_IDENTIFIER_BYTES )
        {
            return -1;
        }
        rocketnet_connect_token_identifier( out, rocketnet_test_frozen_token );
        return ROCKETNET_TOKEN_IDENTIFIER_BYTES;
    }

    if ( strcmp( id, "t6.bad-address-flags" ) == 0 || strcmp( id, "t6.wrong-server-key" ) == 0 ||
         strcmp( id, "t6.tampered-public-field" ) == 0 )
    {
        if ( capacity < ROCKETNET_CONNECT_TOKEN_BYTES )
        {
            return -1;
        }
        rn_test_negative_token( id, out );
        return ROCKETNET_CONNECT_TOKEN_BYTES;
    }

    if ( strcmp( id, "t6.server-key-derivation" ) == 0 )
    {
        if ( capacity < ROCKETNET_SERVER_KEY_BYTES )
        {
            return -1;
        }
        return rocketnet_derive_server_key( rocketnet_test_master_key, (const uint8_t *) "server-1", 8, out ) == ROCKETNET_STATUS_OK
                   ? ROCKETNET_SERVER_KEY_BYTES
                   : -1;
    }

    if ( strcmp( id, "t6.server-key-id" ) == 0 )
    {
        if ( capacity < ROCKETNET_SERVER_KEY_ID_BYTES )
        {
            return -1;
        }
        rocketnet_server_key_id( out, rocketnet_test_server_key );
        return ROCKETNET_SERVER_KEY_ID_BYTES;
    }

    return -1;
}

// the server and client drivers of the cases below
static int rn_zero_client_admits( const uint8_t * token );
static int rn_zero_server_process( const uint8_t * token, struct rocketnet_counters_t * counters, int * response_bytes );

static void test_standard_connect_token_vectors()
{
    const int count = (int) ( sizeof( standard_connect_token_table ) / sizeof( standard_connect_token_table[0] ) );
    rocketnet_unit_check( rn_standard_vectors_walk( standard_connect_token_table, count, standard_connect_token_generate ) == count );

    // the frozen token's identifier is the t3 twin, and the frozen token is
    // the sdk's writer's output for its inputs, sealed by hand here

    uint8_t identifier[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_connect_token_identifier( identifier, rocketnet_test_frozen_token );
    rocketnet_unit_check( memcmp( identifier, rocketnet_test_token_identifier, ROCKETNET_TOKEN_IDENTIFIER_BYTES ) == 0 );

    struct rocketnet_connect_data_t sf;
    struct rocketnet_connect_token_private_t pf;
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    struct rocketnet_connect_token_private_t opened;

    rn_test_fill_signed( &sf );
    const uint8_t frozen_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };
    memcpy( sf.ipv4_address, frozen_address, 6 );
    memcpy( sf.token_nonce, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    rn_test_fill_private( &pf );
    rn_test_seal_by_hand( token, &sf, &pf, rocketnet_test_server_key, -1 );
    rocketnet_unit_check( memcmp( token, rocketnet_test_frozen_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == 0 );

    // the derivation and key id vectors are the formulas of t6.6 computed
    // with the primitives directly

    uint8_t message[8 + 32];
    uint8_t expected[32];
    uint8_t actual[32];
    memcpy( message, "RKTNSKEY", 8 );
    memcpy( message + 8, "server-1", 8 );
    rocketnet_unit_check( crypto_generichash( expected, 32, message, 16, rocketnet_test_master_key, 32 ) == 0 );
    rocketnet_unit_check( rocketnet_derive_server_key( rocketnet_test_master_key, (const uint8_t *) "server-1", 8, actual ) == ROCKETNET_STATUS_OK );
    rocketnet_unit_check( memcmp( expected, actual, 32 ) == 0 );

    memcpy( message, "RKTNKYID", 8 );
    memcpy( message + 8, rocketnet_test_server_key, 32 );
    rocketnet_unit_check( crypto_generichash( expected, 32, message, 40, NULL, 0 ) == 0 );
    rocketnet_server_key_id( actual, rocketnet_test_server_key );
    rocketnet_unit_check( memcmp( expected, actual, 8 ) == 0 );
    rocketnet_unit_check( memcmp( actual, rocketnet_test_server_key_id, 8 ) == 0 );

    // production fresh-nonce token minting opens cleanly

    rn_test_fill_signed( &sf );
    rn_test_fill_private( &pf );
    rocketnet_unit_check( rocketnet_write_connect_token( &sf, &pf, rocketnet_test_server_key, token ) );
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key ) == 1 );
    rocketnet_unit_check( memcmp( &opened, &pf, sizeof( opened ) ) == 0 );

    // the three refusals: build each negative vector's token and run it
    // through the server, which must refuse it for the reason its vector
    // names, unanswered and with no claim

    struct rocketnet_counters_t counters;
    int response_bytes = -1;

    // bad address flags: refused at the flags check, before any crypto, and
    // the client refuses the token before it sends anything

    rn_test_negative_token( "t6.bad-address-flags", token );
    rocketnet_unit_check( token[ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] == 0x05 );
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key ) == 1 );
    rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( response_bytes == 0 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_BAD_ADDRESS_FLAGS] == 1 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 0 );
    rocketnet_unit_check( !rn_zero_client_admits( token ) );

    // wrong server key: a well-formed token for another server, refused at
    // the key id check; its own key opens it, the target server's does not

    rn_test_negative_token( "t6.wrong-server-key", token );
    rocketnet_unit_check( memcmp( token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, 8 ) != 0 );
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_other_server_key ) == 1 );
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key ) == 0 );
    rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( response_bytes == 0 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY] == 1 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 0 );

    // the same token with its key id rewritten to the target server's: past
    // the key id check, and the seal does not open

    memcpy( token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, 8 );
    rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY] == 0 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 1 );

    // tampered public field: the key id matches and the seal does not open

    rn_test_negative_token( "t6.tampered-public-field", token );
    rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key ) == 0 );
    rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( response_bytes == 0 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 1 );

    // the retired counters stay zero on every path

    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY] == 0 );
    rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SEALED_MISMATCH] == 0 );
}

REGISTER_UNIT_TEST( test_standard_connect_token_vectors );

// The zero pad of the connect data (TRANSPORT.md t1 rule 3, t6.2): bytes 57
// to 63 are zero[7], inside the token associated data, so the seal covers
// them. A client refuses a token whose pad is not all zero, and a server
// counts the request as CONNECTION_REQUEST_WRONG_VERSION. Each pad byte is
// poked at the first and last index and sealed by hand over the poked bytes,
// so every refusal is the pad's alone. The address bytes of the absent
// family are bytes[n], any value valid, not a zero field. Time is an
// argument and nothing here opens a socket.

struct rn_zero_token_t
{
    int ipv6;
    int pad_index;
    int absent_index;
};

static void rn_zero_mint( uint8_t * token, const struct rn_zero_token_t * spec )
{
    struct rocketnet_connect_data_t sf;
    struct rocketnet_connect_token_private_t pf;
    rn_test_fill_signed( &sf );
    rn_test_fill_private( &pf );
    memcpy( sf.token_nonce, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );

    if ( spec->ipv6 )
    {
        // [2001:db8::1]:40000, the absent family being IPv4

        sf.address_flags = ROCKETNET_ADDRESS_FLAG_IPV6;
        memset( sf.ipv4_address, 0, sizeof( sf.ipv4_address ) );
        uint8_t * p = sf.ipv6_address;
        rocketnet_write_uint16( &p, 0x2001 );
        rocketnet_write_uint16( &p, 0x0db8 );
        for ( int i = 0; i < 5; i++ )
        {
            rocketnet_write_uint16( &p, 0 );
        }
        rocketnet_write_uint16( &p, 1 );
        rocketnet_write_uint16( &p, 40000 );
        if ( spec->absent_index >= 0 )
        {
            sf.ipv4_address[spec->absent_index] = 0x01;
        }
    }
    else
    {
        // 203.0.113.10:40000, the absent family being IPv6

        const uint8_t server_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };
        memcpy( sf.ipv4_address, server_address, sizeof( server_address ) );
        if ( spec->absent_index >= 0 )
        {
            sf.ipv6_address[spec->absent_index] = 0x01;
        }
    }

    rn_test_seal_by_hand( token, &sf, &pf, rocketnet_test_server_key, spec->pad_index );
}

static const struct rn_zero_token_t rn_zero_none = { 0, -1, -1 };

static int rn_zero_client_admits( const uint8_t * token )
{
    struct rocketnet_counters_t counters;
    memset( &counters, 0, sizeof( counters ) );

    static struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &counters );

    const int admitted = rocketnet_client_protocol_connect( &client, token, 1000.0, ROCKETNET_TEST_CREATE_TS );
    if ( admitted )
    {
        return client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE;
    }

    rocketnet_unit_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = -1;
    rocketnet_client_protocol_update( &client, 1000.0, packet, &packet_bytes );
    rocketnet_unit_check( packet_bytes == 0 );
    return 0;
}

#if ROCKETNET_DEV
extern void ( *rocketnet_token_private_block_hook )( uint8_t * block, int bytes, int at_exit );

static int rn_zero_exit_seen;
static int rn_zero_exit_clean;

static void rn_zero_block_seen( uint8_t * block, int bytes, int at_exit )
{
    if ( at_exit != 1 )
    {
        return;
    }
    rn_zero_exit_seen++;
    rn_zero_exit_clean = sodium_is_zero( block, (size_t) bytes );
}
#endif // #if ROCKETNET_DEV

// returns the process result, with the request check sequence's counters in *counters

static int rn_zero_server_process( const uint8_t * token, struct rocketnet_counters_t * counters, int * response_bytes )
{
    static struct rocketnet_server_protocol_t server;
    memset( &server, 0, sizeof( server ) );
    memset( counters, 0, sizeof( *counters ) );
    server.protocol_id = ROCKETNET_TEST_PROTOCOL_ID;

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( server.packet_filter, tag, ROCKETNET_FILTER_VALUE_BYTES );
    memcpy( server.server_key, rocketnet_test_server_key, 32 );
    memcpy( server.server_key_id, rocketnet_test_server_key_id, 8 );
    // the server advertises the token's own IPv4 address, so a vector minted
    // for 127.0.0.1 reaches the check its vector names

    const uint8_t * ipv4 = token + ROCKETNET_CONNECT_DATA_OFFSET_IPV4;
    char advertised[32];
    snprintf( advertised, sizeof( advertised ), "%d.%d.%d.%d:%d", ipv4[0], ipv4[1], ipv4[2], ipv4[3], ipv4[4] | ( ipv4[5] << 8 ) );
    rocketnet_unit_check( rocketnet_address_parse( &server.advertised_ipv4, ( token[ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] & ROCKETNET_ADDRESS_FLAG_IPV4 ) ? advertised : "203.0.113.10:40000" ) );
    rocketnet_unit_check( rocketnet_address_parse( &server.advertised_ipv6, "[2001:db8::1]:40000" ) );

    memcpy( server.cookie_key, rocketnet_test_cookie_key, 32 );
    server.cookie_lifetime_seconds = 3;
    server.handshakes_per_update = ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE;
    server.handshake_deadline_seconds = 5.0;
    server.max_timeout_seconds = 0;
    server.encryption_map = rocketnet_encryption_map_create( NULL, 8 );
    server.used_token_history = rocketnet_used_token_history_create( NULL, 64 );
    server.client_slots = rocketnet_client_slots_create( NULL, 4 );
    server.counters = counters;
    rocketnet_unit_check( server.encryption_map && server.used_token_history && server.client_slots );

    rocketnet_server_protocol_update( &server, 1000.0 );

    struct rocketnet_address_t client_address;
    rocketnet_unit_check( rocketnet_address_parse( &client_address, token[ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] == ROCKETNET_ADDRESS_FLAG_IPV6 ? "[2001:db8::7]:56789" : "198.51.100.7:56789" ) );

    struct rocketnet_connect_token_t parsed;
    rocketnet_read_connect_token( &parsed, token );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                               rocketnet_test_client_eph_public,
                                               parsed.connect_data );

    const uint64_t cookie_expire = ROCKETNET_TEST_CREATE_TS + 3;
    uint8_t cookie_mac[ROCKETNET_COOKIE_MAC_BYTES];
    rocketnet_unit_check( rocketnet_generate_cookie_mac( cookie_mac, &client_address, rocketnet_test_salt, cookie_expire, server.cookie_key ) );

    uint8_t * cookie = request + ROCKETNET_PREFILTER_BYTES;
    rocketnet_write_uint64( &cookie, cookie_expire );
    memcpy( cookie, cookie_mac, ROCKETNET_COOKIE_MAC_BYTES );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    *response_bytes = 0;
    const int result = rocketnet_server_protocol_process_connection_request( &server, &client_address,
                                                                             request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                                                             ROCKETNET_TEST_CREATE_TS, 1000.0,
                                                                             response, response_bytes );

    const int mapped = rocketnet_encryption_map_find( server.encryption_map, &client_address ) != -1;
    rocketnet_unit_check( mapped == ( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE ) );

    rocketnet_encryption_map_destroy( server.encryption_map );
    rocketnet_used_token_history_destroy( server.used_token_history );
    rocketnet_client_slots_destroy( server.client_slots );

    return result;
}

static void test_standard_connect_token_zero_fields()
{
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];

    // an all-zero pad is accepted, at every layer

    rn_zero_mint( token, &rn_zero_none );
    rocketnet_unit_check( rn_zero_client_admits( token ) );
    {
        struct rocketnet_counters_t counters;
        int response_bytes = 0;
        rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
        rocketnet_unit_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    }
    {
        struct rn_zero_token_t v6 = rn_zero_none;
        v6.ipv6 = 1;
        rn_zero_mint( token, &v6 );
        struct rocketnet_counters_t counters;
        int response_bytes = 0;
        rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    }

    // the pad, first and last byte: the seal opens over the poked bytes, the
    // client refuses the token and the server ignores the request as the
    // wrong version, before any crypto

    const int pad_indices[2] = { 0, ROCKETNET_CONNECT_DATA_PAD_BYTES - 1 };
    for ( int i = 0; i < 2; i++ )
    {
        struct rn_zero_token_t spec = rn_zero_none;
        spec.pad_index = pad_indices[i];
        rn_zero_mint( token, &spec );
        rocketnet_unit_check( !rocketnet_connect_data_pad_is_zero( token ) );

        struct rocketnet_connect_token_private_t opened;
        rocketnet_unit_check( rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key ) == 1 );
        rocketnet_unit_check( !rn_zero_client_admits( token ) );

        struct rocketnet_counters_t counters;
        int response_bytes = -1;
        rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_unit_check( response_bytes == 0 );
        rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION] == 1 );
        rocketnet_unit_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 0 );
    }

    // the address bytes of the absent family are bytes[n], any value valid,
    // not a zero field: a nonzero first or last byte, in each family, is
    // accepted by the client and the server

    const int absent_ipv6_indices[2] = { 0, 17 };
    const int absent_ipv4_indices[2] = { 0, 5 };
    for ( int i = 0; i < 4; i++ )
    {
        struct rn_zero_token_t spec = rn_zero_none;
        spec.ipv6 = i >= 2;
        spec.absent_index = spec.ipv6 ? absent_ipv4_indices[i - 2] : absent_ipv6_indices[i];
        rn_zero_mint( token, &spec );
        rocketnet_unit_check( rn_zero_client_admits( token ) );

        struct rocketnet_counters_t counters;
        int response_bytes = 0;
        rocketnet_unit_check( rn_zero_server_process( token, &counters, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    }

    // a seal that does not open leaves the output untouched and the staging
    // wiped at exit

    rn_zero_mint( token, &rn_zero_none );
    token[ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK] ^= 0x01;

    struct rocketnet_connect_token_private_t opened;
    memset( &opened, 0xaa, sizeof( opened ) );
    struct rocketnet_connect_token_private_t untouched = opened;
#if ROCKETNET_DEV
    rn_zero_exit_seen = 0;
    rn_zero_exit_clean = 0;
    rocketnet_token_private_block_hook = rn_zero_block_seen;
#endif // #if ROCKETNET_DEV
    const int opened_ok = rocketnet_open_connect_token( &opened, token, rocketnet_test_server_key );
#if ROCKETNET_DEV
    rocketnet_token_private_block_hook = NULL;
    rocketnet_unit_check( rn_zero_exit_seen == 1 );
    rocketnet_unit_check( rn_zero_exit_clean );
#endif // #if ROCKETNET_DEV
    rocketnet_unit_check( !opened_ok );
    rocketnet_unit_check( memcmp( &opened, &untouched, sizeof( opened ) ) == 0 );
}

REGISTER_UNIT_TEST( test_standard_connect_token_zero_fields );
