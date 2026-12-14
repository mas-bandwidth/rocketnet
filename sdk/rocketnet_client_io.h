/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_CLIENT_IO_H
#define ROCKETNET_SDK_ROCKETNET_CLIENT_IO_H

#include "rocketnet_time.h"
#include <atomic>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "rocketnet_internal.h"
#include "rocketnet_constants.h"
#include "rocketnet_driver.h"
#include "rocketnet_platform.h"
#include "rocketnet_buffer_handoff.h"
#include "rocketnet_receive_handoff.h"
#include "rocketnet_protocol.h"
#include "rocketnet_read_write.h"
#include "rocketnet_replay.h"
#include "rocketnet_keys.h"
#include "rocketnet_wire.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_test_seams.h"

// The secret wipe of the I/O thread's open copy: sodium_memzero, the
// repository's helper, behind a function of sdk/rocketnet_client_transport.cpp
// so the header needs no sodium include.
void rocketnet_client_io_wipe( void * data, size_t bytes );

// The client I/O step (rocketnet_client_io_step) and wake (the transport's operations->wake),
// and the proofs/tla/RNBufferHandoff.tla actions it names (three rings, three buffers).
// proofs/tla/RNClientIo.tla models the two-ring, two-buffer design this code
// replaced; its actions are named below only as that history. The thread loop is one call per iteration;
// unit tests call it directly, with a fake transport and a test clock, on the
// test's thread.

#define ROCKETNET_CLIENT_IO_BATCH 64
// The idle wait's timeout. The I/O thread wakes on its socket or its wake
// (proofs/tla/RNBufferHandoff.tla WorkerWakes needs no timeout); this only bounds a lost wake,
// so an idle client wakes at most 20 times a second. The 1 ms comparison is
// an unrecorded observation (1000 clients on one host woke 340,000 times a
// second and starved threads for seconds), not a docs/runs/ measurement;
// 0.05 s is a chosen design value.
#define ROCKETNET_CLIENT_IO_GUARD_TIMEOUT_SECONDS ROCKETNET_TIME_MS( 50 )    // a guard, never a cadence
// The retry wait when a transient send refusal (EAGAIN/ENOBUFS) leaves
// committed slots unsent: brief enough that the filling ring does not
// overflow while the kernel send buffer drains.
#define ROCKETNET_CLIENT_IO_SEND_RETRY_TIMEOUT_SECONDS ROCKETNET_TIME_MS( 2 )

// The receive buffers: the receive handoff of sdk/rocketnet_receive_handoff.h
// (proofs/tla/RNReceiveHandoff.tla). The I/O thread appends to one and commits
// its count at the end of each pass; update reads that buffer in place up to
// the committed count, after the unread tail of the buffer the I/O thread
// left, so a datagram committed before update's expose is returned by that
// expose (DeliveredByNextCall).

#define ROCKETNET_CLIENT_IO_NUM_BUFFERS ROCKETNET_RECEIVE_HANDOFF_BUFFERS

// The send rings: game threads fill one, and up to two wait for or are sent
// by the I/O thread (proofs/tla/RNBufferHandoff.tla, MaxReady 2).
// proofs/tla/RNClientIoShutdown.tla Start: three rings at shutdown, one half-sent
// (sending), one ready (handedoff), and the filling ring RequestStop hands over as final.

#define ROCKETNET_CLIENT_IO_NUM_RINGS 3

enum
{
    ROCKETNET_CLIENT_IO_IDLE = 0,
    ROCKETNET_CLIENT_IO_WORKED = 1,
    ROCKETNET_CLIENT_IO_EXITED = 2
};

// rocketnet_client_io_hand_off results: the ring went to the I/O thread, there
// was nothing to hand off, or the exchange was deferred (no ring free, or the
// mutex busy) and the committed slots stay in the Filling ring.

enum
{
    ROCKETNET_CLIENT_RINGS_HANDED_OFF = 0,
    ROCKETNET_CLIENT_RINGS_EMPTY = 1,
    ROCKETNET_CLIENT_RINGS_LATE = 2
};

struct rocketnet_client_io_ring_view_t
{
    uint8_t * data;
    size_t frame_stride;
    size_t wire_offset;    // slot i: data + i * frame_stride + wire_offset
    const uint8_t * wire_bytes;
    size_t wire_bytes_stride;       // slot i's int byte count; 0 is aborted
};

// the I/O thread fills one buffer while update processes another

// Each record carries the I/O thread's verdict (ROCKETNET_CLIENT_IO_VERDICT_*,
// sdk/rocketnet_client_protocol.h) and, when opened, the reconstructed 64-bit
// session sequence (rocketnet_client_io_decrypt_datagram, proofs/tla/RNClientIoDecrypt.tla IoCheck, IoOpen). An opened
// record keeps its wire header and its wire byte count; the plaintext replaces
// the ciphertext behind the header.

struct rocketnet_client_receive_buffer_t
{
    int num_packets;
    rocketnet_address_t from[ROCKETNET_NUM_CLIENT_PACKETS];
    rocketnet_time_t receive_time[ROCKETNET_NUM_CLIENT_PACKETS];
    uint8_t * packet_data[ROCKETNET_NUM_CLIENT_PACKETS];
    size_t packet_bytes[ROCKETNET_NUM_CLIENT_PACKETS];
    uint8_t verdict[ROCKETNET_NUM_CLIENT_PACKETS];
    uint64_t sequence[ROCKETNET_NUM_CLIENT_PACKETS];
    uint8_t data[ROCKETNET_FRAME_SIZE * ROCKETNET_NUM_CLIENT_PACKETS];
};

// What one update reads (rocketnet_client_io_expose and the BASE path's
// expose): records first to end - 1 of each range's buffer, ranges in arrival
// order. The first range is the unread tail of the buffer the receiving thread
// left, the second main's buffer up to the committed count. The records stay
// unchanged until the next expose.

#define ROCKETNET_CLIENT_RECEIVE_VIEW_RANGES 2

struct rocketnet_client_receive_view_t
{
    int num_ranges;
    rocketnet_client_receive_buffer_t * buffer[ROCKETNET_CLIENT_RECEIVE_VIEW_RANGES];
    int first[ROCKETNET_CLIENT_RECEIVE_VIEW_RANGES];
    int end[ROCKETNET_CLIENT_RECEIVE_VIEW_RANGES];
};

// An expose on either client receive path is three steps, around main's one
// try of the handoff mutex (proofs/tla/RNReceiveHandoff.tla Call):
//
//   rocketnet_client_receive_expire  before the try: the previous view has
//                                    expired, so a finished tail is emptied
//                                    for the receiving thread's later use
//                                    (rocketnet_receive_handoff_begin frees it)
//   rocketnet_client_receive_begin   with the mutex held: main catches up to
//                                    what the receiving thread has committed
//   rocketnet_client_receive_view    after the release: the tail's unread
//                                    records, then main's buffer up to the
//                                    committed count, at most budget in all
//
// A busy mutex skips the begin: main reads what it already holds, and the
// next expose catches up.

inline void rocketnet_client_receive_expire( const struct rocketnet_receive_handoff_t * handoff, rocketnet_client_receive_buffer_t * const * buffers )
{
    if ( rocketnet_receive_handoff_tail_finished( handoff ) )
    {
        buffers[handoff->tail]->num_packets = 0;
    }
}

