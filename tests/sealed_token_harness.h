/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// A server request-path harness for connect tokens built field by field and
// then sealed (TRANSPORT.md t6), so a case can present a token that is wrong
// in exactly one way. A token is minted under a chosen server key with a
// chosen nonce, so it is the same bytes on every run and a case's outcome
// never depends on a random draw. The seal is written out here with the AEAD
// itself (XChaCha20-Poly1305, connect data bytes 0 to 71 as associated
// data), in every build, so a case can also:
//  - forge a token: sealed under another key while carrying the key id of
//    the server it is sent to (seal_key differs from key_id_key);
//  - name another server: carry another key's id (key_id_key);
//  - set a byte of the connect data's zero pad before sealing (pad_index);
//  - change a public byte after sealing (tamper_offset, tamper_xor).
// The request carries a return cookie valid for its source address and salt,
// so it reaches every rung past the cookie gate. Time is an argument: the
// token clock is ROCKETNET_TEST_CREATE_TS and the server clock starts at
// 1000.0. Nothing here opens a socket, sleeps or reads a clock.

#pragma once

#ifndef ROCKETNET_TESTS_SEALED_TOKEN_HARNESS_H
#define ROCKETNET_TESTS_SEALED_TOKEN_HARNESS_H

#include "test_unit_registry.h"

#include "rocketnet_server_protocol.h"
#include "rocketnet_encryption_map.h"
#include "rocketnet_client_slots.h"
#include "rocketnet_token_tables.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_protocol.h"
#include "rocketnet_address.h"
#include "rocketnet_read_write.h"
#include "rocketnet_counters.h"
#include "rocketnet_test_vectors.h"
#include "rocketnet_server.h"
#include "rocketnet_ack.h"
#include "rocketnet_crypto_tally.h"

#if defined( ROCKETNET_USE_SYSTEM_SODIUM )
#include <sodium.h>
#else
#include "../sodium/sodium.h"
#endif // #if defined( ROCKETNET_USE_SYSTEM_SODIUM )

#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct sealed_token_server_t
{
    struct rocketnet_server_protocol_t server;
    struct rocketnet_counters_t counters;
    uint64_t cookie_reply_sources[64];
};

// one token, field by field, and the one thing wrong with it. The defaults
// (sealed_token_spec_default) are a valid token for the harness server:
// sealed under rocketnet_test_server_key, carrying its key id, with
// rocketnet_test_token_nonce, the zero pad zero and nothing tampered.

struct sealed_token_spec_t
{
    struct rocketnet_connect_data_t token_fields;               // public fields; server_key_id, token_nonce and sealed_private_block are filled at mint
    struct rocketnet_connect_token_private_t private_fields;
    const uint8_t * seal_key;                                   // the key the private block is sealed under
    const uint8_t * key_id_key;                                 // the key whose id the token carries
    uint8_t token_nonce[ROCKETNET_TOKEN_NONCE_BYTES];
    int pad_index;                                              // a zero pad byte set before sealing; -1 leaves the pad zero
    uint8_t pad_value;
    int tamper_offset;                                          // a connect data byte changed after sealing; -1 changes nothing
    uint8_t tamper_xor;
};

static inline void sealed_token_spec_default( struct sealed_token_spec_t * spec, uint64_t client_id )
{
    memset( spec, 0, sizeof( *spec ) );

    struct rocketnet_connect_data_t * s = &spec->token_fields;
    s->version = ROCKETNET_WIRE_VERSION;
    s->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    s->create_timestamp = ROCKETNET_TEST_CREATE_TS;
    s->expire_timestamp = ROCKETNET_TEST_EXPIRE_TS;
    s->timeout_seconds = ROCKETNET_TEST_TIMEOUT;
    s->address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    const uint8_t server_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };     // 203.0.113.10:40000
    memcpy( s->ipv4_address, server_address, 6 );

    struct rocketnet_connect_token_private_t * p = &spec->private_fields;
    p->client_id = client_id;
    memcpy( p->client_to_server_key, rocketnet_test_token_c2s_key, 32 );
    memcpy( p->server_to_client_key, rocketnet_test_token_s2c_key, 32 );

    spec->seal_key = rocketnet_test_server_key;
    spec->key_id_key = rocketnet_test_server_key;
    memcpy( spec->token_nonce, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    spec->pad_index = -1;
    spec->tamper_offset = -1;
}

// a forgery: the token carries the harness server's key id but its block is
// sealed under another key, so it reaches the open and fails there

static inline void sealed_token_spec_forged( struct sealed_token_spec_t * spec, uint64_t client_id )
{
    sealed_token_spec_default( spec, client_id );
    spec->seal_key = rocketnet_test_other_server_key;
}

// the connect data the spec describes: written with the key id of
// key_id_key and the spec's nonce, the pad byte set, the private block sealed
// under seal_key with bytes 0 to 71 as associated data, then the tamper

