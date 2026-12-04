/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_connect_token.h"
#include "rocketnet_crypto_tally.h"
#include "rocketnet_read_write.h"
#include "rocketnet_address.h"
#include "rocketnet_internal.h"
#include "rocketnet_test_seams.h"

#include <sodium.h>
#include <string.h>

void rocketnet_write_connect_token_private( const struct rocketnet_connect_token_private_t * input, uint8_t * buffer )
{
    uint8_t * p = buffer;
    rocketnet_write_uint64( &p, input->client_id );
    rocketnet_write_bytes( &p, input->client_to_server_key, ROCKETNET_KEY_BYTES );
    rocketnet_write_bytes( &p, input->server_to_client_key, ROCKETNET_KEY_BYTES );
    rocketnet_write_bytes( &p, input->user_data, ROCKETNET_USER_DATA_BYTES );
    rocketnet_assert( p - buffer == ROCKETNET_PRIVATE_BLOCK_BYTES );
}

void rocketnet_read_connect_token_private( struct rocketnet_connect_token_private_t * output, const uint8_t * buffer )
{
    const uint8_t * p = buffer;
    output->client_id = rocketnet_read_uint64( &p );
    rocketnet_read_bytes( &p, output->client_to_server_key, ROCKETNET_KEY_BYTES );
    rocketnet_read_bytes( &p, output->server_to_client_key, ROCKETNET_KEY_BYTES );
    rocketnet_read_bytes( &p, output->user_data, ROCKETNET_USER_DATA_BYTES );
}

