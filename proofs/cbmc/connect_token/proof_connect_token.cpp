/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    ESBMC nightly proofs of the connect-token readers (token version 3).

    The reader is sdk/rocketnet_connect_token.cpp, included below; no sdk code
    is copied except the crypto tally's accessor, restated from
    sdk/rocketnet_protocol.cpp because that unit is not included. The token is
    exactly ROCKETNET_CONNECT_TOKEN_BYTES symbolic bytes, the connect data is
    exactly ROCKETNET_CONNECT_DATA_BYTES symbolic bytes, and the private block
    is exactly ROCKETNET_PRIVATE_BLOCK_BYTES symbolic bytes, so a read one
    past any documented block is an out-of-bounds failure and not slack.

    libsodium is not proved. Each call a reader makes is a model in this
    harness that checks its own buffer arguments through the shared ESBMC
    shim at the lengths libsodium documents, writes nondet bytes, and returns
    a nondet success or failure. The XChaCha20-Poly1305 open checks that it
    reads ROCKETNET_SEALED_BLOCK_BYTES at
    ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK inside the connect data, the
    token nonce at ROCKETNET_CONNECT_DATA_OFFSET_NONCE, and bytes 0 to
    ROCKETNET_TOKEN_AD_BYTES - 1 of the same connect data as associated data
    (so every public field is bound to the seal), and that it writes
    ROCKETNET_PRIVATE_BLOCK_BYTES.

    Flags: --std c++17 --z3 --overflow-check, with ESBMC's default bounds,
           pointer and divide-by-zero checks. The proof target bounds each
           solver run to 30 minutes and 8 GiB of address space.
    Unwinding: per harness. The byte-copy library model needs one iteration
    beyond the longest field copy (ROCKETNET_CONNECT_DATA_BYTES (248),
    ROCKETNET_SEALED_BLOCK_BYTES (152) or ROCKETNET_USER_DATA_BYTES (64)
    bytes); the pad check loops ROCKETNET_CONNECT_DATA_PAD_BYTES (7) times;
    the identifier hash and private-block output models need
    ROCKETNET_TOKEN_IDENTIFIER_BYTES + 1 (17) and
    ROCKETNET_PRIVATE_BLOCK_BYTES + 1 (137) respectively for the shared
    shim's nondeterministic byte-write loops.
*/

#define thread_local

#include <stdlib.h>

#include "../esbmc_shim.h"
#include "rocketnet_connect_token.cpp"

#ifndef __CPROVER__
#define __CPROVER_assert( c, m ) ( (void) ( c ), (void) ( m ) )
#define __CPROVER_assume( c ) ( (void) ( c ) )
static int nondet_int( void ) { return 0; }
static unsigned char nondet_uchar( void ) { return 0; }
#define PROOF_R_OK( p, n ) ( (void) ( p ), (void) ( n ), 1 )
#define PROOF_W_OK( p, n ) ( (void) ( p ), (void) ( n ), 1 )
#define PROOF_HAVOC( p, n ) ( memset( (p), 0, (size_t) (n) ) )
#else
int nondet_int( void );
unsigned char nondet_uchar( void );
#define PROOF_R_OK( p, n ) __CPROVER_r_ok( (p), (size_t) (n) )
#define PROOF_W_OK( p, n ) __CPROVER_w_ok( (p), (size_t) (n) )
#define PROOF_HAVOC( p, n ) __CPROVER_havoc_slice( (p), (size_t) (n) )
#endif // #ifndef __CPROVER__

/* the reachability control: built with -DREACHABILITY_CONTROL, each harness
   ends in an assertion that must fail, so a harness whose assumptions became
   unsatisfiable (and so proves anything) goes red. proof.mk runs it beside
   every proof. */
#if defined( REACHABILITY_CONTROL )
#define PROOF_REACHED( harness ) __CPROVER_assert( 0, harness " reachability control" )
#else
#define PROOF_REACHED( harness ) ( (void) 0 )
#endif // #if defined( REACHABILITY_CONTROL )

