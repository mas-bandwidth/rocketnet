/* RocketNet. Copyright 2026 Más Bandwidth LLC. AGPL-3.0-or-later or MBSL-1.0. See LICENSE and MBSL.md. */
#include "test_unit_registry.h"
#include "rocketnet_ack.h"
#include "rocketnet_internal.h"
#include <math.h>
#include <string.h>

static rocketnet_ack_endpoint_t * stats_endpoint()
{
    auto * endpoint = (rocketnet_ack_endpoint_t *) rocketnet_malloc( NULL, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_unit_check( endpoint );

    // the rings zeroed and every record marked written: the tests write
    // records straight into the rings, and the projection below reads all of
    // them, so each starts as the empty record (sequence 0) that a reset's
    // written bits stand for

    memset( (void *) endpoint, 0, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    memset( endpoint->sent_written, 0xFF, sizeof( rn_full_history_t::written ) );
    memset( endpoint->received_written, 0xFF, sizeof( rn_full_history_t::received_written ) );

    return endpoint;
}

static void stats_sent( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence, double time = 1000.0 )
{
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified( endpoint, sequence, 100, 0, 0, time ) != ROCKETNET_ACK_SENT_REFUSED_STALE );
}

static void stats_ack( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence, double time )
{
    rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = sequence;
    block.first_range_length = 1;

    uint64_t ids[1], unknown = 0, full = 0;
    int count = 0;
    rocketnet_ack_endpoint_process_block( endpoint, &block, time, ids, 1, &count, &unknown, &full );
    rocketnet_unit_check( unknown == 0 && full == 0 && count == 0 );
}

#if ROCKETNET_DEV

// The test-local oracle: the six statistics recomputed from the contract in
// sdk/rocketnet_ack.h, never by calling rocketnet_ack_stats_history_compute,
// so a defect in the library's recompute cannot also be in its reference.
// A sequence is held when its slot's written bit is set and the slot holds
// that sequence. The held sequences of a window's older half are found by
// visiting every slot, then folded in sequence order, the order the first
// record's time needs (a NaN first time poisons the span; a later NaN does
// not move it). The arithmetic is the contract's, term for term, so the same
// history gives the same bits.

struct stats_oracle_span_t
{
    uint64_t bytes;
    double start;
    double finish;
    bool have;
};

static void stats_oracle_span_add( stats_oracle_span_t * span, uint32_t bytes, double time )
{
    span->bytes += bytes;
    if ( !span->have )
    {
        span->start = time;
        span->finish = time;
        span->have = true;
        return;
    }
    if ( time < span->start )
    {
        span->start = time;
    }
    if ( time > span->finish )
    {
        span->finish = time;
    }
}

static float stats_oracle_kbps( const stats_oracle_span_t & span )
{
    if ( !span.have || !( span.finish > span.start ) )
    {
        return 0.0f;
    }
    return (float) ( (double) span.bytes / ( span.finish - span.start ) * 8.0 / 1000.0 );
}

static bool stats_oracle_written( const uint64_t * written, uint64_t slot )
{
    return ( written[slot / 64] >> ( slot % 64 ) ) & 1;
}

// The first sequence of a ring's window older half: the window is the ring's
// worth of sequences ending at the highest, starting no lower than 1.

static uint64_t stats_oracle_base( uint64_t highest, uint64_t ring )
{
    return highest >= ring ? highest - ring + 1 : 1;
}

static bool stats_oracle_in_older_half( uint64_t sequence, uint64_t highest, uint64_t ring )
{
    const uint64_t base = stats_oracle_base( highest, ring );
    return sequence >= base && sequence <= highest && sequence - base < ring / 2;
}

static void stats_history_result( const rocketnet_ack_endpoint_t * endpoint,
                                  rocketnet_ack_stats_result_t * result )
{
    memset( result, 0, sizeof( *result ) );

    // rtt: the smallest positive sample; jitter: the mean of the positive
    // samples' distance above it

    float smallest = 0.0f;
    for ( int i = 0; i < ROCKETNET_RTT_HISTORY_SIZE; ++i )
    {
        const float sample = endpoint->rtt_history[i];
        if ( sample > 0.0f && ( smallest == 0.0f || sample < smallest ) )
        {
            smallest = sample;
        }
    }
    result->rtt = smallest;

    float above = 0.0f;
    int samples = 0;
    for ( int i = 0; i < ROCKETNET_RTT_HISTORY_SIZE; ++i )
    {
        const float sample = endpoint->rtt_history[i];
        if ( sample > 0.0f )
        {
            above += sample - smallest;
            ++samples;
        }
    }
    result->jitter = samples > 0 ? above / (float) samples : 0.0f;

    // sent: every held send of the older half enters the sent bandwidth, and
    // the acked ones the acked bandwidth, both timed by send time. Loss counts
    // only sends at least half a ring below the highest: the newer half's
    // acks are still in flight.

    const uint64_t S = ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    const uint64_t highest_sent = endpoint->highest_sequence;
    const uint64_t sent_base = stats_oracle_base( highest_sent, S );
    auto ** sent = new const rocketnet_sent_packet_record_t *[S / 2]();
    for ( uint64_t slot = 0; slot < S; ++slot )
    {
        const rocketnet_sent_packet_record_t * record = &endpoint->sent[slot];
        if ( stats_oracle_written( endpoint->sent_written, slot ) && record->sequence % S == slot &&
             stats_oracle_in_older_half( record->sequence, highest_sent, S ) )
        {
            sent[record->sequence - sent_base] = record;
        }
    }

    stats_oracle_span_t sent_span = {};
    stats_oracle_span_t acked_span = {};
    int eligible = 0;
    int lost = 0;
    for ( uint64_t offset = 0; offset < S / 2; ++offset )
    {
        const rocketnet_sent_packet_record_t * record = sent[offset];
        if ( !record )
        {
            continue;
        }
        stats_oracle_span_add( &sent_span, record->wire_bytes, record->send_time );
        if ( record->acked )
        {
            stats_oracle_span_add( &acked_span, record->wire_bytes, record->send_time );
        }
        if ( highest_sent - record->sequence >= S / 2 )
        {
            ++eligible;
            if ( !record->acked )
            {
                ++lost;
            }
        }
    }
    delete[] sent;

    result->packet_loss = eligible > 0 ? (float) lost / (float) eligible * 100.0f : 0.0f;
    result->sent_kbps = stats_oracle_kbps( sent_span );
    result->acked_kbps = stats_oracle_kbps( acked_span );

    // received: every held receive of the older half, timed by receive time

    const uint64_t R = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    const uint64_t highest_received = endpoint->highest_received_sequence;
    const uint64_t received_base = stats_oracle_base( highest_received, R );
    auto ** received = new const rocketnet_received_packet_record_t *[R / 2]();
    for ( uint64_t slot = 0; slot < R; ++slot )
    {
        const rocketnet_received_packet_record_t * record = &endpoint->received[slot];
        if ( stats_oracle_written( endpoint->received_written, slot ) && record->sequence % R == slot &&
             stats_oracle_in_older_half( record->sequence, highest_received, R ) )
        {
            received[record->sequence - received_base] = record;
        }
    }

    stats_oracle_span_t received_span = {};
    for ( uint64_t offset = 0; offset < R / 2; ++offset )
    {
        if ( received[offset] )
        {
            stats_oracle_span_add( &received_span, received[offset]->wire_bytes, received[offset]->receive_time );
        }
    }
    delete[] received;

    result->received_kbps = stats_oracle_kbps( received_span );
}

#endif // ROCKETNET_DEV

// Compare the library's recompute with the test-local oracle at every existing
// manual numeric edge assertion. This intentionally updates endpoint; the
// received live aggregate cases below compare without updating.

static void stats_update_and_compare_history( rocketnet_ack_endpoint_t * endpoint )
{
#if ROCKETNET_DEV
    rocketnet_ack_stats_result_t result;
    stats_history_result( endpoint, &result );
#endif // #if ROCKETNET_DEV
    rocketnet_ack_endpoint_update_stats( endpoint );
#if ROCKETNET_DEV
    // the oracle uses the contract's float operations, so equal histories
    // must give exactly equal fields

    rocketnet_unit_check( result.rtt == endpoint->rtt );
    rocketnet_unit_check( result.jitter == endpoint->jitter );
    rocketnet_unit_check( result.packet_loss == endpoint->packet_loss );
    rocketnet_unit_check( result.sent_kbps == endpoint->bandwidth_sent_kbps );
    rocketnet_unit_check( result.received_kbps == endpoint->bandwidth_received_kbps );
    rocketnet_unit_check( result.acked_kbps == endpoint->bandwidth_acked_kbps );
#endif // #if ROCKETNET_DEV
}

static void test_ack_stats_jitter_positive_samples()
{
    auto * endpoint = stats_endpoint();
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->rtt == 0 && endpoint->jitter == 0 );
    stats_sent( endpoint, 1 );
    stats_ack( endpoint, 1, 1000.0 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->rtt == 0 && endpoint->jitter == 0 );
    stats_sent( endpoint, 2 );
    stats_ack( endpoint, 2, 1000.020 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( fabsf( endpoint->rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( endpoint->jitter == 0 );
    stats_sent( endpoint, 3, 1000.020 );
    stats_ack( endpoint, 3, 1000.060 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( fabsf( endpoint->jitter - 10.0f ) < 0.001f );
    stats_ack( endpoint, 2, 1100.0 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( fabsf( endpoint->rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( endpoint->jitter - 10.0f ) < 0.001f );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->rtt == 0 && endpoint->jitter == 0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_jitter_positive_samples );

static void test_ack_stats_loss_excludes_newest_half()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );
    stats_sent( endpoint, half );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );

    // bandwidth keeps its existing cohort despite the new loss warmup rule

    stats_sent( endpoint, 2, 1000.1 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->bandwidth_sent_kbps > 0 );
    stats_sent( endpoint, half + 1, 1000.1 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 100 );
    stats_ack( endpoint, 1, 1000.2 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );
    stats_sent( endpoint, half + 2, 1000.2 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 50 );

    // sequence 3 was never sent: it must not become a lost record

    stats_sent( endpoint, 4, 1000.2 );
    stats_ack( endpoint, 4, 1000.3 );
    stats_sent( endpoint, half + 4, 1000.3 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( fabsf( endpoint->packet_loss - 100.0f / 3.0f ) < 0.001f );
    stats_ack( endpoint, 2, 1001.0 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );
    stats_ack( endpoint, 2, 1002.0 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );

    // wrap the ring: an evicted unacked record is not the new held record

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 * half + 1, 1000.1 );
    stats_ack( endpoint, 2 * half + 1, 1000.2 );
    stats_sent( endpoint, 3 * half + 1, 1000.2 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->packet_loss == 0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_loss_excludes_newest_half );

#include "rocketnet_layers.h"
extern void rocketnet_client_transport_ack_stats_for_test( const rocketnet_ack_endpoint_t *, rocketnet_client_transport_stats_t * );
extern struct rocketnet_client_t * rocketnet_client_ack_stats_public_client_for_test( const rocketnet_ack_endpoint_t * );
extern void rocketnet_client_ack_stats_public_client_for_test_free( struct rocketnet_client_t * );

// rocketnet_client_stats is the public assignment. A hardcoded 0 there fails
// these checks. The seam result is the same ACK history, not a second formula.

static void stats_public_matches_ack_history( const rocketnet_ack_endpoint_t * endpoint, rocketnet_client_stats_t * pub )
{
    rocketnet_client_transport_stats_t seam;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &seam );

    struct rocketnet_client_t * client = rocketnet_client_ack_stats_public_client_for_test( endpoint );
    rocketnet_unit_check( client );
    rocketnet_client_stats( client, pub );
    rocketnet_client_ack_stats_public_client_for_test_free( client );
    rocketnet_unit_check( fabs( pub->packet_loss_percent - (double) seam.packet_loss ) < 0.001 );
    rocketnet_unit_check( fabs( pub->rtt_ms - (double) seam.rtt ) < 0.001 );
    rocketnet_unit_check( fabs( pub->jitter_ms - (double) seam.jitter ) < 0.001 );
}

static void test_ack_stats_client_uses_outbound_history()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 );
    stats_sent( endpoint, 3 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_ack( endpoint, 2, 1000.040 );
    stats_sent( endpoint, half + 3, 1000.040 );

    rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( stats.jitter - 10.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( stats.packet_loss - 100.0f / 3.0f ) < 0.001f );

    // a later ACK lowers the client's outbound loss estimate

    stats_ack( endpoint, 3, 1000.050 );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( stats.packet_loss == 0 );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( stats.rtt == 0 && stats.jitter == 0 && stats.packet_loss == 0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_client_uses_outbound_history );

// An update's time may jump by any finite amount (rocketnet.h). A first ack
// whose elapsed time is at or past ROCKETNET_ACK_RTT_NONE (1e9 ms) is no
// round-trip sample anywhere: not in the minimum, which already ignored it,
// nor in the jitter sum, which it once made infinite and then NaN. A later
// ordinary sample is the rtt, with no jitter.

static void test_ack_stats_huge_elapsed_time_is_no_sample()
{
    auto * endpoint = stats_endpoint();

    stats_sent( endpoint, 1, 1000.0 );
    stats_ack( endpoint, 1, 1000.0 + 1e36 );
    rocketnet_unit_check( isfinite( endpoint->jitter ) && endpoint->jitter == 0.0f && endpoint->rtt == 0.0f );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->jitter == 0.0f && endpoint->rtt == 0.0f );

    stats_sent( endpoint, 2, 1000.0 );
    stats_ack( endpoint, 2, 1000.0 + 2e6 );
    rocketnet_unit_check( endpoint->jitter == 0.0f && endpoint->rtt == 0.0f );

    stats_sent( endpoint, 3, 1000.0 );
    stats_ack( endpoint, 3, 1000.020 );
    rocketnet_unit_check( fabsf( endpoint->rtt - 20.0f ) < 0.001f && endpoint->jitter == 0.0f );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( fabsf( endpoint->rtt - 20.0f ) < 0.001f && endpoint->jitter == 0.0f );

    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_huge_elapsed_time_is_no_sample );

// The getter copies the ACK recompute, checked against the test-local oracle
// the other tests in this file compare against.

static void stats_client_getter_matches_ack_history( const rocketnet_ack_endpoint_t * endpoint )
{
    rocketnet_ack_stats_result_t result;
    stats_history_result( endpoint, &result );

    rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( stats.rtt == result.rtt );
    rocketnet_unit_check( stats.jitter == result.jitter );
    rocketnet_unit_check( stats.packet_loss == result.packet_loss );
}

// First-ACK samples are keyed by sequence. Acknowledging 3, then 1, then 2
// is the same sample set as acknowledging them in send order at those times.

static void test_ack_stats_client_getter_reorder()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1, 1000.0 );
    stats_sent( endpoint, 2, 1000.0 );
    stats_sent( endpoint, 3, 1000.020 );
    stats_ack( endpoint, 3, 1000.060 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_sent( endpoint, half + 3, 1000.060 );
    stats_client_getter_matches_ack_history( endpoint );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );

    rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( stats.jitter - 10.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( stats.packet_loss - 100.0f / 3.0f ) < 0.001f );
    stats_ack( endpoint, 2, 1000.050 );
    stats_client_getter_matches_ack_history( endpoint );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( stats.jitter - 50.0f / 3.0f ) < 0.001f );
    rocketnet_unit_check( stats.packet_loss == 0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_client_getter_reorder );