void rocketnet_write_connect_data( const struct rocketnet_connect_data_t * input, uint8_t * buffer )
{
    uint8_t * p = buffer;
    rocketnet_write_uint32( &p, input->version );
    rocketnet_write_uint64( &p, input->protocol_id );
    rocketnet_write_uint64( &p, input->create_timestamp );
    rocketnet_write_uint64( &p, input->expire_timestamp );
    rocketnet_write_uint32( &p, (uint32_t) input->timeout_seconds );
    rocketnet_write_uint8( &p, input->address_flags );
    rocketnet_write_bytes( &p, input->ipv4_address, 6 );
    rocketnet_write_bytes( &p, input->ipv6_address, 18 );
    rocketnet_write_zero_bytes( &p, ROCKETNET_CONNECT_DATA_PAD_BYTES );
    rocketnet_write_bytes( &p, input->server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );
    rocketnet_write_bytes( &p, input->token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    rocketnet_write_bytes( &p, input->sealed_private_block, ROCKETNET_SEALED_BLOCK_BYTES );
    rocketnet_assert( p - buffer == ROCKETNET_CONNECT_DATA_BYTES );
}

void rocketnet_read_connect_data( struct rocketnet_connect_data_t * output, const uint8_t * buffer )
{
    const uint8_t * p = buffer;
    output->version = rocketnet_read_uint32( &p );
    output->protocol_id = rocketnet_read_uint64( &p );
    output->create_timestamp = rocketnet_read_uint64( &p );
    output->expire_timestamp = rocketnet_read_uint64( &p );
    output->timeout_seconds = (int32_t) rocketnet_read_uint32( &p );
    output->address_flags = rocketnet_read_uint8( &p );
    rocketnet_read_bytes( &p, output->ipv4_address, 6 );
    rocketnet_read_bytes( &p, output->ipv6_address, 18 );
    p += ROCKETNET_CONNECT_DATA_PAD_BYTES;
    rocketnet_read_bytes( &p, output->server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );
    rocketnet_read_bytes( &p, output->token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    rocketnet_read_bytes( &p, output->sealed_private_block, ROCKETNET_SEALED_BLOCK_BYTES );
}

bool rocketnet_connect_data_pad_is_zero( const uint8_t * connect_data )
{
    rocketnet_assert( connect_data );

    uint8_t any = 0;
    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        any |= connect_data[ROCKETNET_CONNECT_DATA_OFFSET_PAD + i];
    }
    return any == 0;
}

bool rocketnet_connect_data_version_is_current( const uint8_t * connect_data )
{
    // t6.4 check 1 (proofs/tla/RNConnectToken.tla Admits, the ver conjunct: a token of
    // an earlier version is a Refuse, whatever its seal): the version field is
    // this wire version. A version 2 token is refused here, before any other
    // field is read.

    rocketnet_assert( connect_data );

    const uint8_t * p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_VERSION;
    return rocketnet_read_uint32( &p ) == ROCKETNET_WIRE_VERSION;
}

bool rocketnet_connect_data_names_server_key( const uint8_t * connect_data, const uint8_t * server_key_id )
{
    // t6.4 check 3 (proofs/tla/RNConnectToken.tla Admits, the kid conjunct: another
    // server's key id is a Refuse): the token's server key id is this
    // server's. A plain memcmp, not sodium_memcmp: the key id is public (it is
    // in every token minted for this server, and is a hash of the key) and
    // the other operand is the sender's own bytes, so an early exit leaks
    // nothing. Not authorization: the open is.

    rocketnet_assert( connect_data );
    rocketnet_assert( server_key_id );

    return memcmp( connect_data + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0;
}

bool rocketnet_connect_data_names_port_zero( const struct rocketnet_connect_data_t * fields )
{
    rocketnet_assert( fields );

    // each port is the address's last two bytes, little-endian

    const bool ipv4_port_zero = fields->ipv4_address[4] == 0 && fields->ipv4_address[5] == 0;
    const bool ipv6_port_zero = fields->ipv6_address[16] == 0 && fields->ipv6_address[17] == 0;

    return ( ( fields->address_flags & ROCKETNET_ADDRESS_FLAG_IPV4 ) != 0 && ipv4_port_zero ) ||
           ( ( fields->address_flags & ROCKETNET_ADDRESS_FLAG_IPV6 ) != 0 && ipv6_port_zero );
}

// t6.6 labels, from the t3 table: 8 ASCII bytes each, no terminator hashed
ROCKETNET_STATIC_ASSERT( sizeof( ROCKETNET_SERVER_KEY_DERIVATION_LABEL ) == ROCKETNET_SERVER_KEY_LABEL_BYTES + 1, "the derivation label is 8 bytes" );
ROCKETNET_STATIC_ASSERT( sizeof( ROCKETNET_SERVER_KEY_ID_LABEL ) == ROCKETNET_SERVER_KEY_LABEL_BYTES + 1, "the key id label is 8 bytes" );

void rocketnet_server_key_id( uint8_t * server_key_id, const uint8_t * server_key )
{
    // t6.6 rule 3: the first 8 bytes of unkeyed BLAKE2b-256 over "RKTNKYID" || server key

    uint8_t hash[32];
    crypto_generichash_state state;
    crypto_generichash_init( &state, NULL, 0, sizeof( hash ) );
    crypto_generichash_update( &state, (const uint8_t *) ROCKETNET_SERVER_KEY_ID_LABEL, ROCKETNET_SERVER_KEY_LABEL_BYTES );
    crypto_generichash_update( &state, server_key, ROCKETNET_TOKEN_SERVER_KEY_BYTES );
    crypto_generichash_final( &state, hash, sizeof( hash ) );
    memcpy( server_key_id, hash, ROCKETNET_SERVER_KEY_ID_BYTES );
    sodium_memzero( &state, sizeof( state ) );
}

// The associated data of the seal: connect data bytes 0 to 71 (t6.2). The
// trace check's plant (ROCKETNET_CONNECT_TOKEN_PLANT, built only into
// tla_trace_plant_connect_token by tests/tla_trace_connect_token.cpp)
// is the defect MCRNConnectTokenBrokenNoAD.cfg names: the writer seals and the
// open opens with no associated data, so a public field rewritten after
// minting still opens.
#if defined( ROCKETNET_CONNECT_TOKEN_PLANT )
#define ROCKETNET_TOKEN_SEAL_AD_BYTES 0
#else  // #if defined( ROCKETNET_CONNECT_TOKEN_PLANT )
#define ROCKETNET_TOKEN_SEAL_AD_BYTES ROCKETNET_TOKEN_AD_BYTES
#endif // #if defined( ROCKETNET_CONNECT_TOKEN_PLANT )

static int rocketnet_write_connect_token_with_nonce( const struct rocketnet_connect_data_t * fields,
                                                     const struct rocketnet_connect_token_private_t * private_fields,
                                                     const uint8_t * server_key,
                                                     const uint8_t * token_nonce,
                                                     uint8_t * token )
{
    // the one writer behind both entry points (proofs/tla/RNConnectToken.tla Mint): the
    // connect data with the key id of server_key and the given nonce, then the
    // private block sealed in place under server_key with bytes 0 to 71 as
    // associated data, then the clear keys

    int result = 0;

    struct rocketnet_connect_data_t connect_data = *fields;
    rocketnet_server_key_id( connect_data.server_key_id, server_key );
    memcpy( connect_data.token_nonce, token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    memset( connect_data.sealed_private_block, 0, sizeof( connect_data.sealed_private_block ) );
    rocketnet_write_connect_data( &connect_data, token );

    uint8_t private_block[ROCKETNET_PRIVATE_BLOCK_BYTES];
    rocketnet_write_connect_token_private( private_fields, private_block );

    unsigned long long sealed_bytes = 0;
    if ( crypto_aead_xchacha20poly1305_ietf_encrypt( token + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK, &sealed_bytes,
                                                     private_block, ROCKETNET_PRIVATE_BLOCK_BYTES,
                                                     token, ROCKETNET_TOKEN_SEAL_AD_BYTES,
                                                     NULL, token_nonce, server_key ) != 0 ||
         sealed_bytes != ROCKETNET_SEALED_BLOCK_BYTES )
    {
        goto out;
    }

    {
        uint8_t * p = token + ROCKETNET_CONNECT_DATA_BYTES;
        rocketnet_write_bytes( &p, private_fields->client_to_server_key, ROCKETNET_KEY_BYTES );
        rocketnet_write_bytes( &p, private_fields->server_to_client_key, ROCKETNET_KEY_BYTES );
        rocketnet_assert( p - token == ROCKETNET_CONNECT_TOKEN_BYTES );
    }

    result = 1;

out:
    // the wipe runs on every path out, and nothing outside this call observes
    // the staging

    sodium_memzero( private_block, sizeof( private_block ) );
    return result;
}

int rocketnet_write_connect_token( const struct rocketnet_connect_data_t * fields,
                                   const struct rocketnet_connect_token_private_t * private_fields,
                                   const uint8_t * server_key,
                                   uint8_t * token )
{
    // t6.5 rule 3: a fresh nonce from a cryptographically secure source for every token

    uint8_t token_nonce[ROCKETNET_TOKEN_NONCE_BYTES];
    randombytes_buf( token_nonce, sizeof( token_nonce ) );
    return rocketnet_write_connect_token_with_nonce( fields, private_fields, server_key, token_nonce, token );
}

#if ROCKETNET_DEV

int rocketnet_write_connect_token_deterministic( const struct rocketnet_connect_data_t * fields,
                                                 const struct rocketnet_connect_token_private_t * private_fields,
                                                 const uint8_t * server_key,
                                                 const uint8_t * token_nonce,
                                                 uint8_t * token )
{
    // TEST-ONLY: exists for standard/vectors/connect_token_v3.json; see the header

    if ( token_nonce == NULL )
    {
        return 0;
    }

    return rocketnet_write_connect_token_with_nonce( fields, private_fields, server_key, token_nonce, token );
}

#endif // #if ROCKETNET_DEV

enum rocketnet_status_t rocketnet_generate_key( uint8_t * key )
{
    if ( !rocketnet_api_null_guard( key ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( !rocketnet_crypto_acquire() )
    {
        return ROCKETNET_STATUS_CRYPTO_INIT_FAILED;
    }

    randombytes_buf( key, ROCKETNET_SERVER_KEY_BYTES );
    rocketnet_crypto_release();

    return ROCKETNET_STATUS_OK;
}

enum rocketnet_status_t rocketnet_derive_server_key( const uint8_t * master_key, const uint8_t * server_id, int server_id_bytes, uint8_t * server_key )
{
    if ( !rocketnet_api_null_guard( master_key ) || !rocketnet_api_null_guard( server_id ) || !rocketnet_api_null_guard( server_key ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( server_id_bytes < 1 || server_id_bytes > ROCKETNET_SERVER_ID_MAX_BYTES )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( !rocketnet_crypto_acquire() )
    {
        return ROCKETNET_STATUS_CRYPTO_INIT_FAILED;
    }

    // t6.6 form 1: BLAKE2b-256 keyed by the master key over "RKTNSKEY" || server id

    crypto_generichash_state state;
    int result = crypto_generichash_init( &state, master_key, ROCKETNET_MASTER_KEY_BYTES, ROCKETNET_SERVER_KEY_BYTES );
    result |= crypto_generichash_update( &state, (const uint8_t *) ROCKETNET_SERVER_KEY_DERIVATION_LABEL, ROCKETNET_SERVER_KEY_LABEL_BYTES );
    result |= crypto_generichash_update( &state, server_id, (unsigned long long) server_id_bytes );
    result |= crypto_generichash_final( &state, server_key, ROCKETNET_SERVER_KEY_BYTES );
    sodium_memzero( &state, sizeof( state ) );
    rocketnet_crypto_release();

    if ( result != 0 )
    {
        sodium_memzero( server_key, ROCKETNET_SERVER_KEY_BYTES );
        return ROCKETNET_STATUS_CRYPTO_INIT_FAILED;
    }

    return ROCKETNET_STATUS_OK;
}

enum rocketnet_status_t rocketnet_write_production_connect_token( const uint8_t * server_key,
                                                                  uint64_t protocol_id,
                                                                  const char * const * server_address_strings,
                                                                  int server_address_count,
                                                                  uint64_t client_id,
                                                                  uint64_t create_timestamp,
                                                                  uint64_t expire_timestamp,
                                                                  int32_t timeout_seconds,
                                                                  const uint8_t * user_data,
                                                                  uint8_t * connect_token,
                                                                  size_t connect_token_bytes )
{
    if ( !rocketnet_api_null_guard( server_key ) ||
         !rocketnet_api_null_guard( server_address_strings ) ||
         !rocketnet_api_null_guard( connect_token ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( server_address_count < 1 || server_address_count > 2 )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( connect_token_bytes < ROCKETNET_CONNECT_TOKEN_BYTES )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( protocol_id == 0 )
    {
        return ROCKETNET_STATUS_INVALID_PROTOCOL_ID;
    }

    // every endpoint refuses these: a production server refuses a timeout of zero or below (t13.2),
    // and a token whose expire is at or before its create is already expired when it is made

    if ( timeout_seconds <= 0 || expire_timestamp <= create_timestamp )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    struct rocketnet_connect_data_t fields;
    memset( &fields, 0, sizeof( fields ) );
    fields.version = ROCKETNET_WIRE_VERSION;
    fields.protocol_id = protocol_id;
    fields.create_timestamp = create_timestamp;
    fields.expire_timestamp = expire_timestamp;
    fields.timeout_seconds = timeout_seconds;

    for ( int i = 0; i < server_address_count; i++ )
    {
        if ( !rocketnet_api_null_guard( server_address_strings[i] ) )
        {
            return ROCKETNET_STATUS_INVALID_ARGUMENT;
        }

        struct rocketnet_address_t address;
        if ( !rocketnet_address_parse( &address, server_address_strings[i] ) )
        {
            return ROCKETNET_STATUS_INVALID_ADDRESS;
        }

        // a token naming port 0 names no server: refuse the address before
        // any field is written

        if ( address.port == 0 )
        {
            return ROCKETNET_STATUS_INVALID_ADDRESS;
        }

        uint8_t * p;
        if ( address.type == ROCKETNET_ADDRESS_IPV4 )
        {
            if ( fields.address_flags & ROCKETNET_ADDRESS_FLAG_IPV4 )
            {
                return ROCKETNET_STATUS_INVALID_ARGUMENT;
            }

            fields.address_flags |= ROCKETNET_ADDRESS_FLAG_IPV4;
            p = fields.ipv4_address;
            rocketnet_write_bytes( &p, address.data.ipv4, 4 );
            rocketnet_write_uint16( &p, address.port );
        }
        else if ( address.type == ROCKETNET_ADDRESS_IPV6 )
        {
            if ( fields.address_flags & ROCKETNET_ADDRESS_FLAG_IPV6 )
            {
                return ROCKETNET_STATUS_INVALID_ARGUMENT;
            }

            fields.address_flags |= ROCKETNET_ADDRESS_FLAG_IPV6;
            p = fields.ipv6_address;

            for ( int j = 0; j < 8; j++ )
            {
                rocketnet_write_uint16( &p, address.data.ipv6[j] );
            }

            rocketnet_write_uint16( &p, address.port );
        }
        else
        {
            return ROCKETNET_STATUS_INVALID_ADDRESS;
        }
    }

    if ( !rocketnet_crypto_acquire() )
    {
        return ROCKETNET_STATUS_CRYPTO_INIT_FAILED;
    }

    struct rocketnet_connect_token_private_t private_fields;
    memset( &private_fields, 0, sizeof( private_fields ) );
    private_fields.client_id = client_id;
    randombytes_buf( private_fields.client_to_server_key, ROCKETNET_KEY_BYTES );
    randombytes_buf( private_fields.server_to_client_key, ROCKETNET_KEY_BYTES );

    if ( user_data != NULL )
    {
        memcpy( private_fields.user_data, user_data, ROCKETNET_USER_DATA_BYTES );
    }

    // the writer draws the token nonce, so the hold covers it
    const int result = rocketnet_write_connect_token( &fields, &private_fields, server_key, connect_token );
    rocketnet_crypto_release();

    sodium_memzero( &private_fields, sizeof( private_fields ) );

    return result ? ROCKETNET_STATUS_OK : ROCKETNET_STATUS_CRYPTO_INIT_FAILED;
}

void rocketnet_read_connect_token( struct rocketnet_connect_token_t * output, const uint8_t * token )
{
    const uint8_t * p = token;
    rocketnet_read_bytes( &p, output->connect_data, ROCKETNET_CONNECT_DATA_BYTES );
    rocketnet_read_bytes( &p, output->client_to_server_key, ROCKETNET_KEY_BYTES );
    rocketnet_read_bytes( &p, output->server_to_client_key, ROCKETNET_KEY_BYTES );
}

// The private block seam, compiled into the unit suite's hook library only
// (ROCKETNET_DEV): rocketnet_open_connect_token hands its private block
// staging to the hook as it enters (at_exit 0, so a unit case can plant a
// canary in it) and on each of its exits (at_exit 1, so the case reads what
// the staging still holds) (test_unit_secrets_wiped.cpp).
#if ROCKETNET_DEV
void ( *rocketnet_token_private_block_hook )( uint8_t * block, int bytes, int at_exit ) = NULL;
#define ROCKETNET_TOKEN_PRIVATE_BLOCK_SEEN( block, bytes, at_exit ) do { if ( rocketnet_token_private_block_hook ) { rocketnet_token_private_block_hook( block, bytes, at_exit ); } } while ( 0 )
#else
#define ROCKETNET_TOKEN_PRIVATE_BLOCK_SEEN( block, bytes, at_exit ) do {} while ( 0 )
#endif // #if ROCKETNET_DEV

int rocketnet_open_connect_token( struct rocketnet_connect_token_private_t * output,
                                  const uint8_t * connect_data,
                                  const uint8_t * server_key )
{
    // t6.4 check 4 (proofs/tla/RNConnectToken.tla Admit, the Opens conjunct): the seal
    // opens under this server's key, with the token nonce and bytes 0 to 71
    // of the connect data as associated data. A token for another server, or
    // one whose public bytes changed after minting, does not open.

    uint8_t private_block[ROCKETNET_PRIVATE_BLOCK_BYTES];
    ROCKETNET_TOKEN_PRIVATE_BLOCK_SEEN( private_block, (int) sizeof( private_block ), 0 );

    ROCKETNET_CRYPTO_TALLY( token_open );

    unsigned long long opened_bytes = 0;
    if ( crypto_aead_xchacha20poly1305_ietf_decrypt( private_block, &opened_bytes, NULL,
                                                     connect_data + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK,
                                                     ROCKETNET_SEALED_BLOCK_BYTES,
                                                     connect_data, ROCKETNET_TOKEN_SEAL_AD_BYTES,
                                                     connect_data + ROCKETNET_CONNECT_DATA_OFFSET_NONCE,
                                                     server_key ) != 0 ||
         opened_bytes != ROCKETNET_PRIVATE_BLOCK_BYTES )
    {
        // the refused exit wipes the staging as the open exit does

        sodium_memzero( private_block, sizeof( private_block ) );
        ROCKETNET_TOKEN_PRIVATE_BLOCK_SEEN( private_block, (int) sizeof( private_block ), 1 );
        return 0;
    }

    rocketnet_read_connect_token_private( output, private_block );
    sodium_memzero( private_block, sizeof( private_block ) );
    ROCKETNET_TOKEN_PRIVATE_BLOCK_SEEN( private_block, (int) sizeof( private_block ), 1 );

    return 1;
}

void rocketnet_connect_token_identifier( uint8_t * identifier, const uint8_t * connect_data )
{
    crypto_generichash( identifier, ROCKETNET_TOKEN_IDENTIFIER_BYTES,
                        connect_data, ROCKETNET_CONNECT_DATA_BYTES,
                        NULL, 0 );
}

// the published development server key, from the standard (t19.2), byte for
// byte, and its key id (the t6.server-key-id vector) -- the test suite
// asserts the key equals the vector copy and the id is its id, so neither
// can drift

const uint8_t rocketnet_dev_server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES] = {
    0xe7, 0xfc, 0xff, 0xd4, 0x63, 0xbf, 0xf9, 0x25
};

bool rocketnet_server_key_id_is_dev( const uint8_t * server_key_id )
{
    return memcmp( server_key_id, rocketnet_dev_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0;
}

#if ROCKETNET_DEV
const uint8_t rocketnet_dev_server_key[ROCKETNET_TOKEN_SERVER_KEY_BYTES] = {
    0xd7, 0x80, 0x35, 0x84, 0xca, 0x62, 0x86, 0x1b, 0x1f, 0x23, 0x22, 0x1b,
    0xc1, 0xc0, 0xac, 0xde, 0xb0, 0x48, 0x17, 0x51, 0x11, 0xea, 0x1b, 0xda,
    0x15, 0x4f, 0x74, 0x8e, 0x65, 0x08, 0x4e, 0x80
};

// the development token: the production writer over the published development
// keys, protocol id, lifetimes and one server address. A token naming port 0
// is refused, as the production writer refuses it.

enum rocketnet_status_t rocketnet_write_test_connect_token( const char * server_address_string,
                                                            uint64_t client_id,
                                                            uint64_t current_timestamp,
                                                            uint8_t * connect_token,
                                                            size_t connect_token_bytes )
{
    if ( !rocketnet_api_null_guard( server_address_string ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( connect_token && connect_token_bytes < ROCKETNET_CONNECT_TOKEN_BYTES )
    {
        rocketnet_error( "test connect token refused: the buffer is %d bytes, not the %d a token needs", (int) connect_token_bytes, ROCKETNET_CONNECT_TOKEN_BYTES );
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    const char * const addresses[1] = { server_address_string };

    return rocketnet_write_production_connect_token( rocketnet_dev_server_key, ROCKETNET_DEV_PROTOCOL_ID,
                                                     addresses, 1, client_id,
                                                     current_timestamp, current_timestamp + ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS,
                                                     ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS, NULL,
                                                     connect_token, connect_token_bytes );
}

enum rocketnet_status_t rocketnet_create_dev_connect_token( const char * server_address_ipv4,
                                                            const char * server_address_ipv6,
                                                            int expire_seconds,
                                                            int timeout_seconds,
                                                            uint64_t client_id,
                                                            uint64_t protocol_id,
                                                            uint64_t unix_timestamp,
                                                            const uint8_t * user_data,
                                                            char * connect_token )
{
    // the public development token: rocketnet_create_connect_token under the
    // published development server key

    struct rocketnet_connect_token_config_t config;
    rocketnet_connect_token_default_config( &config );
    memcpy( config.server_key, rocketnet_dev_server_key, sizeof( config.server_key ) );
    config.server_address_ipv4 = server_address_ipv4;
    config.server_address_ipv6 = server_address_ipv6;
    config.client_id = client_id;
    config.protocol_id = protocol_id;
    if ( user_data )
    {
        memcpy( config.user_data, user_data, sizeof( config.user_data ) );
    }
    config.expire_seconds = expire_seconds;
    config.timeout_seconds = timeout_seconds;
    config.unix_timestamp = unix_timestamp;

    const enum rocketnet_status_t status = rocketnet_create_connect_token( &config, connect_token );

    sodium_memzero( &config, sizeof( config ) );

    return status;
}
#endif // #if ROCKETNET_DEV
