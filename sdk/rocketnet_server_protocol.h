/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_SERVER_PROTOCOL_H
#define ROCKETNET_SDK_ROCKETNET_SERVER_PROTOCOL_H

#include "rocketnet_time.h"
#include <stdint.h>
#include "rocketnet_address.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_protocol.h"
#include "rocketnet_ack.h"
#include "rocketnet_token_tables.h"
#include "rocketnet_server.h"
#include "rocketnet_server_uring.h"
#include "rocketnet_link_mtu.h"

// Server-side connection request processing: the check sequence from the standard,
// every check in its exact order, each rung rejecting what it can at its own
// cost so the expensive rung is reached only by traffic that already cleared
// the cheap ones. Processing returns what to send and the caller sends it.

// Pointer-only dependencies, deliberately incomplete here: the encryption
// map (rocketnet_encryption_map.h), the client slots
// (rocketnet_client_slots.h) and the counters (rocketnet_counters.h). The
// implementation file includes the full definitions it consumes. The ACK and
// used-token-history types are pointer-only here too, but their headers stay
// full includes: sdk/rocketnet_server_transport.cpp, the fuzz harness and
// the soak harness consume those full definitions through this header.
struct rocketnet_encryption_map_t;
struct rocketnet_encryption_mapping_t;
struct rocketnet_client_slots_t;
struct rocketnet_counters_t;

#if ROCKETNET_DEV
#define ROCKETNET_SERVER_TEST_FAIL_WRITER_NONE               0
#define ROCKETNET_SERVER_TEST_FAIL_REQUEST_DENIED_WRITER     1
#define ROCKETNET_SERVER_TEST_FAIL_RESPONSE_DENIED_WRITER    2
#define ROCKETNET_SERVER_TEST_FAIL_KEEP_ALIVE_WRITER         3
#endif // #if ROCKETNET_DEV

// The outcomes of processing a connection request: IGNORED sends nothing;
// SEND_* names the response packet written. BUDGET_EXCEEDED is the handshake
// work budget refusal: the request was dropped unanswered before any
// asymmetric work and counted as
// CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED.

#define ROCKETNET_SERVER_PROCESS_IGNORED            0
#define ROCKETNET_SERVER_PROCESS_SEND_COOKIE        1
#define ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE     2
#define ROCKETNET_SERVER_PROCESS_SEND_DENIED        3
#define ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE    4
#define ROCKETNET_SERVER_PROCESS_ACCEPTED           5
#define ROCKETNET_SERVER_PROCESS_BUDGET_EXCEEDED    6
#define ROCKETNET_SERVER_PROCESS_SEND_PROBE         7

// The cookie reply limit of one update (standard/TRANSPORT.md t12 rule 7,
// proofs/tla/RNCookieReplyLimits.tla): at most one cookie reply to each
// source address and port, remembered as one bit of a bitmap at a keyed
// hash of the address. The bitmap is allocated with the server transport,
// sized for max_clients, and nothing a source sends grows it; a collision
// refuses the other source for the rest of the update.
//
// Its size: the next power of two at or above FACTOR times the most
// connection requests one update can process. That most is the largest
// process view of a built-in transport, io_uring's receive bank
// (rocketnet_server_uring_bank_packets), never smaller than the receive
// budget the other transports and the buffered path take
// (rocketnet_server_receive_packets_per_update, 16 x sized clients). At most
// that many bits are set in one update, so an honest source's bit is already
// set -- and it is refused for that update -- with probability at most 1 in
// FACTOR, and only when a flood fills the whole bound; proportionally less
// below it. FACTOR 16 is a chosen bound, not a measured optimum. A custom
// staged driver whose receive view is larger than the bound raises that
// probability in proportion (proofs/tla/RNCookieReplyLimits.tla AllocBits,
// FalseRefusalBound).

#define ROCKETNET_SERVER_COOKIE_REPLY_SOURCE_FACTOR 16
#define ROCKETNET_SERVER_COOKIE_REPLY_KEY_BYTES     16

static inline int rocketnet_server_cookie_reply_source_words( int max_clients )
{
    const uint64_t bits_needed = (uint64_t) ROCKETNET_SERVER_COOKIE_REPLY_SOURCE_FACTOR * (uint64_t) rocketnet_server_uring_bank_packets( max_clients );
    uint64_t bits = 64;
    while ( bits < bits_needed )
    {
        bits <<= 1;
    }
    return (int) ( bits / 64 );
}