// A second block naming an already acknowledged sequence adds no sample.

static void test_ack_stats_client_getter_duplicate_ack()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 );
    stats_sent( endpoint, 3 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_ack( endpoint, 2, 1000.040 );
    stats_sent( endpoint, half + 3, 1000.040 );
    stats_client_getter_matches_ack_history( endpoint );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );

    rocketnet_client_transport_stats_t before;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &before );
    rocketnet_unit_check( fabsf( before.rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( before.jitter - 10.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( before.packet_loss - 100.0f / 3.0f ) < 0.001f );
    stats_ack( endpoint, 1, 1100.0 );
    stats_ack( endpoint, 2, 1100.0 );
    stats_client_getter_matches_ack_history( endpoint );
    stats_public_matches_ack_history( endpoint, &pub );

    rocketnet_client_transport_stats_t after;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &after );
    rocketnet_unit_check( after.rtt == before.rtt );
    rocketnet_unit_check( after.jitter == before.jitter );
    rocketnet_unit_check( after.packet_loss == before.packet_loss );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_client_getter_duplicate_ack );

// Sequence holes are not sends. A jump that evicts the ring is not a loss.

static void test_ack_stats_client_getter_sparse_jump()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1, 1000.0 );
    stats_sent( endpoint, 50, 1000.010 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_sent( endpoint, half + 50, 1000.040 );
    stats_client_getter_matches_ack_history( endpoint );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );

    rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( stats.jitter == 0 );
    rocketnet_unit_check( fabsf( stats.packet_loss - 50.0f ) < 0.001f );

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 * half + 1, 1000.1 );
    stats_ack( endpoint, 2 * half + 1, 1000.2 );
    stats_sent( endpoint, 3 * half + 1, 1000.2 );
    stats_client_getter_matches_ack_history( endpoint );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( stats.packet_loss == 0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_client_getter_sparse_jump );