// Mutex held. True when main has just started on a buffer the receiving
// thread filled to the brim: that thread reads no more until main has started
// on its buffer, so it waits to be told it can move on.
inline bool rocketnet_client_receive_begin( struct rocketnet_receive_handoff_t * handoff )
{
#if defined( ROCKETNET_RECEIVE_HANDOFF_PLANT )
    const uint32_t seen = handoff->main_limit;
#endif // #if defined( ROCKETNET_RECEIVE_HANDOFF_PLANT )

    const int left = rocketnet_receive_handoff_begin( handoff );

#if defined( ROCKETNET_RECEIVE_HANDOFF_PLANT )
    // the trace check's plant (tests/tla_trace_client_receive_handoff.cpp):
    // main reads only a buffer the receiving thread has left, as the old
    // ready-buffer rule did (proofs/tla/RNReceiveHandoff.tla ReadOnlyLeft)
    if ( handoff->main == handoff->worker )
    {
        handoff->main_limit = left >= 0 ? 0 : seen;
    }
#endif // #if defined( ROCKETNET_RECEIVE_HANDOFF_PLANT )

    return left >= 0 && handoff->committed[handoff->main] >= (uint32_t) ROCKETNET_NUM_CLIENT_PACKETS;
}

inline void rocketnet_client_receive_take( struct rocketnet_client_receive_view_t * view, rocketnet_client_receive_buffer_t * buffer,
                                           uint32_t * cursor, uint32_t end, int * budget )
{
    if ( *cursor >= end || *budget <= 0 )
    {
        return;
    }

    uint32_t take = end - *cursor;
    if ( take > (uint32_t) *budget )
    {
        take = (uint32_t) *budget;
    }

    rocketnet_assert( view->num_ranges < ROCKETNET_CLIENT_RECEIVE_VIEW_RANGES );

    const int range = view->num_ranges++;
    view->buffer[range] = buffer;
    view->first[range] = (int) *cursor;
    view->end[range] = (int) ( *cursor + take );
    *cursor += take;
    *budget -= (int) take;
}

// Returns the number of records in the view.
inline int rocketnet_client_receive_view( struct rocketnet_receive_handoff_t * handoff, rocketnet_client_receive_buffer_t * const * buffers,
                                          struct rocketnet_client_receive_view_t * view, int budget )
{
    const int start = budget;
    view->num_ranges = 0;
    rocketnet_client_receive_take( view, buffers[handoff->tail], &handoff->tail_cursor, handoff->tail_end, &budget );
    rocketnet_client_receive_take( view, buffers[handoff->main], &handoff->main_cursor, handoff->main_limit, &budget );
    return start - budget;
}

// The I/O thread's open block (docs/CLIENT-IO-DECRYPT.md): an I/O-owned copy
// of the session open key, protocol id, connection salt and filter value, an
// open epoch (0 none, odd live generation, a retired value), and the I/O
// thread's own replay window (proofs/tla/RNClientIoDecrypt.tla epoch, ioKeys, ioWin).
// The main thread writes the copy then stores the epoch with release
// (PublishKeys); to retire it stores retired with seq_cst before zeroing its
// own keys (RetireKeys). The I/O thread loads the epoch with acquire at the top
// of each drain (IoTakeKeys, IoDropKeys) and never reads client->keys.
#define ROCKETNET_CLIENT_IO_EPOCH_NONE     0
#define ROCKETNET_CLIENT_IO_EPOCH_LIVE     1u            // the one live generation of a transport's one attempt
#define ROCKETNET_CLIENT_IO_EPOCH_RETIRED  0xFFFFFFFFu

struct rocketnet_client_io_open_t
{
    uint8_t session_server_to_client[ROCKETNET_KEY_BYTES];
    uint64_t protocol_id;
    uint8_t connection_salt[ROCKETNET_CONNECTION_SALT_BYTES];
    uint8_t packet_filter[ROCKETNET_FILTER_VALUE_BYTES];
    rocketnet_address_t server_address;     // only the dialed server's datagrams are opened
    std::atomic<uint32_t> epoch;
    std::atomic<uint32_t> payloads;         // 1 once the client is connected (OpenPayloads); main writes, the I/O thread reads
    struct rocketnet_replay_protection_t replay;
    uint32_t loaded_epoch;          // the epoch the I/O thread last took; I/O thread only
};

// The send handoff is rocketnet_buffer_handoff_t, modelled by
// proofs/tla/RNBufferHandoff.tla: each ring has one owner at a time. The
// receive handoff is rocketnet_receive_handoff_t, modelled by
// proofs/tla/RNReceiveHandoff.tla.
// Only indices and counts cross threads, under the transport's mutex (shared in development
// builds only with rocketnet_network_simulator_reconfigure, which acquires it
// blocking to hand a simulator setting over, and
// rocketnet_network_simulator_take_setting, which only try-acquires it and
// leaves a pending setting for the next uncontended pass). For buffer
// handoffs the main thread only try-acquires it; the I/O thread acquires it.

struct rocketnet_client_io_t
{
    const rocketnet_client_transport_io_t * transport;
    rocketnet_platform_mutex_t * mutex;         // the handoff mutex: index exchanges (and dev simulator settings)
    rocketnet_client_io_ring_view_t ring_view[ROCKETNET_CLIENT_IO_NUM_RINGS];

    // send: game threads fill send_fill; a published ring's committed count
    // and destination are written by the main thread before the exchange
    // that publishes it and read by the I/O thread after the one that takes it

    rocketnet_buffer_handoff_t<ROCKETNET_CLIENT_IO_NUM_RINGS> send;
    int send_fill;                              // main thread only: the ring game threads fill
    int send_ring;                              // I/O thread only: the ring it holds, or -1
    uint64_t send_slot;                         // I/O thread only: first unconsumed slot of that ring
    int send_final;                             // the ring stop hands the I/O thread with quit, or -1
    uint64_t committed[ROCKETNET_CLIENT_IO_NUM_RINGS];
    rocketnet_address_t to[ROCKETNET_CLIENT_IO_NUM_RINGS];   // each ring's destination, bound at its first hand-off attempt
    bool to_held[ROCKETNET_CLIENT_IO_NUM_RINGS];             // main thread only: the Filling ring's destination is bound (a deferred hand-off)

    // receive: the I/O thread appends to buffer[receive.worker]; update reads
    // buffer[receive.tail] and buffer[receive.main]

    struct rocketnet_receive_handoff_t receive;
    rocketnet_client_receive_buffer_t * buffer[ROCKETNET_CLIENT_IO_NUM_BUFFERS];
    int fill_slots;                             // data slots used in the I/O thread's buffer
    rocketnet_time_t ( *time )( void * context );
    void * time_context;
    rocketnet_time_t guard_timeout_seconds;              // ROCKETNET_CLIENT_IO_GUARD_TIMEOUT_SECONDS
    std::atomic<bool> quit;
    std::atomic<bool> stopped; // released only after the final core access
    std::atomic<bool> stop_woken; // stored by the main thread once stop's wake call has returned; the I/O thread's exit closes the wake handle only after it
    struct rocketnet_client_io_open_t open;
    std::atomic<uint64_t> transport_faults;     // written by the I/O thread only: a send result, receive count or byte count this step refused
    std::atomic<uint64_t> receive_too_large;    // written by the receiving thread only: byte counts refused as past the UDP size limit
    uint64_t receive_too_large_folded;          // main thread only: the part of receive_too_large already added to prefilter_too_large
    uint64_t * prefilter_too_large;             // main thread only, optional: the PREFILTER_TOO_LARGE counter rocketnet_client_io_fold_counters adds to
    std::atomic<uint64_t> receive_discarded_at_stop; // written by the I/O thread at its exit, before stopped: datagrams read from the socket there and discarded
};