// the repeat rung's table: one entry for each verify of one update at the
// largest handshake work budget (ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE,
// checked equal in sdk/rocketnet_server_protocol.cpp), and the reasons an
// entry records

#define ROCKETNET_SERVER_REPEAT_TOKENS_MAX              1024
#define ROCKETNET_SERVER_REPEAT_CLIENT_ID_CONNECTED     0
#define ROCKETNET_SERVER_REPEAT_NO_SLOTS                1
#define ROCKETNET_SERVER_REPEAT_ADDRESS_CONNECTED       2
#define ROCKETNET_SERVER_KEPT_PLACES_MAX                1024

struct rocketnet_server_protocol_t
{
    uint64_t protocol_id;
#if ROCKETNET_FIXED_POINT
    int send_rate;                                           // keep-alives per second per client, default style: 10
#else // #if ROCKETNET_FIXED_POINT
    double send_rate;                                       // keep-alives per second per client, default style: 10
#endif // #if ROCKETNET_FIXED_POINT
    uint8_t packet_filter[ROCKETNET_FILTER_VALUE_BYTES];

    uint8_t server_key[ROCKETNET_TOKEN_SERVER_KEY_BYTES];          // secret: the key tokens for this server are sealed under (t6.6)
    uint8_t server_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];          // its id, compared at t6.4 check 3

    struct rocketnet_address_t advertised_ipv4;             // type NONE when not advertised
    struct rocketnet_address_t advertised_ipv6;

    uint8_t cookie_key[ROCKETNET_COOKIE_KEY_BYTES];
    uint8_t previous_cookie_key[ROCKETNET_COOKIE_KEY_BYTES];
    int has_previous_cookie_key;
    int cookie_lifetime_seconds;                            // default 3
    int cookie_rotation_seconds;                            // default 60; 0 means no rotation
    rocketnet_time_t cookie_key_rotation_time;                       // when the current key is next replaced
    rocketnet_time_t previous_cookie_key_expire_time;                // when the previous key stops being accepted

    rocketnet_time_t handshake_deadline_seconds;                     // default 5

    // the link MTU list (sdk/rocketnet_link_mtu.h): the packet sizes a probe
    // is answered at and a connection response may carry. 0 entries is the
    // default list { 1500 }, so a protocol a unit harness builds by hand
    // behaves as a build without the list.
    int link_mtus[ROCKETNET_LINK_MTU_MAX_ENTRIES];
    int num_link_mtus;

    // update's count, from 1 at the first update: a mapping's probe_update
    // holds the update a probe was last opened in, the one-per-update
    // allowance (proofs/tla/RNPathProbe.tla OneReplyPerUpdate)
    uint64_t update_number;
    int handshakes_per_update;                              // the handshake work budget, 1 .. 1024; default 16
    int32_t max_timeout_seconds;                            // clamp; <= 0 means no clamp

    // cookie_reply_source_words words, a power of two, carved with the server
    // transport and cleared by update when cookie_reply_sources_dirty; NULL,
    // with 0 words, only in a protocol a unit harness builds by hand without
    // one, which then keeps no per-source limit (the transport always carves it)
    uint64_t * cookie_reply_sources;
    int cookie_reply_source_words;
    int cookie_reply_sources_dirty;                         // the bitmap was read since update last cleared it
    uint8_t cookie_reply_source_key[ROCKETNET_SERVER_COOKIE_REPLY_KEY_BYTES];        // drawn at create

    struct rocketnet_encryption_map_t * encryption_map;
    struct rocketnet_used_token_history_t * used_token_history;
    struct rocketnet_client_slots_t * client_slots;
    struct rocketnet_server_acks_t * acks;
    struct rocketnet_counters_t * counters;
    struct rocketnet_token_verify_budget_t token_verify_budget;   // per-source failed-verify budget, before the verify

    // the repeat rung (standard/TRANSPORT.md t12 rule 9 item 6;
    // proofs/tla/ReceiveOrder.tla, the repeat rung): the token identifiers
    // this update refused past the verify because their client id already
    // held a slot or the server had no free slot, with that reason. A
    // request for one of them later in the same update is refused before
    // the work budget, so one valid token costs at most one verify an
    // update. An entry is written only after a verify, so the table holds
    // at most handshakes_per_update entries (the array is sized at the
    // largest budget); update empties it.
    uint8_t repeat_tokens[ROCKETNET_SERVER_REPEAT_TOKENS_MAX][ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    uint8_t repeat_reasons[ROCKETNET_SERVER_REPEAT_TOKENS_MAX];    // ROCKETNET_SERVER_REPEAT_*
    int num_repeat_tokens;

    // Takeover (rocketnet_server_set_takeover; proofs/tla/RNTakeover.tla). A client that returns with a fresh token
    // while its last connection still holds a slot gets that place once the old connection has been silent for
    // takeover_silence, 0 for never. Its response, which proves the token's keys, makes the old connection time out
    // in this update's sweep and keeps the place for its client id: nobody else is let in to it before kept_until.
    // From the old connection's own address its mapping waits beside the old one (rocketnet_encryption_map_add_beside).
    // Past the last entry a returning client competes for the place like anybody
    rocketnet_time_t takeover_silence;
    uint64_t kept_client_ids[ROCKETNET_SERVER_KEPT_PLACES_MAX];
    rocketnet_time_t kept_until[ROCKETNET_SERVER_KEPT_PLACES_MAX];
    bool kept_is_free[ROCKETNET_SERVER_KEPT_PLACES_MAX];           // the old connection has left it: only then is it one of the free slots
    int num_kept_places;

    // the connection ids (standard/MESSAGES.md m1.4 rule 5). connection_ids holds one
    // per client slot: nonzero and unique over the server's life while the
    // slot is held (a counter from 1, taken when the slot is assigned), 0
    // while it is free. acked_connection_ids parallels acks->acked_client_index
    // and payload_connection_id is the tag of the payload process_packet last
    // returned (0 when none): each is written when its entry is produced, so
    // an entry names the connection it was received for even when its slot is
    // released and reassigned later in the same update. A protocol built
    // without the arrays (NULL) tags nothing and reads 0.
    uint64_t next_connection_id;
    uint64_t * connection_ids;
    uint64_t * acked_connection_ids;
    // why each slot's last connection ended, a ROCKETNET_DISCONNECT_REASON_*:
    // written by rocketnet_server_connection_reset with the ending path's
    // reason (TIMED_OUT, CLIENT_DISCONNECTED, SERVER_DISCONNECTED,
    // PROTOCOL_VIOLATION for the integrity limit) and cleared to NONE when
    // the slot is next assigned. NULL, as connection_ids, in a protocol
    // built without it.
    int * end_reasons;
    uint64_t payload_connection_id;
    uint64_t payload_sequence;
    int defer_payload_acks;
    bool ack_of_ack;
    uint8_t low_bandwidth;
#if ROCKETNET_DEV
    // One protocol call consumes this private development fault. It lets the
    // unit suite make a fixed-size writer return an impossible size after a
    // valid packet has reached that writer, without bypassing any parsing,
    // authentication or state checks. Production builds carry no field.
    int test_fail_fixed_writer;
    uint64_t test_payload_writes;                           // writes of a payload's plaintext bytes: the open, and any copy after it
#endif // #if ROCKETNET_DEV
};