// Reset drops the old history. The next session's samples are the only ones.

static void test_ack_stats_client_getter_reconnect()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 );
    stats_sent( endpoint, 3 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_ack( endpoint, 2, 1000.040 );
    stats_sent( endpoint, half + 3, 1000.040 );
    stats_client_getter_matches_ack_history( endpoint );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );

    rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.packet_loss - 100.0f / 3.0f ) < 0.001f );

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_client_getter_matches_ack_history( endpoint );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( stats.rtt == 0 && stats.jitter == 0 && stats.packet_loss == 0 );

    stats_sent( endpoint, 4, 2000.0 );
    stats_sent( endpoint, 8, 2000.010 );
    stats_ack( endpoint, 4, 2000.050 );
    stats_sent( endpoint, half + 8, 2000.050 );
    stats_client_getter_matches_ack_history( endpoint );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_client_transport_ack_stats_for_test( endpoint, &stats );
    rocketnet_unit_check( fabsf( stats.rtt - 50.0f ) < 0.001f );
    rocketnet_unit_check( stats.jitter == 0 );
    rocketnet_unit_check( fabsf( stats.packet_loss - 50.0f ) < 0.001f );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_client_getter_reconnect );

// Public packet_loss_percent for a partial ACK. Hardcoding it to 0 fails.