// RNBufferHandoff Init and RNReceiveHandoff Init; main thread. Takes the ring
// views and the receive buffers the transport owns, and the transport's
// handoff mutex. Ring 0 is the first Filling ring and buffer 0 the buffer the
// I/O thread and update share first.

inline void rocketnet_client_io_init( rocketnet_client_io_t * io, const rocketnet_client_transport_io_t * transport,
                                      rocketnet_platform_mutex_t * mutex, const rocketnet_client_io_ring_view_t * views,
                                      rocketnet_client_receive_buffer_t * const * buffers,
                                      rocketnet_time_t ( *time )( void * context ), void * time_context )
{
    io->transport = transport;
    io->mutex = mutex;

    for ( int i = 0; i < ROCKETNET_CLIENT_IO_NUM_RINGS; i++ )
    {
        io->ring_view[i] = views[i];
        io->committed[i] = 0;
        io->to_held[i] = false;
    }

    memset( io->to, 0, sizeof( io->to ) );

    rocketnet_buffer_handoff_init( &io->send, 0 );

    io->send_fill = 0;
    io->send_ring = -1;
    io->send_slot = 0;
    io->send_final = -1;
    rocketnet_receive_handoff_init( &io->receive );

    for ( int i = 0; i < ROCKETNET_CLIENT_IO_NUM_BUFFERS; i++ )
    {
        io->buffer[i] = buffers[i];
        io->buffer[i]->num_packets = 0;
    }

    io->fill_slots = 0;
    io->time = time;
    io->time_context = time_context;
    io->guard_timeout_seconds = ROCKETNET_CLIENT_IO_GUARD_TIMEOUT_SECONDS;
    io->quit.store( false, std::memory_order_relaxed );
    io->stop_woken.store( false, std::memory_order_relaxed );

    io->stopped.store( false, std::memory_order_relaxed );

    memset( io->open.session_server_to_client, 0, sizeof( io->open.session_server_to_client ) );
    io->open.protocol_id = 0;
    memset( io->open.connection_salt, 0, sizeof( io->open.connection_salt ) );
    memset( io->open.packet_filter, 0, sizeof( io->open.packet_filter ) );

    io->open.epoch.store( ROCKETNET_CLIENT_IO_EPOCH_NONE, std::memory_order_relaxed );
    io->open.payloads.store( 0, std::memory_order_relaxed );

    memset( &io->open.replay, 0, sizeof( io->open.replay ) );
    io->open.loaded_epoch = ROCKETNET_CLIENT_IO_EPOCH_NONE;
    io->transport_faults.store( 0, std::memory_order_relaxed );
    io->receive_too_large.store( 0, std::memory_order_relaxed );
    io->receive_too_large_folded = 0;
    io->prefilter_too_large = NULL;
    io->receive_discarded_at_stop.store( 0, std::memory_order_relaxed );
}

// Main thread, at update after the expose. The I/O thread counts every
// transport fault in transport_faults, and the byte counts past the UDP size
// limit in receive_too_large too; this adds the growth of receive_too_large
// since the last call to the PREFILTER_TOO_LARGE counter, which the main
// thread's prefilter also counts into, so one oversize datagram reads
// PREFILTER_TOO_LARGE wherever it is refused. No public counter names the
// other faults (a send result out of range, a receive count, a negative byte
// count): they stay in transport_faults.

inline void rocketnet_client_io_fold_counters( rocketnet_client_io_t * io )
{
    const uint64_t too_large = io->receive_too_large.load( std::memory_order_relaxed );

    if ( io->prefilter_too_large )
    {
        *io->prefilter_too_large += too_large - io->receive_too_large_folded;
    }

    io->receive_too_large_folded = too_large;
}

// proofs/tla/RNClientIoDecrypt.tla PublishKeys; main thread, where the challenge
// derives the session keys. Writes the I/O-owned open copy, then stores the
// live epoch with release; the I/O thread takes the copy at the top of its next
// drain. One attempt per transport: a publish once the epoch has left none is
// refused, so the main thread never writes the copy while the I/O thread may
// read it.

inline void rocketnet_client_io_publish_keys( rocketnet_client_io_t * io, const uint8_t * session_server_to_client,
                                              uint64_t protocol_id, const uint8_t * connection_salt, const uint8_t * packet_filter,
                                              const rocketnet_address_t * server_address )
{
    if ( io->open.epoch.load( std::memory_order_relaxed ) != ROCKETNET_CLIENT_IO_EPOCH_NONE )
    {
        return;
    }

    memcpy( io->open.session_server_to_client, session_server_to_client, ROCKETNET_KEY_BYTES );
    io->open.protocol_id = protocol_id;
    memcpy( io->open.connection_salt, connection_salt, ROCKETNET_CONNECTION_SALT_BYTES );
    memcpy( io->open.packet_filter, packet_filter, ROCKETNET_FILTER_VALUE_BYTES );
    io->open.server_address = *server_address;
    io->open.epoch.store( ROCKETNET_CLIENT_IO_EPOCH_LIVE, std::memory_order_release );
}

// proofs/tla/RNClientIoDecrypt.tla OpenPayloads; main thread, on entering connected.
// Until then the I/O thread leaves a payload unopened and its sequence
// unmarked (the raw verdict), so update counts it WRONG_STATE before any open
// (TRANSPORT.md t11.3) and a later copy of it is still fresh to both windows.
// The word is never cleared: like the key copy, which
// rocketnet_client_io_publish_keys publishes once, it serves one connection
// attempt per transport. A payload the I/O
// thread reads before it sees the store is raw and update opens it.

inline void rocketnet_client_io_open_payloads( rocketnet_client_io_t * io )
{
    io->open.payloads.store( 1, std::memory_order_relaxed );
}

// proofs/tla/RNClientIoDecrypt.tla RetireKeys; main thread, at the integrity limit,
// disconnect and destroy, before the main thread zeroes its own keys. Stores
// retired with seq_cst and wakes the I/O thread, so a blocked I/O thread reads
// the epoch and drops its copy (README-RNClientIoDecrypt.md, Findings). The
// copy is the I/O thread's to zero; the main thread never writes it here.

inline void rocketnet_client_io_retire_keys( rocketnet_client_io_t * io )
{
    if ( io->open.epoch.load( std::memory_order_relaxed ) == ROCKETNET_CLIENT_IO_EPOCH_RETIRED )
    {
        return;
    }

    io->open.epoch.store( ROCKETNET_CLIENT_IO_EPOCH_RETIRED, std::memory_order_seq_cst );

    if ( io->transport->operations->wake )
    {
        io->transport->operations->wake( io->transport->instance );
    }
}

// proofs/tla/RNClientIoDecrypt.tla IoDropKeys; I/O thread. Zeroes the copy and the
// window; nothing opens after.

inline void rocketnet_client_io_drop_keys( rocketnet_client_io_t * io )
{
    rocketnet_client_io_wipe( io->open.session_server_to_client, sizeof( io->open.session_server_to_client ) );

    io->open.protocol_id = 0;
    rocketnet_client_io_wipe( io->open.connection_salt, sizeof( io->open.connection_salt ) );
    rocketnet_client_io_wipe( io->open.packet_filter, sizeof( io->open.packet_filter ) );

    memset( &io->open.server_address, 0, sizeof( io->open.server_address ) );
    memset( &io->open.replay, 0, sizeof( io->open.replay ) );
}

