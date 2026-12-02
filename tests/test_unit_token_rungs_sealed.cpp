/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Second witnesses for admission rungs that one case each used to hold:
// the address flags (t6.2, t6.4 check 2, t12 rule 6), the connect data's zero
// pad (t1.4 rule 3, t6.2, t6.4 check 2), the server key id (t6.4 check 3,
// t12 rule 6), and the open of the sealed block (t6.4 check 4), which refuses
// a forgery and a token whose public bytes changed after sealing. The first
// witnesses edit bytes of a valid request, or set the first or last pad byte;
// these present tokens really sealed, each wrong in one field, through the
// whole request path past the cookie gate, and read the refusal off its own
// counter. So a removed rung shows here as an admitted token (a challenge) or
// as the refusal moving to a later rung. Unit cases: no socket, no clock, no
// sleep.

#include "sealed_token_harness.h"

#define check rocketnet_unit_check

// the harness writes the seal out itself, so it can forge and tamper; the
// control is that a valid spec is byte for byte the library's own mint

#if ROCKETNET_DEV

static void test_token_rung_harness_mint_is_the_library_mint()
{
    struct sealed_token_spec_t spec;
    sealed_token_spec_default( &spec, 7 );

    uint8_t harness_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    sealed_token_mint_token( &spec, harness_token );

    uint8_t library_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    check( rocketnet_write_connect_token_deterministic( &spec.token_fields, &spec.private_fields, rocketnet_test_server_key,
                                                        rocketnet_test_token_nonce, library_token ) == 1 );
    check( memcmp( harness_token, library_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == 0 );
    check( memcmp( harness_token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
}

REGISTER_UNIT_TEST( test_token_rung_harness_mint_is_the_library_mint );

#endif // #if ROCKETNET_DEV

// address flags: an unknown bit beside a valid family, an unknown bit alone,
// every bit, and no bit. Each token is sealed, names 203.0.113.10:40000 in
// its IPv4 field and is refused at the flags rung, not later.

static void test_token_rung_address_flags_sealed_tokens()
{
    struct sealed_token_spec_t spec;
    sealed_token_spec_default( &spec, 1 );
    sealed_token_expect_challenged( &spec );

    const uint8_t flags[4] = { 0x81, 0x04, 0xFF, 0x00 };
    for ( int i = 0; i < 4; i++ )
    {
        sealed_token_spec_default( &spec, 1 );
        spec.token_fields.address_flags = flags[i];
        sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_BAD_ADDRESS_FLAGS );
    }
}

REGISTER_UNIT_TEST( test_token_rung_address_flags_sealed_tokens );

// the zero pad: a middle byte with only its high bit set, and each byte of
// the pad set to 0xFF, each set before sealing so the seal itself would
// open. The refusal is counted with the version refusal, before the cookie
// gate's work.

static void test_token_rung_pad_sealed_tokens()
{
    struct sealed_token_spec_t spec;
    sealed_token_spec_default( &spec, 2 );
    spec.pad_index = ROCKETNET_CONNECT_DATA_PAD_BYTES / 2;
    spec.pad_value = 0x80;
    sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );
    sealed_token_expect_refused_unworked( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );

    // the seal is good: the pad alone refuses

    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( &spec, connect_data );
    struct rocketnet_connect_token_private_t opened;
    memset( &opened, 0, sizeof( opened ) );
    check( rocketnet_open_connect_token( &opened, connect_data, rocketnet_test_server_key ) == 1 );
    check( opened.client_id == 2 );

    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        sealed_token_spec_default( &spec, 2 );
        spec.pad_index = i;
        spec.pad_value = 0xFF;
        sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );
    }
}

REGISTER_UNIT_TEST( test_token_rung_pad_sealed_tokens );

// the server key id names another server. Two shapes: a token minted whole
// for that other server (its block sealed under that server's key), and a
// token that carries the other server's key id but whose block is sealed
// under this server's key, so it would open here. Both are refused at the key
// id rung, before the cookie gate's work, and neither reaches the handshake
// work budget, the per-source verify budget or the sealed block's open (the
// work is read in a development build; the budgets in every build).

