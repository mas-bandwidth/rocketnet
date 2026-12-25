/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_TESTS_TLA_TRACE_SERVER_H
#define ROCKETNET_TESTS_TLA_TRACE_SERVER_H

// A server protocol and clients that connect to it, for the trace walks that
// drive sdk/rocketnet_server_protocol.cpp with real packets
// (tests/tla_trace_takeover.cpp, tests/tla_trace_client_pass.cpp). No socket,
// no clock and no thread: the walk hands in the time.

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_internal.h"
#include "../sdk/rocketnet_constants.h"
#include "../sdk/rocketnet_client_protocol.h"
#include "../sdk/rocketnet_server_protocol.h"
#include "../sdk/rocketnet_encryption_map.h"
#include "../sdk/rocketnet_client_slots.h"
#include "../sdk/rocketnet_token_tables.h"
#include "../sdk/rocketnet_connect_token.h"
#include "../sdk/rocketnet_protocol.h"
#include "../sdk/rocketnet_address.h"
#include "../sdk/rocketnet_counters.h"
#include "../sdk/rocketnet_ack.h"
#include "../sdk/rocketnet_wire.h"
#include "../sdk/rocketnet_test_vectors.h"

struct tla_server_t
{
    struct rocketnet_server_protocol_t server;
    struct rocketnet_counters_t counters;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];    // of the last packet processed
    int response_bytes;
    int max_clients;
};

static inline bool tla_server_create( tla_server_t * s, int max_clients, int max_mappings, int max_tokens )
{
    struct rocketnet_server_protocol_t * server = &s->server;
    s->max_clients = max_clients;
    server->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    const uint8_t filter[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( server->packet_filter, filter, sizeof( filter ) );
    memcpy( server->server_key, rocketnet_test_server_key, 32 );
    memcpy( server->server_key_id, rocketnet_test_server_key_id, 8 );
    memcpy( server->cookie_key, rocketnet_test_cookie_key, 32 );
    server->cookie_lifetime_seconds = 3;
    server->handshakes_per_update = ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE;
    server->handshake_deadline_seconds = ROCKETNET_TIME_SECONDS( 5 );
    server->encryption_map = rocketnet_encryption_map_create( NULL, max_mappings );
    server->used_token_history = rocketnet_used_token_history_create( NULL, max_tokens );
    server->client_slots = rocketnet_client_slots_create( NULL, max_clients );
    server->acks = rocketnet_server_acks_create( NULL, max_clients );
    server->counters = &s->counters;
    return server->encryption_map && server->used_token_history && server->client_slots && server->acks &&
           rocketnet_address_parse( &server->advertised_ipv4, "203.0.113.10:40000" );
}

static inline void tla_server_destroy( tla_server_t * s )
{
    rocketnet_encryption_map_destroy( s->server.encryption_map );
    rocketnet_used_token_history_destroy( s->server.used_token_history );
    rocketnet_client_slots_destroy( s->server.client_slots );
    rocketnet_server_acks_destroy( s->server.acks );
}

// ROCKETNET_SERVER_PROCESS_*, and the reply, if any, in s->response

static inline int tla_server_process( tla_server_t * s, const struct rocketnet_address_t * from, const uint8_t * packet, int bytes, rocketnet_time_t now )
{
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    s->response_bytes = 0;
    return rocketnet_server_protocol_process_packet( &s->server, from, packet, bytes, ROCKETNET_TEST_CREATE_TS, now,
                                                     s->response, &s->response_bytes, payload, &payload_bytes, &payload_client_index );
}

// One connect token, used from one address, and what its client holds

struct tla_token_t
{
    struct rocketnet_address_t address;
    struct rocketnet_client_protocol_t client;
    struct rocketnet_counters_t counters;
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    uint8_t identifier[ROCKETNET_TOKEN_IDENTIFIER_BYTES];       // the server's name for it
    uint8_t answer[ROCKETNET_RECEIVE_CEILING];                  // the response to the last challenge
    int answer_bytes;
    uint64_t sequence;                                          // of the last session packet
};

static inline bool tla_token_create( tla_token_t * t, uint64_t client_id, const char * address, int timeout_seconds )
{
    struct rocketnet_connect_data_t fields;
    memset( &fields, 0, sizeof( fields ) );
    fields.version = ROCKETNET_WIRE_VERSION;
    fields.protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    fields.create_timestamp = ROCKETNET_TEST_CREATE_TS;
    fields.expire_timestamp = ROCKETNET_TEST_EXPIRE_TS;
    fields.timeout_seconds = timeout_seconds;
    fields.address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    const uint8_t server_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };       // 203.0.113.10:40000
    memcpy( fields.ipv4_address, server_address, sizeof( server_address ) );

    struct rocketnet_connect_token_private_t private_fields;
    memset( &private_fields, 0, sizeof( private_fields ) );
    private_fields.client_id = client_id;
    memcpy( private_fields.client_to_server_key, rocketnet_test_token_c2s_key, 32 );
    memcpy( private_fields.server_to_client_key, rocketnet_test_token_s2c_key, 32 );
    if ( !rocketnet_address_parse( &t->address, address ) || !rocketnet_write_connect_token( &fields, &private_fields, rocketnet_test_server_key, t->token ) )
    {
        return false;
    }
    rocketnet_connect_token_identifier( t->identifier, t->token );
    return true;
}