// proofs/tla/RNClientIoDecrypt.tla IoTakeKeys, IoDropKeys and IoKeepKeys; I/O thread,
// at the top of each drain. One acquire load of the epoch: a new live value
// takes the copy and resets the I/O thread's window (IoTakeKeys), retired
// zeroes the copy (IoDropKeys), no change keeps it (IoKeepKeys).

inline void rocketnet_client_io_take_keys( rocketnet_client_io_t * io )
{
    const uint32_t epoch = io->open.epoch.load( std::memory_order_acquire );
    if ( epoch == io->open.loaded_epoch )
    {
        return;
    }

    io->open.loaded_epoch = epoch;

    if ( epoch == ROCKETNET_CLIENT_IO_EPOCH_RETIRED )
    {
        rocketnet_client_io_drop_keys( io );
    }
    else if ( epoch != ROCKETNET_CLIENT_IO_EPOCH_NONE )
    {
        memset( &io->open.replay, 0, sizeof( io->open.replay ) );
    }
}

// proofs/tla/RNClientIoDecrypt.tla IoCheck, the wire floor rung: the per-type size
// check the main thread runs first (sdk/rocketnet_wire.h); 0 for a type that
// is not a session type.

inline int rocketnet_client_io_session_floor( int type )
{
    switch ( type )
    {
        case ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET: return ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES;
        case ROCKETNET_CONNECTION_PAYLOAD_PACKET:    return ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES;
        case ROCKETNET_CONNECTION_DISCONNECT_PACKET: return ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES;
        case ROCKETNET_CONNECTION_ACK_PACKET:        return ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES;
        default:                                     return 0;
    }
}

// proofs/tla/RNClientIoDecrypt.tla IoCheck then IoOpen; I/O thread, per datagram,
// before its count is committed. A datagram that is not a session packet, one from any
// source but the dialed server (update drops it as junk before the protocol,
// so it must not mark the I/O thread's window), a payload before the client is
// connected (TRANSPORT.md t11.3), or any datagram while the copy
// is not live, passes with the raw verdict. Otherwise IoCheck
// runs the cheap rungs that need no protocol state (the prefilter, the type's
// wire floor, the zero sequence) and the I/O thread's own window's
// rocketnet_replay_already_received last; then IoOpen runs
// rocketnet_open_sealed_packet with the copy and, on success,
// rocketnet_replay_advance on the I/O thread's own window, and the plaintext
// replaces the ciphertext behind the wire header. The wire byte count is kept.
// The I/O thread writes no counter in the transport's counter block.

inline void rocketnet_client_io_decrypt_datagram( rocketnet_client_io_t * io, const rocketnet_address_t * from,
                                                  uint8_t * packet_data, int packet_bytes, uint8_t * out_verdict, uint64_t * out_sequence )
{
    *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_RAW;
    *out_sequence = 0;

    if ( io->open.loaded_epoch == ROCKETNET_CLIENT_IO_EPOCH_NONE ||
         io->open.loaded_epoch == ROCKETNET_CLIENT_IO_EPOCH_RETIRED )
    {
        return;
    }
    if ( !rocketnet_address_equal( from, &io->open.server_address ) )
    {
        return;
    }

    const int type = rocketnet_prefilter_check( packet_data, packet_bytes, io->open.packet_filter );
    const int floor = rocketnet_client_io_session_floor( type );
    if ( floor == 0 )
    {
        return;
    }

    // proofs/tla/RNClientIoDecrypt.tla IoSeePayloads then IoCheck: a payload before
    // the client is connected passes raw, unopened and unmarked
    // (rocketnet_client_io_open_payloads). The relaxed load may still read 0 for
    // a while after main stored 1; such a payload passes raw too and update
    // opens it.

    if ( type == ROCKETNET_CONNECTION_PAYLOAD_PACKET && io->open.payloads.load( std::memory_order_relaxed ) == 0 )
    {
        return;
    }

    if ( packet_bytes < floor )
    {
        *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_WRONG_SIZE;
        return;
    }

    const uint8_t * p = packet_data + ROCKETNET_PREFILTER_BYTES;
    const uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), io->open.replay.highest_opened );
    if ( sequence == 0 )
    {
        *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_ZERO_SEQUENCE;
        return;
    }

    if ( rocketnet_replay_already_received( &io->open.replay, sequence ) )
    {
        *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_ALREADY_RECEIVED;
        return;
    }

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    const int opened_bytes = rocketnet_open_sealed_packet( opened, NULL, (int) sizeof( opened ), packet_data, packet_bytes,
                                                           (uint8_t) type, sequence, io->open.protocol_id, io->open.connection_salt, NULL,
                                                           io->open.session_server_to_client );
    if ( opened_bytes < 0 )
    {
        *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_DID_NOT_OPEN;
        return;
    }

    rocketnet_assert( opened_bytes == packet_bytes - ROCKETNET_PACKET_OVERHEAD_BYTES );

    memcpy( packet_data + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, opened, (size_t) opened_bytes );

    rocketnet_client_io_wipe( opened, (size_t) opened_bytes );

    rocketnet_replay_advance( &io->open.replay, sequence );

    *out_verdict = ROCKETNET_CLIENT_IO_VERDICT_OPENED;
    *out_sequence = sequence;
}

// One received datagram becomes the next record of the buffer in hand.

inline void rocketnet_client_io_fill_record( rocketnet_client_io_t * io, rocketnet_client_receive_buffer_t * buffer,
                                             const rocketnet_address_t * from, rocketnet_time_t now, uint8_t * packet_data, size_t packet_bytes )
{
    const int index = buffer->num_packets++;
    buffer->from[index] = *from;
    buffer->receive_time[index] = now;
    buffer->packet_data[index] = packet_data;
    buffer->packet_bytes[index] = packet_bytes;
    rocketnet_client_io_decrypt_datagram( io, &buffer->from[index], packet_data, (int) packet_bytes, &buffer->verdict[index], &buffer->sequence[index] );
}

// proofs/tla/RNBufferHandoff.tla MainStop: stores quit, hands the Filling ring over as final, ends the producer and wakes the worker.
// proofs/tla/RNClientIo.tla Stop (historical two-ring design): the same store, never waiting.
// A filling ring with committed slots passes to the I/O thread with the quit store, so this
// takes no mutex and never waits: no producer touches it afterwards, and the
// I/O thread sends it after every ready ring, then exits. Then the wake.
// The main thread joins, closes the transport, then frees.

inline void rocketnet_client_io_stop( rocketnet_client_io_t * io, uint64_t committed, const rocketnet_address_t * to )
{
    const int ring = io->send_fill;

    if ( committed > 0 )
    {
        if ( !io->to_held[ring] )
        {
            io->to[ring] = *to;
        }

        io->committed[ring] = committed;
        io->send_final = ring;
    }

    io->quit.store( true, std::memory_order_release );

    if ( io->transport->operations->wake )
    {
        io->transport->operations->wake( io->transport->instance );
    }

    // proofs/tla/RNClientIoShutdown.tla RequestReturn: the wake call has
    // returned; the I/O thread's exit may now close the wake handle
    io->stop_woken.store( true, std::memory_order_release );
}