static void test_token_rung_server_key_id_sealed_tokens()
{
    uint8_t other_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( other_id, rocketnet_test_other_server_key );
    check( memcmp( other_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) != 0 );

    struct sealed_token_spec_t spec;
    sealed_token_spec_default( &spec, 3 );
    spec.seal_key = rocketnet_test_other_server_key;
    spec.key_id_key = rocketnet_test_other_server_key;
    sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );
    sealed_token_expect_refused_unworked( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );

    sealed_token_spec_default( &spec, 3 );
    spec.key_id_key = rocketnet_test_other_server_key;
    sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );
    sealed_token_expect_refused_unworked( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );
}

REGISTER_UNIT_TEST( test_token_rung_server_key_id_sealed_tokens );

// one spec through a fresh server from one address, refused at the open: the
// open ran once and failed, the failure is charged to the source's verify
// budget, no claim is recorded, and nothing is admitted

static void token_rung_expect_not_opened( const struct sealed_token_spec_t * spec )
{
    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( spec, connect_data );

    struct rocketnet_connect_token_private_t opened;
    memset( &opened, 0x5a, sizeof( opened ) );
    check( rocketnet_open_connect_token( &opened, connect_data, rocketnet_test_server_key ) == 0 );
    check( opened.client_id == 0x5a5a5a5a5a5a5a5aULL );

    struct sealed_token_server_t test;
    sealed_token_server_setup( &test, rocketnet_test_server_key );

    struct rocketnet_address_t address;
    check( rocketnet_address_parse( &address, "198.51.100.7:56789" ) );

#if ROCKETNET_DEV
    rocketnet_crypto_tally_reset();
#endif // #if ROCKETNET_DEV

    check( sealed_token_send( &test, &address, connect_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 1 );
    check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] == 0 );
    check( test.server.counters->handshakes_processed_this_update == 1 );
    check( test.server.token_verify_budget.failure_count == 1 );
    check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    sealed_token_check_retired_counters_zero( &test );

#if ROCKETNET_DEV
    check( rocketnet_crypto_tally_get().token_open == 1 );
#endif // #if ROCKETNET_DEV

    // no claim was recorded: the same token from a second address is not
    // refused as already claimed; it reaches the open and fails it again

    struct rocketnet_address_t second;
    check( rocketnet_address_parse( &second, "198.51.100.8:56789" ) );
    check( sealed_token_send( &test, &second, connect_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED] == 0 );
    check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 2 );

    sealed_token_server_teardown( &test );
}

// a forgery: the token carries this server's key id, every public field is
// valid, and the block is sealed under another key. Only the open refuses it.

static void test_token_rung_forged_sealed_token()
{
    struct sealed_token_spec_t spec;
    sealed_token_spec_default( &spec, 4 );
    sealed_token_expect_challenged( &spec );

    sealed_token_spec_forged( &spec, 4 );
    sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );
    token_rung_expect_not_opened( &spec );
}

REGISTER_UNIT_TEST( test_token_rung_forged_sealed_token );

// a public byte changed after sealing, in a field no earlier rung reads
// against this request (the expiry by one second, the timeout by one second,
// the IPv6 address the IPv4 arrival never reads), in the nonce, and in the
// sealed block's first byte and its tag's last. The associated data and the
// nonce bind them all, so each is refused at the open; the same token
// untouched is challenged.

static void test_token_rung_public_bytes_tampered_after_sealing()
{
    const int offsets[6] = {
        ROCKETNET_CONNECT_DATA_OFFSET_EXPIRE,
        ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT,
        ROCKETNET_CONNECT_DATA_OFFSET_IPV6,
        ROCKETNET_CONNECT_DATA_OFFSET_NONCE,
        ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK,
        ROCKETNET_CONNECT_DATA_BYTES - 1,
    };

    for ( int i = 0; i < 6; i++ )
    {
        struct sealed_token_spec_t spec;
        sealed_token_spec_default( &spec, 5 );
        sealed_token_expect_challenged( &spec );

        spec.tamper_offset = offsets[i];
        spec.tamper_xor = 0x01;
        sealed_token_expect_refused( &spec, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );
        token_rung_expect_not_opened( &spec );
    }
}

REGISTER_UNIT_TEST( test_token_rung_public_bytes_tampered_after_sealing );
