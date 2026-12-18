/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_memory.h"
#include "rocketnet_ack.h"
#include "rocketnet_read_write.h"
#include "rocketnet_replay.h"
#include "rocketnet_platform.h"
#include "rocketnet_internal.h"

#include <string.h>
#if !ROCKETNET_FIXED_POINT
#include <math.h>
#endif // #if !ROCKETNET_FIXED_POINT
#include <limits.h>

#include <atomic>
#include <new>

#if ROCKETNET_DEV
// Unit-library instrumentation only: each sequence visit during process_block.
// Per thread, so independent endpoints on different threads never share it;
// production and development libraries carry no such state. Static to this
// file: tests read and clear it through the two functions below, never by an
// extern thread_local, which can leave a weak initializer unresolved at
// address 0 in optimized sanitizer builds (rocketnet_server_cookie_mac_count).
static thread_local unsigned long long g_ack_visit_count = 0;

unsigned long long rocketnet_ack_visit_count()
{
    return g_ack_visit_count;
}

void rocketnet_ack_visit_count_reset()
{
    g_ack_visit_count = 0;
}
#endif // #if ROCKETNET_DEV

// -----------------------------------------
//                           the ack block
// -----------------------------------------

int rocketnet_ack_block_write( uint8_t * output, const struct rocketnet_ack_block_t * block )
{
    rocketnet_assert( output );
    rocketnet_assert( block );
    rocketnet_assert( block->num_ranges >= 0 && block->num_ranges <= ROCKETNET_ACK_BLOCK_MAX_RANGES );
    rocketnet_assert( block->first_range_length <= 0xFFFF );

    uint8_t * p = output;
    rocketnet_write_uint32( &p, (uint32_t) ( block->largest & 0xFFFFFFFF ) );

    rocketnet_write_uint8( &p, (uint8_t) block->num_ranges );

    rocketnet_write_uint16( &p, (uint16_t) block->first_range_length );

    for ( int i = 0; i < block->num_ranges; i++ )
    {
        rocketnet_write_uint16( &p, block->range_gap[i] );
        rocketnet_write_uint16( &p, block->range_length[i] );
    }

    return (int) ( p - output );
}

// the replay window is the received state the block is built from: bits are
// meaningful for sequences in (highest_opened - window, highest_opened], and
// the block is silent below that floor -- silence, not a loss claim

// Word-level descending scan of the replay window. The cursor names the
// next sequence to examine (descending from largest); remaining counts the
// sequences in [floor, cursor]. The scan caches one 64-bit word at a time:
// it is masked to the bits in [cursor-chunk+1, cursor] -- masking at the
// largest word above and at the floor word below -- shifted so the top bit
// is bit 63, and leading ones (a run) or leading zeros (a gap) are counted
// with clz as the word is shifted left. Sequence modulo the 4096-bit
// window gives the circular wrap for free.
// The builder below is one descending pass over the window words: a
// three-phase scan (first run, then repeating gap and run) whose counts
// accumulate across word boundaries and whose ranges are emitted when a
// run ends, at the floor, exactly as the bit-by-bit walk emitted them.

// the empty block (largest 0, first range length 0, no ranges) is written
// exactly while nothing is opened, and every other block has a first range
// length of at least one (proofs/tla/AckBlockWrap.tla WriteBlock)

// proofs/tla/SessionAcks.tla SendAck: builds the block the session packet carries from the replay window
// proofs/tla/RNSentHistory.tla ReceiverAck: restates the received set inside the window as one ack block

// proofs/tla/RNAckBuildLayout.tla Step and Finish: the word load, the clz phases, the range cap and the run emitted at the floor
int rocketnet_ack_block_build( uint8_t * output, int capacity, const struct rocketnet_replay_protection_t * replay,
                               uint64_t confirmed, uint64_t * complete_through )
{
    rocketnet_assert( output );
    rocketnet_assert( replay );
    rocketnet_assert( capacity >= ROCKETNET_ACK_BLOCK_MIN_BYTES );

    struct rocketnet_ack_block_t block;
    block.largest = replay->highest_opened;
    if ( complete_through )
    {
        *complete_through = block.largest;
    }
    block.first_range_length = 0;
    block.num_ranges = 0;

    if ( block.largest != 0 )
    {
        // the enumerable floor: the lowest sequence the window can still speak for, never below one

        uint64_t floor_sequence = 1;

        if ( block.largest >= ROCKETNET_REPLAY_WINDOW_BITS )
        {
            floor_sequence = block.largest - ROCKETNET_REPLAY_WINDOW_BITS + 1;
        }

        int max_ranges = ( capacity - ROCKETNET_ACK_BLOCK_MIN_BYTES ) / 4;
        if ( max_ranges > ROCKETNET_ACK_BLOCK_MAX_RANGES )
        {
            max_ranges = ROCKETNET_ACK_BLOCK_MAX_RANGES;
        }

        // walk downward from largest: the first run, then (gap, run) pairs,
        // newest first, stopping at the floor or when out of room --
        // truncation loses only the oldest information, which the next
        // block restates. a trailing gap with no run below it is dropped:
        // every entry states received sequences.

        // One descending word pass. Counts never reach the 0xFFFF caps:
        // the window holds at most ROCKETNET_REPLAY_WINDOW_BITS sequences.

        uint64_t cursor = block.largest;
        uint64_t remaining = block.largest - floor_sequence + 1;
        uint64_t shifted = 0;
        int word_bits = 0;
        uint32_t first_run = 0;
        uint32_t cur_gap = 0;
        uint32_t cur_run = 0;
        int phase = 0; // 0 = first run (ones), 1 = gap (zeros), 2 = run (ones)
        while ( remaining > 0 )
        {
            if ( word_bits == 0 )
            {
                const uint64_t bit_index = cursor % ROCKETNET_REPLAY_WINDOW_BITS;
                const int offset = (int) ( bit_index % 64 );
                uint64_t chunk = (uint64_t) offset + 1;
                if ( chunk > remaining )
                {
                    chunk = remaining;
                }

                const uint64_t low_bit = (uint64_t) offset - chunk + 1;
                const uint64_t mask = ( ~0ull << low_bit ) & ( offset == 63 ? ~0ull : ( ( 1ull << ( offset + 1 ) ) - 1 ) );
                shifted = ( replay->window[bit_index / 64] & mask ) << ( 63 - offset );
                word_bits = (int) chunk;
            }

            const int word_before = word_bits;

            if ( phase == 1 )
            {
                const int zeros = shifted == 0 ? 64 : rocketnet_platform_clz64( shifted );
                const int take = zeros < word_bits ? zeros : word_bits;
                cur_gap += (uint32_t) take;
                shifted = take >= 64 ? 0 : ( shifted << take );
                word_bits -= take;
                cursor -= (uint64_t) take;
                remaining -= (uint64_t) take;

                if ( zeros < word_before )
                {
                    // Stop only between runs. Always state the full newest
                    // run, and never turn a confirmed packet into a gap.
                    if ( cursor <= confirmed )
                    {
                        break;
                    }
                    if ( block.num_ranges >= max_ranges )
                    {
                        if ( complete_through )
                        {
                            *complete_through = 0;
                        }
                        break;
                    }
                    phase = 2; // a received bit follows within this word
                }
            }
            else
            {
                const int ones = shifted == ~0ull ? 64 : rocketnet_platform_clz64( ~shifted );
                const int take = ones < word_bits ? ones : word_bits;

                if ( phase == 0 )
                {
                    first_run += (uint32_t) take;
                }
                else
                {
                    cur_run += (uint32_t) take;
                }

                shifted = take >= 64 ? 0 : ( shifted << take );
                word_bits -= take;
                cursor -= (uint64_t) take;
                remaining -= (uint64_t) take;

                if ( ones < word_before )
                {
                    // a missing bit follows within this word: the run ends
                    if ( phase == 0 )
                    {
                        phase = 1;
                    }
                    else
                    {
                        block.range_gap[block.num_ranges] = (uint16_t) cur_gap;
                        block.range_length[block.num_ranges] = (uint16_t) cur_run;
                        block.num_ranges++;
                        cur_gap = 0;
                        cur_run = 0;
                        phase = 1;
                    }
                }
            }
        }

        rocketnet_assert( first_run >= 1 );     // largest itself is always marked received

        block.first_range_length = first_run;

        // a run that ended at the floor is still stated; a trailing gap
        // (phase 1 at the floor) is dropped, as before

        if ( phase == 2 && cur_run > 0 && block.num_ranges < max_ranges )
        {
            block.range_gap[block.num_ranges] = (uint16_t) cur_gap;
            block.range_length[block.num_ranges] = (uint16_t) cur_run;
            block.num_ranges++;
        }
    }

    return rocketnet_ack_block_write( output, &block );
}

uint64_t rocketnet_reconstruct_ack_largest( uint32_t wire_value, uint64_t highest_sent )
{
    // the wire sequence's reconstruction exactly, with expected = the sender's own highest sent session sequence

    return rocketnet_reconstruct_near( wire_value, highest_sent );
}

// Sparse ACK: u32 largest, u8 tag, u16 zero. The zero run with nonzero
// tag is invalid in the standard codec. Tags 1..65 encode a contiguous
// prefix of 0..64 packets. Tag 66 carries a u64 bitmap, bit i = largest-i.
// A full MTU always fits the prefix. Omitted older bits mean unknown.
int rn_sparse_ack_build( uint8_t * output, int capacity, const rocketnet_replay_protection_t * accepted )
{
    if ( capacity < 7 )
    {
        return 0;
    }
    const uint64_t largest = accepted->highest_opened;
    uint64_t mask = 0;
    for ( unsigned i = 0; i < 64 && i < largest; ++i )
    {
        const uint64_t slot = ( largest - i ) % ROCKETNET_REPLAY_WINDOW_BITS;
        mask |= ( ( accepted->window[slot / 64] >> ( slot % 64 ) ) & 1ULL ) << i;
    }
    const bool bitmap = capacity >= RN_SPARSE_ACK_MAX_BYTES && ( mask & ( mask + 1 ) ) != 0;
    unsigned run = 0;
    while ( run < 64 && ( ( mask >> run ) & 1 ) )
    {
        ++run;
    }
    uint8_t * p = output;
    rocketnet_write_uint32( &p, (uint32_t) largest );
    rocketnet_write_uint8( &p, (uint8_t) ( bitmap ? 66 : run + 1 ) );
    rocketnet_write_uint16( &p, 0 );
    if ( bitmap )
    {
        rocketnet_write_uint64( &p, mask );
    }
    return bitmap ? RN_SPARSE_ACK_MAX_BYTES : 7;
}

int rn_sparse_ack_read( rocketnet_ack_block_t * block, const uint8_t * data, int bytes, uint64_t highest_sent )
{
    if ( bytes < 7 )
    {
        return 0;
    }
    const uint8_t * p = data;
    const uint32_t wire = rocketnet_read_uint32( &p );
    const int tag = rocketnet_read_uint8( &p );
    if ( !tag || tag > 66 || rocketnet_read_uint16( &p ) != 0 )
    {
        return 0;
    }
    block->num_ranges = 0;
    if ( tag == 1 )
    {
        block->largest = 0;
        block->first_range_length = 0;
        return wire == 0 ? 7 : 0;
    }
    const uint64_t largest = rocketnet_reconstruct_ack_largest( wire, highest_sent );
    if ( !largest || largest > highest_sent )
    {
        return 0;
    }
    block->largest = largest;
    if ( tag <= 65 )
    {
        block->first_range_length = (uint32_t) tag - 1;
        return block->first_range_length <= largest ? 7 : 0;
    }
    if ( bytes < RN_SPARSE_ACK_MAX_BYTES )
    {
        return 0;
    }
    uint64_t mask = rocketnet_read_uint64( &p );
    if ( !( mask & 1 ) || ( largest < 64 && ( mask >> largest ) ) )
    {
        return 0;
    }
    static_assert( ROCKETNET_ACK_BLOCK_MAX_RANGES >= 31, "alternating sparse ACK bits" );
    block->first_range_length = 0;
    while ( mask & 1 )
    {
        ++block->first_range_length;
        mask >>= 1;
    }
    while ( mask )
    {
        const int r = block->num_ranges++;
        uint16_t gap = 0, length = 0;
        while ( !( mask & 1 ) )
        {
            ++gap;
            mask >>= 1;
        }
        while ( mask & 1 )
        {
            ++length;
            mask >>= 1;
        }
        block->range_gap[r] = gap;
        block->range_length[r] = length;
    }
    return RN_SPARSE_ACK_MAX_BYTES;
}

int rocketnet_ack_block_read( struct rocketnet_ack_block_t * block, const uint8_t * data, int data_bytes, uint64_t highest_sent )
{
    rocketnet_assert( block );
    rocketnet_assert( data );

    if ( data_bytes < ROCKETNET_ACK_BLOCK_MIN_BYTES )
    {
        return 0;
    }

    const uint8_t * p = data;
    uint32_t wire_largest = rocketnet_read_uint32( &p );
    int num_ranges = rocketnet_read_uint8( &p );
    uint32_t first_range_length = rocketnet_read_uint16( &p );

    // the declared geometry must be contained in the opened size

    int block_bytes = ROCKETNET_ACK_BLOCK_MIN_BYTES + 4 * num_ranges;
    if ( block_bytes > data_bytes )
    {
        return 0;
    }

    // the empty block is recognised on its wire fields, at any highest sent
    // (proofs/tla/AckBlockWrap.tla ReadBlock, EmptyRecognised): wire largest 0,
    // first range length 0 and no ranges is the statement that nothing has
    // been opened yet. Reconstructing first would read a wire 0 as 2^32 once
    // highest sent reaches 2^31 and refuse it
    // (proofs/tla/MCAckBlockWrapBrokenHalfRange.cfg). A block naming a sequence
    // always has a first range length of at least one, so a zero first range
    // length with anything else nonzero is malformed, and a genuine largest
    // whose low 32 bits are zero still reads nonempty.

    if ( first_range_length == 0 )
    {
        if ( wire_largest != 0 || num_ranges != 0 )
        {
            return 0;
        }

        block->largest = 0;
        block->first_range_length = 0;
        block->num_ranges = 0;
        return block_bytes;
    }

    // every other block is evaluated on the reconstructed 64-bit largest
    // (proofs/tla/AckBlockWrap.tla ReadBlock, LargestExact); a largest that
    // reconstructs to zero cannot hold a first range of one or more and is
    // refused by the bound below

    uint64_t largest = rocketnet_reconstruct_ack_largest( wire_largest, highest_sent );

    if ( (uint64_t) first_range_length > largest )
    {
        return 0;
    }

    // the walk: first range length plus the sum of every gap and length
    // must not exceed largest -- equivalently, the lowest sequence the
    // block describes never falls below one. the sum fits comfortably in 64
    // bits (at most 255 entries of two u16s), so no subtraction is made
    // before it is known to be safe.

    uint64_t total = first_range_length;

    for ( int i = 0; i < num_ranges; i++ )
    {
        uint32_t gap = rocketnet_read_uint16( &p );
        uint32_t length = rocketnet_read_uint16( &p );
        if ( gap == 0 || length == 0 )
        {
            return 0;
        }

        block->range_gap[i] = (uint16_t) gap;
        block->range_length[i] = (uint16_t) length;
        total += gap;
        total += length;
    }

    if ( total > largest )
    {
        return 0;
    }

    block->largest = largest;
    block->first_range_length = first_range_length;
    block->num_ranges = num_ranges;

    return block_bytes;
}

// -----------------------------------------
//                     sender bookkeeping
// -----------------------------------------

static inline bool rocketnet_ack_bit( const uint64_t * bits, uint64_t slot )
{
    return ( bits[slot >> 6] >> ( slot & 63 ) ) & 1;
}

static inline void rocketnet_ack_set_bit( uint64_t * bits, uint64_t slot )
{
    bits[slot >> 6] |= 1ull << ( slot & 63 );
}

static bool rocketnet_sent_record_state_equal( const rocketnet_sent_packet_record_t * a, const rocketnet_sent_packet_record_t * b )
{
    return a->sequence == b->sequence &&
           a->packet_id == b->packet_id &&
           a->send_time == b->send_time &&
           a->wire_bytes == b->wire_bytes &&
           a->acked == b->acked &&
           a->has_packet_id == b->has_packet_id &&
           a->was_keep_alive == b->was_keep_alive &&
           a->complete_ack == b->complete_ack;
}