// proofs/tla/RNBufferHandoff.tla MainTryLock: binds the Filling ring's destination, then try-acquires the mutex.
// proofs/tla/RNBufferHandoff.tla ProducerExchange: publishes the Filling ring and takes the next, or returns LATE when no ring is free.
// proofs/tla/RNBufferHandoff.tla MainLate: the mutex is busy, so the attempt returns LATE with the destination bound.
// proofs/tla/RNClientIo.tla HandOffTo and DeferTo (historical two-ring design): the hand-off and the deferral.
// A LATE result is the deferred hand-off (rocketnet_client_io_hand_off,
// RNBufferHandoff MainLate, ProducerExchange): no ring is free, or the I/O thread holds the mutex this
// instant, so the committed slots stay in the Filling ring and leave with the
// next hand-off. This function never waits, spins or retries: it try-acquires
// the mutex for one index exchange, and wakes the I/O thread after releasing
// it, only on HANDED_OFF. The first attempt that finds committed slots binds
// the Filling ring's destination to `to`; a later attempt for the same ring
// (after a LATE) leaves it bound, so the slots leave for the address they were
// committed with whatever `to` a later attempt passes (proofs/tla/RNBufferHandoff.tla
// SentToCommitted, checked with the zeroed address after Reset; the transport
// itself then passes the ring's own io->to, rocketnet_client_transport_fill_destination,
// so this rule and that one guard the disconnect burst twice). The one rebinding is the family race's commit
// (rocketnet_client_io_rebind_held, RNBufferHandoff Rebind).
// On HANDED_OFF send_fill names the next Filling ring; the caller empties it.

// proofs/tla/RNClientRace.tla CallerCommit; main thread. proofs/tla/RNBufferHandoff.tla Rebind:
// a held ring bound to the losing server is bound to the kept one. A Filling ring whose
// destination a deferred hand-off bound to from is bound to to instead. The
// family race calls it at its commit with the losing and the kept server:
// the slots committed after the commit are the kept attempt's, and those
// committed before it were for both families while both were in flight, so
// every slot of the ring leaves for the kept server (RNClientRace
// PostCommitSlotsKept).

inline void rocketnet_client_io_rebind_held( rocketnet_client_io_t * io, const rocketnet_address_t * from, const rocketnet_address_t * to )
{
    const int ring = io->send_fill;
    if ( io->to_held[ring] && rocketnet_address_equal( &io->to[ring], from ) )
    {
        io->to[ring] = *to;
    }
}

inline int rocketnet_client_io_hand_off( rocketnet_client_io_t * io, uint64_t committed, const rocketnet_address_t * to )
{
    const bool quitting = io->quit.load( std::memory_order_acquire );
    rocketnet_assert( !quitting );

    if ( quitting || committed == 0 )
    {
        return ROCKETNET_CLIENT_RINGS_EMPTY;
    }

    const int ring = io->send_fill;
    if ( !io->to_held[ring] )
    {
        io->to[ring] = *to;
        io->to_held[ring] = true;
    }

    io->committed[ring] = committed;
    if ( !rocketnet_platform_mutex_try_acquire( io->mutex ) )
    {
        return ROCKETNET_CLIENT_RINGS_LATE;
    }

    const int next = rocketnet_buffer_handoff_publish( &io->send, ring, ROCKETNET_CLIENT_IO_NUM_RINGS - 1 );

    rocketnet_platform_mutex_release( io->mutex );

    if ( next < 0 )
    {
        return ROCKETNET_CLIENT_RINGS_LATE;
    }

    io->to_held[ring] = false;
    io->send_fill = next;
    io->committed[next] = 0;
    if ( io->transport->operations->wake )
    {
        io->transport->operations->wake( io->transport->instance );
    }

    return ROCKETNET_CLIENT_RINGS_HANDED_OFF;
}

// proofs/tla/RNReceiveHandoff.tla Call (bound by the trace check
// tests/tla_trace_client_receive_handoff.cpp): main thread, at update's start.
// proofs/tla/RNClientIoDecrypt.tla Expose: the committed records, for update to read in arrival order.
// proofs/tla/RNClientIo.tla Expose and Return (historical two-buffer design): the exposure of the
// ready buffer and its give-back at update's end, which this call replaces (nothing is given back).
// Fills view with every record the I/O thread committed before this call
// took the mutex, at most budget of them (the rest are returned by the next
// call; none is lost), and returns how many. The view is valid until the next
// call. When main has just started on a buffer the I/O thread filled to the
// brim, the I/O thread waits on its wake alone (FullWaitsOnWake), so this
// wakes it after the release to move on to the free buffer.

inline int rocketnet_client_io_expose( rocketnet_client_io_t * io, struct rocketnet_client_receive_view_t * view, int budget )
{
    rocketnet_client_receive_expire( &io->receive, io->buffer );

    if ( rocketnet_platform_mutex_try_acquire( io->mutex ) )
    {
        const bool joined_full = rocketnet_client_receive_begin( &io->receive );

        rocketnet_platform_mutex_release( io->mutex );

        if ( joined_full && io->transport->operations->wake )
        {
            io->transport->operations->wake( io->transport->instance );
        }
    }

    return rocketnet_client_receive_view( &io->receive, io->buffer, view, budget );
}

// proofs/tla/RNBufferHandoff.tla Consume: sends each committed slot of one ring whose byte count is nonzero, to io->to[ring] (SentToCommitted).
// proofs/tla/RNClientIo.tla IoSend (historical two-ring design): the same send of one ring.
// Slot i is at data + i * frame_stride +
// wire_offset; a zero int byte count is an aborted slot and stays unsent.
// proofs/tla/RNClientSendCursorLayout.tla Take: a handed-off ring is the slot array and its committed count, cursor at 0.
// proofs/tla/RNClientSendCursorLayout.tla Send: the progress batch skips a zero byte count, keeps at most a batch of live slots, and a prefix consume sets the cursor to slots[consumed], or to the walk's end when the prefix finishes the batch.
// proofs/tla/RNClientSendCursorLayout.tla Commit: rocketnet_client_race_commit chooses the kept family; until then a primary slot is owed on both family bits.

inline bool rocketnet_client_io_send_ring( rocketnet_client_io_t * io, int ring, bool terminal )
{
    const rocketnet_client_io_ring_view_t * view = &io->ring_view[ring];
    const uint64_t committed = io->committed[ring];

    // Synchronous backends and terminal attempts consume the whole suffix.
    // They do not need a compacted-batch-to-ring slot map for a later retry.
    if ( terminal || !io->transport->operations->send_batch_progress )
    {
        if ( io->transport->operations->send_batch )
        {
            rocketnet_platform_send_t sends[ROCKETNET_CLIENT_IO_BATCH];
            int num_sends = 0;

            for ( uint64_t slot = io->send_slot; slot < committed; slot++ )
            {
                int bytes = 0;
                memcpy( &bytes, view->wire_bytes + (size_t) slot * view->wire_bytes_stride, sizeof( bytes ) );

                if ( bytes == 0 )
                {
                    continue;
                }

                sends[num_sends].to = &io->to[ring];
                sends[num_sends].packet_data = view->data + (size_t) slot * view->frame_stride + view->wire_offset;
                sends[num_sends].packet_bytes = bytes;
                num_sends++;
                if ( num_sends == ROCKETNET_CLIENT_IO_BATCH )
                {
                    io->transport->operations->send_batch( io->transport->instance, sends, num_sends );

                    num_sends = 0;
                }
            }

            if ( num_sends > 0 )
            {
                io->transport->operations->send_batch( io->transport->instance, sends, num_sends );
            }
        }
        else
        {
            for ( uint64_t slot = io->send_slot; slot < committed; slot++ )
            {
                int bytes = 0;
                memcpy( &bytes, view->wire_bytes + (size_t) slot * view->wire_bytes_stride, sizeof( bytes ) );

                if ( bytes == 0 )
                {
                    continue;
                }

                const uint8_t * packet_data = view->data + (size_t) slot * view->frame_stride + view->wire_offset;
                io->transport->operations->send( io->transport->instance, &io->to[ring], packet_data, bytes );
            }
        }
        io->send_slot = committed;
        return true;
    }

    while ( io->send_slot < committed )
    {
        rocketnet_platform_send_t sends[ROCKETNET_CLIENT_IO_BATCH];
        uint64_t slots[ROCKETNET_CLIENT_IO_BATCH];
        int num_sends = 0;
        uint64_t next = io->send_slot;
        while ( next < committed && num_sends < ROCKETNET_CLIENT_IO_BATCH )
        {
            int bytes = 0;
            memcpy( &bytes, view->wire_bytes + (size_t) next * view->wire_bytes_stride, sizeof( bytes ) );
            if ( bytes != 0 )
            {
                slots[num_sends] = next;
                sends[num_sends].to = &io->to[ring];
                sends[num_sends].packet_data = view->data + (size_t) next * view->frame_stride + view->wire_offset;
                sends[num_sends].packet_bytes = bytes;
                num_sends++;
            }
            next++;
        }

        int consumed = num_sends;
        if ( num_sends > 0 )
        {
            consumed = io->transport->operations->send_batch_progress( io->transport->instance, sends, num_sends );
            if ( consumed < 0 || consumed > num_sends )
            {
                io->transport_faults++;
                return false;
            }
        }

        // Batch entries omit aborted slots; the cursor remains in the
        // original ring, so a retry never repeats a consumed live slot.
        io->send_slot = consumed < num_sends ? slots[consumed] : next;
        if ( consumed < num_sends )
        {
            return false;
        }
    }
    return true;
}