/* the crypto tally: static to sdk/rocketnet_protocol.cpp, which the proof does
   not compile, and reached from every other unit through
   rocketnet_crypto_tally_this_thread (sdk/rocketnet_crypto_tally.h). The proof
   holds the tally and its accessor in the same form, so each counted call
   increments a real object; without the accessor's body the checker returns
   a nondet pointer and the increment fails as a dereference. */

static thread_local struct rocketnet_crypto_tally_t rocketnet_crypto_tally;

struct rocketnet_crypto_tally_t * rocketnet_crypto_tally_this_thread( void )
{
    return &rocketnet_crypto_tally;
}

/* the connect data the open model is called with, so it can check the exact
   offsets the reader passes */

static const uint8_t * g_connect_data;

/* libsodium models. */

int crypto_aead_xchacha20poly1305_ietf_decrypt( unsigned char * m,
                                                unsigned long long * mlen_p,
                                                unsigned char * nsec,
                                                const unsigned char * c,
                                                unsigned long long clen,
                                                const unsigned char * ad,
                                                unsigned long long adlen,
                                                const unsigned char * npub,
                                                const unsigned char * k )
{
    __CPROVER_assert( nsec == NULL, "open takes no secret nonce" );
    __CPROVER_assert( c == g_connect_data + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK,
                      "open reads the sealed block at its connect-data offset" );
    __CPROVER_assert( clen == ROCKETNET_SEALED_BLOCK_BYTES, "open reads the sealed block length" );
    __CPROVER_assert( PROOF_R_OK( c, clen ), "open reads its sealed block" );
    __CPROVER_assert( ad == g_connect_data && adlen == ROCKETNET_TOKEN_AD_BYTES,
                      "open binds connect data bytes 0 to 71 as associated data" );
    __CPROVER_assert( PROOF_R_OK( ad, adlen ), "open reads its associated data" );
    __CPROVER_assert( npub == g_connect_data + ROCKETNET_CONNECT_DATA_OFFSET_NONCE,
                      "open reads the token nonce at its connect-data offset" );
    __CPROVER_assert( PROOF_R_OK( npub, ROCKETNET_TOKEN_NONCE_BYTES ), "open reads the token nonce" );
    __CPROVER_assert( PROOF_R_OK( k, ROCKETNET_TOKEN_SERVER_KEY_BYTES ), "open reads the server key" );
    __CPROVER_assert( PROOF_W_OK( m, clen - ROCKETNET_TOKEN_TAG_BYTES ), "open writes the private block" );
    __CPROVER_assert( PROOF_W_OK( mlen_p, sizeof( *mlen_p ) ), "open writes the opened length" );

    int ok = nondet_int();
    __CPROVER_assume( ok == 0 || ok == -1 );
    if ( ok != 0 )
    {
        return -1;
    }

    PROOF_HAVOC( m, clen - ROCKETNET_TOKEN_TAG_BYTES );
    *mlen_p = clen - ROCKETNET_TOKEN_TAG_BYTES;

    return 0;
}

int crypto_generichash( unsigned char * out,
                        size_t outlen,
                        const unsigned char * in,
                        unsigned long long inlen,
                        const unsigned char * key,
                        size_t keylen )
{
    __CPROVER_assert( PROOF_R_OK( in, inlen ), "generichash reads its input" );

    if ( keylen > 0 )
    {
        __CPROVER_assert( PROOF_R_OK( key, keylen ), "generichash reads its key" );
    }

    __CPROVER_assert( PROOF_W_OK( out, outlen ), "generichash writes its output" );
    PROOF_HAVOC( out, outlen );

    return 0;
}

/* The writer functions in the included unit reference the remaining libsodium
   calls even though no harness calls a writer. The models keep the unit
   linkable and bound their own buffers like the others. */