#if ROCKETNET_DEV
// The receive path's work since create, for the unit suite: the keyed hashes
// of the server's encryption map and the writes of payload plaintext.
// Defined in sdk/rocketnet_server_transport.cpp.
struct rocketnet_server_transport_t;
void rocketnet_server_transport_test_receive_work( const struct rocketnet_server_transport_t * server_transport,
                                                   uint64_t * map_hashes, uint64_t * payload_writes );
#endif // #if ROCKETNET_DEV

// The bit of cookie_reply_sources that stands for from, 0 ..
// 64 x cookie_reply_source_words - 1: a SipHash of the address bytes, port
// included, under cookie_reply_source_key, masked by the allocated size; -1
// for an address that is not IPv4 or IPv6, or a protocol without the bitmap.

int rocketnet_server_protocol_cookie_reply_source_index( const struct rocketnet_server_protocol_t * server, const struct rocketnet_address_t * from );

// The connection id held by client_index now (P9a): 0 for a free slot, an
// index out of range, or a protocol without the connection id arrays.

uint64_t rocketnet_server_protocol_connection_id( const struct rocketnet_server_protocol_t * server, int client_index );
int rocketnet_server_protocol_end_reason( const struct rocketnet_server_protocol_t * server, int client_index );

// The packet size of the connection in client_index (sdk/rocketnet_link_mtu.h):
// the size its connection response carried, raised only by the client's
// confirm of a larger size and never lowered, ROCKETNET_MAX_PACKET_BYTES on
// the default link MTU list; 0 for a slot that holds no connection.
int rocketnet_server_protocol_client_packet_bytes( const struct rocketnet_server_protocol_t * server, int client_index );