// proofs/tla/RNBufferHandoff.tla Consume: sends every committed slot of the ring in hand.
// proofs/tla/RNReceiveHandoff.tla Bank: reads datagrams into the I/O thread's buffer while it has room.
// proofs/tla/RNReceiveHandoff.tla Commit: commits that buffer's count, and moves to the free buffer once update has started on it.
// proofs/tla/RNBufferHandoff.tla WorkerExit: after every ready ring and the final ring are sent, stores stopped and leaves.
// proofs/tla/RNClientIo.tla IoSend, IoReceive, IoWait, IoWake, IoClearWake and IoExit
// (historical two-ring design): the same steps over two rings and two buffers.
// proofs/tla/RNClientIoDecrypt.tla IoReceive: the same drain opens each datagram before its count is committed.
// proofs/tla/RNClientIoDecrypt.tla IoPublish: the commit makes the I/O thread's records visible after the open.
// proofs/tla/RNClientIoDecrypt.tla IoWait: the same idle wait.
// proofs/tla/RNClientIoDecrypt.tla IoWake: the same return from the idle wait.
// proofs/tla/RNClientIoDecrypt.tla IoClearWake: the same already-set wake returning at once.
// proofs/tla/RNBufferHandoff.tla WorkerWait: the idle worker waits on the wake.
// proofs/tla/RNBufferHandoff.tla WorkerWakes: that wait returns and the worker runs again.

// datagrams read per call at the exit's discard, into the worker's stack
#define ROCKETNET_CLIENT_IO_DISCARD_BATCH 4

// The exit's discard reads at most this many datagrams. A datagram takes at
// least one byte of the socket's receive buffer, which the kernel may double,
// so a queue never holds more; a sender that keeps the queue full cannot hold
// the exit longer than this.
#define ROCKETNET_CLIENT_IO_DISCARD_MAX ( 2 * (uint64_t) ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE )

// proofs/tla/RNClientIoShutdown.tla WorkerExit; I/O thread, at its exit, after
// its last send and before stopped is stored. The worker is the transport's
// last reader: it reads every datagram still queued on the socket, counts each
// one in receive_discarded_at_stop (the transport surfaces it as
// CLIENT_RECEIVE_DISCARDED_AT_STOP), and closes the transport's handles with
// the close operation (sdk/rocketnet_driver.h), so a datagram that arrives
// later meets a closed port and none waits unread until destroy frees it.
// destroy, on the caller's thread, frees the memory and closes nothing more.

inline void rocketnet_client_io_discard_at_stop( rocketnet_client_io_t * io )
{
    const rocketnet_client_transport_io_operations_t * operations = io->transport->operations;
    void * instance = io->transport->instance;

    uint8_t packet_data[ROCKETNET_CLIENT_IO_DISCARD_BATCH * ROCKETNET_FRAME_SIZE];
    uint64_t discarded = 0;

    while ( discarded < ROCKETNET_CLIENT_IO_DISCARD_MAX )
    {
        int got = 0;

        if ( operations->receive_batch )
        {
            rocketnet_address_t from[ROCKETNET_CLIENT_IO_DISCARD_BATCH];
            int packet_bytes[ROCKETNET_CLIENT_IO_DISCARD_BATCH];
            got = operations->receive_batch( instance, from, packet_data, ROCKETNET_FRAME_SIZE, packet_bytes, ROCKETNET_CLIENT_IO_DISCARD_BATCH );
            if ( got > ROCKETNET_CLIENT_IO_DISCARD_BATCH )
            {
                io->transport_faults++;
                got = ROCKETNET_CLIENT_IO_DISCARD_BATCH;
            }
        }
        else
        {
            rocketnet_address_t from;
            const int bytes = operations->receive( instance, &from, packet_data, ROCKETNET_RECEIVE_PACKET_BYTES );
            got = bytes < 0 ? -1 : ( bytes > 0 ? 1 : 0 );
        }

        // a refused read count is a transport fault, as in the step's drain

        if ( got < 0 )
        {
            io->transport_faults++;
            break;
        }

        if ( got == 0 )
        {
            break;
        }

        discarded += (uint64_t) got;
    }

    io->receive_discarded_at_stop.store( discarded, std::memory_order_relaxed );

    // proofs/tla/RNClientIoShutdown.tla WorkerQuiesce: quit is stored before
    // stop's wake call, so the exit can run while that call is still to
    // return; the wake handle closes only once it has (stop_woken), so the
    // call never writes to a closed, possibly reused, descriptor
    while ( !io->stop_woken.load( std::memory_order_acquire ) )
    {
#if ROCKETNET_DEV
        if ( rocketnet_dev_client_io_stop_wait_poll() )
        {
            continue;
        }
#endif // #if ROCKETNET_DEV
        rocketnet_platform_sleep( ROCKETNET_TIME_US( 100 ) );
    }

    if ( operations->close )
    {
        operations->close( instance );
    }
}

