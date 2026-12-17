/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_connection_reset.h"

#include "rocketnet_client_protocol.h"
#include "rocketnet_server_protocol.h"
#include "rocketnet_client_slots.h"
#include "rocketnet_encryption_map.h"
#include "rocketnet_message_object.h"

#include <sodium.h>
#include <stdio.h>
#include <string.h>

void rocketnet_client_protocol_wipe_secrets( struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );
    sodium_memzero( &client->keys, sizeof( client->keys ) );
    sodium_memzero( &client->token, sizeof( client->token ) );
    sodium_memzero( client->client_ephemeral_secret_key, sizeof( client->client_ephemeral_secret_key ) );
}

void rocketnet_client_connection_reset( struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );

    const int terminal_state = client->state;
    uint8_t packet_filter[ROCKETNET_FILTER_VALUE_BYTES];
    memcpy( packet_filter, client->packet_filter, sizeof( packet_filter ) );
#if ROCKETNET_FIXED_POINT
    const int send_rate = client->send_rate;
#else // #if ROCKETNET_FIXED_POINT
    const double send_rate = client->send_rate;
#endif // #if ROCKETNET_FIXED_POINT
    const bool ack_of_ack = client->ack_of_ack;
    const uint8_t low_bandwidth = client->low_bandwidth;
    const int defer_payload_acks = client->defer_payload_acks;
    struct rocketnet_counters_t * counters = client->counters;
    const rocketnet_client_publish_keys_t publish_keys = client->publish_keys;
    const rocketnet_client_retire_keys_t retire_keys = client->retire_keys;
    void * keys_context = client->keys_context;
    int link_mtus[ROCKETNET_LINK_MTU_MAX_ENTRIES];
    memcpy( link_mtus, client->link_mtus, sizeof( link_mtus ) );
    const int num_link_mtus = client->num_link_mtus;

    if ( retire_keys )
    {
        retire_keys( keys_context );
    }

    // key and token erasure must not be optimized away. The following memset
    // establishes the fresh non-secret fields after these secure wipes.

    rocketnet_client_protocol_wipe_secrets( client );
    rocketnet_client_protocol_zero_state( client );

    memcpy( client->packet_filter, packet_filter, sizeof( packet_filter ) );
    client->send_rate = send_rate;
    client->ack_of_ack = ack_of_ack;
    client->low_bandwidth = low_bandwidth;
    client->defer_payload_acks = defer_payload_acks;
    client->counters = counters;
    client->state = terminal_state;
    client->client_index = -1;
    client->state_first_send_time = -ROCKETNET_TIME_ONE;
    client->publish_keys = publish_keys;
    client->retire_keys = retire_keys;
    client->keys_context = keys_context;
    memcpy( client->link_mtus, link_mtus, sizeof( link_mtus ) );
    client->num_link_mtus = num_link_mtus;

    rocketnet_ack_endpoint_reset( &client->ack, &client->ack_storage, client->low_bandwidth );
}

void rocketnet_server_connection_reset( struct rocketnet_server_protocol_t * server, int client_index, int reason )
{
    // proofs/tla/RNXdpReplay.tla Release: ends the session for this slot.
    // proofs/tla/RNDestroyWipe.tla Remove: wipes the mapping's secrets and then clears the slot's user data.

    rocketnet_assert( server );

    if ( !server->client_slots || client_index < 0 ||
         client_index >= rocketnet_client_slots_max_clients( server->client_slots ) )
    {
        return;
    }

    // the slot's queued ack blocks apply before anything about it changes,
    // under the connection they arrived for (rocketnet_server_acks_settle)

    if ( server->acks )
    {
        rocketnet_server_acks_settle( server->acks, client_index );
    }

    int mapping_index = -1;
    uint64_t mapping_generation = 0;
    if ( rocketnet_client_slots_connected( server->client_slots, client_index ) )
    {
        mapping_index = rocketnet_client_slots_mapping_index( server->client_slots, client_index );
        mapping_generation = rocketnet_client_slots_owner_generation( server->client_slots, client_index );
    }

    // remove first: generation-aware removal wipes the session keys and
    // nonce only when the slot still owns this exact mapping instance. A
    // delayed reset that names a reused index leaves the replacement mapping
    // untouched. The stale slot is still released afterwards.

    if ( mapping_index >= 0 && server->encryption_map )
    {
        (void) rocketnet_encryption_map_remove_owned( server->encryption_map, mapping_index, mapping_generation );
    }

    if ( rocketnet_client_slots_connected( server->client_slots, client_index ) )
    {
        rocketnet_client_slots_release( server->client_slots, client_index );
    }

    // proofs/tla/RNSlots.tla Disconnect: the slot's connection id returns to none

    if ( server->connection_ids )
    {
        server->connection_ids[client_index] = 0;
    }

    // proofs/tla/RNSlots.tla Disconnect: the ending path's reason, which the message
    // layer reads when its Observe finds the slot dropped

    if ( server->end_reasons )
    {
        server->end_reasons[client_index] = reason;
    }

    if ( server->acks )
    {
        rocketnet_server_acks_reset_slot( server->acks, client_index );
    }
}

