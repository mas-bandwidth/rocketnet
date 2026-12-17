/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_window_ack.h"
#include "rocketnet_message_object.h"
#include "rocketnet_packet_builder.h"
#include "rocketnet_platform.h"

#if !ROCKETNET_FIXED_POINT
#include <math.h>
#endif // #if !ROCKETNET_FIXED_POINT
#include <string.h>

#if ROCKETNET_DEV
// Unit-library instrumentation only: no production state or per-ACK writes.
static thread_local rn_ack_cost_t rn_ack_cost;
void rn_window_ack_cost_reset() { memset( &rn_ack_cost, 0, sizeof( rn_ack_cost ) ); }
rn_ack_cost_t rn_window_ack_cost_read() { return rn_ack_cost; }
#endif // #if ROCKETNET_DEV

// Layer 3 of the message layer: the sent-packet map, the resend FIFO, RTT,
// RTT estimation, resend delay, failed-send recovery, and reliable timeout (standard/MESSAGES.md
// m9; TLA+ actions Init, WritePacket, WriteOldest, ReceiveAck and
// invariants TablesBounded and EveryReliableAckedAndDelivered in
// proofs/tla/RNWindow.tla). A resend link is its message number's slot; an ack
// reaches it only through the number the packet carried (proofs/tla/RNResendGenerations.tla).
// An ack unlinks its number from the resend sequence before it marks it
// acked, so a walk visits only unacked numbers and walk_visits counts no hole.

static void rn_window_ack_count( const rn_region_t * region, int counter )
{
    if ( region && region->counters )
    {
        rocketnet_platform_atomic_add_u64( (volatile uint64_t *) &region->counters->values[counter], 1 );
    }
}

// ----------------------------------------------------------------
//     Two resend sequences linked through the one region->resend_fifo
// ----------------------------------------------------------------

// The two sequences share the W entries: a number is in at most one of them,
// the one its class picks when it is sequenced (proofs/tla/RNResendTiming.tla, one
// sequence per class). Each entry links to its neighbours by slot index
// inside the fixed window: no allocation, no pointers, O(1) to push at
// either end, insert after a given slot or unlink from anywhere. Bit 31 of
// prev marks the entry linked and bit 31 of next names its class, so a slot
// whose descriptor was freed still unlinks from exactly its own sequence.

#define RN_RESEND_LINKED        0x80000000u
#define RN_RESEND_CHUNK         0x80000000u
#define RN_RESEND_INDEX         0x7FFFFFFFu
#define RN_RESEND_END           0x7FFFFFFFu

static uint32_t rn_resend_index( uint32_t field )
{
    const uint32_t index = field & RN_RESEND_INDEX;
    return index == RN_RESEND_END ? RN_RESEND_NONE : index;
}

static uint32_t rn_resend_field( uint32_t index )
{
    return index == RN_RESEND_NONE ? RN_RESEND_END : index;
}

static bool rn_resend_entry_linked( const rn_resend_link_t * entry )
{
    return ( entry->prev & RN_RESEND_LINKED ) != 0;
}

static bool rn_resend_entry_is_chunk( const rn_resend_link_t * entry )
{
    return ( entry->next & RN_RESEND_CHUNK ) != 0;
}

static void rn_resend_set_prev( rn_resend_link_t * entry, uint32_t prev )
{
    entry->prev = RN_RESEND_LINKED | rn_resend_field( prev );
}

static void rn_resend_set_next( rn_resend_link_t * entry, uint32_t next )
{
    entry->next = ( entry->next & RN_RESEND_CHUNK ) | rn_resend_field( next );
}

bool rn_window_ack_slot_is_chunk( const rn_window_ack_t * ack, uint32_t slot_index )
{
    const rn_region_t * region = ack->region;
    const rn_send_number_t * slot = &region->send_numbers[slot_index];
    if ( slot->descriptor == RN_DESCRIPTOR_NONE || slot->descriptor >= region->queue )
    {
        return false;
    }

    const rn_send_descriptor_t * descriptor = &region->send_descriptors[slot->descriptor];
    return descriptor->in_use && descriptor->fragments > 1;
}

uint32_t rn_window_ack_resend_first( const rn_window_ack_t * ack, bool chunk )
{
    return chunk ? ack->chunk_head : ack->resend_head;
}

uint32_t rn_window_ack_resend_sent( const rn_window_ack_t * ack, bool chunk )
{
    return chunk ? ack->chunk_sent : ack->resend_sent;
}

uint32_t rn_window_ack_resend_next( const rn_window_ack_t * ack, bool chunk, uint32_t slot )
{
    const rn_region_t * region = ack->region;
    if ( slot >= region->window )
    {
        return RN_RESEND_NONE;
    }
    const rn_resend_link_t * entry = &region->resend_fifo[slot];
    if ( !rn_resend_entry_linked( entry ) || rn_resend_entry_is_chunk( entry ) != chunk )
    {
        return RN_RESEND_NONE;
    }
    return rn_resend_index( entry->next );
}

// A link index (bit-31 tags already masked off) outside the window means the
// FIFO memory was corrupted. Release builds compile the asserts out, so the
// walk checks every index it follows: the connection ends as a protocol
// violation through ack->error (read by rn_ordered_decide) and the access is
// skipped, never made.
static bool rn_resend_fifo_index_ok( rn_window_ack_t * ack, uint32_t index )
{
    if ( index == RN_RESEND_NONE || index < ack->region->window )
    {
        return true;
    }
    if ( ack->error == ROCKETNET_DISCONNECT_REASON_NONE )
    {
        ack->error = ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION;
    }
    return false;
}

// Returns false when a link was out of range and nothing was changed.
// proofs/tla/RNResendFifoLayout.tla Unlink: the fields, heads, tails, flag bits and count at W = 4;
// a slot that is its class's sent mark passes the mark to its next (MarkMatch).
static bool rn_resend_fifo_unlink( rn_window_ack_t * ack, uint32_t slot )
{
    rn_resend_link_t * fifo = ack->region->resend_fifo;
    if ( !rn_resend_fifo_index_ok( ack, slot ) || slot == RN_RESEND_NONE )
    {
        return false;
    }
    rn_resend_link_t * entry = &fifo[slot];
    if ( !rn_resend_entry_linked( entry ) )
    {
        return true;
    }

    const bool chunk = rn_resend_entry_is_chunk( entry );
    const uint32_t prev = rn_resend_index( entry->prev );
    const uint32_t next = rn_resend_index( entry->next );
    if ( !rn_resend_fifo_index_ok( ack, prev ) || !rn_resend_fifo_index_ok( ack, next ) )
    {
        return false;
    }
    uint32_t * head = chunk ? &ack->chunk_head : &ack->resend_head;
    uint32_t * tail = chunk ? &ack->chunk_tail : &ack->resend_tail;
    uint32_t * sent = chunk ? &ack->chunk_sent : &ack->resend_sent;

    if ( *sent == slot )
    {
        *sent = next;
    }

    if ( prev != RN_RESEND_NONE )
    {
        rn_resend_set_next( &fifo[prev], next );
    }
    else
    {
        *head = next;
    }

    if ( next != RN_RESEND_NONE )
    {
        rn_resend_set_prev( &fifo[next], prev );
    }
    else
    {
        *tail = prev;
    }

    entry->prev = 0;
    entry->next = 0;

    rocketnet_assert( ack->resend_count > 0 );
    ack->resend_count--;
    return true;
}

