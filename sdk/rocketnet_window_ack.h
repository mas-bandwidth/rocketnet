/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_WINDOW_ACK_H
#define ROCKETNET_SDK_ROCKETNET_WINDOW_ACK_H

#include "rocketnet_time.h"
#include "rocketnet_window_send.h"
#include "rocketnet_constants.h"

// Layer 3 of the message layer: the sent-packet map, the resend FIFO, RTT,
// RTT estimation, resend delay, failed-send recovery, and reliable timeout (standard/MESSAGES.md
// m9; TLA+ actions WritePacket, WriteOldest, ReceiveAck and
// invariants TablesBounded and EveryReliableAckedAndDelivered in
// proofs/tla/RNWindow.tla).
//
// Pure over a carved region (rn_region_t, layer 1) and a sender window
// (rn_window_send_t, section 6.2): allocates nothing, takes no locks, and
// reads no wall clock. Callers pass the update's monotonic time `now` in
// seconds. Compiled with -ffp-contract=off (CMakeLists.txt) so the 5%
// smoothing arithmetic is deterministic across architectures.
//
// Every table this layer touches lives inside the connection's fixed region:
//   - region->sent_packets : P entries of 32 bytes (ring indexed by cursor % P)
//   - region->sent_index   : 2P entries of 16 bytes (open-addressed packet_id -> entry)
//   - region->sent_refs    : 16P u32 entries (ring of referenced message numbers)
//   - region->send_numbers : W entries of 32 bytes (sender per-number table)
//   - region->resend_fifo  : W entries of 8 bytes (prev/next slot links),
//                            shared by the two resend sequences: a number is in at most one.
//                            Capacity is W. An ack unlinks its number before marking it
//                            acked, so a walk visits only unacked numbers
//                            (proofs/tla/RNResendGenerations.tla LinkNamesOwner).
//
// Each sent packet gets a fresh transport sequence `packet_id`, including
// every resend. An ack of `packet_id` therefore measures the exact send that
// produced that packet (study §7.2 item 21: no Karn ambiguity).

// the disconnect reasons (enum rocketnet_disconnect_reason_t)
#include "rocketnet.h"

// probe pacing and the RTT filter: a path with no reliable progress (or no ack while a reliable number is owed one)
// for this long is treated as not delivering (standard/MESSAGES.md m9.2, m9.3)
#define RN_PROBE_SECONDS ROCKETNET_TIME_SECONDS( 1 )

#if ROCKETNET_DEV
// Present only in the unit-test library; counts actual work, not ACK calls.
struct rn_ack_cost_t
{
    uint64_t completed_numbers;
};
void rn_window_ack_cost_reset();
rn_ack_cost_t rn_window_ack_cost_read();


// The resend gap record (development builds only; a release build has neither
// the fields nor the code). For each delay class (0: single-packet records,
// 1: chunks of a block) it holds the extremes of the gap between a number's
// send and its next resend, as measured where rn_window_ack_commit sets
// last_send, against the class delay in force (standard/MESSAGES.md m9.3;
// proofs/tla/RNResendTiming.tla Walk). The walk resends a number at the first update
// whose delay has passed since its last send, so for every resend
//
//   delay at the resend <= gap < delay at the update before + the time between the two updates
//
// The delay of the earlier send is not a bound: an RTT sample between the two
// sends moves the resend delay, and the walk follows the delay in force at each update.
// Nothing allocates; a resend costs a class lookup and a few compares.
struct rn_resend_gaps_t
{
    rocketnet_time_t update_now;             // the update rn_window_ack_gaps_update last saw
    rocketnet_time_t update_delay[2];        // each class's delay at that update
    rocketnet_time_t prev_now;               // the update before it (0 before the second update)
    rocketnet_time_t prev_delay[2];          // each class's delay at the update before
    uint64_t count[2];              // resends measured
    rocketnet_time_t gap_min[2];             // smallest gap, seconds
    rocketnet_time_t gap_max[2];             // largest gap, seconds
    rocketnet_time_t early_min[2];           // min over resends of gap - delay at the resend (>= 0 by the rule)
    rocketnet_time_t late_max[2];            // max over resends of gap - delay at the update before (<= one update by the rule)
};

#endif // #if ROCKETNET_DEV

struct rn_window_ack_t
{
    rn_window_send_t * send;        // the sender's numbering window (U, U', next)
    rn_region_t * region;           // the connection's carved region