static void test_ack_stats_public_getter_positive_loss()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 );
    stats_sent( endpoint, 3 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_ack( endpoint, 2, 1000.040 );
    stats_sent( endpoint, half + 3, 1000.040 );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_unit_check( fabs( pub.packet_loss_percent - 100.0 / 3.0 ) < 0.001 );
    rocketnet_unit_check( fabs( pub.rtt_ms - 20.0 ) < 0.001 );
    rocketnet_unit_check( fabs( pub.jitter_ms - 10.0 ) < 0.001 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_public_getter_positive_loss );

// Reset clears the public getter. The next session's samples are the only ones.

static void test_ack_stats_public_getter_reset_new_session()
{
    auto * endpoint = stats_endpoint();
    const uint64_t half = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    stats_sent( endpoint, 1 );
    stats_sent( endpoint, 2 );
    stats_sent( endpoint, 3 );
    stats_ack( endpoint, 1, 1000.020 );
    stats_ack( endpoint, 2, 1000.040 );
    stats_sent( endpoint, half + 3, 1000.040 );

    rocketnet_client_stats_t pub;
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_unit_check( pub.packet_loss_percent > 0.0 );

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_unit_check( pub.rtt_ms == 0.0 && pub.jitter_ms == 0.0 && pub.packet_loss_percent == 0.0 );

    stats_sent( endpoint, 4, 2000.0 );
    stats_sent( endpoint, 8, 2000.010 );
    stats_ack( endpoint, 4, 2000.050 );
    stats_sent( endpoint, half + 8, 2000.050 );
    stats_public_matches_ack_history( endpoint, &pub );
    rocketnet_unit_check( fabs( pub.packet_loss_percent - 50.0 ) < 0.001 );
    rocketnet_unit_check( fabs( pub.rtt_ms - 50.0 ) < 0.001 );
    rocketnet_unit_check( pub.jitter_ms == 0.0 );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_public_getter_reset_new_session );

static void test_ack_stats_direct_history_uint64_high_water()
{
    auto * endpoint = stats_endpoint();

    // Session sequences never wrap through zero. Exercise the retained
    // window ending exactly at the largest representable sequence instead.

    endpoint->highest_sequence = UINT64_MAX;
    endpoint->highest_received_sequence = UINT64_MAX;
    endpoint->rtt_history[0] = 0.0f;
    endpoint->rtt_history[1] = 20.0f;
    endpoint->rtt_history[2] = 40.0f;

    const uint64_t sent_base = UINT64_MAX - ROCKETNET_SENT_PACKET_BUFFER_SIZE + 1;
    const uint64_t sent_offsets[] = { 0, 2, ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2 - 1 };

    for ( uint32_t i = 0; i < 3; ++i )
    {
        const uint64_t sequence = sent_base + sent_offsets[i];
        auto & record = endpoint->sent[sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE];
        record.sequence = sequence;
        record.send_time = 1000.0 + 0.25 * i;
        record.wire_bytes = 100 * ( i + 1 );
        record.acked = i != 1;
    }

    // an overwritten record at a hole and a newest-half record cannot enter
    // the old cohort's byte sum or loss denominator

    auto & stale = endpoint->sent[( sent_base + 1 ) % ROCKETNET_SENT_PACKET_BUFFER_SIZE];
    stale.sequence = sent_base + 1 - ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    stale.wire_bytes = 10000;

    const uint64_t newest_sequence = sent_base + ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    auto & newest = endpoint->sent[newest_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE];
    newest.sequence = newest_sequence;
    newest.send_time = 1001.0;
    newest.wire_bytes = 10000;

    const uint64_t received_base = UINT64_MAX - ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE + 1;

    for ( uint32_t i = 0; i < 2; ++i )
    {
        const uint64_t sequence = received_base + 2 * i;
        auto & record = endpoint->received[sequence % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE];
        record.sequence = sequence;
        record.receive_time = 1000.0 + 0.5 * i;
        record.wire_bytes = 100 + 200 * i;
    }

    stats_update_and_compare_history( endpoint );

    // independent known sums, in addition to entry-point parity

    rocketnet_unit_check( endpoint->rtt == 20.0f && endpoint->jitter == 10.0f );
    rocketnet_unit_check( fabsf( endpoint->packet_loss - 100.0f / 3.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( endpoint->bandwidth_sent_kbps - 9.6f ) < 0.001f );
    rocketnet_unit_check( fabsf( endpoint->bandwidth_acked_kbps - 6.4f ) < 0.001f );
    rocketnet_unit_check( fabsf( endpoint->bandwidth_received_kbps - 6.4f ) < 0.001f );
    rocketnet_free( NULL, endpoint );
}

REGISTER_UNIT_TEST( test_ack_stats_direct_history_uint64_high_water );

#include "rocketnet_replay.h"

// one accepted session packet as both production receive paths take it:
// replay admits it and advances, then the received statistics record it

static void stats_accept( rocketnet_ack_endpoint_t * endpoint, struct rocketnet_replay_protection_t * replay,
                          uint64_t sequence, int wire_bytes, double time )
{
    rocketnet_unit_check( !rocketnet_replay_already_received( replay, sequence ) );
    rocketnet_replay_advance( replay, sequence );
    rocketnet_ack_endpoint_record_received( endpoint, sequence, wire_bytes, time );
}

// a previously unseen sequence that replay admits more than one received
// ring behind the high-water mark shares its slot with a newer counted
// record: the received statistics refuse it and keep the newer record
// counted (proofs/tla/RNServerStats.tla Write, invariant RetainedIsNewest)

static void test_ack_received_late_alias_keeps_counted_newer()
{
    auto * endpoint = stats_endpoint();
    struct rocketnet_replay_protection_t replay;
    memset( &replay, 0, sizeof( replay ) );

    stats_accept( endpoint, &replay, 3000, 300, 1000.0 );
    stats_accept( endpoint, &replay, 3001, 400, 1001.0 );
    stats_accept( endpoint, &replay, 5000, 500, 1002.0 );

    // the counted window is the older half of the ring behind 5000, and
    // holds 3000 and 3001

    const uint64_t base = 5000 - ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE + 1;
    const uint64_t top = base + ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE / 2 - 1;
    rocketnet_unit_check( base == 2953 && top == 3976 );
    rocketnet_unit_check( 3000 >= base && 3001 <= top );

    // replay admits 952, which shares its received slot with 3000

    const uint64_t late = 952;
    rocketnet_unit_check( !rocketnet_replay_already_received( &replay, late ) );
    rocketnet_unit_check( late % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE == 3000 % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE );
    rocketnet_unit_check( late < base );

    const uint32_t count = endpoint->stats_received_count;
    const uint64_t bytes = endpoint->stats_received_bytes;
    const float kbps = endpoint->bandwidth_received_kbps;
    rocketnet_unit_check( count == 2 && bytes == 700 && kbps > 0.0f );

    stats_accept( endpoint, &replay, late, 100, 1003.0 );

    // refused: the newer record stays in its slot and counted

    rocketnet_unit_check( endpoint->stats_received_count == count );
    rocketnet_unit_check( endpoint->stats_received_bytes == bytes );
    rocketnet_unit_check( endpoint->bandwidth_received_kbps == kbps );
    rocketnet_unit_check( endpoint->received[3000 % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE].sequence == 3000 );
    rocketnet_unit_check( endpoint->highest_received_sequence == 5000 );
    stats_update_and_compare_history( endpoint );
    rocketnet_unit_check( endpoint->bandwidth_received_kbps == kbps );

    // the refusal leaves later writes counted

    stats_accept( endpoint, &replay, 3002, 200, 1004.0 );
    rocketnet_unit_check( endpoint->stats_received_count == 3 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 900 );
    stats_update_and_compare_history( endpoint );

    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_late_alias_keeps_counted_newer );

#if ROCKETNET_DEV

// Stale records may look like current sequence numbers after slot reuse.
// A cleared validity mask must hide them without touching the cold ring.

static void test_ack_stats_history_ignores_unwritten_records()
{
    auto * history = new rocketnet_ack_stats_history_t;
    memset( history, 0xA5, sizeof( *history ) );
    memset( history->rtt_history, 0, sizeof( history->rtt_history ) );
    history->highest_sent = history->highest_received = 3;

    uint64_t sent_written[ROCKETNET_SENT_BITMAP_WORDS] = {};
    uint64_t received_written[ROCKETNET_RECEIVED_STATS_DIRTY_WORDS] = {};

    for ( int i = 1; i <= 3; ++i )
    {
        history->sent[i] = { (uint64_t) i, (double) i, 100, 1, {} };
        history->received[i] = { (uint64_t) i, (double) i, 100, 0 };
    }

    rocketnet_ack_stats_result_t result = {};
    rocketnet_ack_stats_history_compute( history, &result, sent_written, received_written );
    rocketnet_unit_check( result.sent_kbps == 0 && result.received_kbps == 0 && result.acked_kbps == 0 );
    sent_written[0] = received_written[0] = ( 1ull << 1 ) | ( 1ull << 3 );
    rocketnet_ack_stats_history_compute( history, &result, sent_written, received_written );
    rocketnet_unit_check( fabsf( result.sent_kbps - 0.8f ) < 0.0001f );
    rocketnet_unit_check( fabsf( result.received_kbps - 0.8f ) < 0.0001f );
    rocketnet_unit_check( fabsf( result.acked_kbps - 0.8f ) < 0.0001f );

    // a generation reset only clears validity; the exact old records remain

    sent_written[0] = received_written[0] = 0;
    rocketnet_ack_stats_history_compute( history, &result, sent_written, received_written );
    rocketnet_unit_check( result.sent_kbps == 0 && result.received_kbps == 0 && result.acked_kbps == 0 );
    delete history;
}
REGISTER_UNIT_TEST( test_ack_stats_history_ignores_unwritten_records );

static void test_ack_stats_epoch_invalidation_preserves_storage()
{
    rocketnet_stats_epoch_bits_t<2> bits;
    memset( &bits, 0xA5, sizeof( bits ) );
    bits.initialize();
    bits.set( 7 );
    bits.set( 90 );

    const uint64_t first = bits.bits[0], second = bits.bits[1];
    const uint64_t old_epoch = bits.epoch;
    bits.invalidate();
    rocketnet_unit_check( bits.epoch == old_epoch + 1 && !bits.test( 7 ) && !bits.test( 90 ) );
    rocketnet_unit_check( bits.bits[0] == first && bits.bits[1] == second );
    bits.set( 8 );
    rocketnet_unit_check( bits.test( 8 ) && !bits.test( 7 ) && !bits.test( 90 ) );

    // explicit rollover: an ancient epoch-1 tag must never become current

    bits.epoch = UINT64_MAX;
    bits.tags[1] = 1;
    bits.invalidate();
    rocketnet_unit_check( bits.epoch == 1 && !bits.test( 90 ) );
    rocketnet_unit_check( bits.bits[1] == second );

    auto * history = new rocketnet_ack_stats_history_t;
    memset( history, 0xA5, sizeof( *history ) );
    history->highest_sent = history->highest_received = 3;
    history->rtt_history[0] = 20.0f;

    rocketnet_ack_stats_validity_t valid;
    valid.initialize();
    valid.rtt.set( 0 );

    rocketnet_ack_stats_result_t result;
    rocketnet_ack_stats_history_compute( history, &result, NULL, NULL, &valid );
    rocketnet_unit_check( result.rtt == 20.0f && result.jitter == 0 && result.sent_kbps == 0 && result.received_kbps == 0 );
    valid.invalidate();
    rocketnet_ack_stats_history_compute( history, &result, NULL, NULL, &valid );
    rocketnet_unit_check( result.rtt == 0 && result.jitter == 0 && history->rtt_history[0] == 20.0f );
    delete history;
}
REGISTER_UNIT_TEST( test_ack_stats_epoch_invalidation_preserves_storage );

static bool stats_received_time_equal( double a, double b )
{
    return a == b || ( isnan( a ) && isnan( b ) );
}

// Compare the publication left by record_received against a fresh scan without
// calling update_stats: that call would replace the values under test. The
// extra received-only scan checks the block aggregate's unpublished count,
// bytes and extrema as well as the public bandwidth field.

static bool stats_received_live_matches_history( const rocketnet_ack_endpoint_t * endpoint )
{
    rocketnet_ack_stats_result_t result;
    stats_history_result( endpoint, &result );

    uint64_t base = 1;
    if ( endpoint->highest_received_sequence >= ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE )
    {
        base = endpoint->highest_received_sequence - ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE + 1;
    }

    uint64_t bytes = 0;
    uint32_t count = 0;
    double low_time = 0.0;
    double high_time = 0.0;

    for ( int i = 0; i < ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE / 2; ++i )
    {
        const uint64_t sequence = base + (uint64_t) i;
        if ( sequence > endpoint->highest_received_sequence )
        {
            break;
        }

        const uint64_t slot = sequence % ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
        if ( !( ( endpoint->received_written[slot / 64] >> ( slot % 64 ) ) & 1 ) )
        {
            continue;
        }

        const rocketnet_received_packet_record_t * record = &endpoint->received[slot];
        if ( record->sequence != sequence )
        {
            continue;
        }
        bytes += record->wire_bytes;

        if ( count == 0 )
        {
            low_time = record->receive_time;
            high_time = record->receive_time;
        }
        else
        {
            if ( record->receive_time < low_time )
            {
                low_time = record->receive_time;
            }
            if ( record->receive_time > high_time )
            {
                high_time = record->receive_time;
            }
        }

        ++count;
    }

    return result.rtt == endpoint->rtt &&
           result.jitter == endpoint->jitter &&
           result.packet_loss == endpoint->packet_loss &&
           result.sent_kbps == endpoint->bandwidth_sent_kbps &&
           result.received_kbps == endpoint->bandwidth_received_kbps &&
           result.acked_kbps == endpoint->bandwidth_acked_kbps &&
           count == endpoint->stats_received_count &&
           bytes == endpoint->stats_received_bytes &&
           stats_received_time_equal( low_time, endpoint->stats_received_low_time ) &&
           stats_received_time_equal( high_time, endpoint->stats_received_high_time );
}

static void stats_received_step( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence,
                                 int wire_bytes, double time )
{
    rocketnet_ack_endpoint_record_received( endpoint, sequence, wire_bytes, time );
    rocketnet_unit_check( endpoint->stats_received_operations <= 256 );
    rocketnet_unit_check( stats_received_live_matches_history( endpoint ) );
}

// After the descending writes, moving the high-water mark to 3071 makes
// sequences 1025..2047 enter the counted cohort in one call. A time-sorted
// list would walk 1+...+1023 = 523776 predecessor links in that call; the
// fixed block aggregate visits at most 256 blocks/records in any receive.

static void test_ack_received_stats_adversarial_sequence_is_bounded()
{
    auto * endpoint = stats_endpoint();
    double time = 1000.0;

    for ( uint64_t sequence = 2048; sequence >= 1024; --sequence )
    {
        stats_received_step( endpoint, sequence, 100, time );
        time += 1.0;
        if ( sequence == 1024 )
        {
            break;
        }
    }

    stats_received_step( endpoint, 3071, 200, time );
    printf( "received ACK stats cost: block_record_visits=%u\n",
            endpoint->stats_received_operations );
    fflush( stdout );
    rocketnet_unit_check( endpoint->stats_received_operations <= 256 );
    rocketnet_unit_check( endpoint->stats_received_count == 1024 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 102400 );
    rocketnet_unit_check( endpoint->stats_received_low_time == 1001.0 );
    rocketnet_unit_check( endpoint->stats_received_high_time == 2024.0 );
    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_adversarial_sequence_is_bounded );

static void test_ack_received_stats_blocks_match_scan_edges()
{
    const uint64_t N = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    auto * endpoint = stats_endpoint();

    // Equal and decreasing times, duplicate replacement, N/2, N, N+1 and
    // many-N jumps. The scan oracle is checked after every operation.

    stats_received_step( endpoint, 1, 11, 7.0 );
    stats_received_step( endpoint, N / 2, 12, 7.0 );

    // prove this oracle observes the immediate publication rather than
    // silently repairing it through update_stats before comparison

    const float published_received_kbps = endpoint->bandwidth_received_kbps;
    endpoint->bandwidth_received_kbps = published_received_kbps + 1.0f;
    rocketnet_unit_check( !stats_received_live_matches_history( endpoint ) );
    endpoint->bandwidth_received_kbps = published_received_kbps;
    rocketnet_unit_check( stats_received_live_matches_history( endpoint ) );

    stats_received_step( endpoint, N, 13, -5.0 );
    stats_received_step( endpoint, N / 2, 14, 9.0 );
    stats_received_step( endpoint, N + 1, 15, 9.0 );
    stats_received_step( endpoint, 4 * N + 19, 16, 8.0 );
    stats_received_step( endpoint, 4 * N + 20, 17, 8.0 );

    // an alias exactly N apart clears the old physical generation before
    // the new leaf is published; a still older alias is refused unchanged

    const uint64_t live = 5 * N + 19;
    stats_received_step( endpoint, live, 21, 10.0 );

    const uint64_t count = endpoint->stats_received_count;
    const uint64_t bytes = endpoint->stats_received_bytes;
    stats_received_step( endpoint, live - N, 2000, 11.0 );
    rocketnet_unit_check( endpoint->stats_received_count == count );
    rocketnet_unit_check( endpoint->stats_received_bytes == bytes );

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    rocketnet_unit_check( stats_received_live_matches_history( endpoint ) );
    rocketnet_unit_check( endpoint->stats_received_count == 0 );
    stats_received_step( endpoint, 17, 31, 4.0 );
    stats_received_step( endpoint, N + 17, 32, 5.0 );
    rocketnet_unit_check( endpoint->received[17].sequence == N + 17 );

    // crossing the 32-bit boundary must not truncate sequence identity or
    // choose a summary by the low 32 bits alone

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_received_step( endpoint, (uint64_t) UINT32_MAX - N + 1, 33, 1.0 );
    stats_received_step( endpoint, (uint64_t) UINT32_MAX, 34, 2.0 );
    stats_received_step( endpoint, (uint64_t) UINT32_MAX + 1, 35, 3.0 );
    stats_received_step( endpoint, (uint64_t) UINT32_MAX + N, 36, 4.0 );
    rocketnet_unit_check( endpoint->highest_received_sequence == (uint64_t) UINT32_MAX + N );
    rocketnet_unit_check( endpoint->stats_received_count == 1 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 35 );
    rocketnet_unit_check( endpoint->stats_received_low_time == 3.0 );
    rocketnet_unit_check( endpoint->stats_received_high_time == 3.0 );
    rocketnet_unit_check( endpoint->bandwidth_received_kbps == 0.0f );

    // The direct internal entry point historically accepts any double. A
    // first-sequence NaN poisons the reference span; a later NaN is ignored;
    // infinities and negative finite times retain the scan comparisons.

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_received_step( endpoint, 1, 40, nan( "" ) );
    stats_received_step( endpoint, 2, 50, -2.0 );
    rocketnet_unit_check( endpoint->stats_received_count == 2 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 90 );
    rocketnet_unit_check( isnan( endpoint->stats_received_low_time ) );
    rocketnet_unit_check( isnan( endpoint->stats_received_high_time ) );
    rocketnet_unit_check( endpoint->bandwidth_received_kbps == 0.0f );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_received_step( endpoint, 1, 40, -2.0 );
    stats_received_step( endpoint, 2, 50, nan( "" ) );
    stats_received_step( endpoint, 3, 60, HUGE_VAL );
    rocketnet_unit_check( endpoint->stats_received_count == 3 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 150 );
    rocketnet_unit_check( endpoint->stats_received_low_time == -2.0 );
    rocketnet_unit_check( isinf( endpoint->stats_received_high_time ) &&
                          endpoint->stats_received_high_time > 0.0 );
    rocketnet_unit_check( endpoint->bandwidth_received_kbps == 0.0f );

    // Session sequences never wrap through zero, but the retained window may
    // end at UINT64_MAX. Exercise the physical ring wrap and full-width tags.

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    const uint64_t base = UINT64_MAX - N + 1;
    const uint64_t sequences[] = { base, base + N / 2 - 1, base + 3, UINT64_MAX };
    for ( int i = 0; i < 4; ++i )
    {
        stats_received_step( endpoint, sequences[i], 100 + i, 100.0 + i );
    }
    rocketnet_unit_check( endpoint->highest_received_sequence == UINT64_MAX );
    rocketnet_unit_check( endpoint->stats_received_count == 3 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 303 );
    rocketnet_unit_check( endpoint->stats_received_low_time == 100.0 );
    rocketnet_unit_check( endpoint->stats_received_high_time == 102.0 );
    rocketnet_unit_check( fabsf( endpoint->bandwidth_received_kbps - 1.212f ) < 0.0001f );

    // dense full-window state followed by a long, deliberately unaligned
    // overlapping jump exercises two partial clear blocks, whole blocks, a
    // point-block rebuild and wrapped query edges in one bounded operation

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    for ( uint64_t sequence = 1; sequence <= N; ++sequence )
    {
        stats_received_step( endpoint, sequence, (int) ( 100 + sequence % 37 ), (double) sequence );
    }
    stats_received_step( endpoint, N + 2000, 777, 5000.0 );
    rocketnet_unit_check( endpoint->stats_received_operations <= 256 );

    // combined 6-field live aggregate, reference history and independent
    // numeric expectations across reset, unwritten stale ring entries,
    // equal-time history, ring wrap, slot aliases and late out-of-order
    // arrivals without calling update_stats first

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, 1, 100, 0, 0, 2000.0 ) );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, 2, 200, 0, 0, 2000.0 ) );
    stats_ack( endpoint, 1, 2000.0 );
    stats_ack( endpoint, 2, 2000.0 );
    stats_received_step( endpoint, 1, 150, 2000.0 );
    stats_received_step( endpoint, 2, 250, 2000.0 );

    rocketnet_ack_stats_result_t ref = {};
    stats_history_result( endpoint, &ref );
    rocketnet_unit_check( ref.rtt == 0.0f && ref.jitter == 0.0f && ref.packet_loss == 0.0f );
    rocketnet_unit_check( ref.sent_kbps == 0.0f && ref.acked_kbps == 0.0f && ref.received_kbps == 0.0f );

    // reset leaves the prior records in the cold rings as unwritten stale
    // entries; wrap both rings, replace slot 1 with an alias N apart, refuse a
    // stale alias, and check all six fields against independent numbers

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    const uint64_t S = ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    const uint64_t sent_half = S / 2;
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, 1, 500, 0, 0, 900.0 ) );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified( endpoint, S + 1, 100, 0, 0, 1000.00 ) == ROCKETNET_ACK_SENT_EVICTED_UNKNOWN );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, S + 2, 200, 0, 0, 1000.25 ) );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, S + 3, 300, 0, 0, 1000.50 ) );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent( endpoint, S + sent_half + 3, 400, 0, 0, 1001.00 ) );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified( endpoint, 1, 999, 0, 0, 1002.00 ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
    stats_ack( endpoint, S + 1, 1000.020 );
    stats_ack( endpoint, S + 3, 1000.540 );

    stats_received_step( endpoint, 1, 900, 900.0 );
    stats_received_step( endpoint, N + 1, 125, 2000.50 );
    stats_received_step( endpoint, N + 3, 275, 2000.00 );
    stats_received_step( endpoint, N + 2, 100, 2000.50 );
    stats_received_step( endpoint, N + N / 2 + 3, 800, 2005.00 );
    stats_received_step( endpoint, 1, 999, 2006.00 );

    stats_history_result( endpoint, &ref );
    rocketnet_unit_check( fabsf( ref.rtt - 20.0f ) < 0.001f && fabsf( endpoint->rtt - 20.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( ref.jitter - 10.0f ) < 0.001f && fabsf( endpoint->jitter - 10.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( ref.packet_loss - 100.0f / 3.0f ) < 0.001f && fabsf( endpoint->packet_loss - 100.0f / 3.0f ) < 0.001f );
    rocketnet_unit_check( fabsf( ref.sent_kbps - 9.6f ) < 0.001f && fabsf( endpoint->bandwidth_sent_kbps - 9.6f ) < 0.001f );
    rocketnet_unit_check( fabsf( ref.acked_kbps - 6.4f ) < 0.001f && fabsf( endpoint->bandwidth_acked_kbps - 6.4f ) < 0.001f );
    rocketnet_unit_check( fabsf( ref.received_kbps - 8.0f ) < 0.001f && fabsf( endpoint->bandwidth_received_kbps - 8.0f ) < 0.001f );

    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_blocks_match_scan_edges );

#endif // ROCKETNET_DEV

// A send record is written only for a sequence newer than the one its slot
// holds and within one buffer of the highest sent, at a finite time; anything
// else is refused and changes nothing. rocketnet_ack_endpoint_record_sent_
// classified (sdk/rocketnet_ack.cpp) returns ROCKETNET_ACK_SENT_REFUSED_STALE
// and leaves the endpoint byte-identical when the slot already holds this or a
// newer sequence, when the sequence fell more than one buffer behind the
// highest sent, or when the time is not finite. Sequence 0 is an assert, not a
// refusal. The read compares only initialized record fields, not padding
// or unwritten storage.
struct ack_sent_state_t
{
    bool written;
    struct rocketnet_sent_packet_record_t record;
};

static ack_sent_state_t sent_state( const struct rocketnet_ack_endpoint_t * endpoint, uint64_t slot )
{
    ack_sent_state_t state;
    memset( &state, 0, sizeof( state ) );
    state.written = ( endpoint->sent_written[slot >> 6] >> ( slot & 63 ) ) & 1;
    if ( state.written )
    {
        const struct rocketnet_sent_packet_record_t * record = &endpoint->sent[slot];
        state.record.sequence = record->sequence;
        state.record.packet_id = record->packet_id;
        state.record.send_time = record->send_time;
        state.record.wire_bytes = record->wire_bytes;
        state.record.acked = record->acked;
        state.record.has_packet_id = record->has_packet_id;
        state.record.was_keep_alive = record->was_keep_alive;
    }

    return state;
}

static bool sent_state_equal( const ack_sent_state_t & a, const ack_sent_state_t & b )
{
    return memcmp( &a, &b, sizeof( a ) ) == 0;
}

// every slot's state, so a refusal is checked against the whole buffer,
// not only the slot it names

static ack_sent_state_t sent_all_before[ROCKETNET_SENT_PACKET_BUFFER_SIZE];

static void sent_all_capture( const struct rocketnet_ack_endpoint_t * endpoint )
{
    for ( uint64_t slot = 0; slot < ROCKETNET_SENT_PACKET_BUFFER_SIZE; slot++ )
    {
        sent_all_before[slot] = sent_state( endpoint, slot );
    }
}

static bool sent_all_unchanged( const struct rocketnet_ack_endpoint_t * endpoint )
{
    for ( uint64_t slot = 0; slot < ROCKETNET_SENT_PACKET_BUFFER_SIZE; slot++ )
    {
        if ( !sent_state_equal( sent_all_before[slot], sent_state( endpoint, slot ) ) )
        {
            return false;
        }
    }

    return true;
}

static void test_ack_record_sent_refuses_stale_and_nonfinite()
{
    const uint64_t N = ROCKETNET_SENT_PACKET_BUFFER_SIZE;

    struct rocketnet_server_acks_t * acks = rocketnet_server_acks_create( NULL, 1 );
    rocketnet_unit_check( acks );

    struct rocketnet_ack_endpoint_t * endpoint = &acks->endpoints[0];

    // (a) the same sequence twice: the first is recorded, the second (the
    // same slot, not newer) is refused and leaves the record and high-water
    // mark untouched

    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                              endpoint, 5, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_RECORDED );

    {
        const uint64_t highest_before = endpoint->highest_sequence;
        sent_all_capture( endpoint );
        rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                                  endpoint, 5, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
        rocketnet_unit_check( endpoint->highest_sequence == highest_before );
        rocketnet_unit_check( sent_all_unchanged( endpoint ) );
    }

    // (b) a new high is recorded; the older sequence in the same slot is
    // refused

    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                              endpoint, N + 10, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_RECORDED );

    {
        const uint64_t highest_before = endpoint->highest_sequence;
        sent_all_capture( endpoint );
        rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                                  endpoint, 10, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
        rocketnet_unit_check( endpoint->highest_sequence == highest_before );
        rocketnet_unit_check( sent_all_unchanged( endpoint ) );
    }

    rocketnet_server_acks_destroy( acks );

    // (c) on a fresh endpoint, a sequence more than one buffer behind the
    // highest sent (in a different slot) is refused

    struct rocketnet_server_acks_t * acks_fresh = rocketnet_server_acks_create( NULL, 1 );
    rocketnet_unit_check( acks_fresh );

    struct rocketnet_ack_endpoint_t * fresh = &acks_fresh->endpoints[0];

    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                              fresh, 2 * N, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_RECORDED );

    {
        const uint64_t highest_before = fresh->highest_sequence;
        sent_all_capture( fresh );
        rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                                  fresh, N - 1, 100, 0, 0, 1000.0 ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
        rocketnet_unit_check( fresh->highest_sequence == highest_before );
        rocketnet_unit_check( sent_all_unchanged( fresh ) );
    }

    // (d) a non-finite time refuses before any state is touched
    {
        const uint64_t highest_before = fresh->highest_sequence;
        sent_all_capture( fresh );
        rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                                  fresh, 2 * N + 1, 100, 0, 0, (double) NAN ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
        rocketnet_unit_check( fresh->highest_sequence == highest_before );
        rocketnet_unit_check( sent_all_unchanged( fresh ) );
    }

    {
        const uint64_t highest_before = fresh->highest_sequence;
        sent_all_capture( fresh );
        rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified(
                                  fresh, 2 * N + 2, 100, 0, 0, (double) INFINITY ) == ROCKETNET_ACK_SENT_REFUSED_STALE );
        rocketnet_unit_check( fresh->highest_sequence == highest_before );
        rocketnet_unit_check( sent_all_unchanged( fresh ) );
    }

    rocketnet_server_acks_destroy( acks_fresh );
}