// The same packet size read off the connection's mapping: what every session
// packet sealed under it is held to (the ack block's truncation, the payload
// capacity), ROCKETNET_MAX_PACKET_BYTES while the mapping has none recorded.
struct rocketnet_encryption_mapping_t;
int rocketnet_server_protocol_mapping_packet_bytes( const struct rocketnet_encryption_mapping_t * mapping );

// The reported round-trip time of the connection in client_index, in seconds
// (standard/TRANSPORT.md t15.5): the minimum retained first-ack sample, 0
// while it has none, for a free slot, or for an index out of range. The
// message layer takes it as a connection's first RTT sample
// (standard/MESSAGES.md m9.2).

rocketnet_time_t rocketnet_server_protocol_client_rtt( const struct rocketnet_server_protocol_t * server, int client_index );

// Processes one connection request packet, full wire bytes including the
// prefilter header, from this source address. current_timestamp is unix
// seconds for token and cookie checks; current_time is the server clock for
// deadlines. On SEND_*, the response packet is in response_packet -- sized at
// least ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES (66), the largest response
// -- with its length in response_bytes; on IGNORED nothing is sent, ever. A
// request past the per-update handshake budget returns BUDGET_EXCEEDED with
// nothing sent. The exact reason is counted, always, along with the arrival.
// It looks the source up itself; process_received takes the caller's lookup
// instead.

int rocketnet_server_protocol_process_connection_request( struct rocketnet_server_protocol_t * server,
                                                          const struct rocketnet_address_t * from,
                                                          const uint8_t * packet_data,
                                                          int packet_bytes,
                                                          uint64_t current_timestamp,
                                                          rocketnet_time_t current_time,
                                                          uint8_t * response_packet,
                                                          int * response_bytes );

// The server's receive entry for every packet: the reading order from the
// standard over one function. Runs the prefilter, refuses reserved types and
// wrong-direction types, hands type 0 to the request check sequence, and takes the
// sealed types through mapping lookup, sequence reconstruction, replay and
// open, then dispatches. On SEND_* the response is in response_packet with
// its length in response_bytes. A payload that opens for a connected client
// returns ACCEPTED with the bytes in out_payload (sized at least
// ROCKETNET_RECEIVE_PAYLOAD_BYTES) and
// the client index in out_payload_client_index; every other outcome leaves
// out_payload_bytes zero.

int rocketnet_server_protocol_process_packet( struct rocketnet_server_protocol_t * server,
                                              const struct rocketnet_address_t * from,
                                              const uint8_t * packet_data,
                                              int packet_bytes,
                                              uint64_t current_timestamp,
                                              rocketnet_time_t current_time,
                                              uint8_t * response_packet,
                                              int * response_bytes,
                                              uint8_t * out_payload,
                                              int * out_payload_bytes,
                                              int * out_payload_client_index );

// The receive entry the server transport calls, with nothing copied twice.
// known_mapping_index is the caller's encryption-map lookup for from (-1 for
// none), made with nothing changing the map since, or
// ROCKETNET_SERVER_MAPPING_NOT_LOOKED_UP and the protocol looks it up: a
// sealed packet and a connection request each pay one keyed hash, the
// request's existing-mapping rung taking the same answer. The packet opens into opened, the caller's
// ROCKETNET_RECEIVE_CEILING bytes; an accepted payload is delivered where it
// opened, *out_payload pointing at its bytes inside opened (NULL otherwise),
// and one above out_payload_capacity is refused whole as
// RECEIVE_CURSOR_TOO_SMALL. Every counter is the one process_packet counts.

#define ROCKETNET_SERVER_MAPPING_NOT_LOOKED_UP -2

// One pass over the clients (proofs/tla/RNClientPass.tla).
//
// The transport fills one of these for each packet it has received, and chains together the session packets of each
// connected client in arrival order. rocketnet_server_protocol_pass_client then does everything that one client's
// packets ask for, on any thread: decrypt, replay window, acknowledgements, statistics. All of it is that client's own state,
// so different clients run at once and in any order. What is not his own is left for the main thread: the counters
// come back in the pass, and a goodbye only ends the chain. The main thread frees the slot, and processes
// what is left of the chain as packets from an address with no connection, as it would have.