    rocketnet_time_t resend_delay_initial;            // seconds (default 2.0)
    rocketnet_time_t resend_delay_min;                // optional resend delay floor (0.0 means no floor)
    rocketnet_time_t resend_delay_max;                // seconds (default 2.0)
    rocketnet_time_t reliable_timeout;       // seconds; 0.0 is off (the default)
    rocketnet_time_t last_progress;          // the last update that newly acknowledged a reliable number (m9.3 probe)
    rocketnet_time_t last_ack;               // the last update that acknowledged any message packet
    rocketnet_time_t silence_end;            // the last ack after RN_PROBE_SECONDS owed none came (m9.2 RTT filter)
    uint8_t has_last_ack;
    bool low_bandwidth;                     // reset with the connection

    rocketnet_time_t srtt;                   // 5% smoothed RTT
    rocketnet_time_t rttvar;                 // deviation estimate
    rocketnet_time_t resend_delay;                    // adaptive resend delay; retries do not back off (proofs/tla/RNResendTiming.tla)
    uint8_t has_rtt;                // 0 before the first valid ack sample, 1 after
    uint8_t has_oldest;             // 1 while oldest_number is tracked at U
    uint16_t pad;
    int error;                      // ROCKETNET_DISCONNECT_REASON_NONE, _RELIABLE_TIMED_OUT, or _PROTOCOL_VIOLATION (resend link out of range)

    // Two resend sequences over the one flat array region->resend_fifo, one per
    // delay class (standard/MESSAGES.md m9.3; proofs/tla/RNResendTiming.tla
    // NoDueRecordHeld): single-packet records, and the chunks of a
    // block (a record whose send descriptor has more than one fragment). Each
    // is its numbers never sent (a refused first send among them), then its
    // numbers on the wire by last send from its sent mark, a refused resend
    // first at its due-now stamp (proofs/tla/RNResendFifoLayout.tla MarkMatch
    // and Ordered). The walk takes the numbers on the wire while due, then the others.
    uint32_t resend_head;           // oldest slot in the small-record sequence (0..W-1), or RN_RESEND_NONE
    uint32_t resend_tail;           // newest slot in the small-record sequence (0..W-1), or RN_RESEND_NONE
    uint32_t resend_count;          // number of slots sequenced in both resend sequences
    uint32_t chunk_head;            // oldest slot in the chunk sequence (0..W-1), or RN_RESEND_NONE
    uint32_t chunk_tail;            // newest slot in the chunk sequence (0..W-1), or RN_RESEND_NONE
    uint32_t resend_sent;           // first slot of the small-record sequence on the wire, or RN_RESEND_NONE
    uint32_t chunk_sent;            // first slot of the chunk sequence on the wire, or RN_RESEND_NONE
    uint32_t walk_visits;           // FIFO entries the last resend walk examined (O(due): due, one stop per class on the wire, one at a full plan)

    uint64_t pkt_head;              // oldest live or un-reclaimed slot in sent_packets
    uint64_t pkt_tail;              // next slot to write in sent_packets (pkt_tail - pkt_head <= P)
    uint64_t ref_head;              // start of pkt_head's references in sent_refs
    uint64_t ref_tail;              // next slot to write in sent_refs (ref_tail - ref_head <= 16P)

    uint64_t receipt_sweep;         // RNReceipts SweepLoss: next sent-packet entry to examine
    uint64_t receipt_head;          // oldest outcome still in the Rq ring
    uint64_t receipt_tail;          // next outcome slot
    uint64_t receipt_visible_head;  // this update's first outcome
    uint64_t receipt_visible_tail;  // this update's end; later send-side losses wait for the next update

    uint64_t oldest_number;         // message number U whose first_send is cached below
    rocketnet_time_t oldest_first_send;      // first_send time of oldest_number

#if ROCKETNET_DEV
    rn_resend_gaps_t gaps;          // test-visible resend gap record; development builds only
#endif // #if ROCKETNET_DEV
};