// Links slot into its class's sequence right after after (RN_RESEND_NONE:
// at the head), first unlinking it from wherever it was.
static void rn_resend_fifo_insert_after( rn_window_ack_t * ack, uint32_t after, uint32_t slot )
{
    if ( !rn_resend_fifo_index_ok( ack, slot ) || slot == RN_RESEND_NONE || !rn_resend_fifo_index_ok( ack, after ) )
    {
        return;
    }

    if ( !rn_resend_fifo_unlink( ack, slot ) )
    {
        return;
    }

    rn_resend_link_t * fifo = ack->region->resend_fifo;
    const bool chunk = rn_window_ack_slot_is_chunk( ack, slot );
    uint32_t * head = chunk ? &ack->chunk_head : &ack->resend_head;
    uint32_t * tail = chunk ? &ack->chunk_tail : &ack->resend_tail;
    const uint32_t next = after == RN_RESEND_NONE ? *head : rn_resend_index( fifo[after].next );
    if ( !rn_resend_fifo_index_ok( ack, next ) )
    {
        return;
    }

    rn_resend_link_t * entry = &fifo[slot];
    entry->next = chunk ? RN_RESEND_CHUNK : 0u;
    rn_resend_set_next( entry, next );
    rn_resend_set_prev( entry, after );

    if ( after != RN_RESEND_NONE )
    {
        rn_resend_set_next( &fifo[after], slot );
    }
    else
    {
        *head = slot;
    }

    if ( next != RN_RESEND_NONE )
    {
        rn_resend_set_prev( &fifo[next], slot );
    }
    else
    {
        *tail = slot;
    }

    ack->resend_count++;
}

// proofs/tla/RNResendFifoLayout.tla PushTail: a slot that is already the tail links after its prev;
// a number sent into a class with none on the wire becomes its sent mark (MarkMatch).
// proofs/tla/RNResendGenerations.tla Send
static void rn_resend_fifo_push_tail( rn_window_ack_t * ack, uint32_t slot )
{
    const bool chunk = rn_window_ack_slot_is_chunk( ack, slot );
    uint32_t tail = chunk ? ack->chunk_tail : ack->resend_tail;
    if ( tail == slot )
    {
        tail = rn_resend_index( ack->region->resend_fifo[slot].prev );
    }
    rn_resend_fifo_insert_after( ack, tail, slot );

    uint32_t * sent = chunk ? &ack->chunk_sent : &ack->resend_sent;
    if ( *sent == RN_RESEND_NONE && rn_resend_entry_linked( &ack->region->resend_fifo[slot] ) )
    {
        *sent = slot;
    }
}

// proofs/tla/RNResendFifoLayout.tla PushMark: a refused resend goes to the front of its
// class's numbers on the wire, right before the sent mark (or at the tail when the class has
// none), and becomes the mark; its due-now stamp is below every real send time (Ordered).
static void rn_resend_fifo_push_mark( rn_window_ack_t * ack, uint32_t slot )
{
    // the mark is followed below: a mark index outside the FIFO is refused
    // first, with nothing changed (the unlink moves the mark only when it is
    // slot). A corrupt link inside the FIFO is refused later, by
    // insert_after, after the unlink; the connection ends either way.

    const bool chunk = rn_window_ack_slot_is_chunk( ack, slot );
    uint32_t * sent = chunk ? &ack->chunk_sent : &ack->resend_sent;
    if ( !rn_resend_fifo_index_ok( ack, *sent ) )
    {
        return;
    }

    if ( !rn_resend_fifo_unlink( ack, slot ) )
    {
        return;
    }

    const uint32_t tail = chunk ? ack->chunk_tail : ack->resend_tail;
    const uint32_t after = *sent == RN_RESEND_NONE ? tail : rn_resend_index( ack->region->resend_fifo[*sent].prev );
    rn_resend_fifo_insert_after( ack, after, slot );

    if ( rn_resend_entry_linked( &ack->region->resend_fifo[slot] ) )
    {
        *sent = slot;
    }
}

// proofs/tla/RNResendFifoLayout.tla PushHead
static void rn_resend_fifo_push_head( rn_window_ack_t * ack, uint32_t slot )
{
    rn_resend_fifo_insert_after( ack, RN_RESEND_NONE, slot );
}

// proofs/tla/RNResendFifoLayout.tla Park and proofs/tla/RNResendGenerations.tla Write
void rn_window_ack_park( rn_window_ack_t * ack, uint32_t after, uint32_t slot_index )
{
    rocketnet_assert( ack );
    rocketnet_assert( after == RN_RESEND_NONE || rn_window_ack_slot_is_chunk( ack, after ) == rn_window_ack_slot_is_chunk( ack, slot_index ) );
    rocketnet_assert( after != slot_index );
    rocketnet_assert( after == RN_RESEND_NONE || rn_resend_entry_linked( &ack->region->resend_fifo[after] ) );

    rn_resend_fifo_insert_after( ack, after, slot_index );
}

// ----------------------------------------------------------------
//       Open-addressed sent_index (2P entries, O(1) lookup)
// ----------------------------------------------------------------

// a read hint for one line; no effect on any value

#define RN_ACK_PREFETCH_AHEAD 8u

static inline void rn_window_ack_prefetch( const void * address )
{
#if defined( __GNUC__ ) || defined( __clang__ )
    __builtin_prefetch( address );
#elif defined( _MSC_VER ) && ( defined( _M_X64 ) || defined( _M_IX86 ) )
    _mm_prefetch( (const char *) address, _MM_HINT_T0 );
#else
    (void) address;
#endif // #if defined( __GNUC__ ) || defined( __clang__ )
}

// the home cell: h % cap, taken as a mask when cap is a power of two (the
// default index, 2 * 1024 cells), where the two are equal and the mask
// avoids a 64-bit division per lookup
static uint32_t rn_sent_index_hash( uint64_t packet_id, uint32_t cap )
{
    uint64_t h = packet_id * 0x9E3779B97F4A7C15ULL;
    h ^= h >> 32;
    if ( ( cap & ( cap - 1 ) ) == 0 )
    {
        return (uint32_t) ( h & ( cap - 1 ) );
    }
    return (uint32_t) ( h % cap );
}

// the next cell of a probe, wrapping at the end: ( slot + 1 ) % cap for any
// slot < cap, without the division
static inline uint32_t rn_sent_index_next( uint32_t slot, uint32_t cap )
{
    return slot + 1 == cap ? 0 : slot + 1;
}

static bool rn_sent_index_find( const rn_region_t * region, uint64_t packet_id, uint32_t * out_slot )
{
    if ( packet_id == 0 || region->sent_index_entries == 0 )
    {
        return false;
    }

    const uint32_t cap = region->sent_index_entries;
    uint32_t slot = rn_sent_index_hash( packet_id, cap );
    for ( uint32_t step = 0; step < cap; step++ )
    {
        const rn_sent_index_t * entry = &region->sent_index[slot];
        if ( !entry->used )
        {
            return false;
        }

        if ( entry->packet_id == packet_id )
        {
            *out_slot = slot;
            return true;
        }

        slot = rn_sent_index_next( slot, cap );
    }

    return false;
}

