/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_TOKEN_TABLES_H
#define ROCKETNET_SDK_ROCKETNET_TOKEN_TABLES_H

#include "rocketnet_time.h"
#include <stdint.h>
#include "rocketnet_address.h"
#include "rocketnet_connect_token.h"

// The used-token history from the standard uses two independent capacity
// tables. The response-binding table binds a token identifier to the first
// source address that opened a response under it; the binding lives until the
// token expires. The request-claim table binds the same identifier to the
// first source address that presented a valid request, before any asymmetric
// work, and lives only until the handshake deadline or the response binding:
// one token buys one half-open mapping, and a replay from a second address
// waits until the first mapping dies. The two tables are independent, so
// claim pressure cannot consume or evict response-binding capacity. Each
// table is fixed-capacity with bound-first eviction for bindings, no
// eviction of a live claim, and entries that expire with their deadlines.
// Lookup uses a full-identifier open-addressed index under a per-run SipHash,
// with at most twice capacity probes. Free slots are a dense array stack; each
// table also keeps a generation-tagged chronological array, so the common
// free-or-expired query reads only the stack or the oldest entry; a binding
// scans for an expired slot only when its oldest is live and a later one has
// expired.
// Releasing a claim is O(1): its ticket clears and its chronological entry
// becomes a tombstone. A record into a full chronological array compacts it,
// copying at most capacity live entries. The
// one-live-connection rule needs no table of its own: the
// claim and the history refuse a token from a second address before the
// token open, a connected address is refused at the top of the request
// path, and the client-id check refuses a second live connection for a
// token's client id (sdk/rocketnet_server_protocol.cpp).

struct rocketnet_used_token_history_t;

struct rocketnet_used_token_history_t * rocketnet_used_token_history_create( void * context, int capacity );

void rocketnet_used_token_history_destroy( struct rocketnet_used_token_history_t * history );

// returns 1 if this identifier may proceed from this address: either unseen,
// or seen first from this same address and port. returns 0 when the
// identifier is bound to a different address. expired entries are unseen.

int rocketnet_used_token_history_check( const struct rocketnet_used_token_history_t * history,
                                        const uint8_t * token_identifier,
                                        const struct rocketnet_address_t * address,
                                        uint64_t current_timestamp );

// records the identifier bound to this address, evicting an expired entry
// first, the oldest entry otherwise. recording an identifier already bound
// to this address refreshes nothing and is harmless.

void rocketnet_used_token_history_record( struct rocketnet_used_token_history_t * history,
                                          const uint8_t * token_identifier,
                                          const struct rocketnet_address_t * address,
                                          uint64_t expire_timestamp,
                                          uint64_t current_timestamp );

// returns 1 when this token has no live claim, or is claimed for this same
// address; 0 when another address holds the claim. The claim lives until the
// handshake deadline, the response binding, a refusal, or its mapping's
// removal -- whichever comes first -- so it never outlives the half-open
// mapping it stands for.

int rocketnet_used_token_history_claim_check( const struct rocketnet_used_token_history_t * history,
                                              const uint8_t * token_identifier,
                                              const struct rocketnet_address_t * address,
                                              rocketnet_time_t current_time );

// whether claim_record would succeed now, without writing anything: the
// claim rung refuses on capacity with this, read-only, before the token open,
// and the claim itself is written only once the sealed block opens, so an
// unauthenticated request leaves nothing in the claim table.

int rocketnet_used_token_history_claim_can_record( const struct rocketnet_used_token_history_t * history,
                                                   const uint8_t * token_identifier,
                                                   rocketnet_time_t current_time );

// records the request claim for this token until the handshake deadline,
// after the sealed block opens and before any keypair work. returns 0
// when the claim table has no free or expired slot; a live claim is never
// replaced or evicted.

int rocketnet_used_token_history_claim_record( struct rocketnet_used_token_history_t * history,
                                               const uint8_t * token_identifier,
                                               const struct rocketnet_address_t * address,
                                               rocketnet_time_t deadline,
                                               rocketnet_time_t current_time );

// releases this address's claim when a request that holds one is refused
// before its mapping is added, or when the half-open mapping that holds it is
// removed before the handshake deadline.

void rocketnet_used_token_history_claim_release( struct rocketnet_used_token_history_t * history,
                                                 const uint8_t * token_identifier,
                                                 const struct rocketnet_address_t * address );

// the number of claim-table slots on the free list: a count kept on every
// push and pop, O(1), read by the unit tests.

#if ROCKETNET_DEV
int rocketnet_used_token_history_claim_free_count( const struct rocketnet_used_token_history_t * history );

// Borrow the live claim stack and tickets until the next table operation.
// Only the first claim_free_count slots of the stack are initialized members.
void rocketnet_dev_claim_layout( const struct rocketnet_used_token_history_t * history,
                                 const int ** free_slots, const uint64_t ** tickets );

struct rocketnet_token_table_trace_event_t
{
    const char * op;
    int slot;
    int home;
    int capacity;
    int index_capacity;
    int order_capacity;
    uint64_t next_ticket;
    int order_head;
    int order_count;
    const uint64_t * ticket;
    const int * slot_home;
    const int * index;
    const int * order_slot;
    const uint64_t * order_ticket;
};

typedef void ( *rocketnet_token_table_trace_fn_t )( void * user_data,
                                                    const struct rocketnet_token_table_trace_event_t * event );

void rocketnet_used_token_history_set_trace_hook( struct rocketnet_used_token_history_t * history,
                                                  int claims,
                                                  rocketnet_token_table_trace_fn_t fn,
                                                  void * user_data );
#endif // #if ROCKETNET_DEV

#endif // ROCKETNET_SDK_ROCKETNET_TOKEN_TABLES_H