static bool rocketnet_received_record_state_equal( const rocketnet_received_packet_record_t * a, const rocketnet_received_packet_record_t * b )
{
    return a->sequence == b->sequence &&
           a->receive_time == b->receive_time &&
           a->wire_bytes == b->wire_bytes;
}

bool rocketnet_ack_endpoint_state_equal( const struct rocketnet_ack_endpoint_t * a, const struct rocketnet_ack_endpoint_t * b )
{
    rocketnet_assert( a && b );

    if ( a->sent_depth != b->sent_depth || memcmp( a, b, offsetof( rocketnet_ack_endpoint_t, sent ) ) != 0 )
    {
        return false;
    }
    if ( memcmp( a->sent_written, b->sent_written, a->sent_depth / 8 ) != 0 ||
         memcmp( a->sent_held, b->sent_held, a->sent_depth / 8 ) != 0 ||
         memcmp( a->sent_unacked, b->sent_unacked, a->sent_depth / 8 ) != 0 ||
         memcmp( a->received_written, b->received_written, a->received_depth / 8 ) != 0 )
    {
        return false;
    }
    if ( memcmp( a->rtt_history, b->rtt_history, sizeof( rn_rtt_sample_t ) * a->rtt_depth ) != 0 )
    {
        return false;
    }

    for ( uint64_t i = 0; i < (uint64_t) a->sent_depth; i++ )
    {
        if ( rocketnet_ack_bit( a->sent_written, i ) && !rocketnet_sent_record_state_equal( &a->sent[i], &b->sent[i] ) )
        {
            return false;
        }
    }

    for ( uint64_t i = 0; i < (uint64_t) a->received_depth; i++ )
    {
        if ( rocketnet_ack_bit( a->received_written, i ) && !rocketnet_received_record_state_equal( &a->received[i], &b->received[i] ) )
        {
            return false;
        }
    }

    return true;
}

#define ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS 32
#define ROCKETNET_ACK_RECEIVED_STATS_BLOCKS \
    ( ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE / ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS )
#define ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE 8
#define ROCKETNET_ACK_RECEIVED_STATS_TAG_WORD ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE
#define ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_BLOCK ( ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE + 2 )
#define ROCKETNET_ACK_RECEIVED_STATS_SUFFIX_WORD \
    ( ROCKETNET_ACK_RECEIVED_STATS_BLOCKS * ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_BLOCK )
#define ROCKETNET_ACK_RECEIVED_STATS_PIECES_WORD \
    ( ROCKETNET_ACK_RECEIVED_STATS_SUFFIX_WORD + ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS * ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE )
#define ROCKETNET_ACK_RECEIVED_STATS_CACHE_BASE_WORD ROCKETNET_ACK_RECEIVED_STATS_PIECES_WORD
#define ROCKETNET_ACK_RECEIVED_STATS_CACHE_TOP_WORD ( ROCKETNET_ACK_RECEIVED_STATS_PIECES_WORD + 2 )
#define ROCKETNET_ACK_RECEIVED_STATS_MIDDLE_WORD ( ROCKETNET_ACK_RECEIVED_STATS_PIECES_WORD + 4 )
#define ROCKETNET_ACK_RECEIVED_STATS_RIGHT_WORD \
    ( ROCKETNET_ACK_RECEIVED_STATS_MIDDLE_WORD + ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE )
#define ROCKETNET_ACK_RECEIVED_STATS_STORAGE_WORDS \
    ( ROCKETNET_ACK_RECEIVED_STATS_RIGHT_WORD + ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE )

static_assert( ROCKETNET_ACK_RECEIVED_STATS_STORAGE_WORDS <= ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE,
               "received summaries and suffixes fit in reclaimed record words" );

// proofs/tla/RNWrittenRing.tla Reset. Every field but the two record rings, which
// a written bit guards (Write sets it, every Read checks it first): the
// rings' payloads are never zeroed. Reset also clears the 64 generation
// tags and the cached pieces (base, top, middle and right) in the received
// records' reclaimed stats words (592 bytes), without touching
// sequence/time/bytes: an untagged block summarizes nothing, and a suffix is
// always built before it is read. With the base 0 the refresh discards the
// other cached pieces it loads; zeroing them as well means it never loads a
// word no write has set (proofs/tla/RNReceivedBlocksLayout.tla Init).

template <size_t S, size_t R, size_t T>
static void rn_bind_history( rocketnet_ack_endpoint_t * e, rn_ack_storage_t<S, R, T> * h )
{
    e->sent = h->sent;
    e->sent_written = h->written;
    e->sent_held = h->held;
    e->sent_unacked = h->unacked;
    e->received_written = h->received_written;
    memset( h->written, 0, sizeof( h->written ) );
    memset( h->held, 0, sizeof( h->held ) );
    memset( h->unacked, 0, sizeof( h->unacked ) );
    memset( h->received_written, 0, sizeof( h->received_written ) );
    e->received = h->received;
    e->rtt_history = h->rtt;
    e->stats_rtt_min_tree = h->tree;
    e->sent_depth = S;
    e->received_depth = R;
    e->rtt_depth = T;
}

void rocketnet_ack_endpoint_reset( rocketnet_ack_endpoint_t * endpoint, void * storage, bool sparse )
{
    if ( sparse )
    {
        rn_bind_history( endpoint, new ( storage ) rn_sparse_history_t );
    }
    else
    {
        rn_bind_history( endpoint, new ( storage ) rn_full_history_t );
    }
    memset( (void *) endpoint, 0, offsetof( rocketnet_ack_endpoint_t, sent ) );
    memset( (void *) &endpoint->block_memo, 0, sizeof( endpoint->block_memo ) );     // whole, so two endpoints with one history compare equal byte for byte

    for ( uint32_t i = 0; i < endpoint->rtt_depth; i++ )
    {
#if ROCKETNET_FIXED_POINT
        endpoint->rtt_history[i] = -ROCKETNET_TIME_ONE;              // empty
#else // #if ROCKETNET_FIXED_POINT
        endpoint->rtt_history[i] = -1.0f;
#endif // #if ROCKETNET_FIXED_POINT
    }
    for ( uint32_t i = 0; i < endpoint->rtt_depth; i++ )
    {
#if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_min_tree[i] = ROCKETNET_TIME_SECONDS( 1000000 );    // ROCKETNET_ACK_RTT_NONE: no positive sample
#else // #if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_min_tree[i] = 1e9f;                 // ROCKETNET_ACK_RTT_NONE: no positive sample
#endif // #if ROCKETNET_FIXED_POINT
    }
    if ( sparse )
    {
        return; // short histories use the direct statistics scan
    }
    for ( int block = 0; block < ROCKETNET_ACK_RECEIVED_STATS_BLOCKS; ++block )
    {
        const int word = block * ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_BLOCK + ROCKETNET_ACK_RECEIVED_STATS_TAG_WORD;
        endpoint->received[word].stats_word = 0;
        endpoint->received[word + 1].stats_word = 0;
    }
    for ( int word = ROCKETNET_ACK_RECEIVED_STATS_CACHE_BASE_WORD; word < ROCKETNET_ACK_RECEIVED_STATS_STORAGE_WORDS; ++word )
    {
        endpoint->received[word].stats_word = 0;
    }
}

// -----------------------------------------
//                 the running stats aggregates
// -----------------------------------------

// proofs/tla/RNServerStats.tla. The aggregates hold exactly what
// rocketnet_ack_endpoint_update_stats would count over the same windows, so
// the published numbers are current after every send, receive and ack. Every
#if ROCKETNET_FIXED_POINT
// published field matches the recompute exactly, jitter included: both are
// integer, rocketnet_ack_stats_publish_rtt taking ( sum - count * min ) / count
// and the recompute summing sample - min over count, the same number (when
// they were float they agreed only within rounding).
#else // #if ROCKETNET_FIXED_POINT
// published field matches the recompute exactly except jitter, which matches
// within floating-point rounding: rocketnet_ack_stats_publish_rtt takes
// ( sum - count * min ) / count from a double sum, while the recompute sums
// sample - min in float.
#endif // #if ROCKETNET_FIXED_POINT
// Every window is a function of its high-water mark. Sent counters move their
// edges incrementally. Received records are summarized per 32-sequence
// generation and the older half is kept as three cached pieces: in steady
// traffic a receive merges its record into one summary, reads one suffix
// aggregate and appends one record. The fixed worst case is at most 256
// record/summary visits (a duplicate's block rebuild plus a full rebuild of
// the pieces is under 130) and cannot grow into the old quadratic insertion
// walk.


#if ROCKETNET_FIXED_POINT
#define ROCKETNET_ACK_RTT_NONE ROCKETNET_TIME_SECONDS( 1000000 )         // 10^9 ms, as the float history had it
#else // #if ROCKETNET_FIXED_POINT
#define ROCKETNET_ACK_RTT_NONE 1e9f
#endif // #if ROCKETNET_FIXED_POINT

static inline uint64_t rocketnet_ack_stats_window_base( uint64_t highest, uint64_t ring )
{
    return highest >= ring ? highest - ring + 1 : 1;
}

static inline uint64_t rocketnet_ack_stats_window_top( uint64_t highest, uint64_t ring )
{
    const uint64_t top = rocketnet_ack_stats_window_base( highest, ring ) + ring / 2 - 1;
    return highest < top ? highest : top;
}

// the loss-eligible part of the sent window ends here: the newest half of
// the ring is still in flight (0 = nothing eligible)

static inline uint64_t rocketnet_ack_stats_eligible_top( const rocketnet_ack_endpoint_t * endpoint, uint64_t highest )
{
    return highest > (uint64_t) endpoint->sent_depth / 2 ? highest - (uint64_t) endpoint->sent_depth / 2 : 0;
}

static inline bool rocketnet_ack_stats_sent_present( const struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    const uint64_t slot = sequence % endpoint->sent_depth;
    return rocketnet_ack_bit( endpoint->sent_written, slot ) && endpoint->sent[slot].sequence == sequence;
}

// the window edges move one record per send or receive, each endpoint in
// turn: fetching the edge records a little ahead keeps the next updates'
// edge reads in cache instead of a memory miss per endpoint per edge

static inline void rocketnet_ack_stats_prefetch( const void * address )
{
#if defined( __GNUC__ ) || defined( __clang__ )
    __builtin_prefetch( address );
#elif defined( _MSC_VER ) && defined( _M_X64 )
    _mm_prefetch( (const char *) address, _MM_HINT_T0 );
#else
    (void) address;
#endif // #if defined( __GNUC__ ) || defined( __clang__ )
}

static inline int rocketnet_ack_ctz64( uint64_t v )
{
#if defined( _MSC_VER )
    unsigned long idx;
    _BitScanForward64( &idx, v );

    return (int) idx;
#else
    return __builtin_ctzll( v );
#endif // #if defined( _MSC_VER )
}

// the lowest acknowledged record in [from, to], or 0. Acknowledged records
// are held and not unacknowledged in the shadow bitmaps, so whole words of
// unacknowledged or empty slots are skipped; a candidate is checked against
// its record, since a slot's bits can still name a record below the window.

// proofs/tla/RNAckWalkLayout.tla LowestExact: the empty-word skip to the next word boundary and the ctz step
static uint64_t rocketnet_ack_stats_lowest_acked( const struct rocketnet_ack_endpoint_t * endpoint, uint64_t from, uint64_t to )
{
    uint64_t sequence = from;
    while ( sequence <= to )
    {
        const uint64_t slot = sequence % endpoint->sent_depth;
        const uint64_t word = ( endpoint->sent_held[slot >> 6] & ~endpoint->sent_unacked[slot >> 6] ) >> ( slot & 63 );
        if ( !word )
        {
            sequence += 64 - ( slot & 63 );
            continue;
        }

        sequence += (uint64_t) rocketnet_ack_ctz64( word );
        if ( sequence > to )
        {
            break;
        }
        if ( rocketnet_ack_stats_sent_present( endpoint, sequence ) && endpoint->sent[sequence % endpoint->sent_depth].acked )
        {
            return sequence;
        }

        sequence++;
    }

    return 0;
}

static void rocketnet_ack_stats_sent_add_acked( struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence,
                                                const struct rocketnet_sent_packet_record_t * record )
{
    endpoint->stats_acked_count++;
    endpoint->stats_acked_bytes += record->wire_bytes;
    if ( !endpoint->stats_acked_low || sequence < endpoint->stats_acked_low )
    {
        endpoint->stats_acked_low = sequence;
        endpoint->stats_acked_low_time = record->send_time;
    }

    if ( sequence > endpoint->stats_acked_high )
    {
        endpoint->stats_acked_high = sequence;
        endpoint->stats_acked_high_time = record->send_time;
    }
}

// counts a present record that lies in the window; eligible says whether it
// lies in the loss-eligible part too

static void rocketnet_ack_stats_sent_add( struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence, bool eligible )
{
    const struct rocketnet_sent_packet_record_t * record = &endpoint->sent[sequence % endpoint->sent_depth];

    endpoint->stats_sent_count++;
    endpoint->stats_sent_bytes += record->wire_bytes;
    if ( !endpoint->stats_sent_low || sequence < endpoint->stats_sent_low )
    {
        endpoint->stats_sent_low = sequence;
        endpoint->stats_sent_low_time = record->send_time;
    }

    if ( sequence > endpoint->stats_sent_high )
    {
        endpoint->stats_sent_high = sequence;
        endpoint->stats_sent_high_time = record->send_time;
    }

    if ( record->acked )
    {
        rocketnet_ack_stats_sent_add_acked( endpoint, sequence, record );
    }

    if ( eligible )
    {
        endpoint->stats_eligible_count++;

        if ( !record->acked )
        {
            endpoint->stats_eligible_unacked++;
        }
    }
}

static void rocketnet_ack_stats_sent_clear( struct rocketnet_ack_endpoint_t * endpoint )
{
    endpoint->stats_sent_bytes = 0;
    endpoint->stats_acked_bytes = 0;
    endpoint->stats_sent_low = 0;
    endpoint->stats_sent_high = 0;
    endpoint->stats_acked_low = 0;
    endpoint->stats_acked_high = 0;
#if ROCKETNET_FIXED_POINT
    endpoint->stats_sent_low_time = 0;
    endpoint->stats_sent_high_time = 0;
    endpoint->stats_acked_low_time = 0;
    endpoint->stats_acked_high_time = 0;
#else // #if ROCKETNET_FIXED_POINT
    endpoint->stats_sent_low_time = 0.0;
    endpoint->stats_sent_high_time = 0.0;
    endpoint->stats_acked_low_time = 0.0;
    endpoint->stats_acked_high_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
    endpoint->stats_sent_count = 0;
    endpoint->stats_acked_count = 0;
    endpoint->stats_eligible_count = 0;
    endpoint->stats_eligible_unacked = 0;
}

// moves the sent window from the current high-water mark to highest, before
// the mark is raised and before the new record is written
// proofs/tla/RNServerStats.tla Slide: moves the sent window to the new high-water mark, removing, crossing and entering records