// proofs/tla/RNOpenAddress.tla Insert: linear probe from the home cell to the first
// empty one, wrapping at the end of the index
static void rn_sent_index_insert( rn_region_t * region, uint64_t packet_id, uint32_t entry_index )
{
    rocketnet_assert( packet_id != 0 );

    const uint32_t cap = region->sent_index_entries;
    uint32_t slot = rn_sent_index_hash( packet_id, cap );
    for ( uint32_t step = 0; step < cap; step++ )
    {
        rn_sent_index_t * idx = &region->sent_index[slot];
        if ( !idx->used || idx->packet_id == packet_id )
        {
            idx->packet_id = packet_id;
            idx->entry = entry_index;
            idx->used = 1;
            return;
        }

        slot = rn_sent_index_next( slot, cap );
    }

    rocketnet_assert( false && "sent_index 2P table exhausted" );
}

// proofs/tla/RNOpenAddress.tla EraseStart and EraseStep (ClearLast TRUE): the scan
// moves back each entry whose home is not cyclically in (hole, scan], and the
// final hole clears last; the scan ends only on a cell already empty, so the
// index is sized at twice its capacity. Every cell used means the index memory
// was corrupted: the scan stops after cap cells and the connection ends as a
// protocol violation through ack->error.
static void rn_sent_index_remove_at( rn_window_ack_t * ack, uint32_t slot )
{
    rn_region_t * region = ack->region;
    const uint32_t cap = region->sent_index_entries;
    uint32_t empty = slot;
    uint32_t j = rn_sent_index_next( empty, cap );
    uint32_t steps = 0;
    while ( region->sent_index[j].used )
    {
        if ( ++steps == cap )
        {
            if ( ack->error == ROCKETNET_DISCONNECT_REASON_NONE )
            {
                ack->error = ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION;
            }
            return;
        }

        const uint32_t home = rn_sent_index_hash( region->sent_index[j].packet_id, cap );
        const bool move = ( empty < j ) ? ( home <= empty || home > j ) : ( home <= empty && home > j );
        if ( move )
        {
            region->sent_index[empty] = region->sent_index[j];
            empty = j;
        }

        j = rn_sent_index_next( j, cap );
    }

    region->sent_index[empty].packet_id = 0;
    region->sent_index[empty].entry = 0;
    region->sent_index[empty].used = 0;
}

static void rn_sent_index_remove( rn_window_ack_t * ack, uint64_t packet_id )
{
    uint32_t slot = 0;
    if ( rn_sent_index_find( ack->region, packet_id, &slot ) )
    {
        rn_sent_index_remove_at( ack, slot );
    }
}

// ----------------------------------------------------------------
//      Sent-packet ring reclamation & oldest-unacked tracking
// ----------------------------------------------------------------

// proofs/tla/RNReceipts.tla RetireLostPacket: reclaims the retired head of the
// sent-packet ring, dropping a lost packet's references from the map.
static void rn_window_ack_reclaim_head( rn_window_ack_t * ack )
{
    rn_region_t * region = ack->region;
    const uint32_t P = region->packets;
    while ( ack->pkt_head < ack->pkt_tail )
    {
        rn_sent_packet_t * head = &region->sent_packets[ack->pkt_head % P];
        if ( head->packet_id != 0 )
        {
            break;
        }
        ack->ref_head += head->ref_count + head->unreliable_receipts;
        head->ref_first = 0;
        head->ref_count = 0;
        head->unreliable_receipts = 0;
        ack->pkt_head++;
    }

    if ( ack->pkt_head == ack->pkt_tail )
    {
        ack->ref_head = 0;
        ack->ref_tail = 0;
    }
}

// MESSAGES m9.3: the reliable timeout runs from the oldest unacknowledged
// number's own first send. For a chunk that is its own, never its block's:
// a block paced out by the send budget over longer than the timeout keeps
// the connection while each chunk is acked inside it. A number not yet sent
// has no clock: has_oldest stays 0 until rn_window_ack_record_first_send.
static void rn_window_ack_refresh_oldest( rn_window_ack_t * ack )
{
    const rn_window_send_t * send = ack->send;
    const rn_region_t * region = ack->region;
    if ( ack->has_oldest && ack->oldest_number == send->U && send->U < send->next )
    {
        return;
    }

    ack->oldest_number = send->U;

    if ( send->U >= send->next )
    {
        ack->has_oldest = 0;
#if ROCKETNET_FIXED_POINT
        ack->oldest_first_send = 0;
#else // #if ROCKETNET_FIXED_POINT
        ack->oldest_first_send = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
        return;
    }

    const uint32_t slot_index = (uint32_t) ( send->U & ( region->window - 1 ) );
    if ( rn_send_number_never_sent( region->send_numbers[slot_index].last_send ) )
    {
        ack->has_oldest = 0;
#if ROCKETNET_FIXED_POINT
        ack->oldest_first_send = 0;
#else // #if ROCKETNET_FIXED_POINT
        ack->oldest_first_send = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
        return;
    }

    ack->has_oldest = 1;
    ack->oldest_first_send = region->send_first_sends[slot_index];
}

static void rn_window_ack_record_first_send( rn_window_ack_t * ack, rn_send_number_t * slot, rocketnet_time_t now )
{
    rn_region_t * region = ack->region;
    region->send_first_sends[slot->number & ( region->window - 1 )] = now;

    if ( slot->number == ack->send->U && ( !ack->has_oldest || ack->oldest_number != slot->number ) )
    {
        ack->has_oldest = 1;
        ack->oldest_number = slot->number;
        ack->oldest_first_send = now;
    }
}

// ----------------------------------------------------------------
//                        Public operations
// ----------------------------------------------------------------

