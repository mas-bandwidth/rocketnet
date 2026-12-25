/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_ALLOCATOR_H
#define ROCKETNET_SDK_ROCKETNET_ALLOCATOR_H

#include "rocketnet_time.h"
#include "rocketnet_internal.h"
#include "rocketnet_counters.h"

#include <stdint.h>
#include <stddef.h>
#if !ROCKETNET_FIXED_POINT
#include <float.h>
#endif // #if !ROCKETNET_FIXED_POINT

// Layer 1 of the message layer: the region (proofs/tla/RNConnectionMemory.tla, sized per docs/LOAD.md Table 3).
//
// One fixed region per connection: per server slot, and the client's one.
// An arena is the one block an object holds from create, with its regions
// (max_clients for a server, 1 for a client): the one rocketnet_malloc the
// create makes, or a block the caller supplies. Nothing in it is allocated,
// freed or grown again until destroy. A region is carved at connect -- every
// table reset, every free list threaded -- in its own memory, allocating
// nothing. Every queue, window, buffer and block the channel layers need is
// a typed carve-out of the region, sized from the connection's config by
// docs/LOAD.md Table 3's formula.
//
// A send with no room is a counted refusal (MESSAGE_SEND_STORE_FULL,
// MESSAGE_SEND_QUEUE_FULL), never growth, and the connection goes on
// (standard/MESSAGES.md m1.7). Only the receive side's broken invariant takes
// the region to its sticky exhausted state with the reason
// ROCKETNET_DISCONNECT_REASON_MESSAGE_MEMORY_EXHAUSTED; the owner's update reads
// rn_connection_memory_decide and disconnects that connection (a server
// kicks the slot, a client disconnects itself), and rn_region_reset gives
// the slot's next client a fresh region (proofs/tla/RNConnectionMemory.tla).
//
// A region is one connection's, under the one-writer-per-connection rule
// (16.1): nothing here locks. The counters it refuses into are its owner's,
// shared by all of an object's regions, so refusals add atomically.

// ----------------------------------------------------------------
//                          the entry types
// ----------------------------------------------------------------

// Each is pinned to docs/LOAD.md Table 3's working figure by a static assert in
// rocketnet_allocator.cpp, so the formula and the code cannot drift.

#define RN_DESCRIPTOR_NONE      0xFFFFFFFFu

// rn_channel_receive_t held_sequenced: the high bit marks a code-4 hold (its
// receive descriptor index below it), clear for a code-1 hold
#define RN_SEQUENCED_RELIABLE_HOLD 0x80000000u
#define RN_CHUNK_NONE           0xFFFFFFFFu
#define RN_HANDLE_INDEX         0x3FFFFFFFu     // a chunk handle's index bits; its class is the top two
#define RN_RESEND_NONE          0xFFFFFFFFu

struct rn_channel_send_t                // 64 bytes (7.1): ready membership is a ticket plus the head generation, linked by channel index
{
    uint32_t ordered_write;             // next ordering index for an ordered send
    uint32_t sequenced_write;           // next sequencing index; zeroed by every ordered send
    uint32_t queue_head, queue_tail;    // the first and last descriptor of this channel's reliable FIFO, linked by queue_next; RN_DESCRIPTOR_NONE when empty
    uint64_t queued[4];                 // live queued count per priority (holes are not counted)
    uint32_t ready_prev, ready_next;    // the neighbouring ready channels, RN_DESCRIPTOR_NONE at the ends and when not ready
    uint32_t ready_ticket;              // 0 when this channel is not on the ready list; else its membership ticket
    uint32_t ready_generation;          // generation of the live queue head when this channel joined the ready list
};

struct rn_channel_receive_t             // 24 bytes (7.1)
{
    uint32_t ordered_read;              // next ordering index to deliver: 32 bits here, compared modulo 2^24 with the wire's
    uint32_t sequenced_watermark;       // lowest sequencing index still deliverable in this epoch
    uint32_t held_sequenced;            // descriptor of the newest held future sequenced message, or RN_DESCRIPTOR_NONE
    uint32_t held_sequenced_first;      // the first number of that hold when it is code 4
    uint32_t block_in_turn;             // the in-turn code-4 block still collecting fragments, or RN_DESCRIPTOR_NONE
    uint32_t block_in_turn_first;       // that block's first number
};

struct rn_send_number_t                 // 32 bytes: the sender's per-number table, indexed number % W (6.1)
{
    uint64_t number;                    // the message number, reconstructed u64
    uint64_t ring_start;                // absolute ring position of this fragment
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t last_send;                  // RN_SEND_NUMBER_NEVER_SENT: never sent; else the last send time (>= 0), or a negative failed-send sentinel
#else // #if ROCKETNET_FIXED_POINT
    double last_send;                   // RN_SEND_NUMBER_NEVER_SENT: never sent; else the last send time (>= 0.0), or a negative failed-send sentinel
#endif // #if ROCKETNET_FIXED_POINT
    uint32_t descriptor;                // the send descriptor, or RN_DESCRIPTOR_NONE
    uint16_t fragment;                  // index within its block
    uint8_t acked;
};