static void rocketnet_ack_stats_sent_advance( struct rocketnet_ack_endpoint_t * endpoint, uint64_t highest )
{
    const uint64_t ring = endpoint->sent_depth;
    const uint64_t old_highest = endpoint->highest_sequence;
    if ( highest <= old_highest )
    {
        return;
    }

    const uint64_t old_base = rocketnet_ack_stats_window_base( old_highest, ring );
    const uint64_t old_top = rocketnet_ack_stats_window_top( old_highest, ring );
    const uint64_t old_eligible = rocketnet_ack_stats_eligible_top( endpoint, old_highest );
    const uint64_t base = rocketnet_ack_stats_window_base( highest, ring );
    const uint64_t top = rocketnet_ack_stats_window_top( highest, ring );
    const uint64_t eligible = rocketnet_ack_stats_eligible_top( endpoint, highest );

    // leaving: the counted records below the new base

    if ( base > old_top )
    {
        rocketnet_ack_stats_sent_clear( endpoint );
    }
    else
    {
        for ( uint64_t sequence = old_base; sequence < base; sequence++ )
        {
            if ( !rocketnet_ack_stats_sent_present( endpoint, sequence ) )
            {
                continue;
            }

            const struct rocketnet_sent_packet_record_t * record = &endpoint->sent[sequence % ring];

            endpoint->stats_sent_count--;
            endpoint->stats_sent_bytes -= record->wire_bytes;

            if ( record->acked )
            {
                endpoint->stats_acked_count--;
                endpoint->stats_acked_bytes -= record->wire_bytes;
            }

            if ( sequence <= old_eligible )
            {
                endpoint->stats_eligible_count--;

                if ( !record->acked )
                {
                    endpoint->stats_eligible_unacked--;
                }
            }
        }

        // the low bounds left with their records: the next counted one is the lowest survivor in [base, old_top]. the high bounds survive unless nothing does.

        if ( endpoint->stats_sent_count == 0 )
        {
            rocketnet_ack_stats_sent_clear( endpoint );
        }
        else
        {
            if ( endpoint->stats_sent_low < base )
            {
                // counted survivors lie in [base, old_top], at most ring/2 of them.
                // nothing present there is an internal error, not a walk past old_top.
                uint64_t sequence = base;
                bool found = false;
                for ( uint64_t step = 0; step < ring / 2 && sequence <= old_top; step++ )
                {
                    if ( rocketnet_ack_stats_sent_present( endpoint, sequence ) )
                    {
                        found = true;
                        break;
                    }

                    sequence++;
                }

                if ( !found )
                {
                    endpoint->internal_error = 1;
                }
                else
                {
                    endpoint->stats_sent_low = sequence;
                    endpoint->stats_sent_low_time = endpoint->sent[sequence % ring].send_time;
                }

                rocketnet_assert( found );
            }

            if ( endpoint->stats_acked_count == 0 )
            {
                endpoint->stats_acked_low = 0;
                endpoint->stats_acked_high = 0;
#if ROCKETNET_FIXED_POINT
                endpoint->stats_acked_low_time = 0;
                endpoint->stats_acked_high_time = 0;
#else // #if ROCKETNET_FIXED_POINT
                endpoint->stats_acked_low_time = 0.0;
                endpoint->stats_acked_high_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
            }
            else if ( endpoint->stats_acked_low < base )
            {
                const uint64_t sequence = rocketnet_ack_stats_lowest_acked( endpoint, base, old_top );
                rocketnet_assert( sequence != 0 );

                endpoint->stats_acked_low = sequence;
                endpoint->stats_acked_low_time = endpoint->sent[sequence % ring].send_time;
            }
        }

        // crossing into the loss-eligible part: survivors already counted in the window

        const uint64_t cross_low = old_eligible + 1 > base ? old_eligible + 1 : base;
        const uint64_t cross_high = eligible < old_top ? eligible : old_top;
        for ( uint64_t sequence = cross_low; sequence <= cross_high; sequence++ )
        {
            if ( !rocketnet_ack_stats_sent_present( endpoint, sequence ) )
            {
                continue;
            }

            endpoint->stats_eligible_count++;
            if ( !endpoint->sent[sequence % ring].acked )
            {
                endpoint->stats_eligible_unacked++;
            }
        }
    }

    // entering: records between the old top and the new one. nothing above the old mark is recorded yet, so a jump enters nothing it has to visit

    uint64_t enter_low = old_top + 1 > base ? old_top + 1 : base;
    const uint64_t enter_high = top < old_highest ? top : old_highest;
    for ( uint64_t sequence = enter_low; sequence <= enter_high; sequence++ )
    {
        if ( rocketnet_ack_stats_sent_present( endpoint, sequence ) )
        {
            rocketnet_ack_stats_sent_add( endpoint, sequence, sequence <= eligible );
        }
    }

    rocketnet_ack_stats_prefetch( &endpoint->sent[( base + 2 ) % ring] );
    rocketnet_ack_stats_prefetch( &endpoint->sent[( top + 2 ) % ring] );
}

static inline void rocketnet_ack_stats_received_visit( struct rocketnet_ack_endpoint_t * endpoint )
{
#if ROCKETNET_DEV
    endpoint->stats_received_operations++;
#else
    (void) endpoint;
#endif // #if ROCKETNET_DEV
}

typedef struct rocketnet_ack_received_aggregate_t rocketnet_ack_stats_received_block_t;

static inline rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_empty()
{
    rocketnet_ack_stats_received_block_t result = {};
    return result;
}

static inline rocketnet_time_t rocketnet_ack_stats_received_min( rocketnet_time_t a, rocketnet_time_t b )
{
#if !ROCKETNET_FIXED_POINT
    if ( isnan( a ) )
    {
        return b;
    }
    if ( isnan( b ) )
    {
        return a;
    }

#endif // #if !ROCKETNET_FIXED_POINT
    return b < a ? b : a;
}

static inline rocketnet_time_t rocketnet_ack_stats_received_max( rocketnet_time_t a, rocketnet_time_t b )
{
#if !ROCKETNET_FIXED_POINT
    if ( isnan( a ) )
    {
        return b;
    }
    if ( isnan( b ) )
    {
        return a;
    }

#endif // #if !ROCKETNET_FIXED_POINT
    return b > a ? b : a;
}

#if ROCKETNET_FIXED_POINT
// Merge in sequence order: left holds the lower sequences. A rocketnet_time_t receive
// time is never NaN, so first_is_nan (which kept the scan oracle's first
// present NaN when times were doubles) is always 0; the field stays in the
// layout.
#else // #if ROCKETNET_FIXED_POINT
// Merge in sequence order: left holds the lower sequences. first_is_nan
// keeps the scan oracle's first present value; low/high ignore later NaNs
// exactly as its comparisons do.
#endif // #if ROCKETNET_FIXED_POINT

static rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_merge(
    const rocketnet_ack_stats_received_block_t & left,
    const rocketnet_ack_stats_received_block_t & right )
{
    if ( !left.count )
    {
        return right;
    }
    if ( !right.count )
    {
        return left;
    }

    rocketnet_ack_stats_received_block_t result;
    result.bytes = left.bytes + right.bytes;
    result.low_time = rocketnet_ack_stats_received_min( left.low_time, right.low_time );
    result.high_time = rocketnet_ack_stats_received_max( left.high_time, right.high_time );
    result.count = left.count + right.count;
    result.first_is_nan = left.first_is_nan;
    result.first_offset = left.first_offset;
    memset( result.pad, 0, sizeof( result.pad ) );

    return result;
}

static inline rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_record(
    const struct rocketnet_received_packet_record_t * record, int offset )
{
    rocketnet_ack_stats_received_block_t result;
    result.bytes = record->wire_bytes;
    result.low_time = record->receive_time;
    result.high_time = record->receive_time;
    result.count = 1;
#if ROCKETNET_FIXED_POINT
    result.first_is_nan = 0;                                    // a rocketnet_time_t is never NaN
#else // #if ROCKETNET_FIXED_POINT
    result.first_is_nan = isnan( record->receive_time ) ? 1 : 0;
#endif // #if ROCKETNET_FIXED_POINT
    result.first_offset = (uint8_t) offset;
    memset( result.pad, 0, sizeof( result.pad ) );

    return result;
}

// the record of exactly this sequence, or empty when its slot holds another
// sequence or was not written since the reset

static inline rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_present(
    struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    rocketnet_ack_stats_received_visit( endpoint );

    const uint64_t slot = sequence % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    const struct rocketnet_received_packet_record_t * record = &endpoint->received[slot];
    if ( rocketnet_ack_bit( endpoint->received_written, slot ) && record->sequence == sequence )
    {
        return rocketnet_ack_stats_received_record( record, (int) ( sequence % ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS ) );
    }

    return rocketnet_ack_stats_received_empty();
}

// The stats words: one 32-bit word reclaimed from each received record. An
// aggregate takes eight words: bytes (0-1), low time (2-3), high time (4-5),
// count (6), first_is_nan | first_offset << 8 (7). Block b's summary is the
// aggregate at word b * 10 and its generation tag the 64-bit word pair after
// it; the suffix aggregates of the older half's first block follow the
// blocks, one per offset; then the cached pieces: the base and top they were
// built for (0 base = none), the middle and the right piece.

static inline uint32_t rocketnet_ack_stats_received_word( const struct rocketnet_ack_endpoint_t * endpoint, int word )
{
    return endpoint->received[word].stats_word;
}

static inline void rocketnet_ack_stats_received_set_word( struct rocketnet_ack_endpoint_t * endpoint, int word, uint32_t value )
{
    endpoint->received[word].stats_word = value;
}

static inline uint64_t rocketnet_ack_stats_received_u64( const struct rocketnet_ack_endpoint_t * endpoint, int word )
{
    return (uint64_t) rocketnet_ack_stats_received_word( endpoint, word ) |
           ( (uint64_t) rocketnet_ack_stats_received_word( endpoint, word + 1 ) << 32 );
}

static inline void rocketnet_ack_stats_received_set_u64( struct rocketnet_ack_endpoint_t * endpoint, int word, uint64_t value )
{
    rocketnet_ack_stats_received_set_word( endpoint, word, (uint32_t) value );
    rocketnet_ack_stats_received_set_word( endpoint, word + 1, (uint32_t) ( value >> 32 ) );
}

#if ROCKETNET_FIXED_POINT
static inline rocketnet_time_t rocketnet_ack_stats_received_time( const struct rocketnet_ack_endpoint_t * endpoint, int word )
{
    return ROCKETNET_TIME_FROM_RAW( (int64_t) rocketnet_ack_stats_received_u64( endpoint, word ) );
}

static inline void rocketnet_ack_stats_received_set_time( struct rocketnet_ack_endpoint_t * endpoint, int word, rocketnet_time_t value )
{
    rocketnet_ack_stats_received_set_u64( endpoint, word, (uint64_t) ROCKETNET_TIME_RAW( value ) );
}
#else // #if ROCKETNET_FIXED_POINT
static inline double rocketnet_ack_stats_received_double( const struct rocketnet_ack_endpoint_t * endpoint, int word )
{
    const uint64_t bits = rocketnet_ack_stats_received_u64( endpoint, word );
    double value;
    memcpy( &value, &bits, sizeof( value ) );
    return value;
}

static inline void rocketnet_ack_stats_received_set_double( struct rocketnet_ack_endpoint_t * endpoint, int word, double value )
{
    uint64_t bits;
    memcpy( &bits, &value, sizeof( bits ) );
    rocketnet_ack_stats_received_set_u64( endpoint, word, bits );
}
#endif // #if ROCKETNET_FIXED_POINT

static rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_load(
    const struct rocketnet_ack_endpoint_t * endpoint, int word )
{
    rocketnet_ack_stats_received_block_t result;
    result.bytes = rocketnet_ack_stats_received_u64( endpoint, word );
#if ROCKETNET_FIXED_POINT
    result.low_time = rocketnet_ack_stats_received_time( endpoint, word + 2 );
    result.high_time = rocketnet_ack_stats_received_time( endpoint, word + 4 );
#else // #if ROCKETNET_FIXED_POINT
    result.low_time = rocketnet_ack_stats_received_double( endpoint, word + 2 );
    result.high_time = rocketnet_ack_stats_received_double( endpoint, word + 4 );
#endif // #if ROCKETNET_FIXED_POINT
    result.count = rocketnet_ack_stats_received_word( endpoint, word + 6 );
    const uint32_t flags = rocketnet_ack_stats_received_word( endpoint, word + 7 );
    result.first_is_nan = (uint8_t) ( flags & 0xFF );
    result.first_offset = (uint8_t) ( flags >> 8 );
    memset( result.pad, 0, sizeof( result.pad ) );

    return result;
}

static void rocketnet_ack_stats_received_store( struct rocketnet_ack_endpoint_t * endpoint, int word,
                                                const rocketnet_ack_stats_received_block_t & value )
{
    rocketnet_ack_stats_received_set_u64( endpoint, word, value.bytes );
#if ROCKETNET_FIXED_POINT
    rocketnet_ack_stats_received_set_time( endpoint, word + 2, value.low_time );
    rocketnet_ack_stats_received_set_time( endpoint, word + 4, value.high_time );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_ack_stats_received_set_double( endpoint, word + 2, value.low_time );
    rocketnet_ack_stats_received_set_double( endpoint, word + 4, value.high_time );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_ack_stats_received_set_word( endpoint, word + 6, value.count );
    rocketnet_ack_stats_received_set_word( endpoint, word + 7, (uint32_t) value.first_is_nan | ( (uint32_t) value.first_offset << 8 ) );
}

static inline int rocketnet_ack_stats_received_block_word( int block )
{
    return block * ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_BLOCK;
}

static inline uint64_t rocketnet_ack_stats_received_tag( const struct rocketnet_ack_endpoint_t * endpoint, int block )
{
    return rocketnet_ack_stats_received_u64( endpoint, rocketnet_ack_stats_received_block_word( block ) + ROCKETNET_ACK_RECEIVED_STATS_TAG_WORD );
}

static inline int rocketnet_ack_stats_received_suffix_word( int offset )
{
    return ROCKETNET_ACK_RECEIVED_STATS_SUFFIX_WORD + offset * ROCKETNET_ACK_RECEIVED_STATS_WORDS_PER_AGGREGATE;
}

// A block summary holds one generation: the sequences [g * 32, g * 32 + 31],
// all of which live in the same physical block. Its tag is g + 1 (0 after a
// reset: nothing summarized). A summary counts every record of its
// generation written since the tag was set, so no retention clear is needed:
// a newer generation's first write retags the block, and an older one's is
// left out (that generation is never read whole again, since a later one has
// moved the base past its start).
// proofs/tla/RNReceivedBlocksLayout.tla Receive: the summary step: retag, point merge, or the duplicate's rebuild

static void rocketnet_ack_stats_received_summarize( struct rocketnet_ack_endpoint_t * endpoint,
                                                    uint64_t sequence, bool duplicate )
{
    const int slot = (int) ( sequence % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE );
    const int block = slot / ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;
    const int offset = slot % ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;
    const int word = rocketnet_ack_stats_received_block_word( block );
    const uint64_t tag = sequence / ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS + 1;
    const uint64_t held = rocketnet_ack_stats_received_tag( endpoint, block );

    rocketnet_ack_stats_received_visit( endpoint );

    if ( held > tag )
    {
        return;
    }

    const rocketnet_ack_stats_received_block_t record = rocketnet_ack_stats_received_record( &endpoint->received[slot], offset );

    if ( held < tag )
    {
        rocketnet_ack_stats_received_store( endpoint, word, record );
        rocketnet_ack_stats_received_set_u64( endpoint, word + ROCKETNET_ACK_RECEIVED_STATS_TAG_WORD, tag );
        return;
    }

    if ( duplicate )
    {
        // the replaced record's bytes and times leave: rebuild the block from
        // its records of this generation, in offset order

        rocketnet_ack_stats_received_block_t aggregate = rocketnet_ack_stats_received_empty();
        const uint64_t first = ( tag - 1 ) * ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;
        for ( int i = 0; i < ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS; ++i )
        {
            aggregate = rocketnet_ack_stats_received_merge( aggregate, rocketnet_ack_stats_received_present( endpoint, first + (uint64_t) i ) );
        }
        rocketnet_ack_stats_received_store( endpoint, word, aggregate );
        return;
    }

    // a new sequence of this generation joins at its offset: count, bytes and
    // extrema take it in any order; it becomes the first only below the
    // current first offset

    rocketnet_ack_stats_received_block_t summary = rocketnet_ack_stats_received_load( endpoint, word );
    if ( !summary.count )
    {
        summary = record;
    }
    else
    {
        summary.bytes += record.bytes;
        summary.count += 1;
        summary.low_time = rocketnet_ack_stats_received_min( summary.low_time, record.low_time );
        summary.high_time = rocketnet_ack_stats_received_max( summary.high_time, record.high_time );
        if ( offset < summary.first_offset )
        {
            summary.first_is_nan = record.first_is_nan;
            summary.first_offset = record.first_offset;
        }
    }
    rocketnet_ack_stats_received_store( endpoint, word, summary );
}

// generation g's summary when the block holds it, else empty (no record of g was written)

static rocketnet_ack_stats_received_block_t rocketnet_ack_stats_received_generation(
    struct rocketnet_ack_endpoint_t * endpoint, uint64_t generation )
{
    rocketnet_ack_stats_received_visit( endpoint );

    const int block = (int) ( generation % ROCKETNET_ACK_RECEIVED_STATS_BLOCKS );
    const uint64_t held = rocketnet_ack_stats_received_tag( endpoint, block );
    rocketnet_assert( held <= generation + 1 );
    if ( held != generation + 1 )
    {
        return rocketnet_ack_stats_received_empty();
    }

    return rocketnet_ack_stats_received_load( endpoint, rocketnet_ack_stats_received_block_word( block ) );
}