struct rocketnet_server_open_t
{
    const uint8_t * packet_data;
    uint8_t * opened;                                       // ROCKETNET_RECEIVE_CEILING bytes for the plaintext
    uint64_t owner_generation;                              // the mapping's, when it was looked up
    const uint8_t * payload;                                // inside opened, NULL for none
    uint64_t payload_sequence;
    int payload_bytes;
    int packet_bytes;
    int mapping_index;                                      // as rocketnet_encryption_map_find gave it, or ROCKETNET_SERVER_MAPPING_NOT_LOOKED_UP
    int next;                                               // the client's next packet, -1 for none
    int outcome;                                            // ROCKETNET_SERVER_PROCESS_*, once done
    bool shape_valid;
    bool done;                                              // the pass processed it
};

#define ROCKETNET_SERVER_PASS_GOES_ON           0
#define ROCKETNET_SERVER_PASS_GOODBYE           1           // his slot is to be freed
#define ROCKETNET_SERVER_PASS_INTEGRITY_LIMIT   2           // his mapping is to be torn down

struct rocketnet_server_pass_t
{
    uint64_t * counters;                                    // ROCKETNET_NUM_COUNTERS, added to
    uint64_t * acked_ids;                                   // the packet ids his blocks newly acknowledged
    int acked_capacity;
    int num_acked;
    int ended;                                              // ROCKETNET_SERVER_PASS_*
    uint64_t payload_sequence;
};

void rocketnet_server_protocol_pass_client( struct rocketnet_server_protocol_t * server, struct rocketnet_server_open_t * opens, int first,
                                            rocketnet_time_t current_time, struct rocketnet_server_pass_t * pass );

// What the main thread owes a client whose pass ended

void rocketnet_server_protocol_pass_ended( struct rocketnet_server_protocol_t * server, int client_index, int ended );

int rocketnet_server_protocol_process_received( struct rocketnet_server_protocol_t * server,
                                                const struct rocketnet_address_t * from,
                                                int known_mapping_index,
                                                const uint8_t * packet_data,
                                                int packet_bytes,
                                                uint64_t current_timestamp,
                                                rocketnet_time_t current_time,
                                                uint8_t * response_packet,
                                                int * response_bytes,
                                                uint8_t * opened,
                                                int out_payload_capacity,
                                                const uint8_t ** out_payload,
                                                int * out_payload_bytes,
                                                int * out_payload_client_index );

// Rotates the connection cookie key when current_time has reached
// cookie_key_rotation_time. With an on-time rotation the outgoing key is kept
// as previous_cookie_key until cookie_key_rotation_time + period; after a
// stall past the whole window the previous key is zeroed and cleared.

void rocketnet_server_protocol_rotate_cookie_key_if_due( struct rocketnet_server_protocol_t * server,
                                                         rocketnet_time_t current_time );

// The server's per-frame update: cookie key rotation and the sweep. Call once
// per frame with the mocked or real clocks -- nothing in here reads a clock.
// An unestablished mapping past its handshake deadline is removed; an
// established one idle past its timeout releases its slot -- the client timed
// out -- and its mapping with it. The sweep lives here rather than in the map
// because the decision touches the slots.

void rocketnet_server_protocol_update( struct rocketnet_server_protocol_t * server,
                                       rocketnet_time_t current_time );

// Builds a keep-alive for a connected client at the mapping's next session
// sequence, and stamps the send. The sealed plaintext opens with the ack
// block built from this connection's receive state, so the wire size
// varies: 41 bytes with the minimum block, growing with loss events, never
// past the send budget. Returns the wire size, or 0 for a client index
// that is not connected.

int rocketnet_server_write_keep_alive( struct rocketnet_server_protocol_t * server,
                                       int client_index,
                                       rocketnet_time_t current_time,
                                       uint8_t * out_packet );

// The reference an inbound ack block's 32-bit largest is reconstructed
// against: this end's highest session sequence actually sealed and recorded
// sent on the connection, never the next sequence less one, which counts
// sequences a fill has taken but not yet sealed.

uint64_t rocketnet_server_protocol_highest_sent_session( struct rocketnet_server_protocol_t * server,
                                                         int client_index,
                                                         struct rocketnet_encryption_mapping_t * mapping );

// The standalone ack, type 8: built when the client's ack debt -- eliciting
// packets received since the last block this end sent -- has reached the
// threshold. Sending any block resets the debt, so the connection's own
// traffic normally keeps this at zero; it fires when inbound outruns
// outbound. Returns the wire size, or 0 when not due or not connected.