// Initializes the sent-packet map, resend FIFO, and RTT estimator
// (standard/MESSAGES.md m9; proofs/tla/RNWindow.tla Init).
void rn_window_ack_init( rn_window_ack_t * ack, rn_window_send_t * send, rn_region_t * region, const rocketnet_message_config_t * config )
{
    rocketnet_assert( ack );
    rocketnet_assert( send );
    rocketnet_assert( region );
    rocketnet_assert( send->region == region );

    rocketnet_message_config_t defaults;
    if ( !config )
    {
        rocketnet_message_default_config( &defaults );
        config = &defaults;
    }

    memset( ack, 0, sizeof( *ack ) );
    ack->low_bandwidth = config->low_bandwidth != 0;
    ack->send = send;
    ack->region = region;

    // The resend sequences start empty: the region is freshly carved, and
    // rn_region_carve cleared every resend link.

#if ROCKETNET_DEV
    for ( uint32_t n = 0; n < region->window; n++ )
    {
        rocketnet_assert( region->resend_fifo[n].prev == 0 && region->resend_fifo[n].next == 0 );
    }
#endif // #if ROCKETNET_DEV

#if ROCKETNET_FIXED_POINT
    ack->resend_delay_initial = rocketnet_time_from_ms( config->message_resend_delay_initial_ms );
    ack->resend_delay_min = rocketnet_time_from_ms( config->message_resend_delay_min_ms );
    ack->resend_delay_max = rocketnet_time_from_ms( config->message_resend_delay_max_ms );
    ack->reliable_timeout = rocketnet_time_from_ms( config->reliable_message_timeout_ms );
#else // #if ROCKETNET_FIXED_POINT
    ack->resend_delay_initial = (double) config->message_resend_delay_initial_ms / 1000.0;
    ack->resend_delay_min = (double) config->message_resend_delay_min_ms / 1000.0;
    ack->resend_delay_max = (double) config->message_resend_delay_max_ms / 1000.0;
    ack->reliable_timeout = (double) config->reliable_message_timeout_ms / 1000.0;
#endif // #if ROCKETNET_FIXED_POINT

    ack->resend_delay = ack->resend_delay_initial;                // proofs/tla/RNResendTiming.tla Init: rto = RtoInitial

    ack->resend_head = RN_RESEND_NONE;
    ack->resend_tail = RN_RESEND_NONE;
    ack->chunk_head = RN_RESEND_NONE;
    ack->chunk_tail = RN_RESEND_NONE;
    ack->resend_sent = RN_RESEND_NONE;                // proofs/tla/RNResendFifoLayout.tla Init
    ack->chunk_sent = RN_RESEND_NONE;

    ack->oldest_number = send->U;

#if ROCKETNET_DEV
    for ( int c = 0; c < 2; c++ )
    {
#if ROCKETNET_FIXED_POINT
        ack->gaps.gap_min[c] = ROCKETNET_TIME_MAX;              // was 1e30 s: "none yet"
        ack->gaps.gap_max[c] = 0;
        ack->gaps.early_min[c] = ROCKETNET_TIME_MAX;
        ack->gaps.late_max[c] = -ROCKETNET_TIME_MAX;
#else // #if ROCKETNET_FIXED_POINT
        ack->gaps.gap_min[c] = 1.0e30;
        ack->gaps.gap_max[c] = 0.0;
        ack->gaps.early_min[c] = 1.0e30;
        ack->gaps.late_max[c] = -1.0e30;
#endif // #if ROCKETNET_FIXED_POINT
    }
#endif // #if ROCKETNET_DEV
}

#if ROCKETNET_DEV

void rn_window_ack_gaps_update( rn_window_ack_t * ack, rocketnet_time_t now )
{
    rocketnet_assert( ack );
    rn_resend_gaps_t * gaps = &ack->gaps;
    if ( now == gaps->update_now )
    {
        return;
    }

    gaps->prev_now = gaps->update_now;
    gaps->update_now = now;

    for ( int c = 0; c < 2; c++ )
    {
        gaps->prev_delay[c] = gaps->update_delay[c];
        gaps->update_delay[c] = rn_window_ack_class_delay( ack, c == 1 );
    }
}

// The measure of one resend (struct rn_resend_gaps_t): `last_send` is the
// number's previous send, `now` this one.
static void rn_window_ack_gaps_measure( rn_window_ack_t * ack, uint32_t slot_index, rocketnet_time_t last_send, rocketnet_time_t now )
{
    rn_resend_gaps_t * gaps = &ack->gaps;
#if ROCKETNET_FIXED_POINT
    if ( gaps->prev_now <= 0 || gaps->update_now != now )
#else // #if ROCKETNET_FIXED_POINT
    if ( gaps->prev_now <= 0.0 || gaps->update_now != now )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return;                                             // no update before this one to measure against
    }

    const int c = rn_window_ack_slot_is_chunk( ack, slot_index ) ? 1 : 0;
    const rocketnet_time_t gap = now - last_send;
    const rocketnet_time_t early = gap - rn_window_ack_class_delay( ack, c == 1 );
    const rocketnet_time_t late = gap - gaps->prev_delay[c];
    gaps->count[c]++;
    if ( gap < gaps->gap_min[c] )
    {
        gaps->gap_min[c] = gap;
    }
    if ( gap > gaps->gap_max[c] )
    {
        gaps->gap_max[c] = gap;
    }
    if ( early < gaps->early_min[c] )
    {
        gaps->early_min[c] = early;
    }
    if ( late > gaps->late_max[c] )
    {
        gaps->late_max[c] = late;
    }
}

#endif // #if ROCKETNET_DEV

// RNReceipts EmitAck/SweepLoss: an outcome is an accounting event, not a
// message-level ACK. A full ring discards its oldest event, never its history.
// proofs/tla/RNReceipts.tla EmitAck
static void rn_window_ack_receipt_emit( rn_window_ack_t * ack, uint32_t serial, int32_t status )
{
    if ( serial == 0 )
    {
        return;
    }

    rn_region_t * region = ack->region;
    rocketnet_assert( status == ROCKETNET_RECEIPT_STATUS_ACKED || status == ROCKETNET_RECEIPT_STATUS_LOSS );
    rn_window_ack_count( region, status == ROCKETNET_RECEIPT_STATUS_ACKED ? ROCKETNET_COUNTER_MESSAGE_RECEIPT_ACKED : ROCKETNET_COUNTER_MESSAGE_RECEIPT_LOSS );

    const uint32_t capacity = region->receipt_entries;
    rocketnet_assert( capacity > 0 );

    if ( ack->receipt_tail - ack->receipt_head == capacity )
    {
        ack->receipt_head++;
        rn_window_ack_count( region, ROCKETNET_COUNTER_MESSAGE_RECEIPT_RING_FULL );
    }

    rn_receipt_t * event = &region->receipts[ack->receipt_tail % capacity];
    event->serial = serial;
    event->status = status;
    ack->receipt_tail++;
}

// proofs/tla/RNSentRingLayout.tla EmitOther: an event from outside the sent rings, through the same full-ring drop.
void rn_window_ack_receipt_emit_loss( rn_window_ack_t * ack, uint32_t serial )
{
    rocketnet_assert( ack );
    rn_window_ack_receipt_emit( ack, serial, ROCKETNET_RECEIPT_STATUS_LOSS );
}

static void rn_window_ack_receipt_resolve( rn_window_ack_t * ack, rn_sent_packet_t * entry, int32_t status )
{
    const uint32_t max_refs = ack->region->sent_ref_entries;
    for ( uint32_t i = 0; i < entry->unreliable_receipts; i++ )
    {
        uint32_t * serial = &ack->region->sent_refs[( entry->receipt_first + i ) % max_refs];
        rn_window_ack_receipt_emit( ack, *serial, status );
        *serial = 0;                 // RNReceipts ExactlyOneOutcome: a late ACK stutters
    }
}