// The published cohort is the older half [base, top]. When it spans more than
// one generation it is three pieces, each in sequence order: the left piece
// [base, end of base's generation], read from suffix aggregates built over
// that generation; the middle, the whole generations strictly between; the
// right piece [start of top's generation, top], appended record by record as
// top moves. In steady traffic base and top move one sequence a receive: a
// receive reads one suffix aggregate and appends one record, top leaving its
// generation moves the finished right piece into the middle, and base
// leaving its generation rebuilds the suffixes and the middle (32 records and
// 31 summaries, once every 32 receives). A write inside the cached
// [base, top] rebuilds every piece.
// proofs/tla/RNReceivedBlocksLayout.tla Receive: the pieces: reuse with the right piece appended, or rebuild

static void rocketnet_ack_stats_received_refresh( struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    const uint64_t base = rocketnet_ack_stats_window_base(
        endpoint->highest_received_sequence, ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE );
    const uint64_t top = rocketnet_ack_stats_window_top(
        endpoint->highest_received_sequence, ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE );
    const uint64_t base_generation = base / ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;
    const uint64_t top_generation = top / ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;

    rocketnet_ack_stats_received_block_t aggregate = rocketnet_ack_stats_received_empty();

    if ( base_generation == top_generation )
    {
        // one generation: read it record by record, nothing cached

        for ( uint64_t s = base; s <= top; ++s )
        {
            aggregate = rocketnet_ack_stats_received_merge( aggregate, rocketnet_ack_stats_received_present( endpoint, s ) );
        }
        rocketnet_ack_stats_received_set_u64( endpoint, ROCKETNET_ACK_RECEIVED_STATS_CACHE_BASE_WORD, 0 );
    }
    else
    {
        // a write inside the cached [base, top] changed a piece: rebuild them all

        const uint64_t B = ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS;
        const uint64_t cache_base = rocketnet_ack_stats_received_u64( endpoint, ROCKETNET_ACK_RECEIVED_STATS_CACHE_BASE_WORD );
        const uint64_t cache_top = rocketnet_ack_stats_received_u64( endpoint, ROCKETNET_ACK_RECEIVED_STATS_CACHE_TOP_WORD );
        const bool valid = cache_base != 0 && sequence > cache_top;
        const uint64_t cached_base_generation = cache_base / B;
        const uint64_t cached_top_generation = cache_top / B;
        const bool same_base = valid && cached_base_generation == base_generation;
        const bool same_top = valid && cached_top_generation == top_generation;

        // the right piece: appended while top stays in its generation; when
        // top leaves it and base has not moved generation, the finished
        // generation and any whole ones top passed join the middle

        rocketnet_ack_stats_received_block_t middle = rocketnet_ack_stats_received_load( endpoint, ROCKETNET_ACK_RECEIVED_STATS_MIDDLE_WORD );
        rocketnet_ack_stats_received_block_t right = rocketnet_ack_stats_received_load( endpoint, ROCKETNET_ACK_RECEIVED_STATS_RIGHT_WORD );
        uint64_t next = cache_top + 1;
        if ( !same_top )
        {
            if ( same_base )
            {
                for ( ; next < ( cached_top_generation + 1 ) * B; ++next )
                {
                    right = rocketnet_ack_stats_received_merge( right, rocketnet_ack_stats_received_present( endpoint, next ) );
                }
                middle = rocketnet_ack_stats_received_merge( middle, right );
                for ( uint64_t generation = cached_top_generation + 1; generation < top_generation; ++generation )
                {
                    middle = rocketnet_ack_stats_received_merge( middle, rocketnet_ack_stats_received_generation( endpoint, generation ) );
                }
            }
            right = rocketnet_ack_stats_received_empty();
            next = top_generation * B;
        }
        for ( ; next <= top; ++next )
        {
            right = rocketnet_ack_stats_received_merge( right, rocketnet_ack_stats_received_present( endpoint, next ) );
        }

        // the left piece's suffixes and the middle: rebuilt when base changes
        // generation (the middle's first generation becomes the left piece)

        if ( !same_base )
        {
            const uint64_t left_first = base_generation * B;
            const int base_offset = (int) ( base % B );
            rocketnet_ack_stats_received_block_t suffix = rocketnet_ack_stats_received_empty();
            for ( int offset = (int) B - 1; offset >= base_offset; --offset )
            {
                suffix = rocketnet_ack_stats_received_merge(
                    rocketnet_ack_stats_received_present( endpoint, left_first + (uint64_t) offset ), suffix );
                rocketnet_ack_stats_received_store( endpoint, rocketnet_ack_stats_received_suffix_word( offset ), suffix );
            }

            middle = rocketnet_ack_stats_received_empty();
            for ( uint64_t generation = base_generation + 1; generation < top_generation; ++generation )
            {
                middle = rocketnet_ack_stats_received_merge( middle, rocketnet_ack_stats_received_generation( endpoint, generation ) );
            }
        }

        rocketnet_ack_stats_received_store( endpoint, ROCKETNET_ACK_RECEIVED_STATS_MIDDLE_WORD, middle );
        rocketnet_ack_stats_received_store( endpoint, ROCKETNET_ACK_RECEIVED_STATS_RIGHT_WORD, right );
        rocketnet_ack_stats_received_set_u64( endpoint, ROCKETNET_ACK_RECEIVED_STATS_CACHE_BASE_WORD, base );
        rocketnet_ack_stats_received_set_u64( endpoint, ROCKETNET_ACK_RECEIVED_STATS_CACHE_TOP_WORD, top );

        rocketnet_ack_stats_received_visit( endpoint );
        const rocketnet_ack_stats_received_block_t left = rocketnet_ack_stats_received_load(
            endpoint, rocketnet_ack_stats_received_suffix_word( (int) ( base % ROCKETNET_ACK_RECEIVED_STATS_BLOCK_SLOTS ) ) );
        aggregate = rocketnet_ack_stats_received_merge(
            rocketnet_ack_stats_received_merge( left, middle ), right );
    }

    endpoint->stats_received_count = aggregate.count;
    endpoint->stats_received_bytes = aggregate.bytes;

    if ( aggregate.count )
    {
#if ROCKETNET_FIXED_POINT
        endpoint->stats_received_low_time = aggregate.low_time;
        endpoint->stats_received_high_time = aggregate.high_time;
#else // #if ROCKETNET_FIXED_POINT
        endpoint->stats_received_low_time = aggregate.first_is_nan ? nan( "" ) : aggregate.low_time;
        endpoint->stats_received_high_time = aggregate.first_is_nan ? nan( "" ) : aggregate.high_time;
#endif // #if ROCKETNET_FIXED_POINT
    }
    else
    {
#if ROCKETNET_FIXED_POINT
        endpoint->stats_received_low_time = 0;
        endpoint->stats_received_high_time = 0;
#else // #if ROCKETNET_FIXED_POINT
        endpoint->stats_received_low_time = 0.0;
        endpoint->stats_received_high_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
    }
}

#if ROCKETNET_FIXED_POINT
static inline rocketnet_time_t rocketnet_ack_stats_rtt_node( const struct rocketnet_ack_endpoint_t * endpoint, int node )
#else // #if ROCKETNET_FIXED_POINT
static inline float rocketnet_ack_stats_rtt_node( const struct rocketnet_ack_endpoint_t * endpoint, int node )
#endif // #if ROCKETNET_FIXED_POINT
{
    if ( node < (int) endpoint->rtt_depth )
    {
        return endpoint->stats_rtt_min_tree[node];
    }

#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t sample = endpoint->rtt_history[node - (int) endpoint->rtt_depth];
    return sample > 0 && sample < ROCKETNET_ACK_RTT_NONE ? sample : ROCKETNET_ACK_RTT_NONE;
#else // #if ROCKETNET_FIXED_POINT
    const float sample = endpoint->rtt_history[node - (int) endpoint->rtt_depth];
    return sample > 0.0f && sample < ROCKETNET_ACK_RTT_NONE ? sample : ROCKETNET_ACK_RTT_NONE;
#endif // #if ROCKETNET_FIXED_POINT
}

// writes one rtt history entry and keeps the positive sum, count and the
// min tree with it

// proofs/tla/RNRttTreeLayout.tla Write: the leaf, then the walk from (index + size) >> 1 to the root, stopping where the minimum is unchanged
static void rocketnet_ack_stats_rtt_write( struct rocketnet_ack_endpoint_t * endpoint, int index, rn_rtt_sample_t sample )
{
    // In fixed mode at most 2048 samples below 2^52 raw sum to less than 2^63.
    const rn_rtt_sample_t old_sample = endpoint->rtt_history[index];
    if ( old_sample > 0 )
    {
#if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_sum -= ROCKETNET_TIME_RAW( old_sample );
#else // #if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_sum -= (double) old_sample;
#endif // #if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_count--;
    }

    endpoint->rtt_history[index] = sample;

    if ( sample > 0 )
    {
#if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_sum += ROCKETNET_TIME_RAW( sample );
#else // #if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_sum += (double) sample;
#endif // #if ROCKETNET_FIXED_POINT
        endpoint->stats_rtt_count++;
    }

    // a node whose minimum does not change leaves every ancestor unchanged

    for ( int node = ( index + (int) endpoint->rtt_depth ) >> 1; node >= 1; node >>= 1 )
    {
#if ROCKETNET_FIXED_POINT
        const rocketnet_time_t left = rocketnet_ack_stats_rtt_node( endpoint, 2 * node );
        const rocketnet_time_t right = rocketnet_ack_stats_rtt_node( endpoint, 2 * node + 1 );
        const rocketnet_time_t minimum = left < right ? left : right;
#else // #if ROCKETNET_FIXED_POINT
        const float left = rocketnet_ack_stats_rtt_node( endpoint, 2 * node );
        const float right = rocketnet_ack_stats_rtt_node( endpoint, 2 * node + 1 );
        const float minimum = left < right ? left : right;
#endif // #if ROCKETNET_FIXED_POINT
        if ( endpoint->stats_rtt_min_tree[node] == minimum )
        {
            break;
        }

        endpoint->stats_rtt_min_tree[node] = minimum;
    }
}

// publish the aggregates to the fields the transports read, with the
// reference's arithmetic. each event republishes only what it can change:
// a send the sent numbers, a receive the received rate, an ack block the
// rtt and the sent numbers.

static void rocketnet_ack_stats_publish_rtt( struct rocketnet_ack_endpoint_t * endpoint )
{
#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t root = endpoint->stats_rtt_min_tree[1];
    const rocketnet_time_t min_rtt = root < ROCKETNET_ACK_RTT_NONE ? root : 0;
#else // #if ROCKETNET_FIXED_POINT
    const float root = endpoint->stats_rtt_min_tree[1];
    const float min_rtt = root < ROCKETNET_ACK_RTT_NONE ? root : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    endpoint->rtt = min_rtt;
#if ROCKETNET_FIXED_POINT
    // the mean excess over the minimum, rounded down: the same integer the
    // recompute (rocketnet_ack_stats_history_compute) makes summing sample - min
    const int64_t count = (int64_t) endpoint->stats_rtt_count;
    endpoint->jitter = count > 0 ? ROCKETNET_TIME_FROM_RAW( ( endpoint->stats_rtt_sum - count * ROCKETNET_TIME_RAW( min_rtt ) ) / count ) : 0;
#else // #if ROCKETNET_FIXED_POINT
    endpoint->jitter = endpoint->stats_rtt_count > 0 ? (float) ( ( endpoint->stats_rtt_sum - (double) endpoint->stats_rtt_count * (double) min_rtt ) / (double) endpoint->stats_rtt_count ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
}

static void rocketnet_ack_stats_publish_sent( struct rocketnet_ack_endpoint_t * endpoint )
{
#if ROCKETNET_FIXED_POINT
    endpoint->packet_loss_q16 = rocketnet_fixed_ratio( (uint64_t) endpoint->stats_eligible_unacked * 100, endpoint->stats_eligible_count );
#else // #if ROCKETNET_FIXED_POINT
    endpoint->packet_loss = endpoint->stats_eligible_count > 0 ? ( (float) endpoint->stats_eligible_unacked ) / ( (float) endpoint->stats_eligible_count ) * 100.0f : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT

    const rocketnet_time_t sent_span = endpoint->stats_sent_high_time - endpoint->stats_sent_low_time;
#if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_sent_kbps_q16 = endpoint->stats_sent_count > 0 ? rocketnet_kbps_fixed( endpoint->stats_sent_bytes, sent_span ) : 0;
#else // #if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_sent_kbps = ( endpoint->stats_sent_count > 0 && sent_span > 0.0 ) ? (float) ( ( (double) endpoint->stats_sent_bytes ) / sent_span * 8.0 / 1000.0 ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT

    const rocketnet_time_t acked_span = endpoint->stats_acked_high_time - endpoint->stats_acked_low_time;
#if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_acked_kbps_q16 = endpoint->stats_acked_count > 0 ? rocketnet_kbps_fixed( endpoint->stats_acked_bytes, acked_span ) : 0;
#else // #if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_acked_kbps = ( endpoint->stats_acked_count > 0 && acked_span > 0.0 ) ? (float) ( ( (double) endpoint->stats_acked_bytes ) / acked_span * 8.0 / 1000.0 ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
}

static void rocketnet_ack_stats_publish_received( struct rocketnet_ack_endpoint_t * endpoint )
{
    const rocketnet_time_t received_span = endpoint->stats_received_high_time - endpoint->stats_received_low_time;
#if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_received_kbps_q16 = endpoint->stats_received_count > 0 ? rocketnet_kbps_fixed( endpoint->stats_received_bytes, received_span ) : 0;
#else // #if ROCKETNET_FIXED_POINT
    endpoint->bandwidth_received_kbps = ( endpoint->stats_received_count > 0 && received_span > 0.0 ) ? (float) ( ( (double) endpoint->stats_received_bytes ) / received_span * 8.0 / 1000.0 ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
}

void rocketnet_ack_endpoint_accept( struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    rocketnet_assert( sequence != 0 );
    // No earlier block could have reported this late arrival. Reopen the
    // suffix even if an old carrier is acknowledged after this point.
    if ( sequence <= endpoint->confirmed )
    {
        endpoint->confirmed = sequence - 1;
    }
    if ( sequence <= endpoint->checkpoint )
    {
        endpoint->checkpoint = sequence - 1;
    }
}

// proofs/tla/RNSentHistory.tla Send
// proofs/tla/SessionAcks.tla StartPayload: writes the one sequence's record with its packet id and sets its held and unacked bits
// proofs/tla/RNServerStats.tla Send: takes the sent sequence (past the high-water mark, or a refused stale one)
// proofs/tla/RNServerStats.tla Write: the slide already retired the overwritten record; write the ring slot and add it.
// The abstract Rem is redundant after that slide, not another code-side retirement.

enum rocketnet_ack_sent_result_t rocketnet_ack_endpoint_record_sent_classified( struct rocketnet_ack_endpoint_t * endpoint,
                                                                                uint64_t sequence, int wire_bytes,
                                                                                uint64_t packet_id, int has_packet_id,
                                                                                rocketnet_time_t time, int block_bytes,
                                                                                bool standalone, uint64_t complete_through )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( sequence != 0 );

#if ROCKETNET_FIXED_POINT
    if ( !sequence )
#else // #if ROCKETNET_FIXED_POINT
    if ( !sequence || !isfinite( time ) )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return ROCKETNET_ACK_SENT_REFUSED_STALE;
    }

    rocketnet_platform_spin_lock_u64( &endpoint->sent_lock );

    struct rocketnet_sent_packet_record_t * record = &endpoint->sent[sequence % endpoint->sent_depth];

    // Count each sealed session packet, even if its history slot is stale.
    endpoint->ack_block_bytes_sent += (uint64_t) block_bytes;
    endpoint->standalone_acks_sent += standalone ? 1 : 0;

    // an unwritten slot is the empty record: sequence 0, nothing to evict

    const bool written = rocketnet_ack_bit( endpoint->sent_written, sequence % endpoint->sent_depth );
    if ( ( written && record->sequence >= sequence ) ||
         ( endpoint->highest_sequence >= endpoint->sent_depth &&
           sequence <= endpoint->highest_sequence - endpoint->sent_depth ) )
    {
        rocketnet_platform_spin_unlock_u64( &endpoint->sent_lock );
        return ROCKETNET_ACK_SENT_REFUSED_STALE;
    }

    // the record this write replaces: empty or acknowledged is a clean
    // write; unacknowledged is an eviction, and the receiver having
    // acknowledged a sequence ROCKETNET_LOSS_PACKET_THRESHOLD above it is
    // what makes the eviction a known path loss (RFC 9002 6.1.1) rather than
    // an unknown fate. largest_acked_sequence is written by the update
    // thread alone, which never overlaps the fill phase.

    enum rocketnet_ack_sent_result_t result = ROCKETNET_ACK_SENT_RECORDED;

    if ( written && record->sequence && !record->acked )
    {
        result = record->sequence + ROCKETNET_LOSS_PACKET_THRESHOLD <= endpoint->largest_acked_sequence
                     ? ROCKETNET_ACK_SENT_EVICTED_LOST
                     : ROCKETNET_ACK_SENT_EVICTED_UNKNOWN;
    }

    // the stats window moves before the replaced record is overwritten:
    // that record lies below the new window, so it has already left it

    rocketnet_ack_stats_sent_advance( endpoint, sequence > endpoint->highest_sequence ? sequence : endpoint->highest_sequence );

    record->sequence = sequence;
    record->packet_id = packet_id;
    record->send_time = time;
    record->wire_bytes = (uint32_t) wire_bytes;
    record->acked = 0;
    record->has_packet_id = (uint8_t) ( has_packet_id != 0 );
    record->was_keep_alive = 0;
    record->complete_ack = complete_through != 0;
    // Any later complete block also covers this prefix. So losing the
    // first carrier cannot stall progress, and a truncated one cannot
    // confirm packets for which it had no room.
    if ( complete_through > endpoint->confirmed && !endpoint->checkpoint )
    {
        endpoint->checkpoint = complete_through;
        endpoint->checkpoint_sequence = sequence;
    }

    // RNSentHistory Send writes the record; the shadow bitmaps mark the slot
    // held and unacknowledged so the walk (ReceiveAck) can skip everything
    // else. The write is under sent_lock with the record, so the update
    // thread's reconcile and walk never see a half-published slot.

    uint32_t slot = (uint32_t) ( sequence % endpoint->sent_depth );
    rocketnet_ack_set_bit( endpoint->sent_written, slot );

    endpoint->sent_held[slot >> 6] |= 1ull << ( slot & 63 );
    endpoint->sent_unacked[slot >> 6] |= 1ull << ( slot & 63 );

    // a new unacknowledged slot: the last applied block, applied again,
    // could now ack it, so it is no longer known to be a no-op
    endpoint->block_memo.valid = 0;

    // fill-phase threads record concurrently under distinct sequences, so
    // the high-water fold is a compare-exchange max: whatever the
    // interleaving, the mark ends at the largest recorded sequence

    rocketnet_platform_atomic_max_u64( &endpoint->highest_sequence, sequence );

    if ( sequence >= rocketnet_ack_stats_window_base( endpoint->highest_sequence, endpoint->sent_depth ) &&
         sequence <= rocketnet_ack_stats_window_top( endpoint->highest_sequence, endpoint->sent_depth ) )
    {
        rocketnet_ack_stats_sent_add( endpoint, sequence, sequence <= rocketnet_ack_stats_eligible_top( endpoint, endpoint->highest_sequence ) );
    }

    rocketnet_ack_stats_publish_sent( endpoint );

    rocketnet_platform_spin_unlock_u64( &endpoint->sent_lock );

    return result;
}