REGISTER_UNIT_TEST( test_ack_record_sent_refuses_stale_and_nonfinite );

// Steady in-order traffic is the hot path: every receive moves the older half
// by one sequence. A receive that keeps base and top in their generations
// merges its record into one summary, appends one record to the right piece
// and reads one suffix aggregate; the receive that moves base into a new
// generation rebuilds the left piece and the middle. Rebuilding or rescanning
// the older half on every receive costs over a hundred visits each and fails
// both checks.

static void test_ack_received_stats_steady_receive_is_constant_work()
{
    const uint64_t N = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    auto * endpoint = stats_endpoint();

    uint64_t total = 0;
    uint64_t receives = 0;
    uint32_t inside_max = 0;
    for ( uint64_t sequence = 1; sequence <= 4 * N; ++sequence )
    {
        rocketnet_ack_endpoint_record_received( endpoint, sequence, 100, (double) sequence );
        if ( sequence <= N )
        {
            continue;
        }

        const uint32_t operations = endpoint->stats_received_operations;
        total += operations;
        ++receives;
        const uint64_t base = sequence - N + 1;
        if ( base % 32 != 0 && operations > inside_max )
        {
            inside_max = operations;
        }
    }

    printf( "received ACK stats steady cost: inside_generation_max=%u mean_x100=%llu\n", inside_max,
            (unsigned long long) ( total * 100 / receives ) );
    fflush( stdout );
    rocketnet_unit_check( inside_max <= 3 );
    rocketnet_unit_check( total <= receives * 6 );
    rocketnet_unit_check( stats_received_live_matches_history( endpoint ) );
    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_steady_receive_is_constant_work );