static inline void sealed_token_mint( const struct sealed_token_spec_t * spec, uint8_t * connect_data )
{
    struct rocketnet_connect_data_t fields = spec->token_fields;
    rocketnet_server_key_id( fields.server_key_id, spec->key_id_key );
    memcpy( fields.token_nonce, spec->token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    memset( fields.sealed_private_block, 0, sizeof( fields.sealed_private_block ) );
    rocketnet_write_connect_data( &fields, connect_data );

    if ( spec->pad_index >= 0 )
    {
        rocketnet_unit_check( spec->pad_index < ROCKETNET_CONNECT_DATA_PAD_BYTES );
        connect_data[ROCKETNET_CONNECT_DATA_OFFSET_PAD + spec->pad_index] = spec->pad_value;
    }

    uint8_t private_block[ROCKETNET_PRIVATE_BLOCK_BYTES];
    rocketnet_write_connect_token_private( &spec->private_fields, private_block );

    unsigned long long sealed_bytes = 0;
    rocketnet_unit_check( crypto_aead_xchacha20poly1305_ietf_encrypt( connect_data + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK, &sealed_bytes,
                                                                      private_block, ROCKETNET_PRIVATE_BLOCK_BYTES,
                                                                      connect_data, ROCKETNET_TOKEN_AD_BYTES,
                                                                      NULL, spec->token_nonce, spec->seal_key ) == 0 );
    rocketnet_unit_check( sealed_bytes == ROCKETNET_SEALED_BLOCK_BYTES );

    if ( spec->tamper_offset >= 0 )
    {
        rocketnet_unit_check( spec->tamper_offset < ROCKETNET_CONNECT_DATA_BYTES );
        connect_data[spec->tamper_offset] ^= spec->tamper_xor;
    }
}

// the whole token: the connect data, then the clear keys

static inline void sealed_token_mint_token( const struct sealed_token_spec_t * spec, uint8_t * token )
{
    sealed_token_mint( spec, token );
    memcpy( token + ROCKETNET_CONNECT_DATA_BYTES, spec->private_fields.client_to_server_key, ROCKETNET_KEY_BYTES );
    memcpy( token + ROCKETNET_CONNECT_DATA_BYTES + ROCKETNET_KEY_BYTES, spec->private_fields.server_to_client_key, ROCKETNET_KEY_BYTES );
}

// a request-path server holding server_key (and its key id), advertised at
// 203.0.113.10:40000

static inline void sealed_token_server_setup( struct sealed_token_server_t * test, const uint8_t * server_key )
{
    memset( test, 0, sizeof( *test ) );

    struct rocketnet_server_protocol_t * server = &test->server;
    server->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( server->packet_filter, tag, ROCKETNET_FILTER_VALUE_BYTES );
    memcpy( server->server_key, server_key, ROCKETNET_TOKEN_SERVER_KEY_BYTES );
    rocketnet_server_key_id( server->server_key_id, server_key );
    rocketnet_unit_check( rocketnet_address_parse( &server->advertised_ipv4, "203.0.113.10:40000" ) );
    memcpy( server->cookie_key, rocketnet_test_cookie_key, 32 );
    server->cookie_lifetime_seconds = 3;
    server->handshakes_per_update = ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE;
    server->handshake_deadline_seconds = 5.0;
    server->max_timeout_seconds = 0;
    server->encryption_map = rocketnet_encryption_map_create( NULL, 64 );
    server->used_token_history = rocketnet_used_token_history_create( NULL, 64 );
    server->client_slots = rocketnet_client_slots_create( NULL, 4 );
    server->acks = rocketnet_server_acks_create( NULL, 4 );
    server->counters = &test->counters;
    server->cookie_reply_sources = test->cookie_reply_sources;
    server->cookie_reply_source_words = 64;
    rocketnet_unit_check( server->encryption_map && server->used_token_history && server->client_slots && server->acks );

    rocketnet_server_protocol_update( server, 1000.0 );
}

static inline void sealed_token_server_teardown( struct sealed_token_server_t * test )
{
    rocketnet_encryption_map_destroy( test->server.encryption_map );
    rocketnet_used_token_history_destroy( test->server.used_token_history );
    rocketnet_client_slots_destroy( test->server.client_slots );
    rocketnet_server_acks_destroy( test->server.acks );
}

// a connection request around the connect data, with a return cookie valid
// for this source address and the harness's salt

static inline void sealed_token_request( uint8_t * request, const uint8_t * connect_data,
                                         const struct rocketnet_address_t * address, const uint8_t * cookie_key )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                               rocketnet_test_client_eph_public, connect_data );

    const uint64_t cookie_expire = ROCKETNET_TEST_CREATE_TS + 3;
    uint8_t cookie_mac[ROCKETNET_COOKIE_MAC_BYTES];
    rocketnet_unit_check( rocketnet_generate_cookie_mac( cookie_mac, address, rocketnet_test_salt, cookie_expire, cookie_key ) );

    uint8_t * cookie = request + ROCKETNET_PREFILTER_BYTES;
    rocketnet_write_uint64( &cookie, cookie_expire );
    memcpy( cookie, cookie_mac, ROCKETNET_COOKIE_MAC_BYTES );
}