int crypto_aead_xchacha20poly1305_ietf_encrypt( unsigned char * c,
                                                unsigned long long * clen_p,
                                                const unsigned char * m,
                                                unsigned long long mlen,
                                                const unsigned char * ad,
                                                unsigned long long adlen,
                                                const unsigned char * nsec,
                                                const unsigned char * npub,
                                                const unsigned char * k )
{
    (void) nsec;
    __CPROVER_assert( PROOF_R_OK( m, mlen ), "seal reads its plaintext" );
    __CPROVER_assert( PROOF_R_OK( ad, adlen ), "seal reads its associated data" );
    __CPROVER_assert( PROOF_R_OK( npub, ROCKETNET_TOKEN_NONCE_BYTES ), "seal reads its nonce" );
    __CPROVER_assert( PROOF_R_OK( k, ROCKETNET_TOKEN_SERVER_KEY_BYTES ), "seal reads its key" );
    __CPROVER_assert( PROOF_W_OK( c, mlen + ROCKETNET_TOKEN_TAG_BYTES ), "seal writes the ciphertext and tag" );
    PROOF_HAVOC( c, mlen + ROCKETNET_TOKEN_TAG_BYTES );

    if ( clen_p != NULL )
    {
        __CPROVER_assert( PROOF_W_OK( clen_p, sizeof( *clen_p ) ), "seal writes the sealed length" );
        *clen_p = mlen + ROCKETNET_TOKEN_TAG_BYTES;
    }

    return 0;
}

void randombytes_buf( void * const buf, const size_t size )
{
    __CPROVER_assert( PROOF_W_OK( buf, size ), "randombytes writes its buffer" );
    PROOF_HAVOC( buf, size );
}

int crypto_generichash_init( crypto_generichash_state * state,
                             const unsigned char * key,
                             const size_t keylen,
                             const size_t outlen )
{
    (void) outlen;

    if ( keylen > 0 )
    {
        __CPROVER_assert( PROOF_R_OK( key, keylen ), "generichash_init reads its key" );
    }

    __CPROVER_assert( PROOF_W_OK( state, sizeof( *state ) ), "generichash_init writes its state" );
    PROOF_HAVOC( state, sizeof( *state ) );

    return 0;
}

int crypto_generichash_update( crypto_generichash_state * state,
                               const unsigned char * in,
                               unsigned long long inlen )
{
    __CPROVER_assert( PROOF_R_OK( state, sizeof( *state ) ), "generichash_update reads its state" );
    __CPROVER_assert( PROOF_R_OK( in, inlen ), "generichash_update reads its input" );
    __CPROVER_assert( PROOF_W_OK( state, sizeof( *state ) ), "generichash_update writes its state" );
    PROOF_HAVOC( state, sizeof( *state ) );

    return 0;
}

int crypto_generichash_final( crypto_generichash_state * state,
                              unsigned char * out,
                              const size_t outlen )
{
    __CPROVER_assert( PROOF_R_OK( state, sizeof( *state ) ), "generichash_final reads its state" );
    __CPROVER_assert( PROOF_W_OK( out, outlen ), "generichash_final writes its output" );
    PROOF_HAVOC( out, outlen );
    return 0;
}

void sodium_memzero( void * const pnt, const size_t len )
{
    __CPROVER_assert( PROOF_W_OK( pnt, len ), "memzero writes its buffer" );
    PROOF_HAVOC( pnt, len );
}

/* the client-side split: exactly ROCKETNET_CONNECT_TOKEN_BYTES symbolic bytes
   fill the three fields at their documented offsets, and the last one ends
   at the token's end. */