// Every receive shape against the scan oracle: in order, short reorders,
// duplicates, arrivals late by more than the older half, refused stale
// sequences, jumps inside and past the ring, equal and decreasing times and
// NaN times, with the visit bound checked on each step. A fixed seed keeps
// the sequence of operations the same on every run.

static uint64_t stats_received_random( uint64_t * state )
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void test_ack_received_stats_random_receives_match_scan()
{
    const uint64_t N = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    auto * endpoint = stats_endpoint();
    uint64_t state = 0x9E3779B97F4A7C15ull;
    double time = 100.0;

    for ( int step = 0; step < 60000; ++step )
    {
        if ( step % 20000 == 0 )
        {
            rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
        }

        const uint64_t highest = endpoint->highest_received_sequence;
        const uint64_t roll = stats_received_random( &state ) % 100;
        const uint64_t r = stats_received_random( &state );
        uint64_t sequence;
        if ( roll < 55 || highest == 0 )
        {
            sequence = highest + 1;                                     // in order
        }
        else if ( roll < 70 )
        {
            sequence = highest > 40 ? highest - r % 40 : highest + 1;   // short reorder or duplicate
        }
        else if ( roll < 80 )
        {
            sequence = highest + 1 + r % 64;                            // a gap
        }
        else if ( roll < 88 )
        {
            sequence = highest > N ? highest - N / 2 - r % ( N / 2 ) : highest + 1;    // late past the older half's top
        }
        else if ( roll < 92 )
        {
            sequence = highest > N ? highest - N - r % 8 : highest + 1;                // refused, or the oldest kept
        }
        else if ( roll < 97 )
        {
            sequence = highest + N / 2 + r % N;                         // a jump inside or past the ring
        }
        else
        {
            sequence = highest + 1 + r % ( 4 * N );                     // a far jump
        }

        if ( sequence == 0 )
        {
            sequence = 1;
        }

        const uint64_t kind = r % 16;
        if ( kind == 0 )
        {
            time -= 3.0;
        }
        else if ( kind != 1 )
        {
            time += 0.25;
        }
        const double at = kind == 2 ? (double) NAN : time;

        stats_received_step( endpoint, sequence, (int) ( 40 + r % 1200 ), at );
    }

    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_random_receives_match_scan );