// The first deviation equals the first RTT sample. Later deviation
// moves 5% toward the absolute error from the prior smoothed RTT, then
// smoothed RTT moves 5% toward the ACK sample. Its resend delay is 2*srtt + 4*deviation + 30 ms,
// bounded by the configured minimum and maximum; default minimum 0 applies
// no floor (standard/MESSAGES.md m9.2).
#if ROCKETNET_FIXED_POINT
//
// srtt and rttvar are round trips the update clock bounds only at 2^30 s, and
// 2 * srtt + 4 * rttvar there is past what a rocketnet_time_t holds. The maximum is at
// most 60 s (message_resend_delay_max_ms), so either term past it is the
// maximum, before any product: srtt above max / 2 makes 2 * srtt alone exceed
// max, and so does rttvar above max / 4. Below those, the sum is under 2 * max
// + 30 ms, far inside a rocketnet_time_t. The minimum is never above the maximum.
#endif // #if ROCKETNET_FIXED_POINT
static inline rocketnet_time_t rn_window_ack_compute_resend_delay( rocketnet_time_t srtt, rocketnet_time_t rttvar, rocketnet_time_t resend_delay_min, rocketnet_time_t resend_delay_max )
{
#if ROCKETNET_FIXED_POINT
    if ( srtt > resend_delay_max / 2 || rttvar > resend_delay_max / 4 )
    {
        return resend_delay_max;
    }
    const rocketnet_time_t candidate = 2 * srtt + 4 * rttvar + ROCKETNET_TIME_MS( 30 );
#else // #if ROCKETNET_FIXED_POINT
    const double candidate = 2.0 * srtt + 4.0 * rttvar + 0.030;
#endif // #if ROCKETNET_FIXED_POINT
    return candidate < resend_delay_min ? resend_delay_min : ( candidate > resend_delay_max ? resend_delay_max : candidate );
}

// A single-packet record waits for its adaptive resend delay on every resend.
static inline rocketnet_time_t rn_window_ack_resend_delay( const rn_window_ack_t * ack )
{
    if ( !ack->low_bandwidth )
    {
        return ack->resend_delay;
    }

    // Start at 10 Hz. Once measured, respect a longer adaptive delay.
    // The configured interval bounds still apply, including a fixed interval.
    const rocketnet_time_t target = ROCKETNET_TIME_MS( 100 );
    const rocketnet_time_t retry = ack->has_rtt && ack->resend_delay > target ? ack->resend_delay : target;
    const rocketnet_time_t delay = retry < ack->resend_delay_min ? ack->resend_delay_min : ( retry > ack->resend_delay_max ? ack->resend_delay_max : retry );
    // Two tick timestamps can fall just short of the nominal boundary.
#if ROCKETNET_FIXED_POINT
    return delay - ROCKETNET_TIME_FROM_RAW( 1 );
#else // #if ROCKETNET_FIXED_POINT
    return delay - 1.0e-9;
#endif // #if ROCKETNET_FIXED_POINT
}

// The resend delay of a chunk of a block uses the same adaptive resend delay,
// so a large block on a long path is not sent again before its acks can
// return (standard/MESSAGES.md m9.3; proofs/tla/RNResendTiming.tla Delay("c")).
// It is capped at reliable_timeout / ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS
// (ChunkCap) so the attempts rule holds for chunks under any accepted
// resend_delay_max; at defaults the 2 s resend delay stays below the 2.5 s chunk cap.
// The same for every resend, with no back-off.
static inline rocketnet_time_t rn_window_ack_chunk_resend_delay( const rn_window_ack_t * ack )
{
#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t cap = ack->reliable_timeout / ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS;    // rounded down, by a 2^-32 s unit at most
    return ( ack->reliable_timeout <= 0 || ack->resend_delay < cap ) ? ack->resend_delay : cap;
#else // #if ROCKETNET_FIXED_POINT
    const double cap = ack->reliable_timeout / (double) ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS;
    return ( ack->reliable_timeout <= 0.0 || ack->resend_delay < cap ) ? ack->resend_delay : cap;
#endif // #if ROCKETNET_FIXED_POINT
}

// Whether the number in send_numbers slot `slot_index` is a chunk of a block:
// its send descriptor is in use with more than one fragment (standard/MESSAGES.md
// m8). It picks the number's resend FIFO and delay.
bool rn_window_ack_slot_is_chunk( const rn_window_ack_t * ack, uint32_t slot_index );

// The delay of the FIFO a slot is in: rn_window_ack_chunk_resend_delay for a
// chunk, rn_window_ack_resend_delay otherwise.
static inline rocketnet_time_t rn_window_ack_class_delay( const rn_window_ack_t * ack, bool chunk )
{
    return chunk ? rn_window_ack_chunk_resend_delay( ack ) : rn_window_ack_resend_delay( ack );
}

// The first slot of a class's resend sequence, or RN_RESEND_NONE, and
// the slot after `slot` in that sequence, or RN_RESEND_NONE. Walkers follow
// the resend_fifo array by its slot links (proofs/tla/RNResendFifoLayout.tla).
uint32_t rn_window_ack_resend_first( const rn_window_ack_t * ack, bool chunk );
uint32_t rn_window_ack_resend_next( const rn_window_ack_t * ack, bool chunk, uint32_t slot );

