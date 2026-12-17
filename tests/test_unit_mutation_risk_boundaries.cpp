/* RocketNet. Copyright 2026 Más Bandwidth LLC. AGPL-3.0-or-later or MBSL-1.0. See LICENSE and MBSL.md. */

// Boundary tests for the risk survivors of the 2026-10-24 mutation audit
// (docs/audits/2026-10-24-mutation-testing.md, findings 1, 3, 4 and 5). Each
// case pins the exact boundary a surviving mutant blurred. No real time,
// sockets, network or threads: every time is passed as an argument.

#include "test_unit_registry.h"
#include "unit_arena.h"
#include "red_zones.h"

#include "rocketnet_ack.h"
#include "rocketnet_allocator.h"
#include "rocketnet_counters.h"
#include "rocketnet_internal.h"
#include "rocketnet_message.h"
#include "rocketnet_window_ack.h"
#include "rocketnet_window_send.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define check rocketnet_unit_check

// ----------------------------------------------------------------
// Finding 1: loss threshold, exact boundary (rocketnet_ack.cpp)
// ----------------------------------------------------------------

static rocketnet_ack_endpoint_t * risk_ack_endpoint()
{
    auto * endpoint = (rocketnet_ack_endpoint_t *) rocketnet_malloc( NULL, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    check( endpoint );
    memset( (void *) endpoint, 0, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    memset( endpoint->sent_written, 0xFF, sizeof( rn_full_history_t::written ) );
    memset( endpoint->received_written, 0xFF, sizeof( rn_full_history_t::received_written ) );
    return endpoint;
}

static void risk_ack_record( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence, double time )
{
    check( rocketnet_ack_endpoint_record_sent_classified( endpoint, sequence, 100, 0, 0, time ) != ROCKETNET_ACK_SENT_REFUSED_STALE );
}

static void risk_ack_largest( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence, double time )
{
    rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = sequence;
    block.first_range_length = 1;
    uint64_t ids[1], unknown = 0, full = 0;
    int count = 0;
    rocketnet_ack_endpoint_process_block( endpoint, &block, time, ids, 1, &count, &unknown, &full );
    check( unknown == 0 && full == 0 );
    check( endpoint->largest_acked_sequence == sequence );
}

// A record exactly ROCKETNET_LOSS_PACKET_THRESHOLD below the largest acked
// is EVICTED_LOST; one closer is EVICTED_UNKNOWN.
static void test_ack_loss_threshold_exact_boundary()
{
    const uint64_t base = 100;
    for ( int delta = ROCKETNET_LOSS_PACKET_THRESHOLD - 1; delta <= ROCKETNET_LOSS_PACKET_THRESHOLD; delta++ )
    {
        auto * endpoint = risk_ack_endpoint();
        risk_ack_record( endpoint, base, 1000.0 );
        risk_ack_record( endpoint, base + (uint64_t) delta, 1000.0 );
        risk_ack_largest( endpoint, base + (uint64_t) delta, 1000.1 );
        const enum rocketnet_ack_sent_result_t result = rocketnet_ack_endpoint_record_sent_classified(
            endpoint, base + ROCKETNET_SENT_PACKET_BUFFER_SIZE, 100, 0, 0, 1000.2 );
        if ( delta == ROCKETNET_LOSS_PACKET_THRESHOLD )
        {
            check( result == ROCKETNET_ACK_SENT_EVICTED_LOST );
        }
        else
        {
            check( result == ROCKETNET_ACK_SENT_EVICTED_UNKNOWN );
        }
        rocketnet_free( NULL, endpoint );
    }
}

REGISTER_UNIT_TEST( test_ack_loss_threshold_exact_boundary );

// ----------------------------------------------------------------
// Shared window fixture (findings 3, 4 and 5)
// ----------------------------------------------------------------

struct risk_window_t
{
    rocketnet_message_config_t config;
    struct rocketnet_counters_t counters;
    rn_arena_t * arena;
    rn_region_t * region;
    rn_window_send_t send;
    rn_window_ack_t ack;
};

static void risk_window_begin( struct risk_window_t * w )
{
    rocketnet_message_default_config( &w->config );
    memset( &w->counters, 0, sizeof( w->counters ) );
    w->arena = rn_unit_arena_create( &w->config, 1, &w->counters );
    check( w->arena );
    w->region = rn_arena_region( w->arena, 0 );
    rn_region_carve( w->region );
    rn_window_send_init( &w->send, w->region, 0 );
    rn_window_ack_init( &w->ack, &w->send, w->region, &w->config );
}

static void risk_window_end( struct risk_window_t * w )
{
    rn_unit_arena_destroy( w->arena );
}

// ----------------------------------------------------------------
// Finding 3: descriptor upper bound (rocketnet_window_ack.cpp)
// ----------------------------------------------------------------

// Descriptors queue - 1, queue and RN_DESCRIPTOR_NONE; only the first
// is dereferenced.
static void test_window_ack_descriptor_equal_queue()
{
    struct risk_window_t w;
    risk_window_begin( &w );
    rn_region_t * region = w.region;
    const uint32_t queue = region->queue;
    check( queue >= 2 );

    // The in-range descriptor names a live multi-fragment block.
    region->send_descriptors[queue - 1].in_use = 1;
    region->send_descriptors[queue - 1].fragments = 3;
    region->send_numbers[0].descriptor = queue - 1;
    check( rn_window_ack_slot_is_chunk( &w.ack, 0 ) == true );

    region->send_descriptors[queue - 1].fragments = 1;
    check( rn_window_ack_slot_is_chunk( &w.ack, 0 ) == false );
    region->send_descriptors[queue - 1].fragments = 3;

    // One past the queue must not be dereferenced. Plant the bytes a
    // dereference would read there (the send store follows the
    // descriptor array) as a live multi-fragment descriptor, so a
    // build that reads it answers true. In an ASan build those bytes are the
    // descriptors' red zone (sdk/rocketnet_memory.h), so the plant is written
    // raw and a dereference is also reported by ASan.
    // The plant is a whole descriptor written through the struct, so its
    // fields sit where rn_send_descriptor_t puts them on any layout and host;
    // only the prefix through fragments is copied raw.
    uint8_t * past = (uint8_t *) &region->send_descriptors[queue];
    struct rn_send_descriptor_t planted;
    memset( &planted, 0, sizeof( planted ) );
    planted.in_use = 1;
    planted.fragments = 3;
    const size_t planted_bytes = offsetof( struct rn_send_descriptor_t, fragments ) + sizeof( planted.fragments );
    static_assert( offsetof( struct rn_send_descriptor_t, in_use ) < offsetof( struct rn_send_descriptor_t, fragments ),
                   "the raw prefix copied past the queue holds in_use" );
    rocketnet_test_raw_copy( past, &planted, planted_bytes );
    region->send_numbers[0].descriptor = queue;
    check( rn_window_ack_slot_is_chunk( &w.ack, 0 ) == false );

    region->send_numbers[0].descriptor = RN_DESCRIPTOR_NONE;
    check( rn_window_ack_slot_is_chunk( &w.ack, 0 ) == false );

    risk_window_end( &w );
}

REGISTER_UNIT_TEST( test_window_ack_descriptor_equal_queue );

// ----------------------------------------------------------------
// Finding 4: pipelined reliable timeout (rocketnet_window_ack.cpp)
// ----------------------------------------------------------------

// Two reliable numbers in flight, the older acked, the newer still
// times out with the reliable-timeout disconnect reason.
static void test_window_ack_pipelined_reliable_timeout()
{
    struct risk_window_t w;
    risk_window_begin( &w );
    w.ack.reliable_timeout = 1.0;

    const uint32_t d0 = rn_region_send_alloc( w.region, 16 );
    const uint32_t d1 = rn_region_send_alloc( w.region, 16 );
    check( d0 != RN_DESCRIPTOR_NONE && d1 != RN_DESCRIPTOR_NONE );
    uint64_t n0 = 0, n1 = 0, ring = 0;
    check( rn_window_send_first_write( &w.send, ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED, 16, d0, &n0, &ring ) == RN_WINDOW_SEND_NUMBERED );
    check( rn_window_send_first_write( &w.send, ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED, 16, d1, &n1, &ring ) == RN_WINDOW_SEND_NUMBERED );
    rn_window_ack_commit_packet( &w.ack, 1, &n0, 1, 1000.0 );
    rn_window_ack_commit_packet( &w.ack, 2, &n1, 1, 1000.0 );

    check( rn_window_ack_check_timeout( &w.ack, 1000.5 ) == 0 );
    check( rn_window_ack_on_ack( &w.ack, 1, 1000.1 ) == 1 );   // older acked
    check( w.send.U == n1 );
    check( w.ack.has_oldest == 1 && w.ack.oldest_number == n1 );
    check( rn_window_ack_check_timeout( &w.ack, 1000.9 ) == 0 );
    check( w.ack.error == ROCKETNET_DISCONNECT_REASON_NONE );
    check( rn_window_ack_check_timeout( &w.ack, 1001.0 ) == 1 );
    check( w.ack.error == ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT );

    risk_window_end( &w );
}

REGISTER_UNIT_TEST( test_window_ack_pipelined_reliable_timeout );

// ----------------------------------------------------------------
// Finding 5: out-of-order fragment acks (rocketnet_window_ack.cpp)
// ----------------------------------------------------------------

// Out-of-order three-fragment acks with an interleaved descriptor: each
// distinct ack counts one fragment, the span stays live until the third,
// and only the third returns its room and its descriptor.
static void test_window_ack_out_of_order_fragments()
{
    struct risk_window_t w;
    risk_window_begin( &w );
    rn_region_t * region = w.region;
    const uint32_t desc_total = region->queue;

    const uint32_t d_other = rn_region_send_take( region, 64 );
    const uint32_t d_block = rn_region_send_take( region, 2500 );
    const uint32_t d_late = rn_region_send_take( region, 64 );
    check( d_other != RN_DESCRIPTOR_NONE && d_block != RN_DESCRIPTOR_NONE && d_late != RN_DESCRIPTOR_NONE );
    check( region->send_descriptors[d_block].fragments == 3 );
    check( region->send_descriptors[d_block].flags & RN_SEND_FLAG_SPAN );
    check( region->span_first == d_block && region->span_last == d_block );

    uint64_t n_other = 0, n_first = 0, n_late = 0, ring = 0;
    check( rn_window_send_first_write( &w.send, ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED, 64, d_other, &n_other, &ring ) == RN_WINDOW_SEND_NUMBERED );
    check( rn_window_send_first_write_block( &w.send, ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED, 2500, d_block, &n_first, &ring ) == 3 );
    check( rn_window_send_first_write( &w.send, ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED, 64, d_late, &n_late, &ring ) == RN_WINDOW_SEND_NUMBERED );
    const uint64_t n_mid = n_first + 1, n_last = n_first + 2;
    rn_window_ack_commit_packet( &w.ack, 1, &n_other, 1, 1000.0 );
    rn_window_ack_commit_packet( &w.ack, 2, &n_first, 1, 1000.0 );
    rn_window_ack_commit_packet( &w.ack, 3, &n_mid, 1, 1000.0 );
    rn_window_ack_commit_packet( &w.ack, 4, &n_last, 1, 1000.0 );
    rn_window_ack_commit_packet( &w.ack, 5, &n_late, 1, 1000.0 );

    // Middle fragment acked first: one fragment counted, the span still live.
    check( rn_window_ack_on_ack( &w.ack, 3, 1000.05 ) == 1 );
    check( region->send_descriptors[d_block].in_use == 1 );
    check( region->send_descriptors[d_block].fragments_acked == 1 );
    check( region->span_first == d_block );

    // An interleaved unrelated descriptor acks without touching the span.
    check( rn_window_ack_on_ack( &w.ack, 1, 1000.06 ) == 1 );
    check( region->send_descriptors[d_block].fragments_acked == 1 );
    check( region->descriptors_free == desc_total - 2 );

    // The same packet acked again counts nothing.
    check( rn_window_ack_on_ack( &w.ack, 3, 1000.065 ) == 0 );
    check( region->send_descriptors[d_block].fragments_acked == 1 );

    // Last fragment acked second: the span still live.
    check( rn_window_ack_on_ack( &w.ack, 4, 1000.07 ) == 1 );
    check( region->send_descriptors[d_block].in_use == 1 );
    check( region->send_descriptors[d_block].fragments_acked == 2 );
    check( region->span_first == d_block );

    // First fragment acked last: the send completes only now.
    check( rn_window_ack_on_ack( &w.ack, 2, 1000.08 ) == 1 );
    check( region->send_descriptors[d_block].in_use == 0 );
    check( region->span_first == RN_DESCRIPTOR_NONE );
    check( region->descriptors_free == desc_total - 1 );   // d_late still held

    check( rn_window_ack_on_ack( &w.ack, 5, 1000.09 ) == 1 );
    check( region->descriptors_free == desc_total );

    risk_window_end( &w );
}

REGISTER_UNIT_TEST( test_window_ack_out_of_order_fragments );