// Commits a sent packet and its referenced reliable message numbers into the
// P-entry sent-packet ring, 16P reference ring, 2P open-addressed sent_index,
// and W-entry resend FIFO (standard/MESSAGES.md m9.1;
// proofs/tla/RNWindow.tla WritePacket, WriteOldest, TablesBounded).
// proofs/tla/RNReceipts.tla WritePacket, EvictMap: evicts the oldest live sent-map entry when a ring needs room, resolving its unreliable receipts as LOSS
// proofs/tla/RNSentMap.tla WriteAny: records the packet in the ring in send order, reclaiming the head past holes; the oldest entry is evicted only when the ring spans packets_in_flight
// proofs/tla/RNSentRingLayout.tla Commit: the eviction tests (>= P, + total > max_refs) and the writes at pkt_tail % P and ref_tail % max_refs.
static void rn_window_ack_commit( rn_window_ack_t * ack, uint64_t packet_id, const uint64_t * numbers, uint32_t count,
                                  const uint32_t * serials, uint32_t receipt_count, rocketnet_time_t now )
{
    rocketnet_assert( ack );
    if ( ( count == 0 && receipt_count == 0 ) || packet_id == 0 )
    {
        return;
    }

    rocketnet_assert( count == 0 || numbers );
    rocketnet_assert( receipt_count == 0 || serials );

    rn_region_t * region = ack->region;
    const uint32_t W = region->window;
    const uint32_t P = region->packets;
    const uint32_t max_refs = region->sent_ref_entries;

    static_assert( RN_MESSAGE_RECEIPT_SERIALS_MAX == ROCKETNET_PACKET_BUILDER_MAX_RECORDS, "the receipt bound is the sent map's record limit" );
    static_assert( RN_MESSAGE_RECEIPT_SERIALS_MAX <= UINT16_MAX, "a sent entry's 16-bit ref_count holds every legal count" );
    rocketnet_assert( count + receipt_count <= RN_MESSAGE_RECEIPT_SERIALS_MAX ); // one record table holds at most this many records

    const uint32_t total = count + receipt_count;

    // 1. Update each referenced number's last_send (and first_send on its
    //    first send) and link/move it to the tail of the resend FIFO
    //    (proofs/tla/RNRttFilter.tla Send and Resend: a first send stamps U's oldest, a resend keeps it).

    for ( uint32_t i = 0; i < count; i++ )
    {
        const uint64_t n = numbers[i];
        const uint32_t slot_index = (uint32_t) ( n & ( W - 1 ) );
        rn_send_number_t * slot = &region->send_numbers[slot_index];
        rocketnet_assert( slot->number == n );

        if ( rn_send_number_never_sent( slot->last_send ) )
        {
            rn_window_ack_record_first_send( ack, slot, now );
        }

#if ROCKETNET_DEV
#if ROCKETNET_FIXED_POINT
        if ( slot->last_send >= 0 )                         // a resend: not a first send, not a failed send's retry
#else // #if ROCKETNET_FIXED_POINT
        if ( slot->last_send >= 0.0 )                       // a resend: not a first send, not a failed send's retry
#endif // #if ROCKETNET_FIXED_POINT
        {
            rn_window_ack_gaps_measure( ack, slot_index, slot->last_send, now );
        }
#endif // #if ROCKETNET_DEV

        slot->last_send = now;
        if ( !slot->acked )
        {
            rn_resend_fifo_push_tail( ack, slot_index );
        }
    }

    // 2. Reclaim any already-acked entries at the head of the sent-packet ring,
    //    then evict the oldest live entries while either the P-entry packet ring
    //    or the 16P-entry reference ring needs room (standard/MESSAGES.md m9.1):
    //    numbers stay in the resend FIFO, MESSAGE_SENT_MAP_EVICTED
    //    is incremented once per evicted packet entry). The config keeps
    //    P >= W (rocketnet_message_validate_config_internal), so with acks in
    //    send order one round trip later, the resend delay above it and no
    //    receipt-only packets the evicted entry is never one whose ack is
    //    still on its way (proofs/tla/RNSentMap.tla NoLiveEviction). In
    //    general an entry is evicted only by the P-th tracked packet written
    //    after it: holes behind a live head are not reclaimed, and
    //    receipt-only packets take entries that W does not bound, so tracked
    //    packets past P between a send and its ack evict an entry whose ack is
    //    on its way (MCRNSentMapReceiptEviction.cfg). That is the documented
    //    contract (sdk/rocketnet.h packets_in_flight, m9.1); the repair is
    //    docs/roadmap.sexp sent-map-receipts-give-way.

    rn_window_ack_reclaim_head( ack );

    while ( ack->pkt_tail - ack->pkt_head >= P || ( ack->ref_tail - ack->ref_head ) + total > max_refs )
    {
        rocketnet_assert( ack->pkt_head < ack->pkt_tail );

        rn_sent_packet_t * oldest = &region->sent_packets[ack->pkt_head % P];
        if ( oldest->packet_id != 0 )
        {
            rn_window_ack_receipt_resolve( ack, oldest, ROCKETNET_RECEIPT_STATUS_LOSS ); // RNReceipts EvictMap
            rn_sent_index_remove( ack, oldest->packet_id );
            oldest->packet_id = 0;
            rn_window_ack_count( region, ROCKETNET_COUNTER_MESSAGE_SENT_MAP_EVICTED );
        }

        ack->ref_head += oldest->ref_count + oldest->unreliable_receipts;
        oldest->ref_first = 0;
        oldest->ref_count = 0;
        oldest->unreliable_receipts = 0;
        ack->pkt_head++;
        rn_window_ack_reclaim_head( ack );
    }

    // 3. Write the new sent-packet entry, its references in sent_refs, and its
    //    lookup slot in sent_index.

    const uint32_t entry_index = (uint32_t) ( ack->pkt_tail % P );
    const uint32_t ref_first = (uint32_t) ( ack->ref_tail % max_refs );

    // Only ordered reliable sends are possible in sparse mode. Preserve
    // the full low 32 bits via a per-packet base, even over a number wrap.
    const bool compact = region->sent_index_entries == 0;
    const uint64_t base = ack->send->U;
    if ( compact && receipt_count != 0 )
    {
        ack->error = ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION;
        return;
    }
    for ( uint32_t i = 0; i < count; i++ )
    {
        const uint32_t slot = (uint32_t) ( ( ack->ref_tail + i ) % max_refs );
        if ( compact )
        {
            if ( numbers[i] - base >= W )
            {
                ack->error = ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION;
                return;
            }
            reinterpret_cast<uint8_t *>( region->sent_refs )[slot] = (uint8_t) ( numbers[i] - base );
        }
        else
        {
            region->sent_refs[slot] = (uint32_t) numbers[i];
        }
    }
    for ( uint32_t i = 0; i < receipt_count; i++ )
    {
        region->sent_refs[( ack->ref_tail + count + i ) % max_refs] = serials[i];
    }
    ack->ref_tail += total;

    rn_sent_packet_t * entry = &region->sent_packets[entry_index];
    entry->packet_id = packet_id;
    entry->send_time = now;
    entry->ref_first = ref_first;
    entry->ref_count = (uint16_t) count;
    entry->unreliable_receipts = (uint16_t) receipt_count;
    entry->receipt_first = compact ? (uint32_t) base : ( ref_first + count ) % max_refs;
    ack->pkt_tail++;

    if ( !compact )
    {
        rn_sent_index_insert( region, packet_id, entry_index );
    }
}

// proofs/tla/RNReceipts.tla WritePacket
void rn_window_ack_commit_packet( rn_window_ack_t * ack, uint64_t packet_id, const uint64_t * numbers, uint32_t count, rocketnet_time_t now )
{
    rn_window_ack_commit( ack, packet_id, numbers, count, NULL, 0, now );
}

// proofs/tla/RNSentMap.tla WriteReceipt: a receipt-only packet takes a ring entry like any write
void rn_window_ack_commit_receipt_packet( rn_window_ack_t * ack, uint64_t packet_id, const uint32_t * serials, uint32_t count, rocketnet_time_t now )
{
    rn_window_ack_commit( ack, packet_id, NULL, 0, serials, count, now );
}