inline int rocketnet_client_io_step( rocketnet_client_io_t * io, bool block )
{
    rocketnet_assert( io );

    // a step after the exit does nothing: the final ring went once

    if ( io->stopped.load( std::memory_order_acquire ) )
    {
        return ROCKETNET_CLIENT_IO_EXITED;
    }

    // RNBufferHandoff MainStop: the main thread stores quit and wakes. Read it first:
    // every ring the main thread published, and the final ring stop handed
    // over, happened before the store this load sees.

    const bool quitting = io->quit.load( std::memory_order_acquire );

    bool worked = false;

    // proofs/tla/RNClientIo.tla IoFinishRing (historical two-ring design): the release of a sent ring.
    // proofs/tla/RNClientSendCursorLayout.tla Release: send_slot == committed gives the ring back, and a later ring does not send it.
    // proofs/tla/RNClientIoShutdown.tla FinishRing: the same release, the sending ring becoming sent.
    // proofs/tla/RNClientIoShutdown.tla TakeRing: takes the oldest handed-off ring into the sending hand.
    // proofs/tla/RNBufferHandoff.tla WorkerLock, ConsumerExchange and Unlock: acquires the mutex, gives back the ring sent last step and takes the oldest ready one, and releases it.
    // The send runs outside the mutex. Once quit is stored this repeats until no ring is ready.

    do
    {
        if ( io->send_ring < 0 || io->send_slot == io->committed[io->send_ring] )
        {
            rocketnet_platform_mutex_acquire( io->mutex );
            if ( io->send_ring >= 0 )
            {
                rocketnet_buffer_handoff_release( &io->send, io->send_ring );
            }
            io->send_ring = rocketnet_buffer_handoff_take( &io->send );
            io->send_slot = 0;
            rocketnet_platform_mutex_release( io->mutex );
        }

        if ( io->send_ring >= 0 )
        {
            const uint64_t before = io->send_slot;
            rocketnet_client_io_send_ring( io, io->send_ring, quitting );
            worked = io->send_slot > before || worked;
        }
    } while ( quitting && io->send_ring >= 0 );

    if ( quitting )
    {
        // proofs/tla/RNBufferHandoff.tla WorkerExit: no ring is left in hand, so the final ring is sent, then stopped is stored.
        // proofs/tla/RNClientIo.tla IoExit (historical two-ring design): the same exit.
        // proofs/tla/RNClientIoShutdown.tla WorkerExit: the same exit after the last ring.
        if ( io->send_final >= 0 )
        {
            io->send_slot = 0;
            rocketnet_client_io_send_ring( io, io->send_final, true );
        }

        rocketnet_client_io_drop_keys( io );

        rocketnet_client_io_discard_at_stop( io );

        io->stopped.store( true, std::memory_order_release );
        return ROCKETNET_CLIENT_IO_EXITED;
    }

    // proofs/tla/RNReceiveHandoff.tla Bank: drains datagrams into the buffer the I/O thread appends to.
    // proofs/tla/RNClientIo.tla IoReceive (historical two-ring design): the same drain.
    // proofs/tla/RNClientIoDecrypt.tla IoReceive: each of those datagrams is opened before its count is committed.
    // Every received datagram within the UDP size limit becomes a record, a
    // runt or an oversize one too: the main thread's prefilter
    // (sdk/rocketnet_client_protocol.cpp, sizes checked in
    // sdk/rocketnet_protocol.cpp) refuses it and counts PREFILTER_TOO_SHORT or
    // PREFILTER_TOO_LARGE. A byte count past that limit is dropped here as a
    // transport fault and reaches PREFILTER_TOO_LARGE through the fold. One
    // clock read per transport call.

    // only the I/O thread changes receive.worker (rocketnet_receive_handoff_commit)
    rocketnet_client_receive_buffer_t * buffer = io->buffer[io->receive.worker];

    // proofs/tla/RNClientIoDecrypt.tla IoTakeKeys, IoDropKeys, IoKeepKeys: the epoch
    // is read once at the top of the drain. The keys are published before the
    // connection response is handed off, and this read comes before the drain
    // of the step that sends it, so every reply to the response is received
    // after the copy is taken.

    rocketnet_client_io_take_keys( io );

    while ( io->fill_slots < ROCKETNET_NUM_CLIENT_PACKETS )
    {
        if ( io->transport->operations->receive_batch )
        {
            const int room = ROCKETNET_NUM_CLIENT_PACKETS - io->fill_slots;
            const int max_packets = room < ROCKETNET_CLIENT_IO_BATCH ? room : ROCKETNET_CLIENT_IO_BATCH;
            rocketnet_address_t from[ROCKETNET_CLIENT_IO_BATCH];
            int packet_bytes[ROCKETNET_CLIENT_IO_BATCH];
            const rocketnet_time_t now = io->time( io->time_context );
            uint8_t * packet_data = buffer->data + (size_t) io->fill_slots * ROCKETNET_FRAME_SIZE;
            const int got = io->transport->operations->receive_batch( io->transport->instance, from, packet_data,
                                                                      ROCKETNET_FRAME_SIZE, packet_bytes, max_packets );

            // a count past the slots asked for, or a byte count that is
            // negative or beyond the UDP envelope, is a transport fault and is not stored

            if ( got < 0 )
            {
                io->transport_faults++;
                break;
            }

            if ( got == 0 )
            {
                break;
            }

            int count = got;

            if ( got > max_packets )
            {
                io->transport_faults++;
                count = max_packets;
            }

            // proofs/tla/RNClientIoCompactLayout.tla Receive, Step and EndBatch: a faulty datagram is skipped and each
            // other one moved down to slot fill_slots + accepted, the slot its record names.
            int accepted = 0;

            for ( int i = 0; i < count; i++ )
            {
                if ( packet_bytes[i] < 0 || packet_bytes[i] > ROCKETNET_TRANSPORT_MAX_DATAGRAM_BYTES )
                {
                    io->transport_faults++;
                    if ( packet_bytes[i] > ROCKETNET_TRANSPORT_MAX_DATAGRAM_BYTES )
                    {
                        io->receive_too_large.store( io->receive_too_large.load( std::memory_order_relaxed ) + 1, std::memory_order_relaxed );
                    }
                    continue;
                }

                if ( accepted != i )
                {
                    memmove( packet_data + (size_t) accepted * ROCKETNET_FRAME_SIZE,
                             packet_data + (size_t) i * ROCKETNET_FRAME_SIZE,
                             (size_t) ( packet_bytes[i] < ROCKETNET_FRAME_SIZE ? packet_bytes[i] : ROCKETNET_FRAME_SIZE ) );
                }

                rocketnet_client_io_fill_record( io, buffer, &from[i], now,
                                                 buffer->data + (size_t) ( io->fill_slots + accepted ) * ROCKETNET_FRAME_SIZE,
                                                 (size_t) packet_bytes[i] );
                accepted++;
            }

            if ( accepted == 0 )
            {
                break;
            }

            io->fill_slots += accepted;
            worked = true;
        }
        else
        {
            rocketnet_address_t from;
            const rocketnet_time_t now = io->time( io->time_context );
            uint8_t * packet_data = buffer->data + (size_t) io->fill_slots * ROCKETNET_FRAME_SIZE;
            const int bytes = io->transport->operations->receive( io->transport->instance, &from, packet_data,
                                                                  ROCKETNET_RECEIVE_PACKET_BYTES );
            if ( bytes == 0 )
            {
                break;
            }

            if ( bytes < 0 || bytes > ROCKETNET_TRANSPORT_MAX_DATAGRAM_BYTES )
            {
                io->transport_faults++;
                if ( bytes > ROCKETNET_TRANSPORT_MAX_DATAGRAM_BYTES )
                {
                    io->receive_too_large.store( io->receive_too_large.load( std::memory_order_relaxed ) + 1, std::memory_order_relaxed );
                }
                break;
            }

            rocketnet_client_io_fill_record( io, buffer, &from, now, packet_data, (size_t) bytes );
            io->fill_slots++;
            worked = true;
        }
    }

    // proofs/tla/RNReceiveHandoff.tla Commit (bound by the trace check
    // tests/tla_trace_client_receive_handoff.cpp): the pass ends by making its
    // buffer's count visible to update under the mutex, each datagram opened
    // before it (proofs/tla/RNClientIoDecrypt.tla IoPublish), and, when update
    // has started on this buffer, moving to the free one, which update emptied
    // before freeing it. Otherwise the I/O thread keeps its buffer and appends
    // to it while it has room; full, it reads no more until update starts on
    // it and wakes this thread (FullWaitsOnWake). A pass that read nothing
    // still commits a buffer holding records, so a full buffer update has
    // started on is left. A move is worked. The I/O thread does wait on
    // update: it acquires the mutex here blocking (update only ever tries it
    // and holds it for the exchange alone), a full buffer it cannot leave
    // waits on the wake below until update starts on it, and its exit waits
    // for stop's wake call to return (stop_woken). Update's side never waits.
    // proofs/tla/RNClientIo.tla IoPublish and IoOwe (historical two-buffer design): the publish, or the
    // owed publish, which the commit replaces: there is no owed publish now.
    // proofs/tla/RNClientIoCompactLayout.tla Publish: the next buffer fills from slot 0 again.

    if ( buffer->num_packets > 0 )
    {
        rocketnet_platform_mutex_acquire( io->mutex );

        const int next = rocketnet_receive_handoff_commit( &io->receive, (uint32_t) buffer->num_packets );

        rocketnet_platform_mutex_release( io->mutex );

        if ( next >= 0 )
        {
            rocketnet_assert( io->buffer[next]->num_packets == 0 );
            io->fill_slots = 0;
            worked = true;
        }
    }

    // proofs/tla/RNClientIo.tla IoWait, IoWake and IoClearWake (historical two-ring design): the same idle wait, its return, and a set wake returning at once.
    // proofs/tla/RNClientIoDecrypt.tla IoWait: the same idle wait.
    // proofs/tla/RNClientIoDecrypt.tla IoWake: the same return from that wait.
    // proofs/tla/RNClientIoDecrypt.tla IoClearWake: the same already-set wake returning at once.
    // proofs/tla/RNBufferHandoff.tla WorkerWait: the idle worker waits here.
    // proofs/tla/RNBufferHandoff.tla WorkerWakes: that wait returns and the worker runs again.
    // waitReadable: wait only when nothing was done.
    // readable is true only while the I/O thread's buffer has room. With a
    // full buffer this waits on the wake alone: a wait that also returned on
    // readable would return at once every time and the I/O thread would spin
    // (FullWaitsOnWake). The full count was committed under the mutex above,
    // before this wait, so the expose that starts on this buffer wakes it.

    if ( block && !worked && !quitting && io->transport->operations->wait )
    {
        const bool readable = io->fill_slots < ROCKETNET_NUM_CLIENT_PACKETS;
        // Unsent committed slots mean the kernel refused a send transiently
        // (EAGAIN/ENOBUFS): retry in 1-2 ms instead of after the idle guard,
        // or the filling ring overflows while no inbound traffic wakes us.
        const bool send_pending = io->send_ring >= 0 && io->send_slot < io->committed[io->send_ring];
        rocketnet_time_t timeout = io->guard_timeout_seconds;
        if ( send_pending && ROCKETNET_CLIENT_IO_SEND_RETRY_TIMEOUT_SECONDS < timeout )
        {
            timeout = ROCKETNET_CLIENT_IO_SEND_RETRY_TIMEOUT_SECONDS;
        }
        io->transport->operations->wait( io->transport->instance, readable, timeout );
    }

    return worked ? ROCKETNET_CLIENT_IO_WORKED : ROCKETNET_CLIENT_IO_IDLE;
}