// The mapping a token's request made: tokens may share an address, which then
// has the mapping of a connection and one that waits beside it.

static inline struct rocketnet_encryption_mapping_t * tla_token_mapping( const tla_server_t * s, const tla_token_t * t )
{
    struct rocketnet_encryption_map_t * map = s->server.encryption_map;
    for ( int index = rocketnet_encryption_map_find( map, &t->address ); index >= 0; index = rocketnet_encryption_map_beside( map, index ) )
    {
        struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( map, index );
        if ( memcmp( mapping->token_identifier, t->identifier, sizeof( t->identifier ) ) == 0 )
        {
            return mapping;
        }
    }
    return NULL;
}

// The token's client asks to connect, twice as every client does: for a
// cookie, then with it. The server's answer to the second, or to the first
// when that got no cookie. After a challenge the client's answer is in
// t->answer.

static inline int tla_token_request( tla_server_t * s, tla_token_t * t, rocketnet_time_t now )
{
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int bytes = 0;
    int payload_bytes = 0;
    memset( &t->counters, 0, sizeof( t->counters ) );
    rocketnet_client_protocol_init( &t->client, &t->counters );
    if ( !rocketnet_client_protocol_connect( &t->client, t->token, now, ROCKETNET_TEST_CREATE_TS ) )
    {
        return -1;
    }
    rocketnet_client_protocol_update( &t->client, now, packet, &bytes );
    const int first = tla_server_process( s, &t->address, packet, bytes, now );
    if ( first != ROCKETNET_SERVER_PROCESS_SEND_COOKIE )
    {
        return first;
    }
    rocketnet_client_protocol_process_packet( &t->client, s->response, s->response_bytes, now, payload, (int) sizeof( payload ), &payload_bytes );
    rocketnet_client_protocol_update( &t->client, now, packet, &bytes );
    const int outcome = tla_server_process( s, &t->address, packet, bytes, now );
    if ( outcome == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE )
    {
        rocketnet_client_protocol_process_packet( &t->client, s->response, s->response_bytes, now, payload, (int) sizeof( payload ), &payload_bytes );
        rocketnet_client_protocol_update( &t->client, now, t->answer, &t->answer_bytes );
        t->sequence = 0;
    }
    return outcome;
}

static inline int tla_token_respond( tla_server_t * s, const tla_token_t * t, rocketnet_time_t now )
{
    return tla_server_process( s, &t->address, t->answer, t->answer_bytes, now );
}

// A session packet of the token's connection that acknowledges nothing.
// Returns its size. A wrong key makes a forgery.

static inline int tla_token_seal( const tla_server_t * s, const tla_token_t * t, uint8_t * packet, uint8_t type, uint64_t sequence, bool wrong_key )
{
    uint8_t plain[ROCKETNET_ACK_BLOCK_MIN_BYTES + 8];
    memset( plain, 0, sizeof( plain ) );
    const int type_bytes = type == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET ? 8 : ( type == ROCKETNET_CONNECTION_PAYLOAD_PACKET ? 1 : 0 );
    uint8_t key[ROCKETNET_KEY_BYTES];
    memcpy( key, t->client.keys.session_client_to_server, sizeof( key ) );
    key[0] = (uint8_t) ( key[0] ^ ( wrong_key ? 1 : 0 ) );
    return rocketnet_write_sealed_packet( packet, type, s->server.packet_filter, sequence, NULL, plain, ROCKETNET_ACK_BLOCK_MIN_BYTES + type_bytes,
                                          s->server.protocol_id, t->client.connection_salt, NULL, key );
}

#endif // ROCKETNET_TESTS_TLA_TRACE_SERVER_H