// the request through the server's check sequence; a refused request is never
// answered

static inline int sealed_token_send( struct sealed_token_server_t * test, const struct rocketnet_address_t * address,
                                     const uint8_t * connect_data )
{
    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    sealed_token_request( request, connect_data, address, test->server.cookie_key );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    const int result = rocketnet_server_protocol_process_connection_request( &test->server, address,
                                                                             request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                                                             ROCKETNET_TEST_CREATE_TS, 1000.0,
                                                                             response, &response_bytes );
    if ( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE )
    {
        rocketnet_unit_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    }
    else
    {
        rocketnet_unit_check( response_bytes == 0 );
    }
    return result;
}

// the two retired refusals (a signature that did not verify, a sealed field
// that disagreed with the public one) have no path left: nothing counts them

static inline void sealed_token_check_retired_counters_zero( const struct sealed_token_server_t * test )
{
    rocketnet_unit_check( test->counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY] == 0 );
    rocketnet_unit_check( test->counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SEALED_MISMATCH] == 0 );
}

// one spec through a fresh server holding rocketnet_test_server_key, from one
// address: refused, with the counter the case expects read off as the refusal
// counted, and nothing admitted

static inline void sealed_token_expect_refused( const struct sealed_token_spec_t * spec, int counter )
{
    struct sealed_token_server_t test;
    sealed_token_server_setup( &test, rocketnet_test_server_key );

    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( spec, connect_data );

    struct rocketnet_address_t address;
    rocketnet_unit_check( rocketnet_address_parse( &address, "198.51.100.7:56789" ) );

    const struct rocketnet_counters_t before = test.counters;
    rocketnet_unit_check( sealed_token_send( &test, &address, connect_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( test.counters.values[counter] == before.values[counter] + 1 );
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] == 0 );
    rocketnet_unit_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    sealed_token_check_retired_counters_zero( &test );

    sealed_token_server_teardown( &test );
}

#if ROCKETNET_DEV
extern uint64_t rocketnet_server_cookie_mac_count();
#endif // #if ROCKETNET_DEV

// sealed_token_expect_refused, for a rung that sits before the cookie gate:
// the refusal spends none of the work past it. No request reaches the
// handshake work budget or the per-source verify budget, in every build; in a
// development build the cookie MAC is never computed and the sealed block's
// open never runs.

static inline void sealed_token_expect_refused_unworked( const struct sealed_token_spec_t * spec, int counter )
{
    struct sealed_token_server_t test;
    sealed_token_server_setup( &test, rocketnet_test_server_key );

    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( spec, connect_data );

    struct rocketnet_address_t address;
    rocketnet_unit_check( rocketnet_address_parse( &address, "198.51.100.7:56789" ) );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    sealed_token_request( request, connect_data, &address, test.server.cookie_key );

#if ROCKETNET_DEV
    const uint64_t macs_before = rocketnet_server_cookie_mac_count();
    rocketnet_crypto_tally_reset();
#endif // #if ROCKETNET_DEV

    const struct rocketnet_counters_t before = test.counters;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = -1;
    rocketnet_unit_check( rocketnet_server_protocol_process_connection_request( &test.server, &address,
                                                                                request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                                                                ROCKETNET_TEST_CREATE_TS, 1000.0,
                                                                                response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( response_bytes == 0 );
    rocketnet_unit_check( test.counters.values[counter] == before.values[counter] + 1 );
    rocketnet_unit_check( test.server.counters->handshakes_processed_this_update == 0 );
    rocketnet_unit_check( test.server.token_verify_budget.failure_count == 0 );

#if ROCKETNET_DEV
    const struct rocketnet_crypto_tally_t tally = rocketnet_crypto_tally_get();
    rocketnet_unit_check( rocketnet_server_cookie_mac_count() == macs_before );
    rocketnet_unit_check( tally.token_open == 0 );
#endif // #if ROCKETNET_DEV

    rocketnet_unit_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    sealed_token_check_retired_counters_zero( &test );

    sealed_token_server_teardown( &test );
}

static inline void sealed_token_expect_challenged( const struct sealed_token_spec_t * spec )
{
    struct sealed_token_server_t test;
    sealed_token_server_setup( &test, rocketnet_test_server_key );

    uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( spec, connect_data );

    struct rocketnet_address_t address;
    rocketnet_unit_check( rocketnet_address_parse( &address, "198.51.100.7:56789" ) );

    rocketnet_unit_check( sealed_token_send( &test, &address, connect_data ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_unit_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );
    sealed_token_check_retired_counters_zero( &test );

    sealed_token_server_teardown( &test );
}

#endif // ROCKETNET_TESTS_SEALED_TOKEN_HARNESS_H