// proofs/tla/RNResendTiming.tla Seed: the transport's measured round trip is
// the first sample, taken only while the estimator has none of its own.
int rn_window_ack_seed_rtt( rn_window_ack_t * ack, rocketnet_time_t rtt )
{
    rocketnet_assert( ack );

#if ROCKETNET_FIXED_POINT
    if ( ack->has_rtt || !( rtt > 0 ) )
#else // #if ROCKETNET_FIXED_POINT
    if ( ack->has_rtt || !( rtt > 0.0 ) )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return 0;
    }

    ack->srtt = rtt;
    ack->rttvar = rtt;
    ack->has_rtt = 1;
    ack->resend_delay = rn_window_ack_compute_resend_delay( ack->srtt, ack->rttvar, ack->resend_delay_min, ack->resend_delay_max );

    return 1;
}

int rn_window_ack_seed_rtt_from( rn_window_ack_t * ack, rocketnet_time_t ( *rtt )( void * transport, int client_index ), void * transport, int client_index )
{
    rocketnet_assert( ack );
    rocketnet_assert( rtt );

    if ( ack->has_rtt )
    {
        return 0;
    }

    return rn_window_ack_seed_rtt( ack, rtt( transport, client_index ) );
}

// Processes one acked transport sequence `packet_id` at time `now`
// (standard/MESSAGES.md m9.1 and m9.2; proofs/tla/RNWindow.tla ReceiveAck,
// proofs/tla/RNRttFilter.tla Ack).
// proofs/tla/RNReceipts.tla ReceiveAck: marks the acked packet's numbers acked, removes its sent-map entry and emits the receipts it completes.
// proofs/tla/RNChannelTypes.tla AckAny: one acked packet id retires that packet's reliable send.
// proofs/tla/RNSentMap.tla Ack: an id the ring still holds marks its numbers acked and leaves a hole; an id it no longer holds is ignored.
// proofs/tla/RNSentRingLayout.tla Ack: the entry becomes a hole and the head is reclaimed.
int rn_window_ack_on_ack( rn_window_ack_t * ack, uint64_t packet_id, rocketnet_time_t now )
{
    rocketnet_assert( ack );

    rn_region_t * region = ack->region;
    rn_window_send_t * send = ack->send;

    uint32_t index_slot = 0;
    const bool compact = region->sent_index_entries == 0;
    uint32_t entry_index = 0;
    if ( compact )
    {
        // Usually one live packet. Search only live ring positions, never
        // the unused tail or a previous generation of this connection.
        if ( !packet_id )
        {
            return 0;
        }
        uint64_t cursor = ack->pkt_head;
        for ( ; cursor != ack->pkt_tail; ++cursor )
        {
            entry_index = (uint32_t) ( cursor % region->packets );
            if ( region->sent_packets[entry_index].packet_id == packet_id )
            {
                break;
            }
        }
        if ( cursor == ack->pkt_tail )
        {
            return 0;
        }
    }
    else
    {
        if ( !rn_sent_index_find( region, packet_id, &index_slot ) )
        {
            return 0;
        }
        entry_index = region->sent_index[index_slot].entry;
    }
    rocketnet_assert( entry_index < region->packets );
    rn_sent_packet_t * entry = &region->sent_packets[entry_index];
    rocketnet_assert( entry->packet_id == packet_id );

    rn_window_ack_receipt_resolve( ack, entry, ROCKETNET_RECEIPT_STATUS_ACKED ); // RNReceipts ReceiveAck, EmitAck

    // 1. Each referenced number still unacked leaves its resend sequence,
    //    returns its fragment's room and is marked acked

    const uint32_t W = region->window;
    const uint32_t max_refs = region->sent_ref_entries;
    const uint64_t u_before = send->U;
    uint32_t acked = 0;

    for ( uint32_t i = 0; i < entry->ref_count; i++ )
    {
        const uint32_t ref_slot = ( entry->ref_first + i ) % max_refs;
        const uint32_t ref_u32 = compact
                                     ? entry->receipt_first + reinterpret_cast<const uint8_t *>( region->sent_refs )[ref_slot]
                                     : region->sent_refs[ref_slot];
        const uint32_t slot_index = ref_u32 & ( W - 1 );
        rn_send_number_t * slot = &region->send_numbers[slot_index];

        // proofs/tla/RNResendGenerations.tla Ack: a packet can reference a number
        // whose slot now holds a later one, possibly of the same descriptor at a
        // later generation; the number comparison skips it (NamedGenerationOnly),
        // and it is the only test between a stale packet and the later number.

        if ( slot->acked || slot->number < send->U || slot->number >= send->next || (uint32_t) slot->number != ref_u32 )
        {
            continue;
        }

        // a number that passed the skips is the one the packet carried: it
        // leaves its resend sequence before it is marked acked

        rn_resend_fifo_unlink( ack, slot_index );

#if ROCKETNET_DEV
        rn_ack_cost.completed_numbers++;
#endif // #if ROCKETNET_DEV

        if ( slot->descriptor != RN_DESCRIPTOR_NONE && slot->descriptor < region->queue )
        {
            const uint32_t d = slot->descriptor;
            const rn_send_descriptor_t * descriptor = &region->send_descriptors[d];

            // RNReceipts EmitAck/BlockAckedOnlyWhenAllFragmentsAcked: only the
            // final distinct transport ACK completes a public 6/7 message or
            // a promoted type-5 block.
            // Read the descriptor before its last fragment can free it.

            if ( descriptor->in_use && ( descriptor->flags & ( RN_SEND_FLAG_RECEIPT_PROMOTED | RN_SEND_FLAG_RECEIPT_RELIABLE ) ) &&
                 descriptor->fragments_acked + 1 == descriptor->fragments )
            {
                rn_window_ack_receipt_emit( ack, descriptor->serial, ROCKETNET_RECEIPT_STATUS_ACKED );
            }

            rn_region_send_free_fragment( region, d );
        }

        rn_window_send_mark_acked( send, slot->number );
        ack->last_progress = now;                                   // proofs/tla/RNResendTiming.tla Ack: sinceProgress = 0
        acked++;
    }

    // 2. One unambiguous RTT sample per acked packet_id, except from a packet
    //    sent before the latest ack silence ended less one srtt: its ack
    //    waited out the silence, so it measures the outage, not the path (m9.2;
    //    proofs/tla/RNRttFilter.tla Ack, NoSampleAcrossSilence). A packet whose
    //    reliable numbers were all acknowledged already, by another copy, gives
    //    none: a number is sampled once (m9.1; RNRttFilter DupSample).

    if ( entry->ref_count == 0 || acked > 0 )
    {
#if ROCKETNET_FIXED_POINT
        const rocketnet_time_t rtt = now >= entry->send_time ? ( now - entry->send_time ) : 0;
#else // #if ROCKETNET_FIXED_POINT
        const double rtt = now >= entry->send_time ? ( now - entry->send_time ) : 0.0;
#endif // #if ROCKETNET_FIXED_POINT
        if ( !ack->has_rtt )
        {
            ack->srtt = rtt;
            ack->rttvar = rtt;
            ack->has_rtt = 1;
        }
        else if ( entry->send_time >= ack->silence_end - ack->srtt )
        {
#if ROCKETNET_FIXED_POINT
            // 0.95 * x + 0.05 * y as x + ( y - x ) / 20, the step rounded to
            // nearest (half away from zero) in integers: no product overflows
            const rocketnet_time_t diff = ack->srtt > rtt ? ack->srtt - rtt : rtt - ack->srtt;
            ack->rttvar = ack->rttvar + rocketnet_time_scale( diff - ack->rttvar, 1, 20 );
            ack->srtt = ack->srtt + rocketnet_time_scale( rtt - ack->srtt, 1, 20 );
#else // #if ROCKETNET_FIXED_POINT
            const double diff = fabs( ack->srtt - rtt );
            ack->rttvar = 0.95 * ack->rttvar + 0.05 * diff;
            ack->srtt = 0.95 * ack->srtt + 0.05 * rtt;
#endif // #if ROCKETNET_FIXED_POINT
        }

        // The resend delay is min(2*RTT + 4*deviation + 30 ms, configured max).
        // The first deviation is the first sample. Apply the configured floor
        // (standard/MESSAGES.md m9.2). Fixed mode rounds the 5% step to the
        // nearest Q32.32 tick, with ties away from zero.
        // proofs/tla/RNRttFilter.tla Ack models sample selection.
        // proofs/tla/RNResendTiming.tla Sample models the bounded delay.

        ack->resend_delay = rn_window_ack_compute_resend_delay( ack->srtt, ack->rttvar, ack->resend_delay_min, ack->resend_delay_max );
    }

    // 3. Remove the entry from sent_index and reclaim the head of sent_packets

    if ( !compact )
    {
        rn_sent_index_remove_at( ack, index_slot );
    }
    entry->packet_id = 0;
    rn_window_ack_reclaim_head( ack );

    if ( send->U != u_before )
    {
        rn_window_ack_refresh_oldest( ack );
    }

    return 1;
}