// The first slot of a class's resend sequence whose number is on the wire
// (sent, or a refused resend at its due-now stamp), or RN_RESEND_NONE: every
// slot before it is never sent and due now without a time test, every slot
// from it on is ordered by last send, a refused resend's stamp below every
// send time.
uint32_t rn_window_ack_resend_sent( const rn_window_ack_t * ack, bool chunk );

// Links a never-sent number into its class's resend FIFO right after `after`
// (a slot of the same FIFO), or at that FIFO's head when `after` is
// RN_RESEND_NONE. rn_ordered_write parks new numbers behind the never-sent
// ones already waiting, ahead of every number on the wire: `after` is a
// number never sent, so the class's sent mark stays where it is
// (proofs/tla/RNResendFifoLayout.tla Park and its reversed witness
// MCRNResendFifoLayoutBrokenParkAfterOnWire.cfg).
void rn_window_ack_park( rn_window_ack_t * ack, uint32_t after, uint32_t slot_index );

// Initializes the sent-packet map, resend FIFO, and RTT estimator over a
// carved region and an initialized sender window (standard/MESSAGES.md m9;
// proofs/tla/RNWindow.tla Init). NULL config uses rocketnet_message_default_config.
void rn_window_ack_init( rn_window_ack_t * ack, rn_window_send_t * send, rn_region_t * region, const rocketnet_message_config_t * config );

// Commits a sent packet carrying `count` reliable message numbers (1 <= count, and
// count plus the packet's receipt serials at most RN_MESSAGE_RECEIPT_SERIALS_MAX, 16)
// under `packet_id` at time `now` (standard/MESSAGES.md m9.1;
// proofs/tla/RNWindow.tla WritePacket and WriteOldest).
// Updates each number's last_send = now (and first_send = now on its first send),
// links or moves each number to the tail of the resend FIFO, evicts the oldest
// sent-packet entry (counting MESSAGE_SENT_MAP_EVICTED) if the P-entry packet
// ring or 16P-entry reference ring needs room, and inserts packet_id -> entry
// into the 2P open-addressed sent_index.
void rn_window_ack_commit_packet( rn_window_ack_t * ack, uint64_t packet_id, const uint64_t * numbers, uint32_t count, rocketnet_time_t now );

// RNReceipts WritePacket: commit a packet containing code-5 serials to the
// same sent map as reliable numbers. Pure unreliable packets use count=0.
void rn_window_ack_commit_receipt_packet( rn_window_ack_t * ack, uint64_t packet_id, const uint32_t * serials, uint32_t count, rocketnet_time_t now );

// RNReceipts EmitAck/SweepLoss/TakeReceipt. Outcomes share the region's Rq
// ring; they are listed for one update without allocating or resending.
void rn_window_ack_receipt_begin_update( rn_window_ack_t * ack );
void rn_window_ack_receipt_end_update( rn_window_ack_t * ack );
void rn_window_ack_receipt_sweep( rn_window_ack_t * ack, rocketnet_time_t now );
void rn_window_ack_receipt_emit_loss( rn_window_ack_t * ack, uint32_t serial );
// Returns the available count and copies at most capacity entries. NULL out
// with zero capacity is a count query; invalid arguments return zero.
int rn_window_ack_receipts( const rn_window_ack_t * ack, rocketnet_message_receipt_t * out, int capacity );

// Takes the transport's reported round-trip time of the connection, in
// seconds, as the first RTT sample while the estimator has none of its own
// (standard/MESSAGES.md m9.2; proofs/tla/RNResendTiming.tla Seed): srtt and
// rttvar become `rtt` and resend_delay is recomputed by the sample rule. A
// later ack's sample then moves the estimate 5% as any later sample does.
// Does nothing and returns 0 once the estimator has a sample, or when `rtt`
// is not positive (the transport has no measurement yet). Returns 1 when it
// seeded.
int rn_window_ack_seed_rtt( rn_window_ack_t * ack, rocketnet_time_t rtt );

// rn_window_ack_seed_rtt with the transport's figure read through rtt( transport,
// client_index ) only while the estimator has no sample: once it has one the
// seed would ignore the figure, so it is not read. Returns as
// rn_window_ack_seed_rtt.
int rn_window_ack_seed_rtt_from( rn_window_ack_t * ack, rocketnet_time_t ( *rtt )( void * transport, int client_index ), void * transport, int client_index );