// proofs/tla/RNSentHistory.tla Send

bool rocketnet_ack_endpoint_record_sent( struct rocketnet_ack_endpoint_t * endpoint,
                                         uint64_t sequence, int wire_bytes,
                                         uint64_t packet_id, int has_packet_id,
                                         rocketnet_time_t time )
{
    return rocketnet_ack_endpoint_record_sent_classified( endpoint, sequence, wire_bytes, packet_id, has_packet_id,
                                                          time ) == ROCKETNET_ACK_SENT_RECORDED;
}

// proofs/tla/RNSentHistory.tla Send

void rocketnet_ack_count_sent_result( enum rocketnet_ack_sent_result_t result, uint64_t * lost_counter, uint64_t * overflow_counter )
{
    rocketnet_assert( lost_counter );
    rocketnet_assert( overflow_counter );

    switch ( result )
    {
        case ROCKETNET_ACK_SENT_RECORDED:
            break;
        case ROCKETNET_ACK_SENT_EVICTED_LOST:
            rocketnet_platform_atomic_add_u64( lost_counter, 1 );
            break;
        case ROCKETNET_ACK_SENT_EVICTED_UNKNOWN:
        case ROCKETNET_ACK_SENT_REFUSED_STALE:
            rocketnet_platform_atomic_add_u64( overflow_counter, 1 );
            break;
    }
}

void rocketnet_ack_endpoint_mark_keep_alive( struct rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( sequence != 0 );

    // serialize the compare and tag with aliased record publication

    rocketnet_platform_spin_lock_u64( &endpoint->sent_lock );

    auto * record = &endpoint->sent[sequence % endpoint->sent_depth];
    if ( rocketnet_ack_bit( endpoint->sent_written, sequence % endpoint->sent_depth ) && record->sequence == sequence )
    {
        record->was_keep_alive = 1;
    }

    rocketnet_platform_spin_unlock_u64( &endpoint->sent_lock );
}

// proofs/tla/RNServerStats.tla Send: takes any received sequence the remote end chose
// proofs/tla/RNServerStats.tla Write: writes the exact-tagged ring slot and merges it into its generation's summary
// proofs/tla/RNServerStats.tla Slide: the older half moves with the high-water mark; the cached pieces follow it
// proofs/tla/RNReceivedBlocksLayout.tla Receive: the refusal, the write, the summary step and the older-half pieces

void rocketnet_ack_endpoint_record_received( struct rocketnet_ack_endpoint_t * endpoint,
                                             uint64_t sequence, int wire_bytes, rocketnet_time_t time )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( sequence != 0 );
#if ROCKETNET_DEV
    endpoint->stats_received_operations = 0;
#endif // #if ROCKETNET_DEV

    // refused: a sequence at least one received ring behind the high-water
    // mark. Replay admits sequences that far back (its window is wider than
    // this ring), but such a sequence is below the stats window base, so it
    // is never counted, and its slot holds a newer sequence of [base,
    // highest] that the write would erase (proofs/tla/RNServerStats.tla Write,
    // invariant RetainedIsNewest)

    if ( endpoint->highest_received_sequence >= endpoint->received_depth &&
         sequence <= endpoint->highest_received_sequence - endpoint->received_depth )
    {
        return;
    }

    const uint64_t slot = sequence % endpoint->received_depth;
    struct rocketnet_received_packet_record_t * record = &endpoint->received[slot];
    const bool duplicate = rocketnet_ack_bit( endpoint->received_written, slot ) && record->sequence == sequence;

    rocketnet_ack_set_bit( endpoint->received_written, slot );

    record->sequence = sequence;
    record->receive_time = time;
    record->wire_bytes = (uint32_t) wire_bytes;

    if ( sequence > endpoint->highest_received_sequence )
    {
        endpoint->highest_received_sequence = sequence;
    }

    if ( endpoint->received_depth == RN_SPARSE_HISTORY )
    {
        // The general running summaries occupy more words than the entire
        // sparse ring. Scan only the older half, at most 32 samples.
        const uint64_t first = rocketnet_ack_stats_window_base( endpoint->highest_received_sequence, RN_SPARSE_HISTORY );
        const uint64_t last = rocketnet_ack_stats_window_top( endpoint->highest_received_sequence, RN_SPARSE_HISTORY );
        endpoint->stats_received_bytes = 0;
        endpoint->stats_received_count = 0;
        endpoint->stats_received_low_time = endpoint->stats_received_high_time = 0;
        for ( uint64_t seq = first; seq <= last; ++seq )
        {
            const unsigned index = seq % RN_SPARSE_HISTORY;
            const auto & sample = endpoint->received[index];
            if ( !rocketnet_ack_bit( endpoint->received_written, index ) || sample.sequence != seq )
            {
                continue;
            }
            if ( !endpoint->stats_received_count || sample.receive_time < endpoint->stats_received_low_time )
            {
                endpoint->stats_received_low_time = sample.receive_time;
            }
            if ( !endpoint->stats_received_count || sample.receive_time > endpoint->stats_received_high_time )
            {
                endpoint->stats_received_high_time = sample.receive_time;
            }
            endpoint->stats_received_bytes += sample.wire_bytes;
            ++endpoint->stats_received_count;
        }
        rocketnet_ack_stats_publish_received( endpoint );
        return;
    }

    rocketnet_ack_stats_received_summarize( endpoint, sequence, duplicate );

    rocketnet_ack_stats_received_refresh( endpoint, sequence );

    rocketnet_ack_stats_publish_received( endpoint );
}

// Bitmap helpers over the sent ring: slot = sequence % N maps to word
// slot/64, bit slot%64. The sent ring is a multiple of 64 (static_assert in
// rocketnet_ack.h), so a window of at most N slots is a contiguous run of
// words, possibly wrapping at the ring boundary.

// the portable popcount: a branch-free bit sum that needs no instruction
// set extension, used where the compiler offers no popcount builtin and the
// target is not x64 (MSVC for ARM64 has no __popcnt64)

static inline int rn_popcount64_sum( uint64_t v )
{
    v = v - ( ( v >> 1 ) & 0x5555555555555555ull );
    v = ( v & 0x3333333333333333ull ) + ( ( v >> 2 ) & 0x3333333333333333ull );
    v = ( v + ( v >> 4 ) ) & 0x0f0f0f0f0f0f0f0full;
    return (int) ( ( v * 0x0101010101010101ull ) >> 56 );
}

int rocketnet_ack_popcount64_portable( uint64_t v )
{
    return rn_popcount64_sum( v );
}

// gcc and clang inline __builtin_popcountll on arm64 (cnt) and on x86 when
// the target has POPCNT (__POPCNT__); an x86 build without it would call
// libgcc's __popcountdi2 per word, so it takes the inline portable sum.
// MSVC on x64 has __popcnt64; MSVC on ARM64 takes the portable sum.

static inline int rn_popcount64( uint64_t v )
{
#if ( defined( __GNUC__ ) || defined( __clang__ ) ) && ( defined( __x86_64__ ) || defined( __i386__ ) ) && !defined( __POPCNT__ )
    return rn_popcount64_sum( v );
#elif defined( __GNUC__ ) || defined( __clang__ )
    return __builtin_popcountll( v );
#elif defined( _MSC_VER ) && defined( _M_X64 )
    return (int) __popcnt64( v );
#else
    return rn_popcount64_sum( v );
#endif // #if ( defined( __GNUC__ ) || defined( __clang__ ) ) && ( defined( __x86_64__ ) || defined( __i386__ ) ) && !defined( __POPCNT__ )
}

// popcount of one bitmap over the linear slot range [a,b] (a<=b), masking the
// partial end words

static inline int rn_bitmap_range_popcount( const uint64_t * bitmap, uint32_t a, uint32_t b )
{
    uint32_t w_hi = b >> 6;
    uint32_t w_lo = a >> 6;
    int count = 0;

    for ( uint32_t w = w_lo;; w++ )
    {
        uint64_t word = bitmap[w];

        if ( w == w_lo )
        {
            word &= ~0ull << ( a & 63 );
        }

        if ( w == w_hi )
        {
            uint32_t hi_bit = b & 63;
            word &= hi_bit == 63 ? ~0ull : ( ( 1ull << ( hi_bit + 1 ) ) - 1 );
        }

        count += rn_popcount64( word );

        if ( w == w_hi )
        {
            break;
        }
    }

    return count;
}

// invoke op(sequence) for every set bit of one bitmap in the linear slot range
// [a,b] (a<=b), newest slot first, word by word with clz. sequence at slot a is
// seq_at_a, so sequence = seq_at_a + (slot - a).

template <typename Fn>
static void rn_bitmap_walk_bits_desc( const uint64_t * bitmap, uint32_t a, uint32_t b,
                                      uint64_t seq_at_a, Fn && op )
{
    uint32_t w_hi = b >> 6;
    uint32_t w_lo = a >> 6;

    for ( uint32_t w = w_hi;; w-- )
    {
        uint64_t word = bitmap[w];

        if ( w == w_lo )
        {
            word &= ~0ull << ( a & 63 );
        }

        if ( w == w_hi )
        {
            uint32_t hi_bit = b & 63;
            word &= hi_bit == 63 ? ~0ull : ( ( 1ull << ( hi_bit + 1 ) ) - 1 );
        }

        while ( word )
        {
            int bit = 63 - rocketnet_platform_clz64( word );
            word &= ~( 1ull << bit );

            uint64_t seq = seq_at_a + ( w * 64 + (uint32_t) bit ) - a;
            op( seq );
        }

        if ( w == w_lo )
        {
            break;
        }
    }
}

// read hints for the records of the unacknowledged slots in [a, b] (a <= b)
// and their rtt history entries: for each nonzero masked word, the lines
// from its lowest to its highest set slot, at most
// ROCKETNET_ACK_PREFETCH_LINES lines in all. No effect on any value.

#define ROCKETNET_ACK_PREFETCH_LINES 32

static inline void rn_ack_prefetch_unacked( const struct rocketnet_ack_endpoint_t * endpoint, uint32_t a, uint32_t b )
{
    int lines = 0;
    for ( uint32_t w = a >> 6; w <= ( b >> 6 ) && lines < ROCKETNET_ACK_PREFETCH_LINES; w++ )
    {
        uint64_t word = endpoint->sent_unacked[w];
        if ( w == ( a >> 6 ) )
        {
            word &= ~0ull << ( a & 63 );
        }

        if ( w == ( b >> 6 ) && ( b & 63 ) != 63 )
        {
            word &= ( 1ull << ( ( b & 63 ) + 1 ) ) - 1;
        }

        if ( !word )
        {
            continue;
        }

        const uint32_t first = w * 64 + (uint32_t) rocketnet_ack_ctz64( word );
        const uint32_t last = w * 64 + 63 - (uint32_t) rocketnet_platform_clz64( word );
        // two records a cache line: every second record from the first, then
        // the last, names each line the run [first, last] lies on
        static_assert( sizeof( endpoint->sent[0] ) == 32, "the read-ahead steps two sent records a cache line" );
        for ( uint32_t s = first; s < last && lines < ROCKETNET_ACK_PREFETCH_LINES; s += 2 )
        {
            rocketnet_ack_stats_prefetch( &endpoint->sent[s] );
            lines++;
        }
        if ( lines < ROCKETNET_ACK_PREFETCH_LINES )
        {
            rocketnet_ack_stats_prefetch( &endpoint->sent[last] );
            lines++;
        }

        rocketnet_ack_stats_prefetch( &endpoint->rtt_history[first % endpoint->rtt_depth] );
        rocketnet_ack_stats_prefetch( &endpoint->rtt_history[last % endpoint->rtt_depth] );
    }
}

// marks one described run of received sequences [low, high], clamped to the
// retained window, and appends newly acknowledged packet ids to the batch
// (proofs/tla/SessionAcks.tla, RecvAck: SurfacedOnce, SurfacedOnlyIfOpened,
// AckedMeansSurfaced, BurnedNeverNamed)
// proofs/tla/RNSentHistory.tla ReceiveAck
// proofs/tla/RNServerStats.tla Ack: marks each held, unacknowledged record acked and moves it to the acked aggregates