// proofs/tla/RNReceipts.tla TakeReceipt
// proofs/tla/RNSentRingLayout.tla BeginUpdate
void rn_window_ack_receipt_begin_update( rn_window_ack_t * ack )
{
    rocketnet_assert( ack );

    // RNReceipts TakeReceipt: the prior update's list expires; losses made by
    // send_packets since then remain queued for this update.

    if ( ack->receipt_head < ack->receipt_visible_tail )
    {
        ack->receipt_head = ack->receipt_visible_tail;
    }

    ack->receipt_visible_head = ack->receipt_head;
    ack->receipt_visible_tail = ack->receipt_head;
}

// proofs/tla/RNReceipts.tla TakeReceipt
// proofs/tla/RNSentRingLayout.tla EndUpdate
void rn_window_ack_receipt_end_update( rn_window_ack_t * ack )
{
    rocketnet_assert( ack );
    ack->receipt_visible_head = ack->receipt_head;
    ack->receipt_visible_tail = ack->receipt_tail;
}

// proofs/tla/RNSentRingLayout.tla Sweep: the cursor clamped at pkt_head before any read.
void rn_window_ack_receipt_sweep( rn_window_ack_t * ack, rocketnet_time_t now )
{
    rocketnet_assert( ack );

    // proofs/tla/RNReceipts.tla SweepLoss, LossOnlyAfterDeadline: a type-5 receipt is
    // LOSS only once its packet's receipt deadline has passed. The deadline is
    // the fixed maximum resend delay (message_resend_delay_max_ms), never the
    // adaptive resend delay, so an ACK that arrives after the RTO estimate but
    // inside the deadline still reports ACKED. Sent order and a fixed deadline
    // make the first unexpired entry the stopping point. Reliable references
    // remain in the map for late ACKs.

    if ( ack->receipt_sweep < ack->pkt_head )
    {
        ack->receipt_sweep = ack->pkt_head;
    }

    while ( ack->receipt_sweep < ack->pkt_tail )
    {
        rn_sent_packet_t * entry = &ack->region->sent_packets[ack->receipt_sweep % ack->region->packets];
        if ( entry->packet_id != 0 && now < entry->send_time + ack->resend_delay_max )
        {
            break;
        }

        if ( entry->packet_id != 0 )
        {
            rn_window_ack_receipt_resolve( ack, entry, ROCKETNET_RECEIPT_STATUS_LOSS );
        }
        ack->receipt_sweep++;
    }
}

// proofs/tla/RNReceipts.tla TakeReceipt
// proofs/tla/RNSentRingLayout.tla ReadReceipts: the first reported event is clamped at receipt_head.
int rn_window_ack_receipts( const rn_window_ack_t * ack, rocketnet_message_receipt_t * out, int capacity )
{
    if ( !ack || capacity < 0 || ( !out && capacity > 0 ) )
    {
        return 0;
    }

    uint64_t first = ack->receipt_visible_head;
    if ( first < ack->receipt_head )
    {
        first = ack->receipt_head;
    }

    const uint64_t available = ack->receipt_visible_tail > first ? ack->receipt_visible_tail - first : 0;
    const uint64_t copied = available < (uint64_t) capacity ? available : (uint64_t) capacity;
    for ( uint64_t i = 0; i < copied; i++ )
    {
        const rn_receipt_t * event = &ack->region->receipts[( first + i ) % ack->region->receipt_entries];
        out[i].serial = event->serial;
        out[i].status = event->status;
    }

    return (int) available;
}

uint32_t rn_window_ack_on_acks( rn_window_ack_t * ack, const uint64_t * packet_ids, uint32_t count, rocketnet_time_t now )
{
    rocketnet_assert( ack );
    if ( count == 0 || !packet_ids )
    {
        return 0;
    }

    // an ack ends an ack silence (the RTT filter in rn_window_ack_on_ack) when, for RN_PROBE_SECONDS
    // before it, a reliable number was on the wire unacknowledged and no ack arrived: from the later of
    // the last ack and U's first send, or from U's first send alone before the first ack. A sender with
    // nothing on the wire owed no ack, so a gap with nothing sent is not a silence. Like probe pacing it is
    // off when the game opted in, so an opted-in connection samples as v1.0 does
    // (proofs/tla/RNRttFilter.tla Ack, EndsSilence)
#if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout <= 0 && ack->has_oldest && ack->send->U < ack->send->next )
#else // #if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout <= 0.0 && ack->has_oldest && ack->send->U < ack->send->next )
#endif // #if ROCKETNET_FIXED_POINT
    {
        const rocketnet_time_t owed = ack->has_last_ack && ack->last_ack > ack->oldest_first_send ? ack->last_ack : ack->oldest_first_send;
        if ( now - owed >= RN_PROBE_SECONDS )
        {
            ack->silence_end = now;
        }
    }
    ack->last_ack = now;
    ack->has_last_ack = 1;

    // sent_index holds exactly the live entries of the sent-packet ring
    // (rn_window_ack_commit inserts at pkt_tail, an ack or an eviction removes
    // the entry's cell), so an empty ring means every id below is absent and
    // rn_window_ack_on_ack would return 0 for each without writing anything:
    // the probes of a 2P-cell index for nothing are skipped
    // (proofs/tla/RNSentMap.tla Ack: an id the ring no longer holds is ignored)

    if ( ack->pkt_head == ack->pkt_tail )
    {
        return 0;
    }

    // each id's index cell is wherever the hash puts it, and on a server it
    // is a line the filling thread wrote at commit: fetching the cells
    // RN_ACK_PREFETCH_AHEAD ids ahead overlaps those misses instead of
    // taking them one id at a time. A hint only: nothing is read through it.

    const uint32_t cap = ack->region->sent_index_entries;
    if ( cap != 0 )
    {
        for ( uint32_t i = 0; i < count && i < RN_ACK_PREFETCH_AHEAD; i++ )
        {
            rn_window_ack_prefetch( &ack->region->sent_index[rn_sent_index_hash( packet_ids[i], cap )] );
        }
    }

    uint32_t matched = 0;
    for ( uint32_t i = 0; i < count; i++ )
    {
        if ( cap != 0 && i + RN_ACK_PREFETCH_AHEAD < count )
        {
            rn_window_ack_prefetch( &ack->region->sent_index[rn_sent_index_hash( packet_ids[i + RN_ACK_PREFETCH_AHEAD], cap )] );
        }

        if ( rn_window_ack_on_ack( ack, packet_ids[i], now ) )
        {
            matched++;

            // the last live entry retired: nothing inserts during this call,
            // so the ids after it are all absent (as above)

            if ( ack->pkt_head == ack->pkt_tail )
            {
                break;
            }
        }
    }

    return matched;
}