#if ROCKETNET_FIXED_POINT
// A real send time is >= 0, so no real send can equal this sentinel (or a
#else // #if ROCKETNET_FIXED_POINT
// A real send time is >= 0.0, so no real send can equal this sentinel (or a
#endif // #if ROCKETNET_FIXED_POINT
// negative sentinel). Whether a number has been sent is never inferred from a
// send time a real send can have (RNResendTiming!Due reads lastSend as a real
// tick, 0 included).
#if ROCKETNET_FIXED_POINT
#define RN_SEND_NUMBER_NEVER_SENT   ( -ROCKETNET_TIME_MAX )
#else // #if ROCKETNET_FIXED_POINT
#define RN_SEND_NUMBER_NEVER_SENT   ( -DBL_MAX )
#endif // #if ROCKETNET_FIXED_POINT

// the number was never sent
static inline bool rn_send_number_never_sent( rocketnet_time_t last_send ) { return last_send == RN_SEND_NUMBER_NEVER_SENT; }

// unsent (never sent) or a failed send (negative sentinel): due now as a first
// write, in the same class's FIFO
#if ROCKETNET_FIXED_POINT
static inline bool rn_send_number_unsent_due( rocketnet_time_t last_send ) { return last_send < 0; }
#else // #if ROCKETNET_FIXED_POINT
static inline bool rn_send_number_unsent_due( double last_send ) { return last_send < 0.0; }
#endif // #if ROCKETNET_FIXED_POINT

struct rn_receive_descriptor_t          // 32 bytes: the receiver's descriptors, indexed number % W (6.1)
{
    uint64_t number;
    uint32_t ordering;
    uint32_t sequencing;
    uint32_t ring;                      // offset in the receive ring
    uint32_t bytes;
    uint16_t channel;
    uint8_t code;
    uint8_t live;
    uint16_t block_have;                // fragments received, on a block's first-number descriptor
    uint16_t block_count;
};

struct rn_held_entry_t                  // 16 bytes: the held-ordered index, 2W open-addressed entries (6.1)
{
    uint64_t key;                       // ( channel & 0x1FFFF ) << 24 | ordering, 41 bits (rn_held_key)
    uint32_t number;                    // the low 32 bits of the held descriptor's number: its slot (number % W) and its identity
    uint32_t used;
};

struct rn_send_descriptor_t             // 72 bytes: one queued or in-flight send (Q of them)
{
    uint32_t chunk;                     // the store chunk's handle, RN_CHUNK_NONE for a span
    uint32_t bytes;
    uint32_t serial;                    // the receipt serial (7.4)
    uint32_t generation;                // the slot's generation tag: bumped on every take, never reset by a free
    uint32_t ordering;
    uint32_t sequencing;
    uint64_t first_number;              // the first message number, once numbered (6.2)
    uint16_t channel;
    uint8_t reliability;
    uint8_t priority;
    uint8_t in_use;                     // the slot's live bit: 1 while the descriptor is held
    uint8_t flags;                      // RN_SEND_FLAG_*
    uint16_t fragments;
    uint16_t fragments_acked;
    uint16_t schedule_flags;            // RN_SCHEDULE_QUEUED while this descriptor is a live queue entry
    uint8_t reserved[2];                // unused spare bytes
    uint32_t enqueue_ticket;            // 0 not queued; else the enqueue ticket (from 1)
    uint32_t queue_next;                // the next descriptor in its channel's reliable FIFO, RN_DESCRIPTOR_NONE at the tail
    uint32_t span_prev;                 // RN_SEND_FLAG_SPAN: the next older live span, RN_DESCRIPTOR_NONE at span_first
    uint32_t span_start;                // RN_SEND_FLAG_SPAN: the span's byte offset in the send spans (4)
    uint32_t span_next;                 // RN_SEND_FLAG_SPAN: the next newer live span, RN_DESCRIPTOR_NONE at span_last
    uint32_t free_slot;                 // the flat descriptor free stack's slot at this descriptor's index: the descriptor at that stack depth
};

// a send descriptor's flags

#define RN_SEND_FLAG_SPAN       0x01    // the message lives in one contiguous span of the send spans, not in store chunks
#define RN_SEND_FLAG_RECEIPT_PROMOTED 0x02 // a large public type 5 uses reliable wire code 2 and receives one ACKED outcome
#define RN_SEND_FLAG_RECEIPT_RELIABLE 0x04 // public type 6 or 7 uses reliable wire code 2 or 3 and receives one ACKED outcome
#define RN_SEND_FLAG_CONTROL    0x08    // a layer control record (CONFIG, standard/MESSAGES.md m11): code 2 with CONTROL set, never an application message

#define RN_SCHEDULE_QUEUED      0x0001u