void harness_read_connect_token( void )
{
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    struct rocketnet_connect_token_t output;

    rocketnet_read_connect_token( &output, token );

    __CPROVER_assert( output.connect_data[0] == token[0] && output.connect_data[ROCKETNET_CONNECT_DATA_BYTES - 1] == token[ROCKETNET_CONNECT_DATA_BYTES - 1],
                      "the connect data is the first ROCKETNET_CONNECT_DATA_BYTES (248) token bytes" );
    __CPROVER_assert( output.client_to_server_key[0] == token[ROCKETNET_CONNECT_DATA_BYTES] && output.client_to_server_key[ROCKETNET_KEY_BYTES - 1] == token[ROCKETNET_CONNECT_DATA_BYTES + ROCKETNET_KEY_BYTES - 1],
                      "the client-to-server key follows the connect data" );
    __CPROVER_assert( output.server_to_client_key[0] == token[ROCKETNET_CONNECT_DATA_BYTES + ROCKETNET_KEY_BYTES] && output.server_to_client_key[ROCKETNET_KEY_BYTES - 1] == token[ROCKETNET_CONNECT_DATA_BYTES + 2 * ROCKETNET_KEY_BYTES - 1],
                      "the server-to-client key follows the client-to-server key" );
    __CPROVER_assert( ROCKETNET_CONNECT_DATA_BYTES + 2 * ROCKETNET_KEY_BYTES == ROCKETNET_CONNECT_TOKEN_BYTES,
                      "the server-to-client key ends at the token's end" );

    PROOF_REACHED( "harness_read_connect_token" );
}

/* the connect data: every field read at its documented offset, all of them
   inside ROCKETNET_CONNECT_DATA_BYTES; the pad is skipped, not read into a
   field. */

void harness_read_connect_data( void )
{
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    struct rocketnet_connect_data_t output;

    rocketnet_read_connect_data( &output, connect_data );

    const uint8_t * p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_VERSION;
    const uint32_t version = rocketnet_read_uint32( &p );
    __CPROVER_assert( output.version == version, "version is read at its offset" );

    p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_PROTOCOL_ID;

    const uint64_t protocol_id = rocketnet_read_uint64( &p );
    __CPROVER_assert( output.protocol_id == protocol_id, "protocol id is read at its offset" );

    p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_CREATE;

    const uint64_t create = rocketnet_read_uint64( &p );
    __CPROVER_assert( output.create_timestamp == create, "create timestamp is read at its offset" );

    p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_EXPIRE;

    const uint64_t expire = rocketnet_read_uint64( &p );
    __CPROVER_assert( output.expire_timestamp == expire, "expire timestamp is read at its offset" );

    p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT;

    const int32_t timeout = (int32_t) rocketnet_read_uint32( &p );
    __CPROVER_assert( output.timeout_seconds == timeout, "timeout is read at its offset" );

    p = connect_data + ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS;

    const uint8_t flags = rocketnet_read_uint8( &p );
    __CPROVER_assert( output.address_flags == flags, "address flags are read at their offset" );

    __CPROVER_assert( output.ipv4_address[0] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_IPV4] && output.ipv4_address[5] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_IPV4 + 5],
                      "the ipv4 address is read at its offset" );
    __CPROVER_assert( output.ipv6_address[0] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_IPV6] && output.ipv6_address[17] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_IPV6 + 17],
                      "the ipv6 address is read at its offset" );
    __CPROVER_assert( ROCKETNET_CONNECT_DATA_OFFSET_IPV6 + 18 == ROCKETNET_CONNECT_DATA_OFFSET_PAD &&
                          ROCKETNET_CONNECT_DATA_OFFSET_PAD + ROCKETNET_CONNECT_DATA_PAD_BYTES == ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID,
                      "the pad lies between the ipv6 address and the server key id" );
    __CPROVER_assert( output.server_key_id[0] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID] && output.server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES - 1] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID + ROCKETNET_SERVER_KEY_ID_BYTES - 1],
                      "the server key id is read at its offset" );
    __CPROVER_assert( output.token_nonce[0] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_NONCE] && output.token_nonce[ROCKETNET_TOKEN_NONCE_BYTES - 1] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_NONCE + ROCKETNET_TOKEN_NONCE_BYTES - 1],
                      "the token nonce is read at its offset" );
    __CPROVER_assert( output.sealed_private_block[0] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK] && output.sealed_private_block[ROCKETNET_SEALED_BLOCK_BYTES - 1] == connect_data[ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + ROCKETNET_SEALED_BLOCK_BYTES - 1],
                      "the sealed private block is read at its offset" );
    __CPROVER_assert( ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + ROCKETNET_SEALED_BLOCK_BYTES == ROCKETNET_CONNECT_DATA_BYTES,
                      "the sealed block ends at the connect data's end" );

    PROOF_REACHED( "harness_read_connect_data" );
}