// A reset forgets the cached older-half pieces whole. The cache base is a
// 64-bit pair of stats words; with sequences above 2^32 its high word is
// nonzero, so a reset that cleared only the low word would leave a cache
// that still looks valid for the next connection's window in the same
// generation, and its stale middle piece would count a record the new
// connection never received. After the reset every publication matches a
// fresh scan of the records written since it.

static void test_ack_received_stats_reset_forgets_high_cache_base()
{
    const uint64_t N = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE;
    const uint64_t high = 1ull << 33;

    auto * endpoint = stats_endpoint();

    // the first connection: a record in the middle generations, then a
    // high-water mark that puts the older half's base at high + 40

    stats_received_step( endpoint, high + 100, 100, 1000.0 );
    stats_received_step( endpoint, high + N + 39, 100, 1001.0 );
    rocketnet_unit_check( endpoint->stats_received_count == 1 );

    // the slot's next connection reuses the endpoint: a high-water mark whose
    // older half starts at high + 3, the cached base's generation

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    stats_received_step( endpoint, high + N + 2, 100, 1002.0 );
    rocketnet_unit_check( endpoint->stats_received_count == 0 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 0 );

    // and it counts what it receives itself

    stats_received_step( endpoint, high + 100, 60, 1003.0 );
    rocketnet_unit_check( endpoint->stats_received_count == 1 );
    rocketnet_unit_check( endpoint->stats_received_bytes == 60 );

    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_reset_forgets_high_cache_base );