// proofs/tla/RNBufferHandoff.tla WorkerExit: runs the step until it has stored stopped and returned exited.
// proofs/tla/RNClientIo.tla IoExit (historical two-ring design): the same exit.
// The transport creates the thread with this function and joins it before closing the transport.

inline void rocketnet_client_io_thread_function( rocketnet_platform_thread_t * thread, void * data )
{
    rocketnet_client_io_t * io = (rocketnet_client_io_t *) data;

    while ( true )
    {
        const int result = rocketnet_client_io_step( io, true );
        if ( result == ROCKETNET_CLIENT_IO_EXITED )
        {
            break;
        }

        // Built-in loopback has no native wait object. Keep its bounded idle polling on the worker; the caller still exchanges only indices.

        if ( result == ROCKETNET_CLIENT_IO_IDLE && !io->transport->operations->wait )
        {
            rocketnet_platform_thread_sleep( thread, ROCKETNET_TIME_MS( 1 ) );
        }
    }
}

// The transport's wiring of this core (sdk/rocketnet_client_transport.cpp);
// internal, not exported. True when the operations have both wait and wake:
// the transport then runs the I/O thread design through rocketnet_client_io_t,
// and otherwise the BASE path.
bool rocketnet_client_transport_uses_io_thread( const rocketnet_client_transport_io_operations_t * operations );

// Unit tests only: a client transport on the caller's transport operations (the
// transport's create receives transport_context) with no I/O thread. When the
// operations have wait and wake the caller runs rocketnet_client_io_step on
// rocketnet_client_transport_client_io in place of the thread. After stop,
// explicit steps or transport_update advance completion; stopped only polls,
// and destroy requires completion. Returns NULL on any create refusal.
#if ROCKETNET_DEV
struct rocketnet_client_transport_t * rocketnet_client_transport_create_step_driven( void * context, const uint8_t * connect_token,
                                                                                     const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time,
                                                                                     const rocketnet_client_transport_io_operations_t * operations, void * transport_context );

// Unit tests only: as create_step_driven, with the Unix timestamp supplied by
// the test so token expiry is deterministic and no wall clock is read. It
// reads the whole current config (rocketnet_client_transport_default_config_current),
// so a loopback client carries its loopback_hub.
struct rocketnet_client_transport_t * rocketnet_client_transport_create_step_driven_at_timestamp( void * context, const uint8_t * connect_token,
                                                                                                  const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time, uint64_t current_timestamp,
                                                                                                  const rocketnet_client_transport_io_operations_t * operations, void * transport_context );

// As create_step_driven_at_timestamp, and when status is not NULL it is
// written with ROCKETNET_STATUS_OK or the refusal's section-2.1 code.
struct rocketnet_client_transport_t * rocketnet_client_transport_create_step_driven_at_timestamp_internal( void * context, const uint8_t * connect_token,
                                                                                                           const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time, uint64_t current_timestamp,
                                                                                                           const rocketnet_client_transport_io_operations_t * operations, void * transport_context, int * status );

// As the step-driven create above, and when status is not NULL it is written
// with ROCKETNET_STATUS_OK or the refusal's section-2.1 code (a config whose
// step_driven field asks for a transport with no non-blocking step is refused).
struct rocketnet_client_transport_t * rocketnet_client_transport_create_step_driven_internal( void * context, const uint8_t * connect_token,
                                                                                              const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time,
                                                                                              const rocketnet_client_transport_io_operations_t * operations, void * transport_context, int * status );

// Unit tests only: execute one legacy receive-worker iteration on a transport
// created by the no-thread fixture, stamping receives with synthetic time.
// Never use concurrently with a real worker.
void rocketnet_client_transport_step_legacy_for_test( struct rocketnet_client_transport_t * client_transport, rocketnet_time_t time );
#endif // #if ROCKETNET_DEV

// The transport's I/O core, or NULL on the BASE path.
rocketnet_client_io_t * rocketnet_client_transport_client_io( struct rocketnet_client_transport_t * client_transport );

// Stop's count of the final ring's committed slots, sent at the I/O thread's exit; returns committed.
uint64_t rocketnet_client_transport_count_final( struct rocketnet_client_transport_t * client_transport, uint64_t committed );

#endif // ROCKETNET_SDK_ROCKETNET_CLIENT_IO_H