struct rn_sent_packet_t                 // 32 bytes: the sent-packet ring, P entries (6.4)
{
    uint64_t packet_id;
    rocketnet_time_t send_time;
    uint32_t ref_first;                 // first of this packet's references in the reference ring
    uint16_t ref_count;
    uint16_t unreliable_receipts;
    uint32_t receipt_first;
};

struct rn_sent_index_t                  // 16 bytes: packet_id -> sent ring entry, 2P open-addressed entries (6.1)
{
    uint64_t packet_id;
    uint32_t entry;
    uint32_t used;
};

struct rn_delivery_t                    // 24 bytes: one delivered message, valid until the next update (10.1)
{
    union
    {
        const uint8_t * data;           // into the payload (zero copy) or the receive ring
        uint64_t data_bits;             // pins the field at 8 bytes on a 32-bit target too
    };
    int32_t bytes;
    uint16_t channel;
    uint8_t code;
    uint8_t pad;
    uint32_t serial;
    uint32_t descriptor;                // the receive descriptor slot to release when the update ends, or RN_DESCRIPTOR_NONE (7.2, 8)
};

struct rn_sequenced_hold_t              // 16 hot bytes: metadata for the newest unreliable sequenced hold (7.3)
{
    uint32_t bytes;
    uint32_t ordering;
    uint32_t sequencing;
    uint16_t channel;
    uint8_t used;
    uint8_t code;
};