// proofs/tla/RNAckWalkLayout.tla VisitsExact: the window clamp, the slot split at the ring end, the masked popcount and the descending walk
static int rocketnet_ack_apply_run( struct rocketnet_ack_endpoint_t * endpoint,
                                    uint64_t low, uint64_t high, rocketnet_time_t time,
                                    uint64_t * acked_packet_ids, int acked_capacity, int * acked_count,
                                    uint64_t * unknown_sequence_counter,
                                    uint64_t * batch_full_counter )
{
    // sequences named above everything this end has sent were never sent:
    // counted arithmetically, never visited

    if ( high > endpoint->highest_sequence )
    {
        uint64_t above_low = low > endpoint->highest_sequence + 1 ? low : endpoint->highest_sequence + 1;
        *unknown_sequence_counter += high - above_low + 1;

        if ( low > endpoint->highest_sequence )
        {
            return 0;
        }

        high = endpoint->highest_sequence;
    }

    // everything below the retained window is silently ignored without being visited

    uint64_t window_low = 1;

    if ( endpoint->highest_sequence >= endpoint->sent_depth )
    {
        window_low = endpoint->highest_sequence - endpoint->sent_depth + 1;
    }

    if ( high < window_low )
    {
        return 0;
    }
    if ( low < window_low )
    {
        low = window_low;
    }

    int newly_acked = 0;

    // RNSentHistory ReceiveAck marks exactly the named records that are held
    // and unacknowledged; SessionAcks RecvAck carries the batch deferral
    // (SurfacedOnce, AckedMeansSurfaced, BurnedNeverNamed,
    // OpenedSurfacesOrLaps). The held count over the named slots yields the
    // unknown count arithmetically (the named-but-never-sent sequences); only
    // the unacknowledged slots are visited.

    uint64_t window_len = high - low + 1;
    uint32_t slot_low = (uint32_t) ( low % endpoint->sent_depth );
    uint32_t slot_high = (uint32_t) ( high % endpoint->sent_depth );

    int held;

    if ( slot_high >= slot_low )
    {
        held = rn_bitmap_range_popcount( endpoint->sent_held, slot_low, slot_high );
    }
    else
    {
        held = rn_bitmap_range_popcount( endpoint->sent_held, slot_low, endpoint->sent_depth - 1 ) + rn_bitmap_range_popcount( endpoint->sent_held, 0, slot_high );
    }

    *unknown_sequence_counter += window_len - (uint64_t) held;

    // the stats window and its loss-eligible top, read once: the walk never
    // moves highest_sequence (only a recorded send does)

    const uint64_t stats_base = rocketnet_ack_stats_window_base( endpoint->highest_sequence, endpoint->sent_depth );
    const uint64_t stats_top = rocketnet_ack_stats_window_top( endpoint->highest_sequence, endpoint->sent_depth );
    const uint64_t eligible_top = rocketnet_ack_stats_eligible_top( endpoint, endpoint->highest_sequence );

    auto visit = [&]( uint64_t sequence )
    {
#if ROCKETNET_DEV
        g_ack_visit_count++;
#endif // #if ROCKETNET_DEV
        struct rocketnet_sent_packet_record_t * record = &endpoint->sent[sequence % endpoint->sent_depth];

        // a set bit names a held, unacknowledged record; a mismatch is a
        // reconcile failure, asserted in debug builds and never counted here
        // (the held count already told the unknown count)

        if ( record->sequence != sequence )
        {
            rocketnet_assert( record->sequence == sequence );
            return;
        }

        // Production batches hold all retained records. With a smaller
        // batch, leave the record unacknowledged so a later block naming
        // it can surface its id after the batch drains.

        if ( record->has_packet_id && *acked_count >= acked_capacity )
        {
            ( *batch_full_counter )++;
        }
        else
        {
            record->acked = 1;
            if ( record->complete_ack && endpoint->checkpoint && sequence >= endpoint->checkpoint_sequence )
            {
                endpoint->confirmed = endpoint->checkpoint;
                endpoint->checkpoint = 0;
            }
            if ( sequence >= stats_base && sequence <= stats_top )
            {
                rocketnet_ack_stats_sent_add_acked( endpoint, sequence, record );
                if ( sequence <= eligible_top )
                {
                    endpoint->stats_eligible_unacked--;
                }
            }
            newly_acked++;

            uint32_t s = (uint32_t) ( sequence % endpoint->sent_depth );
            endpoint->sent_unacked[s >> 6] &= ~( 1ull << ( s & 63 ) );

            // the loss rule's evidence: the highest sequence the receiver has
            // acknowledged. update thread only, per the threading comment on
            // the endpoint.

            if ( sequence > endpoint->largest_acked_sequence )
            {
                endpoint->largest_acked_sequence = sequence;
            }

            // the claim _Keep-alive generation_ turns on: this client says it
            // received a keep-alive, so it says it holds its client index.
            // unverifiable here, and by design

            if ( record->was_keep_alive )
            {
                endpoint->keep_alive_acked = 1;
            }

            // the first block that acknowledges a sequence yields one rtt
            // sample: the elapsed time between sending it and receiving the
            // block. An elapsed time at or past ROCKETNET_ACK_RTT_NONE
            // (a legal jump of the update clock) is no sample, as the
#if ROCKETNET_FIXED_POINT
            // minimum already has it, and it keeps the history's sum in range

            const rocketnet_time_t sample = time - record->send_time;
            if ( sample >= 0 && sample < ROCKETNET_ACK_RTT_NONE )
            {
                rocketnet_ack_stats_rtt_write( endpoint, (int) ( sequence % endpoint->rtt_depth ), sample );
                endpoint->has_rtt_sample = 1;
            }
#else // #if ROCKETNET_FIXED_POINT

            // minimum already has it: summed, it made the jitter infinite,
            // then NaN, and past float's range its conversion is undefined

            const double sample_ms = ( time - record->send_time ) * 1000.0;
            if ( sample_ms >= 0.0 && sample_ms < (double) ROCKETNET_ACK_RTT_NONE )
            {
                rocketnet_ack_stats_rtt_write( endpoint, (int) ( sequence % endpoint->rtt_depth ), (float) sample_ms );
                endpoint->has_rtt_sample = 1;
            }
#endif // #if ROCKETNET_FIXED_POINT

            if ( record->has_packet_id )
            {
                acked_packet_ids[( *acked_count )++] = record->packet_id;
            }
        }
    };

    // the records the walk will visit were written by the filling threads,
    // so their lines are cold here: fetch them, and their rtt history
    // entries, before the walk reads them one at a time. A hint only.

    if ( slot_high >= slot_low )
    {
        rn_ack_prefetch_unacked( endpoint, slot_low, slot_high );
    }
    else
    {
        rn_ack_prefetch_unacked( endpoint, slot_low, endpoint->sent_depth - 1 );
        rn_ack_prefetch_unacked( endpoint, 0, slot_high );
    }

    // visit the set bits (the base order: highest sequence first), word by word with clz, splitting the slot range where it wraps at the ring

    if ( slot_high >= slot_low )
    {
        rn_bitmap_walk_bits_desc( endpoint->sent_unacked, slot_low, slot_high, low, visit );
    }
    else
    {
        rn_bitmap_walk_bits_desc( endpoint->sent_unacked, 0, slot_high, high - slot_high, visit );
        rn_bitmap_walk_bits_desc( endpoint->sent_unacked, slot_low, endpoint->sent_depth - 1, low, visit );
    }

    return newly_acked;
}

static void rn_ack_reconcile( struct rocketnet_ack_endpoint_t * endpoint )
{
    // Reconcile the shadow bitmaps to the ring (update thread only; update
    // and the fill phase never overlap). Every sequence at or above the window
    // low whose record does not hold that exact sequence -- a burned or
    // refused sequence, or a slot recycled below the window -- clears its
    // slot's bits. One check per sent sequence, amortized across blocks, so
    // the bitmaps stay equal to the ring (BitsMatchRing).

    if ( endpoint->sent_bits_checked >= endpoint->highest_sequence )
    {
        return;
    }

    {
        uint64_t reconcile_low = 1;

        if ( endpoint->highest_sequence >= endpoint->sent_depth )
        {
            reconcile_low = endpoint->highest_sequence - endpoint->sent_depth + 1;
        }

        uint64_t x = endpoint->sent_bits_checked + 1;
        if ( x < reconcile_low )
        {
            x = reconcile_low;
        }

        for ( ;; )
        {
            struct rocketnet_sent_packet_record_t * record = &endpoint->sent[x % endpoint->sent_depth];
            if ( !rocketnet_ack_bit( endpoint->sent_written, x % endpoint->sent_depth ) || record->sequence != x )
            {
                uint32_t slot = (uint32_t) ( x % endpoint->sent_depth );
                endpoint->sent_held[slot >> 6] &= ~( 1ull << ( slot & 63 ) );
                endpoint->sent_unacked[slot >> 6] &= ~( 1ull << ( slot & 63 ) );
            }
            if ( x == endpoint->highest_sequence )
            {
                break;
            }
            x++;
        }

        endpoint->sent_bits_checked = endpoint->highest_sequence;
    }
}

// the block's runs, highest first, then the published aggregates

static int rn_ack_apply_block( struct rocketnet_ack_endpoint_t * endpoint,
                               const struct rocketnet_ack_block_t * block,
                               rocketnet_time_t time,
                               uint64_t * acked_packet_ids, int acked_capacity, int * acked_count,
                               uint64_t * unknown_sequence_counter,
                               uint64_t * batch_full_counter )
{
    int newly_acked = 0;

    // the first range: a received run ending at largest inclusive. validity already proved every subtraction here safe.

    uint64_t high = block->largest;
    uint64_t low = high - block->first_range_length + 1;

    newly_acked += rocketnet_ack_apply_run( endpoint, low, high, time,
                                            acked_packet_ids, acked_capacity, acked_count,
                                            unknown_sequence_counter, batch_full_counter );

    for ( int i = 0; i < block->num_ranges; i++ )
    {
        high = low - 1 - block->range_gap[i];
        low = high - block->range_length[i] + 1;

        newly_acked += rocketnet_ack_apply_run( endpoint, low, high, time,
                                                acked_packet_ids, acked_capacity, acked_count,
                                                unknown_sequence_counter, batch_full_counter );
    }

    if ( newly_acked )
    {
        rocketnet_ack_stats_publish_rtt( endpoint );
        rocketnet_ack_stats_publish_sent( endpoint );
    }

    return newly_acked;
}

int rocketnet_ack_endpoint_process_block_full( struct rocketnet_ack_endpoint_t * endpoint,
                                               const struct rocketnet_ack_block_t * block,
                                               rocketnet_time_t time,
                                               uint64_t * acked_packet_ids, int acked_capacity, int * acked_count,
                                               uint64_t * unknown_sequence_counter,
                                               uint64_t * batch_full_counter )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( block );
    rocketnet_assert( acked_packet_ids );
    rocketnet_assert( acked_count );
    rocketnet_assert( unknown_sequence_counter );
    rocketnet_assert( batch_full_counter );

    if ( block->largest == 0 )
    {
        return 0;
    }

    rn_ack_reconcile( endpoint );

    return rn_ack_apply_block( endpoint, block, time, acked_packet_ids, acked_capacity, acked_count,
                               unknown_sequence_counter, batch_full_counter );
}

static bool rn_ack_block_memo_matches( const struct rocketnet_ack_endpoint_t * endpoint, const struct rocketnet_ack_block_t * block )
{
    const struct rocketnet_ack_block_memo_t * memo = &endpoint->block_memo;

    if ( !memo->valid || memo->highest_sequence != endpoint->highest_sequence || memo->largest != block->largest ||
         memo->first_range_length != block->first_range_length || (int) memo->num_ranges != block->num_ranges )
    {
        return false;
    }

    for ( int i = 0; i < block->num_ranges; i++ )
    {
        if ( memo->range_gap[i] != block->range_gap[i] || memo->range_length[i] != block->range_length[i] )
        {
            return false;
        }
    }

    return true;
}

// proofs/tla/SessionAcks.tla RecvAck, and RecvAckRepeat for a block equal to
// the memo. Why the repeat is exact: the full apply that set the memo
// deferred nothing, so it cleared the unacknowledged bit of every slot its
// runs name (a set bit whose record does not hold the sequence is a reconcile
// failure, asserted, and stays set under either path). Since then nothing was
// sent: only record_sent sets a bit or moves highest_sequence, and it clears
// the memo; the reconcile ran again above and, highest_sequence unchanged,
// changed nothing. So the same block applied again visits no record, acks
// nothing, publishes nothing, and its unknown count -- arithmetic over the
// runs, highest_sequence and sent_held, all unchanged -- is the memo's.

int rocketnet_ack_endpoint_process_block( struct rocketnet_ack_endpoint_t * endpoint,
                                          const struct rocketnet_ack_block_t * block,
                                          rocketnet_time_t time,
                                          uint64_t * acked_packet_ids, int acked_capacity, int * acked_count,
                                          uint64_t * unknown_sequence_counter,
                                          uint64_t * batch_full_counter )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( block );
    rocketnet_assert( acked_packet_ids );
    rocketnet_assert( acked_count );
    rocketnet_assert( unknown_sequence_counter );
    rocketnet_assert( batch_full_counter );

    if ( block->largest == 0 )
    {
        return 0;
    }

    rn_ack_reconcile( endpoint );

    if ( rn_ack_block_memo_matches( endpoint, block ) )
    {
        *unknown_sequence_counter += endpoint->block_memo.unknown;
        return 0;
    }

    const uint64_t unknown_before = *unknown_sequence_counter;
    const uint64_t batch_full_before = *batch_full_counter;

    const int newly_acked = rn_ack_apply_block( endpoint, block, time, acked_packet_ids, acked_capacity, acked_count,
                                                unknown_sequence_counter, batch_full_counter );

    struct rocketnet_ack_block_memo_t * memo = &endpoint->block_memo;
    memo->valid = 0;
    if ( *batch_full_counter == batch_full_before && block->num_ranges >= 0 && block->num_ranges <= ROCKETNET_ACK_BLOCK_MEMO_RANGES )
    {
        memo->largest = block->largest;
        memo->highest_sequence = endpoint->highest_sequence;
        memo->unknown = *unknown_sequence_counter - unknown_before;
        memo->first_range_length = block->first_range_length;
        memo->num_ranges = (uint8_t) block->num_ranges;
        for ( int i = 0; i < block->num_ranges; i++ )
        {
            memo->range_gap[i] = block->range_gap[i];
            memo->range_length[i] = block->range_length[i];
        }
        memo->valid = 1;
    }

    return newly_acked;
}