// Processes one acked transport sequence `packet_id` at time `now`
// (standard/MESSAGES.md m9.1 and m9.2; proofs/tla/RNWindow.tla ReceiveAck,
// proofs/tla/RNRttFilter.tla Ack).
// Looks up `packet_id` in sent_index in O(1). If absent (an ack of a keep-alive
// or pure-unreliable packet, a duplicate ack, or an ack arriving after eviction),
// does nothing and returns 0.
// If present: takes one RTT sample now - send_time, updates srtt, rttvar, and
// resend_delay = clamp(2*srtt + 4*rttvar + 30ms, resend_delay_min, resend_delay_max), marks
// each still-unacked referenced number >= U acked, unlinks it from the resend
// FIFO, frees its chunk in region->store (and frees its send descriptor back to Q
// when its last fragment is acked), advances U and U', and removes the entry
// from sent_index. Returns 1.
int rn_window_ack_on_ack( rn_window_ack_t * ack, uint64_t packet_id, rocketnet_time_t now );

// Processes a batch of `count` acked transport sequence numbers at time `now`
// (standard/MESSAGES.md m9.1). Returns the number of sent-packet entries matched.
uint32_t rn_window_ack_on_acks( rn_window_ack_t * ack, const uint64_t * packet_ids, uint32_t count, rocketnet_time_t now );

// Recovers reliable numbers from a packet that finish_packet refused
// (standard/MESSAGES.md m9.1). The packet is not entered in the sent
// map; its reliable numbers keep their assigned numbers and ring offsets and
// are due now. A number on the wire before keeps its first send (its timeout
// clock), takes a due-now stamp and goes back on the wire as its class's
// sent mark, so the next write plans it as that class's first retransmit,
// ahead of the numbers never sent (proofs/tla/RNResendTiming.tla
// RetryPlanned). A number never sent stays never sent, with no clock, at
// the head of its class ahead of the numbers never sent after it.
void rn_window_ack_packet_failed( rn_window_ack_t * ack, const uint64_t * numbers, uint32_t count, rocketnet_time_t now );

// Checks the per-connection reliable timeout before resending (standard/MESSAGES.md
// m9.3). If U < next and the oldest unacked number at U has
// now - first_send >= reliable_timeout, sets ack->error to
// ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT and returns 1. Otherwise returns
// whether ack->error is already set.
int rn_window_ack_check_timeout( rn_window_ack_t * ack, rocketnet_time_t now );

// Whether only U may be resent: no reliable number newly acknowledged for
// RN_PROBE_SECONDS since the later of the last progress and U's first send (m9.3)
bool rn_window_ack_probing( const rn_window_ack_t * ack, rocketnet_time_t now );

// Whether probe pacing holds this number on the wire: every number but U
// while probing. The one rule for both rn_ordered_walk, which skips a held
// number, and rn_endpoint_ordered_due, which never reports one due, so no
// frame is started for a held number (proofs/tla/RNResendTiming.tla Held,
// DueMeansWritten).
bool rn_window_ack_held( const rn_window_ack_t * ack, uint64_t number, rocketnet_time_t now );

// U's send_numbers slot when U is in the class's resend FIFO, or NULL: while
// probing, the only number of that class the walk may resend.
const rn_send_number_t * rn_window_ack_probe_slot( const rn_window_ack_t * ack, bool chunk );

// The resend gap record's clock (development builds only; a no-op otherwise):
// called once per update before the update's packets are written, with the
// update's time, after its acks have moved the resend delay. It keeps this update's and
// the previous update's class delays for rn_window_ack_commit's measure.
#if ROCKETNET_DEV
void rn_window_ack_gaps_update( rn_window_ack_t * ack, rocketnet_time_t now );
#else // #if ROCKETNET_DEV
static inline void rn_window_ack_gaps_update( rn_window_ack_t *, rocketnet_time_t ) {}
#endif // #if ROCKETNET_DEV

#if ROCKETNET_DEV
// Number of live (unacked, non-evicted) packet entries currently in the sent-packet map.
uint32_t rn_window_ack_entries_in_flight( const rn_window_ack_t * ack );

// Span of reference slots currently occupied between ref_head and ref_tail (<= 16P).
uint32_t rn_window_ack_refs_in_flight( const rn_window_ack_t * ack );
#endif // #if ROCKETNET_DEV

#endif // ROCKETNET_SDK_ROCKETNET_WINDOW_ACK_H