// A reset sets every cached piece of the older half, not only its base: the
// base and top pairs and the middle and right aggregates (8 words each). The
// first refresh that spans two generations loads all of them before its
// validity check, and with the base 0 it discards what it loaded, so a stale
// top, middle or right never reaches a published number; set by the reset,
// those loads read only words a write has set (proofs/tla/RNReceivedBlocksLayout.tla
// Init). The word indexes are sdk/rocketnet_ack.cpp's layout: 64 blocks of
// 10 words, 32 suffix aggregates of 8, then the cached pieces. Every word of
// the endpoint starts poisoned; no time, no socket.

static void test_ack_received_stats_reset_sets_every_cached_piece()
{
    const int blocks = ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE / 32;
    const int pieces = blocks * 10 + 32 * 8;
    const int words = 2 + 2 + 8 + 8;
    rocketnet_unit_check( pieces + words <= ROCKETNET_RECEIVED_PACKET_BUFFER_SIZE );

    auto * endpoint = (rocketnet_ack_endpoint_t *) rocketnet_malloc( NULL, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_unit_check( endpoint );
    memset( (void *) endpoint, 0xA5, sizeof( rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    for ( int word = pieces; word < pieces + words; ++word )
    {
        rocketnet_unit_check( endpoint->received[word].stats_word == 0 );
    }

    // the suffix aggregates before them are built before they are read, and
    // a reset leaves them as they were
    rocketnet_unit_check( endpoint->received[pieces - 1].stats_word == 0xA5A5A5A5u );

    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_received_stats_reset_sets_every_cached_piece );

// A drifted sent count whose low record has left the window. Counted
// survivors lie only in [base, old_top]. The scan must stop there and record
// the internal error. A present record one ring above the scan base lets an
// unbounded walk finish, so the check fails instead of spinning. A present
// record in (old_top, highest] is not a counted survivor. No sleep, no
// socket, no network.

static void stats_plant_present( rocketnet_ack_endpoint_t * endpoint, uint64_t sequence )
{
    const uint64_t slot = sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    endpoint->sent_written[slot >> 6] |= 1ull << ( slot & 63 );
    endpoint->sent[slot].sequence = sequence;
}

static void stats_quiet_assert( const char *, const char *, const char *, int )
{
}

static void stats_slide_one_past_ring( rocketnet_ack_endpoint_t * endpoint )
{
    const uint64_t ring = ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    endpoint->highest_sequence = ring;
    endpoint->stats_sent_count = 1;
    endpoint->stats_sent_low = 1;
    endpoint->stats_sent_high = 0;
    endpoint->internal_error = 0;
    const rocketnet_assert_function_t saved_assert = rn_assert_function;
    rocketnet_assert_function( stats_quiet_assert );
    rocketnet_unit_check( rocketnet_ack_endpoint_record_sent_classified( endpoint, ring + 1, 100, 0, 0, 1000.0 ) !=
                          ROCKETNET_ACK_SENT_REFUSED_STALE );
    rocketnet_assert_function( saved_assert );
}

static void test_ack_stats_sent_low_scan_far_record_not_in_window()
{
    auto * endpoint = stats_endpoint();
    memset( endpoint->sent_written, 0, sizeof( rn_full_history_t::written ) );
    memset( endpoint->sent_held, 0, sizeof( rn_full_history_t::held ) );
    memset( endpoint->sent_unacked, 0, sizeof( rn_full_history_t::unacked ) );

    const uint64_t ring = ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    const uint64_t highest = ring + 1;
    const uint64_t base = highest >= ring ? highest - ring + 1 : 1;
    stats_plant_present( endpoint, base + ring );

    stats_slide_one_past_ring( endpoint );
    rocketnet_unit_check( endpoint->internal_error != 0 );
    rocketnet_unit_check( endpoint->stats_sent_low == 1 );
    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_stats_sent_low_scan_far_record_not_in_window );

static void test_ack_stats_sent_low_scan_record_above_old_top()
{
    auto * endpoint = stats_endpoint();
    memset( endpoint->sent_written, 0, sizeof( rn_full_history_t::written ) );
    memset( endpoint->sent_held, 0, sizeof( rn_full_history_t::held ) );
    memset( endpoint->sent_unacked, 0, sizeof( rn_full_history_t::unacked ) );

    // ring 4096, highest 4096 -> 4097, the only present record at 4096.
    // old_top is ring/2, so 4096 is in (old_top, highest].
    const uint64_t ring = ROCKETNET_SENT_PACKET_BUFFER_SIZE;
    stats_plant_present( endpoint, ring );

    stats_slide_one_past_ring( endpoint );
    rocketnet_unit_check( endpoint->internal_error != 0 );
    rocketnet_unit_check( endpoint->stats_sent_low == 1 );
    rocketnet_unit_check( endpoint->stats_sent_high == 0 );
    rocketnet_free( NULL, endpoint );
}
REGISTER_UNIT_TEST( test_ack_stats_sent_low_scan_record_above_old_top );