// Recovers reliable numbers from a packet refused by finish_packet
// (standard/MESSAGES.md m9.1).
void rn_window_ack_packet_failed( rn_window_ack_t * ack, const uint64_t * numbers, uint32_t count, rocketnet_time_t now )
{
    rocketnet_assert( ack );
    (void) now;
    if ( count == 0 || !numbers )
    {
        return;
    }

    rn_region_t * region = ack->region;
    const uint32_t W = region->window;

    // Negative sentinel: guarantees now >= last_send + rn_window_ack_resend_delay
#if ROCKETNET_FIXED_POINT
    // for all now >= 0, while marking a failed-send retry apart from a resend.
#else // #if ROCKETNET_FIXED_POINT
    // for all now >= 0.0, while marking a failed-send retry apart from a resend.
#endif // #if ROCKETNET_FIXED_POINT

    const rocketnet_time_t due_now_sentinel = -( ack->resend_delay_max + ROCKETNET_TIME_ONE );

    for ( uint32_t i = count; i > 0; i-- )
    {
        const uint64_t n = numbers[i - 1];
        const uint32_t slot_index = (uint32_t) ( n & ( W - 1 ) );
        rn_send_number_t * slot = &region->send_numbers[slot_index];
        rocketnet_assert( slot->number == n );

        // never on the wire: stays never sent, so no reliable timeout clock (m9.3;
        // proofs/tla/RNResendTiming.tla WalkRefused), and goes back to the head of
        // its class, ahead of the numbers never sent after it. On the wire before:
        // keeps its first send (its clock), takes the due-now stamp and goes back
        // on the wire as its class's mark, so the next walk resends it ahead of
        // every other number of its class (proofs/tla/RNResendTiming.tla WriteRefused).
        if ( rn_send_number_never_sent( slot->last_send ) )
        {
            if ( !slot->acked )
            {
                rn_resend_fifo_push_head( ack, slot_index );
            }
        }
        else
        {
            slot->last_send = due_now_sentinel;
            if ( !slot->acked )
            {
                rn_resend_fifo_push_mark( ack, slot_index );
            }
        }
    }
}

// Probe pacing (standard/MESSAGES.md m9.3): a path that acknowledges no
// reliable number for RN_PROBE_SECONDS gets only U, at the resend delay,
// until a reliable number is newly acknowledged again. An opted-in
// reliable timeout keeps today's behaviour whole: no probe pacing
// (the probe would change what the timeout measures).
// proofs/tla/RNResendTiming.tla Probing and Held: the hold Walk honours
// (ProbeOnlyU), released by the first Ack of a reliable number.
bool rn_window_ack_probing( const rn_window_ack_t * ack, rocketnet_time_t now )
{
    // Low bandwidth retries the entire bounded set, even after a long silence.
    if ( ack->low_bandwidth )
    {
        return false;
    }
#if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout > 0 || !ack->has_oldest || ack->send->U >= ack->send->next )
#else // #if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout > 0.0 || !ack->has_oldest || ack->send->U >= ack->send->next )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return false;
    }
    const rocketnet_time_t from = ack->last_progress > ack->oldest_first_send ? ack->last_progress : ack->oldest_first_send;
    return now - from >= RN_PROBE_SECONDS;
}

// proofs/tla/RNResendTiming.tla Held: the hold Walk and the due test share
bool rn_window_ack_held( const rn_window_ack_t * ack, uint64_t number, rocketnet_time_t now )
{
    return number != ack->send->U && rn_window_ack_probing( ack, now );
}

const rn_send_number_t * rn_window_ack_probe_slot( const rn_window_ack_t * ack, bool chunk )
{
    const rn_region_t * region = ack->region;
    const uint32_t slot_index = (uint32_t) ( ack->send->U & ( region->window - 1 ) );
    const rn_resend_link_t * entry = &region->resend_fifo[slot_index];
    const rn_send_number_t * slot = &region->send_numbers[slot_index];
    if ( !rn_resend_entry_linked( entry ) || rn_resend_entry_is_chunk( entry ) != chunk || slot->acked || slot->number != ack->send->U )
    {
        return NULL;
    }
    return slot;
}

// Checks the per-connection reliable timeout (standard/MESSAGES.md m9.3); off, it ends nothing and only
// the silence timeout ends the connection (proofs/tla/RNResendTiming.tla SilenceEnd, NoEndBeforeT).
// proofs/tla/RNReceipts.tla Disconnect: ends the connection when the oldest unacked number reaches the reliable timeout
int rn_window_ack_check_timeout( rn_window_ack_t * ack, rocketnet_time_t now )
{
    rocketnet_assert( ack );
    if ( ack->error != ROCKETNET_DISCONNECT_REASON_NONE )
    {
        return 1;
    }

    const rn_window_send_t * send = ack->send;
    if ( send->U >= send->next )
    {
        return 0;
    }

    rn_window_ack_refresh_oldest( ack );

#if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout > 0 && ack->has_oldest && ( now - ack->oldest_first_send ) >= ack->reliable_timeout )
#else // #if ROCKETNET_FIXED_POINT
    if ( ack->reliable_timeout > 0.0 && ack->has_oldest && ( now - ack->oldest_first_send ) >= ack->reliable_timeout )
#endif // #if ROCKETNET_FIXED_POINT
    {
        ack->error = ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT;
        return 1;
    }

    return 0;
}

#if ROCKETNET_DEV
uint32_t rn_window_ack_entries_in_flight( const rn_window_ack_t * ack )
{
    rocketnet_assert( ack );

    const rn_region_t * region = ack->region;
    const uint32_t P = region->packets;
    uint32_t live = 0;
    for ( uint64_t p = ack->pkt_head; p < ack->pkt_tail; p++ )
    {
        if ( region->sent_packets[p % P].packet_id != 0 )
        {
            live++;
        }
    }

    return live;
}

uint32_t rn_window_ack_refs_in_flight( const rn_window_ack_t * ack )
{
    rocketnet_assert( ack );
    return (uint32_t) ( ack->ref_tail - ack->ref_head );
}
#endif // #if ROCKETNET_DEV