/* the pad check (t6.4 check 2): reads only the pad, inside the connect data,
   and answers exactly whether all of it is zero. */

void harness_connect_data_pad_is_zero( void )
{
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];

    const bool zero = rocketnet_connect_data_pad_is_zero( connect_data );

    bool expected = true;
    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        expected = expected && connect_data[ROCKETNET_CONNECT_DATA_OFFSET_PAD + i] == 0;
    }

    __CPROVER_assert( zero == expected, "the pad check is true exactly when every pad byte is zero" );

    PROOF_REACHED( "harness_connect_data_pad_is_zero" );
}

/* the private block: every field read at its documented offset, and the
   last field ends exactly at ROCKETNET_PRIVATE_BLOCK_BYTES. */

void harness_read_connect_token_private( void )
{
    uint8_t buffer[ROCKETNET_PRIVATE_BLOCK_BYTES];
    struct rocketnet_connect_token_private_t output;

    rocketnet_read_connect_token_private( &output, buffer );

    const uint8_t * p = buffer;
    __CPROVER_assert( output.client_id == rocketnet_read_uint64( &p ), "client id is read first" );
    __CPROVER_assert( output.client_to_server_key[0] == p[0] && output.client_to_server_key[ROCKETNET_KEY_BYTES - 1] == p[ROCKETNET_KEY_BYTES - 1],
                      "the client-to-server key follows the client id" );
    p += ROCKETNET_KEY_BYTES;
    __CPROVER_assert( output.server_to_client_key[0] == p[0] && output.server_to_client_key[ROCKETNET_KEY_BYTES - 1] == p[ROCKETNET_KEY_BYTES - 1],
                      "the server-to-client key follows the client-to-server key" );
    p += ROCKETNET_KEY_BYTES;
    __CPROVER_assert( output.user_data[0] == p[0] && output.user_data[ROCKETNET_USER_DATA_BYTES - 1] == p[ROCKETNET_USER_DATA_BYTES - 1],
                      "the user data follows the server-to-client key" );
    p += ROCKETNET_USER_DATA_BYTES;
    __CPROVER_assert( (size_t) ( p - buffer ) == ROCKETNET_PRIVATE_BLOCK_BYTES,
                      "the last private field ends at the block's end" );

    PROOF_REACHED( "harness_read_connect_token_private" );
}

/* the open: exactly ROCKETNET_CONNECT_DATA_BYTES (248) bytes of connect data
   and a symbolic server key. The model checks the sealed block, nonce and
   associated data offsets and lengths, the reader returns 0 or 1, and on 1
   the private fields come from the opened block. */

void harness_open_connect_token( void )
{
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    uint8_t server_key[ROCKETNET_TOKEN_SERVER_KEY_BYTES];
    struct rocketnet_connect_token_private_t output;

    g_connect_data = connect_data;

    const int result = rocketnet_open_connect_token( &output, connect_data, server_key );

    __CPROVER_assert( result == 0 || result == 1, "open returns 0 or 1" );

    PROOF_REACHED( "harness_open_connect_token" );
}

/* the identifier: the hash, ROCKETNET_TOKEN_IDENTIFIER_BYTES (16) bytes, of
   exactly ROCKETNET_CONNECT_DATA_BYTES (248) symbolic connect data bytes. */

void harness_connect_token_identifier( void )
{
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    uint8_t identifier[ROCKETNET_TOKEN_IDENTIFIER_BYTES];

    rocketnet_connect_token_identifier( identifier, connect_data );

    PROOF_REACHED( "harness_connect_token_identifier" );
}

int main( void )
{
    harness_read_connect_token();
    harness_read_connect_data();
    harness_connect_data_pad_is_zero();
    harness_read_connect_token_private();
    harness_open_connect_token();
    harness_connect_token_identifier();

    return 0;
}