// Cold bytes live in a separate array, indexed by the same hold slot. Scans
// and view expiry touch only the compact metadata array above.
struct rn_sequenced_payload_t
{
    uint8_t data[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
};

struct rn_receipt_t                     // 16 bytes: the receipt ring, Rq entries (7.4)
{
    uint32_t serial;
    int32_t status;                     // ROCKETNET_RECEIPT_STATUS_*
    uint32_t reserved[2];
};

struct rn_unreliable_entry_t            // 8 bytes: one unreliable queue entry (proofs/tla/RNIndexRing.tla)
{
    uint32_t descriptor;                // the queued send descriptor
    uint32_t ticket;                    // its enqueue ticket when pushed; a tombstone once the descriptor's ticket differs
};

struct rn_resend_link_t                 // 8 bytes: resend sequence entry, indexed number % W (6.4)
{
    uint32_t prev;                      // previous slot in its sequence in bits 0..30 (0x7FFFFFFF: the head), linked flag in bit 31; 0 when not in a sequence
    uint32_t next;                      // next slot in its sequence in bits 0..30 (0x7FFFFFFF: the tail), chunk-class flag in bit 31
};

// Queue scheduling (proofs/tla/RNChannelQueuesLayout.tla, proofs/tla/RNUnreliableRingLayout.tla). A descriptor's enqueue ticket is
// unique on the connection until the counter wraps, and nonzero while the
// descriptor is queued. The unreliable ring names an entry by it, so an entry
// whose descriptor took another ticket is a tombstone; the per-channel reliable
// FIFO is linked by queue_next and nothing leaves it from the middle.
// Resend capacity stays W: one slot is in at most one resend sequence, linked
// to its neighbours by slot index in rn_resend_link_t, and an ack unlinks its
// number before marking it acked, so a resend walk visits only unacked numbers
// (proofs/tla/RNResendGenerations.tla).

// ----------------------------------------------------------------
//                        the region's layout
// ----------------------------------------------------------------

enum
{
    RN_PART_CHANNEL_SEND = 0,           // 64 C
    RN_PART_CHANNEL_RECEIVE,            // 24 C
    RN_PART_SEND_NUMBERS,               // 32 W
    RN_PART_SEND_FIRST_SENDS,           // 8 W
    RN_PART_RECEIVE_DESCRIPTORS,        // 32 W
    RN_PART_RECEIVED_BITS,              // W / 8
    RN_PART_HELD_INDEX,                 // 16 * 2W
    RN_PART_RECEIVE_RING,               // B
    RN_PART_SEND_DESCRIPTORS,           // 72 Q
    RN_PART_SEND_STORE,                 // S
    RN_PART_SENT_PACKETS,               // 32 P
    RN_PART_SENT_INDEX,                 // 16 * 2P
    RN_PART_SENT_REFS,                  // 4 * 16P
    RN_PART_DELIVERIES,                 // 24 (W + Du)
    RN_PART_SEQUENCED_HOLDS,            // 1440 Ru (16 hot + 1416 payload + 4 free-stack + 4 delivered list per hold)
    RN_PART_RECEIPTS,                   // 16 Rq
    RN_PART_RESEND_FIFO,                // 8 W
    RN_PART_UNRELIABLE_RING,            // 8 * 2Q
    RN_PART_SEND_SPANS,                 // B
    RN_NUM_PARTS
};

#define RN_STORE_SMALL          0
#define RN_STORE_MEDIUM         1
#define RN_STORE_LARGE          2
#define RN_STORE_NUM_CLASSES    3

#define RN_STORE_SMALL_BYTES    128
#define RN_STORE_MEDIUM_BYTES   512
#define RN_STORE_LARGE_BYTES    ROCKETNET_MESSAGE_FRAGMENT_BYTES

struct rn_region_layout_t
{
    uint64_t offset[RN_NUM_PARTS];      // from the region base, each 64-aligned
    uint64_t bytes[RN_NUM_PARTS];       // the formula's term, exactly
    uint64_t formula_bytes;             // the sum of the terms: docs/LOAD.md Table 3's figure
    uint64_t region_bytes;              // the exact region: the formula plus each part's alignment padding
    uint32_t store_chunks[RN_STORE_NUM_CLASSES];
};

// the parts the maximum resend-delay payload reserve sizes: the send
// descriptors Q, the send store S and its chunks per class, and the send
// spans SR. A reserve whose descriptor or chunk indices, or whose span bytes,
// do not fit in 32 bits is refused, false with a log line naming the rule.
// rocketnet_message_validate_config runs it, so a validate and a create
// refuse the same configs. The config's fields are already in range.
struct rn_region_reserve_sizes_t
{
    uint64_t Q;
    uint64_t SR;
    uint64_t S;
    uint32_t chunks[RN_STORE_NUM_CLASSES];
};

bool rn_region_reserve_sizes( const rocketnet_message_config_t * config, rn_region_reserve_sizes_t * sizes );

// false, with a log line naming the rule, for a refused config. NULL is the defaults.
bool rn_region_layout( const rocketnet_message_config_t * config, rn_region_layout_t * layout );

#if ROCKETNET_DEV
const char * rn_region_part_name( int part );
#endif // #if ROCKETNET_DEV

// the message table's field descriptors, as the transports' (rocketnet_config.h)
struct rocketnet_config_field_t;
const struct rocketnet_config_field_t * rocketnet_message_config_fields( int * num_fields );

// ----------------------------------------------------------------
//                            the send store
// ----------------------------------------------------------------

// S bytes in three classes of fixed chunks (4). A message of 1 to 1152 bytes
// takes one chunk of the smallest class that fits, and only that class; a
// larger message takes a span of the send spans, never the store. A class's
// part of S holds its chunks, then one u32 of metadata per chunk (the class's
// meta array): a live bit and the slot's generation tag, bumped on every take
// of the chunk and never 0 on a live chunk; then one u32 per chunk for the
// class's free stack. No chunk stores a reference to another, and no byte
// outside S is spent on them. The live bit makes a double free a refusal,
// never a corrupted pool.
//
// A handle is the class in its top two bits and the chunk index below.
//
// The pool is lazy (proofs/tla/RNSendStoreLayout.tla): chunks [0, fresh)
// have been taken at least once since the init and are free or held; chunks
// [fresh, num_chunks) were never taken, and neither their meta nor their
// bytes are written or read until they are. The free stack holds exactly the
// free chunks below fresh, each once, in entries [0, free_top); entries at or
// past free_top are never read. A take pops the stack, or takes fresh when the
// stack is empty, and a free pushes: both O(1), and the choice never reads a
// held chunk's meta, whichever chunks the receiver's acks have freed.

#define RN_META_LIVE            0x80000000u     // the chunk is held
#define RN_META_GENERATION      0x7FFFFFFFu     // the chunk's generation tag: 1 on its first take, skipping 0 when it wraps

struct rn_store_class_t
{
    uint8_t * data;
    uint32_t * meta;                    // one u32 per chunk, after the class's chunks
    uint32_t * free_stack;              // one u32 per chunk, after the meta: the free chunks below fresh in [0, free_top)
    uint32_t chunk_bytes;
    uint32_t num_chunks;
    uint32_t free_top;                  // the free stack's depth: the free chunks below fresh
    uint32_t free_count;
    uint32_t fresh;                     // chunks [0, fresh) have been taken since the init
};

struct rn_send_store_t
{
    rn_store_class_t classes[RN_STORE_NUM_CLASSES];
};

uint32_t rn_send_store_chunks_for( uint64_t store_bytes, int class_index );

int rn_send_store_class_for( int bytes );

// true when a message of `bytes` (1 to RN_STORE_LARGE_BYTES) can take a chunk
// now, with the chunk's index in its class: the one test the allocation makes
// (proofs/tla/RNSendStoreLayout.tla Alloc's guard); pure
bool rn_send_store_find( const rn_send_store_t * store, int bytes, uint32_t * out_index );

// takes the chunk rn_send_store_find returned, unchanged since: its handle
uint32_t rn_send_store_take( rn_send_store_t * store, int bytes, uint32_t index );

bool rn_send_store_free_checked( rn_send_store_t * store, uint32_t handle );     // false: not a held chunk, nothing changed

void rn_send_store_free( rn_send_store_t * store, uint32_t handle );

uint8_t * rn_send_store_chunk_data( const rn_send_store_t * store, uint32_t handle );

inline int rn_send_store_chunk_class( uint32_t handle ) { return (int) ( handle >> 30 ); }

#if ROCKETNET_DEV
uint32_t rn_send_store_free_chunks( const rn_send_store_t * store, int class_index );

uint32_t rn_send_store_total_chunks( const rn_send_store_t * store, int class_index );

// the chunk slot's current generation tag, or 0 for a handle the store did
// not issue
uint32_t rn_send_store_chunk_generation( const rn_send_store_t * store, uint32_t handle );

// Present only in the unit-test library; counts the entries the store
// examines to choose a chunk (rn_send_store_find, so every allocation and
// every room query), never production state.
struct rn_store_cost_t
{
    uint64_t choice_visits;
};
void rn_store_cost_reset();
rn_store_cost_t rn_store_cost_read();
#endif // #if ROCKETNET_DEV

// ----------------------------------------------------------------
//                              the region
// ----------------------------------------------------------------

struct rn_region_t
{
    uint8_t * base;
    uint64_t bytes;
    rocketnet_counters_t * counters;    // the owner's; refusals count here
    uint64_t carves;                    // connections this region has carried