// The reference recompute: the endpoint and a standalone history use the same
// calculations, which the running aggregates must equal at every step.
// Typed array views keep their native strides and require no scratch copy.
// sent_written and received_written guard both kinds of ring: an
// unwritten record is empty without reading its cold bytes. A fully initialized
// standalone history may omit the masks.
template <typename SentRecord, typename ReceivedRecord>
static void rocketnet_ack_compute_stats( uint64_t highest_sent, uint64_t highest_received, uint32_t sent_depth, uint32_t received_depth, uint32_t rtt_depth,
#if ROCKETNET_FIXED_POINT
                                         const rocketnet_time_t * rtt_history, const SentRecord * sent,
#else // #if ROCKETNET_FIXED_POINT
                                         const float * rtt_history, const SentRecord * sent,
#endif // #if ROCKETNET_FIXED_POINT
                                         const ReceivedRecord * received,
                                         const uint64_t * sent_written, const uint64_t * received_written,
#if ROCKETNET_FIXED_POINT
                                         rocketnet_time_t * out_rtt, rocketnet_time_t * out_jitter, rocketnet_fixed_t * out_packet_loss,
                                         rocketnet_fixed_t * out_sent_kbps, rocketnet_fixed_t * out_received_kbps, rocketnet_fixed_t * out_acked_kbps
#else // #if ROCKETNET_FIXED_POINT
                                         float * out_rtt, float * out_jitter, float * out_packet_loss,
                                         float * out_sent_kbps, float * out_received_kbps, float * out_acked_kbps
#endif // #if ROCKETNET_FIXED_POINT
#if ROCKETNET_DEV
                                         ,
                                         const rocketnet_ack_stats_validity_t * validity = NULL
#endif // #if ROCKETNET_DEV
)
{
    // rtt: the minimum over the history of first-ack samples. a sample of
    // exactly zero -- possible only on a held or loopback clock -- is
    // excluded from the minimum, the reference's rule, so the
    // published number stays a real round trip.

    rn_rtt_sample_t min_rtt = 0;
    {
#if ROCKETNET_FIXED_POINT
        rocketnet_time_t best = ROCKETNET_ACK_RTT_NONE;
#else // #if ROCKETNET_FIXED_POINT
        float best = 1e9f;
#endif // #if ROCKETNET_FIXED_POINT

        for ( uint32_t i = 0; i < rtt_depth; i++ )
        {
#if ROCKETNET_DEV
            if ( validity && !validity->rtt.test( (int) i ) )
            {
                continue;
            }
#endif // #if ROCKETNET_DEV
#if ROCKETNET_FIXED_POINT
            const rocketnet_time_t sample = rtt_history[i];
            if ( sample > 0 && sample < best )
#else // #if ROCKETNET_FIXED_POINT
            const float sample = rtt_history[i];
            if ( sample > 0.0f && sample < best )
#endif // #if ROCKETNET_FIXED_POINT
            {
                best = sample;
            }
        }

#if ROCKETNET_FIXED_POINT
        if ( best < ROCKETNET_ACK_RTT_NONE )
#else // #if ROCKETNET_FIXED_POINT
        if ( best < 1e9f )
#endif // #if ROCKETNET_FIXED_POINT
        {
            min_rtt = best;
        }

        *out_rtt = min_rtt;
    }

    // jitter: use the same positive samples as the minimum. A zero-time
    // ACK is not a positive RTT and must not contribute negative deviation.

    {
#if ROCKETNET_FIXED_POINT
        int64_t sum = 0;                    // exact: see rocketnet_ack_stats_rtt_write
        int64_t count = 0;
#else // #if ROCKETNET_FIXED_POINT
        float sum = 0.0f;
        int count = 0;
#endif // #if ROCKETNET_FIXED_POINT

        for ( uint32_t i = 0; i < rtt_depth; i++ )
        {
#if ROCKETNET_DEV
            if ( validity && !validity->rtt.test( (int) i ) )
            {
                continue;
            }
#endif // #if ROCKETNET_DEV
#if ROCKETNET_FIXED_POINT
            const rocketnet_time_t sample = rtt_history[i];
            if ( sample > 0 )
            {
                sum += ROCKETNET_TIME_RAW( sample - min_rtt );
                count++;
            }
#else // #if ROCKETNET_FIXED_POINT
            const float sample = rtt_history[i];
            if ( sample > 0.0f )
            {
                sum += sample - min_rtt;
                count++;
            }
#endif // #if ROCKETNET_FIXED_POINT
        }

#if ROCKETNET_FIXED_POINT
        *out_jitter = count > 0 ? ROCKETNET_TIME_FROM_RAW( sum / count ) : 0;     // rounded down, as the running form
#else // #if ROCKETNET_FIXED_POINT
        *out_jitter = count > 0 ? sum / (float) count : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    }

    // packet loss and the sent/acked bandwidth, over the older half of the
    // sent window -- the newer half's acks are still in flight, so counting
    // it would report loss that is only latency

    {
        uint64_t base = 1;

        if ( highest_sent >= sent_depth )
        {
            base = highest_sent - sent_depth + 1;
        }

        int num_sent = 0;
        int num_dropped = 0;
        uint64_t bytes_sent = 0;
        uint64_t bytes_acked = 0;
#if ROCKETNET_FIXED_POINT
        rocketnet_time_t sent_start = 0, sent_finish = 0;
        rocketnet_time_t acked_start = 0, acked_finish = 0;
#else // #if ROCKETNET_FIXED_POINT
        double sent_start = 0.0, sent_finish = 0.0;
        double acked_start = 0.0, acked_finish = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
        int have_sent_time = 0, have_acked_time = 0;

        for ( uint32_t i = 0; i < sent_depth / 2; i++ )
        {
            uint64_t sequence = base + (uint64_t) i;
            if ( sequence > highest_sent )
            {
                break;
            }

            const SentRecord * record = &sent[sequence % sent_depth];
#if ROCKETNET_DEV
            if ( validity && !validity->sent.test( (int) ( sequence % sent_depth ) ) )
            {
                continue;
            }
#endif // #if ROCKETNET_DEV
            if ( sent_written && !rocketnet_ack_bit( sent_written, sequence % sent_depth ) )
            {
                continue;
            }
            if ( record->sequence != sequence )
            {
                continue;
            }

            // A partial ring must exclude the newest half-window too.
            // Sequence holes are not sends; only held records enter loss.

            const bool loss_eligible = highest_sent > sent_depth / 2 &&
                                       sequence <= highest_sent - sent_depth / 2;
            if ( loss_eligible )
            {
                num_sent++;
            }

            bytes_sent += record->wire_bytes;

            if ( !have_sent_time )
            {
                sent_start = record->send_time;
                sent_finish = record->send_time;
                have_sent_time = 1;
            }
            else
            {
                if ( record->send_time < sent_start )
                {
                    sent_start = record->send_time;
                }
                if ( record->send_time > sent_finish )
                {
                    sent_finish = record->send_time;
                }
            }

            if ( record->acked )
            {
                bytes_acked += record->wire_bytes;

                if ( !have_acked_time )
                {
                    acked_start = record->send_time;
                    acked_finish = record->send_time;
                    have_acked_time = 1;
                }
                else
                {
                    if ( record->send_time < acked_start )
                    {
                        acked_start = record->send_time;
                    }
                    if ( record->send_time > acked_finish )
                    {
                        acked_finish = record->send_time;
                    }
                }
            }
            else
            {
                if ( loss_eligible )
                {
                    num_dropped++;
                }
            }
        }

#if ROCKETNET_FIXED_POINT
        *out_packet_loss = rocketnet_fixed_ratio( (uint64_t) num_dropped * 100, (uint64_t) num_sent );

        *out_sent_kbps = have_sent_time ? rocketnet_kbps_fixed( bytes_sent, sent_finish - sent_start ) : 0;

        *out_acked_kbps = have_acked_time ? rocketnet_kbps_fixed( bytes_acked, acked_finish - acked_start ) : 0;
#else // #if ROCKETNET_FIXED_POINT
        *out_packet_loss = num_sent > 0 ? ( (float) num_dropped ) / ( (float) num_sent ) * 100.0f : 0.0f;

        *out_sent_kbps = ( have_sent_time && sent_finish > sent_start ) ? (float) ( ( (double) bytes_sent ) / ( sent_finish - sent_start ) * 8.0 / 1000.0 ) : 0.0f;

        *out_acked_kbps = ( have_acked_time && acked_finish > acked_start ) ? (float) ( ( (double) bytes_acked ) / ( acked_finish - acked_start ) * 8.0 / 1000.0 ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    }

    // received bandwidth, over the older half of the received window

    {
        uint64_t base = 1;

        if ( highest_received >= received_depth )
        {
            base = highest_received - received_depth + 1;
        }

        uint64_t bytes_received = 0;
#if ROCKETNET_FIXED_POINT
        rocketnet_time_t start = 0, finish = 0;
#else // #if ROCKETNET_FIXED_POINT
        double start = 0.0, finish = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
        int have_time = 0;

        for ( uint32_t i = 0; i < received_depth / 2; i++ )
        {
            uint64_t sequence = base + (uint64_t) i;
            if ( sequence > highest_received )
            {
                break;
            }

            const ReceivedRecord * record = &received[sequence % received_depth];
#if ROCKETNET_DEV
            if ( validity && !validity->received.test( (int) ( sequence % received_depth ) ) )
            {
                continue;
            }
#endif // #if ROCKETNET_DEV
            if ( received_written && !rocketnet_ack_bit( received_written, sequence % received_depth ) )
            {
                continue;
            }
            if ( record->sequence != sequence )
            {
                continue;
            }

            bytes_received += record->wire_bytes;

            if ( !have_time )
            {
                start = record->receive_time;
                finish = record->receive_time;
                have_time = 1;
            }
            else
            {
                if ( record->receive_time < start )
                {
                    start = record->receive_time;
                }
                if ( record->receive_time > finish )
                {
                    finish = record->receive_time;
                }
            }
        }

#if ROCKETNET_FIXED_POINT
        *out_received_kbps = have_time ? rocketnet_kbps_fixed( bytes_received, finish - start ) : 0;
#else // #if ROCKETNET_FIXED_POINT
        *out_received_kbps = ( have_time && finish > start ) ? (float) ( ( (double) bytes_received ) / ( finish - start ) * 8.0 / 1000.0 ) : 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    }
}

#if ROCKETNET_DEV

void rocketnet_ack_stats_history_compute( const rocketnet_ack_stats_history_t * history,
                                          rocketnet_ack_stats_result_t * result,
                                          const uint64_t * sent_written, const uint64_t * received_written,
                                          const rocketnet_ack_stats_validity_t * validity )
{
    rocketnet_assert( history && result );
    rocketnet_ack_compute_stats( history->highest_sent, history->highest_received, ROCKETNET_SENT_PACKET_BUFFER_SIZE, ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE, ROCKETNET_RTT_HISTORY_SIZE,
                                 history->rtt_history, history->sent, history->received, sent_written, received_written,
#if ROCKETNET_FIXED_POINT
                                 &result->rtt, &result->jitter, &result->packet_loss_q16,
                                 &result->sent_kbps_q16, &result->received_kbps_q16, &result->acked_kbps_q16, validity );
#else // #if ROCKETNET_FIXED_POINT
                                 &result->rtt, &result->jitter, &result->packet_loss,
                                 &result->sent_kbps, &result->received_kbps, &result->acked_kbps, validity );
#endif // #if ROCKETNET_FIXED_POINT
}

#endif // #if ROCKETNET_DEV

void rocketnet_ack_endpoint_update_stats( struct rocketnet_ack_endpoint_t * endpoint )
{
    rocketnet_assert( endpoint );
    rocketnet_ack_compute_stats( endpoint->highest_sequence, endpoint->highest_received_sequence, endpoint->sent_depth, endpoint->received_depth, endpoint->rtt_depth,
                                 endpoint->rtt_history, endpoint->sent, endpoint->received,
                                 endpoint->sent_written, endpoint->received_written,
#if ROCKETNET_FIXED_POINT
                                 &endpoint->rtt, &endpoint->jitter, &endpoint->packet_loss_q16,
                                 &endpoint->bandwidth_sent_kbps_q16, &endpoint->bandwidth_received_kbps_q16, &endpoint->bandwidth_acked_kbps_q16 );
#else // #if ROCKETNET_FIXED_POINT
                                 &endpoint->rtt, &endpoint->jitter, &endpoint->packet_loss,
                                 &endpoint->bandwidth_sent_kbps, &endpoint->bandwidth_received_kbps, &endpoint->bandwidth_acked_kbps );
#endif // #if ROCKETNET_FIXED_POINT
}

// -----------------------------------------
//                    the server's acks
// -----------------------------------------

static size_t rn_history_bytes( bool sparse )
{
    return sparse ? sizeof( rn_sparse_history_t ) : sizeof( rn_full_history_t );
}

static void rn_reset_server_ack( rocketnet_server_acks_t * acks, int index )
{
    const bool sparse = acks->depth == RN_SPARSE_HISTORY;
    auto * storage = reinterpret_cast<uint8_t *>( acks->endpoints + acks->max_clients );
    if ( acks->maintenance_after )
    {
        acks->maintenance_after[index] = 0;
    }
    rocketnet_ack_endpoint_reset( &acks->endpoints[index], storage + (size_t) index * rn_history_bytes( sparse ), sparse );
}

uint64_t rocketnet_server_acks_allocation_bytes( int clients, bool sparse )
{
    if ( clients < 1 || clients > INT_MAX / rn_sent_depth( sparse ) )
    {
        return 0;
    }

    const uint64_t n = (uint64_t) clients;
    return rocketnet_memory_allocations( { sizeof( rocketnet_server_acks_t ),
                                           n * (uint64_t) rn_sent_depth( sparse ) * sizeof( int ), n * (uint64_t) rn_sent_depth( sparse ) * sizeof( uint64_t ),
                                           n * ( sizeof( rocketnet_ack_endpoint_t ) + rn_history_bytes( sparse ) + ( sparse ? sizeof( rocketnet_time_t ) : 0 ) ) } );
}

struct rocketnet_server_acks_t * rocketnet_server_acks_create( void * context, int max_clients, bool sparse )
{
    rocketnet_assert( max_clients > 0 );

    if ( max_clients < 1 || max_clients > INT_MAX / rn_sent_depth( sparse ) )
    {
        return NULL;
    }

    struct rocketnet_server_acks_t * acks = (struct rocketnet_server_acks_t *) rocketnet_malloc( context, sizeof( struct rocketnet_server_acks_t ) );
    if ( !acks )
    {
        return NULL;
    }

#if ROCKETNET_FIXED_POINT
    acks = new ( acks ) rocketnet_server_acks_t();     // every field zero (value-initialized, as when the update time was a double)
#else // #if ROCKETNET_FIXED_POINT
    acks = new ( acks ) rocketnet_server_acks_t();     // every field zero (the struct holds the update's time, a double: no memset)
#endif // #if ROCKETNET_FIXED_POINT

    acks->context = context;
    acks->max_clients = max_clients;

    // one delayed ACK may acknowledge every retained record. Capacity follows retained state, not an assumed number of sends per update.

    acks->depth = rn_sent_depth( sparse );
    acks->acked_capacity = acks->depth * max_clients;

    acks->acked_client_index = (int *) rocketnet_malloc( context, (size_t) acks->acked_capacity * sizeof( int ) );
    acks->acked_packet_ids = (uint64_t *) rocketnet_malloc( context, (size_t) acks->acked_capacity * sizeof( uint64_t ) );
    acks->endpoints = (struct rocketnet_ack_endpoint_t *) rocketnet_malloc( context, (size_t) max_clients * ( sizeof( rocketnet_ack_endpoint_t ) + rn_history_bytes( sparse ) + ( sparse ? sizeof( rocketnet_time_t ) : 0 ) ) );

    if ( !acks->acked_client_index || !acks->acked_packet_ids || !acks->endpoints )
    {
        rocketnet_server_acks_destroy( acks );
        return NULL;
    }

    if ( sparse )
    {
        static_assert( sizeof( rn_sparse_history_t ) % alignof( rocketnet_time_t ) == 0,
                       "compact histories must preserve the alignment of the maintenance times" );
        auto * histories = reinterpret_cast<uint8_t *>( acks->endpoints + max_clients );
        acks->maintenance_after = new ( histories + size_t( max_clients ) * rn_history_bytes( true ) ) rocketnet_time_t[size_t( max_clients )];
    }
    for ( int i = 0; i < max_clients; i++ )
    {
        rn_reset_server_ack( acks, i );
    }

    return acks;
}

// one client's part of the deferred apply. claim is the only field two
// threads ever touch: open sets it, and exactly one exchange takes it.

struct alignas( 64 ) rocketnet_server_ack_client_t
{
    std::atomic<uint32_t> claim;
    int head;                                   // the first queued entry not yet applied, -1 for none
    int tail;
    int ids;                                    // ids in the client's segment since the last gather
    int gathered;                               // 1 once the gather has taken this client's counters
    uint32_t padding_0;                         // the counters start on an 8-byte boundary, explicit
    uint64_t unknown_sequence;
    uint64_t batch_full;
    uint8_t padding_1[64 - sizeof( std::atomic<uint32_t> ) - 5 * sizeof( int ) - 2 * sizeof( uint64_t )];   // the rest of the cache line, explicit
};

static_assert( sizeof( rocketnet_server_ack_client_t ) == 64, "one client's part of the deferred apply is one cache line with no implicit padding" );

// a block carries at most this many ranges on average per received packet
// before the queue applies and gathers early (exact either way)
#define ROCKETNET_SERVER_ACK_PENDING_RANGES_PER_BLOCK 8

static int rocketnet_server_acks_pending_capacity( int clients, bool sparse )
{
    if ( sparse )
    {
        return 2 * rocketnet_server_send_batch_packets( clients > 4096 ? 4096 : clients );
    }
    return rocketnet_server_receive_packets_per_update( clients );
}

uint64_t rocketnet_server_acks_defer_allocation_bytes( int clients, bool sparse )
{
    if ( clients < 1 || clients > INT_MAX / rn_sent_depth( sparse ) )
    {
        return 0;
    }

    const uint64_t n = (uint64_t) clients;
    const uint64_t pending = (uint64_t) rocketnet_server_acks_pending_capacity( clients, sparse );
    return rocketnet_memory_allocations( { pending * sizeof( rocketnet_server_ack_pending_t ),
                                           pending * ROCKETNET_SERVER_ACK_PENDING_RANGES_PER_BLOCK * 2 * sizeof( uint16_t ),
                                           n * sizeof( rocketnet_server_ack_client_t ),
                                           n * (uint64_t) rn_sent_depth( sparse ) * sizeof( uint64_t ) } );
}

static void rocketnet_server_acks_free_deferral( struct rocketnet_server_acks_t * acks )
{
    if ( acks->pending )
    {
        rocketnet_free( acks->context, acks->pending );
        acks->pending = NULL;
    }
    if ( acks->ranges )
    {
        rocketnet_free( acks->context, acks->ranges );
        acks->ranges = NULL;
    }
    if ( acks->clients )
    {
        for ( int i = 0; i < acks->max_clients; i++ )
        {
            acks->clients[i].~rocketnet_server_ack_client_t();
        }
        rocketnet_free( acks->context, acks->clients );
        acks->clients = NULL;
    }
    if ( acks->segments )
    {
        rocketnet_free( acks->context, acks->segments );
        acks->segments = NULL;
    }
    acks->deferred = 0;
}