static void rocketnet_message_connection_reset( struct rn_message_object_t * object, int client_index )
{
    rocketnet_assert( object );
    rocketnet_assert( client_index >= 0 );
    rocketnet_assert( client_index < object->num_connections );

    struct rn_message_connection_t * connection = &object->connections[client_index];
    const int disconnect_reason = connection->disconnect_reason;

    // rn_endpoint_reset releases queued channel state and resets its region.
    // views is an allocation inside that region and remains stable; its
    // contents and the receive cursor become fresh with the region. A start
    // pending on this connection is cancelled by the update before it calls this reset
    // (sdk/rocketnet_message_server.cpp, rn_message_connection_cancel_at_reset).

    rn_endpoint_reset( connection, object->time );
    memset( &connection->unreliable_build, 0, sizeof( connection->unreliable_build ) );
    memset( connection->hot->views, 0, connection->region->delivery_entries );
    connection->hot->receive_cursor = 0;
    connection->hot->held = 0;
    connection->hot->delivered = false;
    connection->hot->dormant = false;
    connection->hot->connection_id = 0;
    connection->hot->state = RN_MESSAGE_CONNECTION_FREE;
    connection->disconnect_reason = disconnect_reason;
}

void rocketnet_client_connection_reset( struct rn_message_object_t * client )
{
    rocketnet_assert( client );
    rocketnet_assert( !client->is_server );
    rocketnet_message_connection_reset( client, 0 );
}

void rocketnet_server_connection_reset( struct rn_message_object_t * server, int client_index )
{
    rocketnet_assert( server );
    rocketnet_assert( server->is_server );
    rocketnet_message_connection_reset( server, client_index );
}

#if ROCKETNET_DEV

static size_t rocketnet_reset_align_up( size_t value, size_t alignment )
{
    return ( value + alignment - 1 ) & ~( alignment - 1 );
}

bool rocketnet_reset_inventory_matches( const char * structure,
                                        const struct rocketnet_reset_member_t * members, size_t num_members,
                                        const struct rocketnet_reset_member_t * decisions, size_t num_decisions,
                                        size_t first_offset, size_t struct_bytes, size_t struct_alignment,
                                        char * failure, size_t failure_bytes )
{
    rocketnet_assert( structure && members && decisions && failure && failure_bytes > 0 );

    failure[0] = '\0';

    for ( size_t i = 0; i < num_members; i++ )
    {
        int matches = 0;
        for ( size_t j = 0; j < num_decisions; j++ )
        {
            if ( strcmp( members[i].name, decisions[j].name ) != 0 )
            {
                continue;
            }

            matches++;

            if ( decisions[j].offset != members[i].offset || decisions[j].bytes != members[i].bytes )
            {
                snprintf( failure, failure_bytes, "%s.%s: the inventory entry does not cover the member", structure, members[i].name );
                return false;
            }
        }

        if ( matches != 1 )
        {
            snprintf( failure, failure_bytes, "%s.%s: %s", structure, members[i].name,
                      matches == 0 ? "no RESET or KEEP decision" : "more than one decision" );
            return false;
        }
    }

    for ( size_t j = 0; j < num_decisions; j++ )
    {
        size_t matches = 0;
        for ( size_t i = 0; i < num_members; i++ )
        {
            matches += strcmp( members[i].name, decisions[j].name ) == 0;
        }
        if ( matches == 0 )
        {
            snprintf( failure, failure_bytes, "%s.%s: decided, but not a member", structure, decisions[j].name );
            return false;
        }
    }

    size_t end = first_offset;
    for ( size_t i = 0; i < num_members; i++ )
    {
        if ( members[i].bytes == 0 || members[i].alignment == 0 ||
             members[i].offset != rocketnet_reset_align_up( end, members[i].alignment ) ||
             members[i].offset + members[i].bytes > struct_bytes )
        {
            snprintf( failure, failure_bytes, "%s.%s: bytes before it are covered by no member", structure, members[i].name );
            return false;
        }

        end = members[i].offset + members[i].bytes;
    }

    if ( rocketnet_reset_align_up( end, struct_alignment ) != struct_bytes )
    {
        snprintf( failure, failure_bytes, "%s.%s: bytes after it are covered by no member", structure,
                  num_members ? members[num_members - 1].name : "(none)" );
        return false;
    }

    return true;
}

#endif // #if ROCKETNET_DEV