    uint32_t num_channels;              // C
    uint32_t window;                    // W
    uint32_t ring_bytes;                // B
    uint32_t queue;                     // Q
    uint32_t packets;                   // P
    uint32_t held_entries;              // 2W
    uint32_t sent_index_entries;        // 2P
    uint32_t sent_ref_entries;          // 16P
    uint32_t delivery_entries;          // W + Du
    uint32_t holds;                     // Ru
    uint32_t receipt_entries;           // Rq
    uint32_t max_message_bytes;
    uint32_t fragment_bytes;            // F, the block stride of this region's connection (F(P), sdk/rocketnet_link_mtu.h): ROCKETNET_MESSAGE_FRAGMENT_BYTES until the connection's packet size sets it (rn_endpoint_reset)
    uint32_t room_refusals;             // this region's sends refused for no room (QUEUE_FULL, STORE_FULL): written by its connection's one filler, so a start reads its own refusal here, not on the owner's shared counters

    rn_channel_send_t * channel_send;
    rn_channel_receive_t * channel_receive;
    rn_send_number_t * send_numbers;
    rocketnet_time_t * send_first_sends;         // each number's first send time, indexed number % W like send_numbers; valid once its last_send is not RN_SEND_NUMBER_NEVER_SENT
    rn_receive_descriptor_t * receive_descriptors;
    uint64_t * received_bits;
    rn_held_entry_t * held_index;
    uint8_t * receive_ring;
    rn_send_descriptor_t * send_descriptors;
    uint8_t * store_memory;
    uint64_t store_bytes;
    rn_send_store_t store;
    uint8_t * send_spans;               // the contiguous spans of messages above one store chunk (4)
    uint32_t span_bytes;                // SR, the spans' size
    uint32_t span_head;                 // the byte offset of the oldest live span's start (the reclaim floor)
    uint32_t span_tail;                 // the byte offset the next span is placed at
    uint32_t span_tail_undo;            // the tail before the newest span was linked, 0xFFFFFFFF once spent: freeing that span while older ones live puts the tail back
    uint32_t span_first, span_last;     // the oldest and the newest live span's descriptor, RN_DESCRIPTOR_NONE when none
    uint32_t schedule_ticket_next;      // next enqueue ticket (from 1); 0 is never issued
    uint32_t schedule_ticket_wrapped;   // 1 once the ticket counter wraps, until the unreliable queue's next push renumbers its entries
    rn_sent_packet_t * sent_packets;
    rn_sent_index_t * sent_index;
    uint32_t * sent_refs;
    rn_delivery_t * deliveries;
    rn_sequenced_hold_t * sequenced_messages_held;
    rn_sequenced_payload_t * sequenced_message_payloads;
    uint32_t * sequenced_hold_free_stack;       // free hold indices in the holds part, the top at sequenced_hold_free_count - 1
    uint32_t sequenced_hold_free_count;         // holds on the free stack: taken in O(1), never scanned for
    uint32_t held_count;                        // held-index entries in use: at most W, one per live number (proofs/tla/RNHeldOwnership.tla HeldBound); the used cells exactly (proofs/tla/RNOpenAddress.tla CountExact)
    uint32_t * sequenced_holds_delivered;       // delivered (used == 2) hold indices in the holds part, this update's
    uint32_t sequenced_holds_delivered_count;   // delivered holds the end-of-update pass returns, none when zero
    rn_receipt_t * receipts;
    rn_resend_link_t * resend_fifo;
    rn_unreliable_entry_t * unreliable_ring;    // 2 x queue entries: the unreliable FIFO in push order
    uint32_t unreliable_ring_entries;

    uint32_t descriptors_free_top;      // the descriptor free stack's depth: taken-then-freed handles on the stack, in the descriptors' free_slot array
    uint32_t descriptors_free;          // queue less the descriptors in use
    uint32_t descriptors_fresh;         // descriptors [0, fresh) have been taken since the carve; the rest are untouched (proofs/tla/RNLazyPool.tla)