bool rocketnet_server_acks_defer( struct rocketnet_server_acks_t * acks )
{
    rocketnet_assert( acks );
    rocketnet_assert( !acks->deferred );
    rocketnet_assert( acks->phase == ROCKETNET_SERVER_ACKS_CLOSED );

    const int pending = rocketnet_server_acks_pending_capacity( acks->max_clients, acks->depth == RN_SPARSE_HISTORY );
    acks->pending_capacity = pending;
    acks->ranges_capacity = pending * ROCKETNET_SERVER_ACK_PENDING_RANGES_PER_BLOCK;
    rocketnet_assert( acks->ranges_capacity >= ROCKETNET_ACK_BLOCK_MAX_RANGES );   // one block's ranges always fit an empty store (RNAckApplyPhase MaxRanges <= RangesCap)
    acks->pending = (struct rocketnet_server_ack_pending_t *) rocketnet_malloc( acks->context, (size_t) pending * sizeof( struct rocketnet_server_ack_pending_t ) );
    acks->ranges = (uint16_t *) rocketnet_malloc( acks->context, (size_t) acks->ranges_capacity * 2 * sizeof( uint16_t ) );
    void * clients = rocketnet_malloc( acks->context, (size_t) acks->max_clients * sizeof( struct rocketnet_server_ack_client_t ) );
    acks->segments = (uint64_t *) rocketnet_malloc( acks->context, (size_t) acks->max_clients * (size_t) acks->depth * sizeof( uint64_t ) );

    if ( clients )
    {
        struct rocketnet_server_ack_client_t * client = (struct rocketnet_server_ack_client_t *) clients;
        for ( int i = 0; i < acks->max_clients; i++ )
        {
            new ( &client[i] ) rocketnet_server_ack_client_t();
            client[i].claim.store( 0, std::memory_order_relaxed );
            client[i].head = -1;
            client[i].tail = -1;
            client[i].ids = 0;
            client[i].gathered = 0;
            client[i].unknown_sequence = 0;
            client[i].batch_full = 0;
        }
        acks->clients = client;
    }

    if ( !acks->pending || !acks->ranges || !acks->clients || !acks->segments )
    {
        rocketnet_server_acks_free_deferral( acks );
        return false;
    }

    acks->num_pending = 0;
    acks->num_ranges = 0;
    acks->deferred = 1;
    return true;
}

// the inline apply: the block into the shared batch, each new entry tagged
// with its client and connection, as the receive loop always did

static void rocketnet_server_acks_apply_inline( struct rocketnet_server_acks_t * acks, int client_index,
                                                const struct rocketnet_ack_block_t * block, rocketnet_time_t time,
                                                uint64_t connection_id, uint64_t * acked_connection_ids,
                                                uint64_t * unknown_sequence_counter, uint64_t * batch_full_counter )
{
    const int before = acks->num_acked;
    rocketnet_ack_endpoint_process_block( &acks->endpoints[client_index], block, time,
                                          acks->acked_packet_ids, acks->acked_capacity, &acks->num_acked,
                                          unknown_sequence_counter, batch_full_counter );

    // P9b: each acked id is tagged with the connection it was received
    // for, beside its client index, as it is appended

    for ( int i = before; i < acks->num_acked; i++ )
    {
        acks->acked_client_index[i] = client_index;
        if ( acked_connection_ids )
        {
            acked_connection_ids[i] = connection_id;
        }
    }
}

// one client's queued blocks, in arrival order, into its own segment and
// counters: the only work that runs on a job thread

static int rocketnet_server_acks_apply_queued( struct rocketnet_server_acks_t * acks, int client_index )
{
    struct rocketnet_server_ack_client_t * client = &acks->clients[client_index];
    struct rocketnet_ack_endpoint_t * endpoint = &acks->endpoints[client_index];
    uint64_t * segment = acks->segments + (size_t) client_index * (size_t) acks->depth;

    int applied = 0;
    struct rocketnet_ack_block_t block = {};            // whole once: the ranges past an entry's count are never garbage
    for ( int e = client->head; e >= 0; e = acks->pending[e].next )
    {
        struct rocketnet_server_ack_pending_t * entry = &acks->pending[e];
        rocketnet_assert( entry->client_index == client_index );
        block.largest = entry->largest;
        block.first_range_length = entry->first_range_length;
        block.num_ranges = entry->num_ranges;
        const uint16_t * ranges = acks->ranges + (size_t) 2 * (size_t) entry->range_offset;
        for ( int r = 0; r < entry->num_ranges; r++ )
        {
            const size_t k = (size_t) 2 * (size_t) r;
            block.range_gap[r] = ranges[k];
            block.range_length[r] = ranges[k + 1];
        }

        const int before = client->ids;
        rocketnet_ack_endpoint_process_block( endpoint, &block, acks->pending_time,
                                              segment, acks->depth, &client->ids,
                                              &client->unknown_sequence, &client->batch_full );
        entry->ids_offset = before;
        entry->ids_count = client->ids - before;
        applied++;
    }

    client->head = -1;
    client->tail = -1;
    return applied;
}

// main: every queued client applied, then the ids gathered into the batch in
// arrival order, the counters added, the queue emptied

static void rocketnet_server_acks_gather( struct rocketnet_server_acks_t * acks, uint64_t * acked_connection_ids,
                                          uint64_t * unknown_sequence_counter, uint64_t * batch_full_counter )
{
    for ( int e = 0; e < acks->num_pending; e++ )
    {
        const int c = acks->pending[e].client_index;
        struct rocketnet_server_ack_client_t * client = &acks->clients[c];
        if ( client->head >= 0 )
        {
            client->claim.store( 0, std::memory_order_relaxed );
            (void) rocketnet_server_acks_apply_queued( acks, c );
        }
    }

    for ( int e = 0; e < acks->num_pending; e++ )
    {
        const struct rocketnet_server_ack_pending_t * entry = &acks->pending[e];
        const int c = entry->client_index;
        struct rocketnet_server_ack_client_t * client = &acks->clients[c];

        if ( !client->gathered )
        {
            client->gathered = 1;
            *unknown_sequence_counter += client->unknown_sequence;
            *batch_full_counter += client->batch_full;
            client->unknown_sequence = 0;
            client->batch_full = 0;
        }

        int count = entry->ids_count;
        if ( count > acks->acked_capacity - acks->num_acked )
        {
            // the batch holds every retained record of every client, and one
            // client surfaces each retained record at most once between two
            // sends, so this never happens; counted as a deferral if it does
            rocketnet_assert( 0 && "the acked batch holds every client's retained records" );
            *batch_full_counter += (uint64_t) ( count - ( acks->acked_capacity - acks->num_acked ) );
            count = acks->acked_capacity - acks->num_acked;
        }

        const uint64_t * ids = acks->segments + (size_t) c * (size_t) acks->depth + (size_t) entry->ids_offset;
        for ( int i = 0; i < count; i++ )
        {
            const int k = acks->num_acked + i;
            acks->acked_packet_ids[k] = ids[i];
            acks->acked_client_index[k] = c;
            if ( acked_connection_ids )
            {
                acked_connection_ids[k] = entry->connection_id;
            }
        }
        acks->num_acked += count;
    }

    for ( int e = 0; e < acks->num_pending; e++ )
    {
        struct rocketnet_server_ack_client_t * client = &acks->clients[acks->pending[e].client_index];
        client->gathered = 0;
        client->ids = 0;
    }

    acks->num_pending = 0;
    acks->num_ranges = 0;
}

void rocketnet_server_acks_begin_receive( struct rocketnet_server_acks_t * acks, rocketnet_time_t time )
{
    rocketnet_assert( acks );
    rocketnet_assert( acks->phase == ROCKETNET_SERVER_ACKS_CLOSED );
    rocketnet_assert( acks->num_pending == 0 );

    // proofs/tla/RNAckApplyPhase.tla BeginReceive: the batch empties, and
    // from here blocks queue
    acks->num_acked = 0;
    acks->pending_time = time;
    if ( acks->deferred )
    {
        acks->phase = ROCKETNET_SERVER_ACKS_RECEIVING;
    }
}

void rocketnet_server_acks_receive_block( struct rocketnet_server_acks_t * acks, int client_index,
                                          const struct rocketnet_ack_block_t * block, rocketnet_time_t time,
                                          uint64_t connection_id, uint64_t * acked_connection_ids,
                                          uint64_t * unknown_sequence_counter, uint64_t * batch_full_counter )
{
    rocketnet_assert( acks );
    rocketnet_assert( block );
    rocketnet_assert( client_index >= 0 && client_index < acks->max_clients );

    if ( !acks->deferred || acks->phase != ROCKETNET_SERVER_ACKS_RECEIVING )
    {
        rocketnet_server_acks_apply_inline( acks, client_index, block, time, connection_id, acked_connection_ids,
                                            unknown_sequence_counter, batch_full_counter );
        return;
    }

    rocketnet_assert( time == acks->pending_time );

    // the empty block acks nothing and counts nothing (process_block's own
    // first test): nothing to queue

    if ( block->largest == 0 )
    {
        return;
    }

    // proofs/tla/RNAckApplyPhase.tla Receive: the block goes to the queue's
    // end and onto its client's chain; one that does not fit the queue or
    // the range store has everything queued applied and gathered first
    if ( acks->num_pending == acks->pending_capacity || block->num_ranges > acks->ranges_capacity - acks->num_ranges )
    {
        rocketnet_server_acks_gather( acks, acked_connection_ids, unknown_sequence_counter, batch_full_counter );
    }

    rocketnet_assert( block->num_ranges >= 0 && block->num_ranges <= acks->ranges_capacity );

    const int e = acks->num_pending++;
    struct rocketnet_server_ack_pending_t * entry = &acks->pending[e];
    entry->largest = block->largest;
    entry->connection_id = connection_id;
    entry->first_range_length = block->first_range_length;
    entry->num_ranges = block->num_ranges;
    entry->range_offset = acks->num_ranges;
    entry->client_index = client_index;
    entry->next = -1;
    entry->ids_offset = 0;
    entry->ids_count = 0;

    uint16_t * ranges = acks->ranges + (size_t) 2 * (size_t) acks->num_ranges;
    for ( int r = 0; r < block->num_ranges; r++ )
    {
        const size_t k = (size_t) 2 * (size_t) r;
        ranges[k] = block->range_gap[r];
        ranges[k + 1] = block->range_length[r];
    }
    acks->num_ranges += block->num_ranges;

    struct rocketnet_server_ack_client_t * client = &acks->clients[client_index];
    if ( client->head < 0 )
    {
        client->head = e;
    }
    else
    {
        acks->pending[client->tail].next = e;
    }
    client->tail = e;
}

void rocketnet_server_acks_settle( struct rocketnet_server_acks_t * acks, int client_index )
{
    rocketnet_assert( acks );

    if ( !acks->deferred || client_index < 0 || client_index >= acks->max_clients || acks->clients[client_index].head < 0 )
    {
        return;
    }

    // proofs/tla/RNAckApplyPhase.tla Settle: only main settles, and never
    // while the clients are open to the jobs: a settle then is refused in
    // every build, the blocks left queued and claimed for the client's job
    if ( acks->phase != ROCKETNET_SERVER_ACKS_RECEIVING )
    {
        rocketnet_assert( false && "ack settle while the clients are open to the jobs" );
        return;
    }

    (void) rocketnet_server_acks_apply_queued( acks, client_index );
}

void rocketnet_server_acks_open( struct rocketnet_server_acks_t * acks )
{
    rocketnet_assert( acks );

    if ( !acks->deferred )
    {
        return;
    }

    rocketnet_assert( acks->phase == ROCKETNET_SERVER_ACKS_RECEIVING );

    // proofs/tla/RNAckApplyPhase.tla Open: every client with blocks queued
    // gets its claim set
    for ( int e = 0; e < acks->num_pending; e++ )
    {
        struct rocketnet_server_ack_client_t * client = &acks->clients[acks->pending[e].client_index];
        if ( client->head >= 0 )
        {
            client->claim.store( 1, std::memory_order_relaxed );
        }
    }

    acks->phase = ROCKETNET_SERVER_ACKS_OPEN;
}

int rocketnet_server_acks_apply_client( struct rocketnet_server_acks_t * acks, int client_index )
{
    rocketnet_assert( acks );

    if ( !acks->deferred || client_index < 0 || client_index >= acks->max_clients )
    {
        return 0;
    }

    // proofs/tla/RNAckApplyPhase.tla Take: one exchange, one taker. A call
    // that finds the claim clear does nothing: TakeRefused while open
    // (nothing queued for the client, or taken already), TakeOutside in any
    // other phase (no claim stands outside the open phase)
#if defined( ROCKETNET_ACK_APPLY_PLANT )
    // the trace check's plant (tests/tla_trace_ack_apply.cpp): the claim is
    // read and left set, so the client can be taken again
    if ( acks->clients[client_index].claim.load( std::memory_order_acquire ) == 0 )
    {
        return 0;
    }
#else  // #if defined( ROCKETNET_ACK_APPLY_PLANT )
    if ( acks->clients[client_index].claim.exchange( 0, std::memory_order_acquire ) == 0 )
    {
        return 0;
    }
#endif // #if defined( ROCKETNET_ACK_APPLY_PLANT )

    return rocketnet_server_acks_apply_queued( acks, client_index );
}

void rocketnet_server_acks_close( struct rocketnet_server_acks_t * acks, uint64_t * acked_connection_ids,
                                  uint64_t * unknown_sequence_counter, uint64_t * batch_full_counter )
{
    rocketnet_assert( acks );

    if ( !acks->deferred )
    {
        return;
    }

    rocketnet_assert( acks->phase == ROCKETNET_SERVER_ACKS_OPEN || acks->phase == ROCKETNET_SERVER_ACKS_RECEIVING );

    // proofs/tla/RNAckApplyPhase.tla Close: every client still claimed is
    // applied here, then the batch is gathered in arrival order
    rocketnet_server_acks_gather( acks, acked_connection_ids, unknown_sequence_counter, batch_full_counter );
    acks->phase = ROCKETNET_SERVER_ACKS_CLOSED;
}

#if ROCKETNET_DEV
// The trace check's seam (tests/tla_trace_ack_apply.cpp): one client's part
// of the deferred apply, read by value. Main thread, with no taker running.
void rocketnet_server_acks_client_for_test( const struct rocketnet_server_acks_t * acks, int client_index, int * head, int * tail, int * claim, int * ids )
{
    rocketnet_assert( acks && acks->deferred && client_index >= 0 && client_index < acks->max_clients );
    const struct rocketnet_server_ack_client_t * client = &acks->clients[client_index];
    *head = client->head;
    *tail = client->tail;
    *claim = (int) client->claim.load( std::memory_order_relaxed );
    *ids = client->ids;
}

// The trace check's seam: lowers the deferred apply's queue to pending
// entries and its range store to ranges ranges, so a walk fills them. It
// never raises either, keeps one whole block's ranges, and runs only while
// nothing is queued. False, with nothing changed, otherwise.
bool rocketnet_server_acks_lower_capacity_for_test( struct rocketnet_server_acks_t * acks, int pending, int ranges )
{
    rocketnet_assert( acks );
    if ( !acks->deferred || acks->phase != ROCKETNET_SERVER_ACKS_CLOSED || acks->num_pending != 0 || acks->num_ranges != 0 ||
         pending < 1 || pending > acks->pending_capacity || ranges < ROCKETNET_ACK_BLOCK_MAX_RANGES || ranges > acks->ranges_capacity )
    {
        return false;
    }
    acks->pending_capacity = pending;
    acks->ranges_capacity = ranges;
    return true;
}
#endif // #if ROCKETNET_DEV

void rocketnet_server_acks_destroy( struct rocketnet_server_acks_t * acks )
{
    rocketnet_assert( acks );

    if ( acks->acked_client_index )
    {
        rocketnet_free( acks->context, acks->acked_client_index );
    }
    if ( acks->acked_packet_ids )
    {
        rocketnet_free( acks->context, acks->acked_packet_ids );
    }
    if ( acks->endpoints )
    {
        rocketnet_free( acks->context, acks->endpoints );
    }

    rocketnet_server_acks_free_deferral( acks );

    rocketnet_free( acks->context, acks );
}

void rocketnet_server_acks_reset_slot( struct rocketnet_server_acks_t * acks, int client_index )
{
    rocketnet_assert( acks );
    rocketnet_assert( client_index >= 0 && client_index < acks->max_clients );
    // a slot's queued blocks are settled before it resets (rocketnet_server_connection_reset)
    rocketnet_assert( !acks->deferred || acks->clients[client_index].head < 0 );
    rn_reset_server_ack( acks, client_index );
}