int rocketnet_server_protocol_write_ack_if_due( struct rocketnet_server_protocol_t * server,
                                                int client_index,
                                                rocketnet_time_t current_time,
                                                uint8_t * out_packet );

// The paced form, and which clock it reads turns on whether this client has
// ACKNOWLEDGED a keep-alive:
//
//   until it has -- paced off the last keep-alive sent to it, and ordinary
//   traffic MUST NOT suppress it. The keep-alive carries the client index and
//   a client lacking its index cannot re-provoke one, so this is the repair
//   that must not be suppressible.
//
//   once it has -- paced off the last send of anything, so ordinary traffic
//   suppresses it and keep-alives appear only on an otherwise idle
//   connection.
//
// The acknowledgment is the client's unverifiable claim, not proof; see
// _Keep-alive generation_ in standard/RATIONALE.md. The caller loops the client indices each frame. Returns 0 when
// not connected or not due.

int rocketnet_server_protocol_write_keep_alive_if_due( struct rocketnet_server_protocol_t * server,
                                                       int client_index,
                                                       rocketnet_time_t current_time,
                                                       uint8_t * out_packet );

// Read-only preflight for the update sweep. True when the keep-alive or
// standalone ACK writer may need a frame; the writers retain priority and
// all packet/state changes. Also leaves a missing mapping for the transport's diagnostic.
int rocketnet_server_protocol_maintenance_due( const struct rocketnet_server_protocol_t * server,
                                               int client_index, rocketnet_time_t current_time, rocketnet_time_t * next_check = nullptr );

// Records the same missing-mapping diagnostic as the protocol writers when
// the transport cannot look up an address for an internally allowed -1 slot.
void rocketnet_server_protocol_note_missing_mapping( struct rocketnet_server_protocol_t * server );

#define ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS 10

// The deliberate server-side disconnect of one connected client: fills the
// redundant burst -- ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS sealed
// disconnect packets at consecutive session sequences, each opening with
// the same ack block, at ROCKETNET_SEND_BUDGET stride in out_packets --
// sets out_packet_count and the shared per-packet wire size, then releases
// the slot and destroys the mapping immediately. The reasons live above
// the library: the game decides why. Does nothing (count zero) when the
// client is not connected.

void rocketnet_server_protocol_disconnect_client( struct rocketnet_server_protocol_t * server,
                                                  int client_index,
                                                  uint8_t * out_packets,
                                                  int * out_packet_count,
                                                  int * out_packet_bytes );

// Starts a payload packet for a connected client: writes the client's address
// to *to and takes the next session send sequence into *sequence. Returns 1,
// or 0 when the client is not connected or has no mapping.

int rocketnet_server_protocol_start_payload( struct rocketnet_server_protocol_t * server,
                                             int client_index,
                                             struct rocketnet_address_t * to,
                                             uint64_t * sequence );

// seals the frame's payload in place, opening the sealed plaintext with the
// ack block, records the sent packet in the delivery bookkeeping under
// packet_id -- the join key surfaced when the packet is acknowledged -- and
// stamps the send.

int rocketnet_server_protocol_seal_payload_frame( struct rocketnet_server_protocol_t * server,
                                                  int client_index,
                                                  uint64_t sequence,
                                                  uint64_t packet_id,
                                                  uint8_t * wire_start,
                                                  int payload_bytes,
                                                  rocketnet_time_t current_time );

#if ROCKETNET_DEV
int rocketnet_server_protocol_write_payload( struct rocketnet_server_protocol_t * server,
                                             int client_index,
                                             const uint8_t * payload_data,
                                             int payload_bytes,
                                             rocketnet_time_t current_time,
                                             uint8_t * out_packet );
#endif // #if ROCKETNET_DEV

// the connected client's address, for fill-phase callers that build wire
// frames without burning a sequence. returns 0 when not connected.

int rocketnet_server_protocol_client_address( struct rocketnet_server_protocol_t * server,
                                              int client_index,
                                              struct rocketnet_address_t * out_address );

// Commit only after the message layer accepted the entire payload.
void rocketnet_server_protocol_accept_payload( struct rocketnet_server_protocol_t * server, int client_index, uint64_t connection_id, uint64_t sequence, bool before_sweep = false );

#endif // ROCKETNET_SDK_ROCKETNET_SERVER_PROTOCOL_H