    uint32_t exhausted;                 // sticky until reset: the receive side or the CONFIG found no room (RNConnectionMemory Exhaust); a send with none is refused (Refuse)
    int32_t exhausted_reason;           // ROCKETNET_DISCONNECT_REASON_*: NONE, or MESSAGE_MEMORY_EXHAUSTED

    uint32_t send_room_armed;           // 1 until the send room watch reports a crossing, 1 again below half (rn_region_send_room_watch)
    uint32_t short_messages;            // 1: a packet of one plain message leaves in the SINGLE form (rn_message_object_set_short_messages). Kept across connections

    uint64_t held_key_a;                // the held index's home key (rn_held_home): drawn at every carve, never logged or sent
    uint64_t held_key_b;
};

// The block stride F of the region's connection (standard/MESSAGES.md m2.2,
// m8): F(P) of its packet size, ROCKETNET_MESSAGE_FRAGMENT_BYTES (1152) at the
// ceiling and for a region no connection has set. Every fragment count,
// fragment offset and block shape of this connection reads it, so both ends,
// which know the same P, agree.
inline uint32_t rn_region_fragment_bytes( const rn_region_t * region )
{
    return region->fragment_bytes > 0 ? region->fragment_bytes : (uint32_t) ROCKETNET_MESSAGE_FRAGMENT_BYTES;
}

// The next enqueue ticket on this connection. 0 is never issued.
// proofs/tla/RNUnreliableRingLayout.tla DrawOther: one counter for every enqueue, the wrap noted.

static inline uint32_t rn_region_schedule_ticket( rn_region_t * region )
{
    uint32_t ticket = region->schedule_ticket_next;
    if ( ticket == 0 )
    {
        ticket = 1;
    }

    uint32_t next = ticket + 1;
    if ( next == 0 )
    {
        next = 1;
        region->schedule_ticket_wrapped = 1;
    }

    region->schedule_ticket_next = next;

    return ticket;
}

static inline void rn_descriptor_enqueue_stamp( rn_region_t * region, rn_send_descriptor_t * descriptor )
{
    descriptor->enqueue_ticket = rn_region_schedule_ticket( region );
    descriptor->queue_next = RN_DESCRIPTOR_NONE;
    descriptor->schedule_flags = (uint16_t) RN_SCHEDULE_QUEUED;
}

static inline bool rn_descriptor_schedule_live( const rn_send_descriptor_t * descriptor )
{
    return descriptor->in_use && ( descriptor->schedule_flags & RN_SCHEDULE_QUEUED ) != 0 &&
           descriptor->enqueue_ticket != 0;
}

#if ROCKETNET_DEV
// Present only in the unit-test library; counts descriptors examined by
// rn_span_unlink's edge search, never production state.
struct rn_span_cost_t
{
    uint64_t edge_visits;
};
void rn_span_cost_reset();
rn_span_cost_t rn_span_cost_read();
#endif // #if ROCKETNET_DEV

// at connect: every table back to its empty state, every free list
// emptied (the descriptor pool and the store's classes are lazy,
// proofs/tla/RNLazyPool.tla) and the exhausted state cleared, in the region's own
// memory. Allocates nothing. The ring's, the store's and the pools' bytes
// are not cleared: nothing reads them before writing them. The held index's
// home key is drawn fresh (randombytes_buf), so no connection's key tells a
// sender the next one's.
void rn_region_carve( rn_region_t * region );

// the slot's region when its connection ends and before the slot is reused
// (RNConnectionMemory Reuse): the carve, so a reused slot starts exactly as
// a fresh one and nothing of the previous client is reachable.
void rn_region_reset( rn_region_t * region );

// one send's descriptor and store chunk, both or neither. The descriptor
// index, or RN_DESCRIPTOR_NONE: a full pool counts MESSAGE_SEND_QUEUE_FULL,
// a full store class MESSAGE_SEND_STORE_FULL; either is a refusal that leaves
// the region as it was (standard/MESSAGES.md m1.7). bytes outside 1..min(max_message_bytes,
// RN_STORE_LARGE_BYTES) is the caller's refusal to count, takes nothing here
// and is not exhaustion.
uint32_t rn_region_send_alloc( rn_region_t * region, int bytes );

// RNConnectionMemory Exhaust: an operation of this region's connection found
// no room for something it must not drop (the CONFIG, a receive ring placement,
// a hold). Sticky until rn_region_reset; the first call counts
// MESSAGE_MEMORY_EXHAUSTED on the owner's counters, later calls nothing.
void rn_region_exhaust( rn_region_t * region );

bool rn_region_exhausted( const rn_region_t * region );

#if ROCKETNET_DEV
int rn_region_exhausted_reason( const rn_region_t * region );     // ROCKETNET_DISCONNECT_REASON_*
#endif // #if ROCKETNET_DEV

// RNConnectionMemory Kick, the decision: pure, allocation-free, called by the
// owner every update. ROCKETNET_DISCONNECT_REASON_NONE, or the reason to end
// this connection with: a server disconnects the slot
// (rocketnet_server_transport_disconnect_client) and resets its region; a
// client disconnects itself (rocketnet_client_transport_disconnect). An
// exhausted connection takes no further room before the kick: both send
// allocators refuse (rn_region_send_alloc and rn_region_send_alloc_span in sdk/rocketnet_allocator.cpp) and a payload is taken no further
// (rn_ordered_receive in sdk/rocketnet_channel.cpp). Room can still come back:
// an ack (rn_endpoint_on_acked in sdk/rocketnet_endpoint.cpp) or an abort frees
// through rn_region_send_free, and nothing takes that room again before the
// reset (RNConnectionMemory Release, allowed while exhausted).
int rn_connection_memory_decide( const rn_region_t * region );

void rn_region_send_free( rn_region_t * region, uint32_t descriptor );

// ----------------------------------------------------------------
//                      the send room watch
// ----------------------------------------------------------------

// The send room is five pools a start message takes from: the send queue's
// descriptors (send_queue_messages), each of the store's three chunk classes
// (send_message_buffer_bytes), and the send spans (receive_message_buffer_bytes). A pool fills
// as start messages take room and empties as the receiver acks them. Running one
// out refuses starts until room returns (m1.7), so a debug build warns before it does.

#define RN_SEND_ROOM_WARN_PERMILLE      750     // a crossing: the fullest pool reaches 75%
#define RN_SEND_ROOM_REARM_PERMILLE     500     // the watch rearms once every pool is below 50%

#define RN_SEND_ROOM_NONE               0
#define RN_SEND_ROOM_CROSSED            1

struct rn_send_room_t
{
    uint64_t store_used_bytes;          // the store's chunks in use, in bytes
    uint64_t store_bytes;               // all of the store's chunks, in bytes
    uint64_t span_used_bytes;           // the send spans from the oldest live span to the tail, padding included
    uint64_t span_bytes;                // SR
    uint32_t used_messages;             // the send queue's descriptors in use
    uint32_t messages;                  // Q
    uint32_t permille;                  // the fullest pool's use, in thousandths
};

// the region's send room now; pure, allocation-free
void rn_region_send_room( const rn_region_t * region, rn_send_room_t * room );

// 1 when a start message of `bytes` bytes would be given room now, so it
// would not be refused; pure. The pool it would take from (the
// store class for up to one fragment, the send spans above it): its free
// bytes and its size, and the free descriptors; each out pointer may be NULL.
int rn_region_send_fits( const rn_region_t * region, int bytes, uint64_t * free_bytes, uint64_t * pool_bytes, uint32_t * free_messages );

// The watch's decision, called around every start message:
// RN_SEND_ROOM_CROSSED once when the fullest pool first reaches
// RN_SEND_ROOM_WARN_PERMILLE, then RN_SEND_ROOM_NONE until every pool is
// below RN_SEND_ROOM_REARM_PERMILLE again. A connection that stays above the
// warning crosses once.
int rn_region_send_room_watch( rn_region_t * region );

// The debug-build warnings, through the log sink at ROCKETNET_LOG_LEVEL_WARN:
// a crossing (rn_region_send_room_watch) and a receive-side exhaustion just
// before its kick, each naming the client or the server slot, the room used against its
// limits and the config fields to raise. A release build compiles both to
// nothing; rn_send_room_warnings is 1 when they are compiled in.
extern const int rn_send_room_warnings;
void rn_region_send_room_note( rn_region_t * region, int is_server, int index );
void rn_region_send_room_exhausted( const rn_region_t * region, int is_server, int index );

// The largest message that takes a store chunk is one fragment of the
// connection's block stride (rn_region_fragment_bytes), 1152 bytes at the
// ceiling. A message above it takes a contiguous span
// (rn_region_send_alloc_span): the application writes it once, in place, and
// every fragment is copied from it into a frame (4, 8). RN_SPAN_MIN_BYTES is
// the ceiling's smallest span; a connection with a smaller stride starts
// spans lower, so a block always lives in a span.
#define RN_SPAN_MIN_BYTES       ( RN_STORE_LARGE_BYTES + 1 )

// One send's descriptor and a contiguous span of the send spans, both or
// neither, for a message of 1 to max_message_bytes bytes. The span is placed
// as RNRing places a holdable record (proofs/tla/RNRing.tla, PlaceSingle): at the
// tail, or at the start of the ring when the tail leaves too little room
// before the end, and admitted only when it stays clear of the oldest live
// span's start. Spans are freed in any order; the head moves to the oldest
// live span. A refusal counts MESSAGE_SEND_STORE_FULL (or QUEUE_FULL) and
// leaves the region as it was, like rn_region_send_alloc (m1.7). The descriptor index, or
// RN_DESCRIPTOR_NONE.
uint32_t rn_region_send_alloc_span( rn_region_t * region, int bytes );

// ----------------------------------------------------------------
//                      the send room decision
// ----------------------------------------------------------------

// The one decision a send's room is taken by. rn_region_send_alloc and
// rn_region_send_alloc_span act on it, and the public room query
// (rocketnet_client_can_send_message, rocketnet_server_can_send_message)
// reads it, so the query and the send never disagree. Pure and
// allocation-free. Checked in the allocation's order: the size, then the sticky
// exhaustion, then a free descriptor, then the chunk or the span. Every check
// is O(1): the span placement of rn_region_send_fit_span, and the chunk of
// rn_region_send_fit_store, which is the chosen class's free stack top or its
// first fresh chunk (rn_send_store_find), whichever chunks are held.
#define RN_SEND_FIT_OK              0   // room: the allocation takes it
#define RN_SEND_FIT_REFUSED         1   // bytes outside the pool's range: the caller's refusal, not exhaustion
#define RN_SEND_FIT_EXHAUSTED       2   // the region is already exhausted (sticky until reset)
#define RN_SEND_FIT_QUEUE_FULL      3   // no free send descriptor: the allocation is refused
#define RN_SEND_FIT_STORE_FULL      4   // no chunks, or no span placement: the allocation is refused

int rn_region_send_fit_store( const rn_region_t * region, int bytes, uint32_t * out_first );
int rn_region_send_fit_span( const rn_region_t * region, int bytes, uint32_t * out_start );

// A start message's room: a store chunk up to one fragment of the
// connection's block stride, a span above it. rn_region_send_take allocates
// it (rn_region_send_alloc or rn_region_send_alloc_span) and
// rn_region_send_fit decides it, by the same size rule.

inline bool rn_region_send_is_span( const rn_region_t * region, int bytes )
{
    return bytes > (int) rn_region_fragment_bytes( region );
}

int rn_region_send_fit( const rn_region_t * region, int bytes );
uint32_t rn_region_send_take( rn_region_t * region, int bytes );

// The bytes of fragment `fragment` of a send, and their length: from the span
// at fragment * F, or from the single store chunk. NULL for a descriptor not in
// use or a fragment outside the send.
const uint8_t * rn_region_send_data( const rn_region_t * region, uint32_t descriptor, uint32_t fragment, uint32_t * out_bytes );

// The writable start of a send's bytes: the span's start, or the store chunk.
uint8_t * rn_region_send_write_pointer( rn_region_t * region, uint32_t descriptor );

// counts one fragment of an in-use send acked, and frees the send (its chunk
// or span, and its descriptor) when its last fragment is acked (6.4).
void rn_region_send_free_fragment( rn_region_t * region, uint32_t descriptor );

#if ROCKETNET_DEV
bool rn_region_contains( const rn_region_t * region, const void * p, uint64_t bytes );
#endif // #if ROCKETNET_DEV

// the receiver's only ring logic (4.3): a placement is 16-aligned and inside B
bool rn_region_ring_span_valid( const rn_region_t * region, uint64_t offset, uint64_t bytes );

// ----------------------------------------------------------------
//                              the arena
// ----------------------------------------------------------------

struct rn_arena_t;

#if ROCKETNET_DEV
// the one allocation: num_regions regions, each laid out, pointed and
// carved. NULL (allocating nothing) for a refused config or count.
rn_arena_t * rn_arena_create( void * context, const rocketnet_message_config_t * config, int num_regions, rocketnet_counters_t * counters );
#endif // #if ROCKETNET_DEV

// the exact bytes of an arena of num_regions regions at config: its header,
// its region structs and its regions. 0 for a refused config or count.
uint64_t rn_arena_required_bytes( const rocketnet_message_config_t * config, int num_regions );

// the same arena in the caller's block, allocating nothing: block must be
// ROCKETNET_ALLOCATION_ALIGNMENT-aligned and block_bytes at least
// rn_arena_required_bytes. A short, misaligned or NULL block is refused
// (NULL), never truncated. Destroy then frees nothing; the block stays the
// caller's, and must outlive the arena.
rn_arena_t * rn_arena_create_in_block( void * block, uint64_t block_bytes, const rocketnet_message_config_t * config, int num_regions, rocketnet_counters_t * counters );

void rn_arena_destroy( rn_arena_t * arena );

#if ROCKETNET_DEV
int rn_arena_num_regions( const rn_arena_t * arena );
#endif // #if ROCKETNET_DEV

rn_region_t * rn_arena_region( rn_arena_t * arena, int index );

#if ROCKETNET_DEV
uint64_t rn_arena_bytes( const rn_arena_t * arena );     // the block's size: rn_arena_required_bytes for its config
#endif // #if ROCKETNET_DEV

#endif // ROCKETNET_SDK_ROCKETNET_ALLOCATOR_H
