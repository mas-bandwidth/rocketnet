/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The scripted session target, on a
// real message server and a real message client over the loopback transport.
// The input is a script of operations -- send a message (fuzz picks the side,
// channel and size), tick, drop, duplicate, hold back, reorder, corrupt,
// inject -- and every packet on the wire comes from the real write paths, so
// the receivers never bail out early: the reliable window, block
// fragmentation and reassembly, resend, ack reconstruction, the sequenced
// and ordered delivery state and the receipts all run under a fuzz-chosen
// message stream on a fuzz-chosen hostile wire.
//
// THE INVARIANTS ARE THE DST'S (dst_checks.h, each mirroring a TLA+ module in
// proofs/tla/): channel c carries reliability type c, and every delivery is checked
// against what was sent -- ordered types in order and exactly once, reliable
// types exactly once, sequenced types never backwards, unreliable at most
// once, every message whole. After the script a quiet window runs with a
// clean wire while both sides keep sending, and every reliable message sent
// in it must arrive by the end (liveness). On top: nothing allocates after
// create, and every counter block is conserved.
//
// Unauthenticated damage (drops, duplicates, reordering, corruption, garbage
// from anywhere) can never excuse a broken guarantee, so it never switches a
// check off. The one operation that does is the authenticated injection,
// which seals fuzz plaintext under the live keys: that is the remote endpoint itself
// misbehaving, and a forged ack may legitimately end a resend. An input that
// uses it keeps the safety checks on deliveries it can attribute and drops
// the liveness check. A connection the script itself tears down (a sealed
// disconnect, or a long enough silence) also skips liveness; a script with
// neither, once connected (or from the start of a handshake with no wire fault
// or silence and timeout room left), whose wire was never silent either way
// for half the timeout before either side dropped (the quiet that follows
// never counts; client -> server, only session datagrams break a silence),
// must end connected, and an untainted client never fails before the timeout.
//
// INPUT: [selector][op]...
//   selector bit 4: start the script during the handshake
//   each op is one byte (op % 12) and its arguments:
//    0 tick: one clean step
//    1 client sends: [channel][u16 size]
//    2 server sends: [channel][u16 size]
//    3 faulty tick: per captured datagram, one byte: deliver, drop,
//      duplicate or hold back to a later step
//    4 drop every captured client -> server datagram
//    5 drop every captured server -> client datagram
//    6 duplicate every captured datagram, both ways
//    7 reverse both captured queues, then a clean step
//    8 corrupt: [direction][u16 position][xor]
//    9 inject garbage: [where][u16 length][bytes]
//   10 authenticated injection: [direction][type][skip][u16 length][plaintext]
//   11 silence: [ticks] steps with nothing delivered

#include "rocketnet_fuzz_pair.h"
#include "../dst_checks.h"

#include <filesystem>
#include <algorithm>
#include <string>
#include <vector>

#define ROCKETNET_FUZZ_SESSION_MAGIC       0xF7
#define ROCKETNET_FUZZ_SESSION_HEADER      8
#define ROCKETNET_FUZZ_SESSION_SERVER      0       // the dst session the server's slot 0 receives on
#define ROCKETNET_FUZZ_SESSION_CLIENT      16      // the dst session client 0 receives on
#define ROCKETNET_FUZZ_SESSION_QUIET_STEPS 300
#define ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS 10.0      // the pair's connect token timeout_seconds (rocketnet_fuzz_pair.h)

static struct rocketnet_fuzz_pair_t rocketnet_fuzz_session_pair;
static struct rocketnet_dst_check_state_t rocketnet_fuzz_session_checks;
static uint32_t rocketnet_fuzz_session_next[2][8];     // [direction][channel] next sequence
static bool rocketnet_fuzz_session_tainted;
static uint64_t rocketnet_fuzz_session_step;
static uint64_t rocketnet_fuzz_session_delivered_tally[2][ROCKETNET_FUZZ_NUM_CHANNELS];   // the generator's every-type check
// the time each way (0 client -> server, 1 server -> client) last carried a
// clean delivery, and the longest silence either way so far
static double rocketnet_fuzz_session_heard[2];
static double rocketnet_fuzz_session_dark;
// whether the pair has connected yet, whether a wire fault ran during the
// handshake before connecting, whether each side was connected after the last
// step, and whether an established side dropped: once connected, silence is
// measured from connect until any drop
static bool rocketnet_fuzz_session_ever_up;
static bool rocketnet_fuzz_session_handshake_faulted;
// when the server's slot 0 last came up before the pair connected: the server
// sets the slot's receive clock then, and a challenge response the client
// resends before it hears the server is not session activity, so it never
// winds that clock (rocketnet_server_protocol.cpp, "A response retransmission
// is not fresh session activity"). Silence is still measured from connect;
// only a drop that comes before any client -> server datagram was delivered
// after connect measures the client -> server silence from here, since
// nothing since the slot came up can have wound the server's clock.
static double rocketnet_fuzz_session_server_up_time;
static bool rocketnet_fuzz_session_c2s_since_connect;
static bool rocketnet_fuzz_session_was_up[2];     // [0] the client CONNECTED, [1] the server's slot 0 connected
static bool rocketnet_fuzz_session_went_down;
static double rocketnet_fuzz_session_connect_time;

// the seed generator's negative control for the end-connected check, never
// set by a fuzzer run: plant_drop has the server free slot 0 one second after
// the first client -> server delivery past connect, a drop on a clean wire the
// oracle must catch; witness makes that check record its verdict here rather
// than abort, so the generator can require that it fails
static bool rocketnet_fuzz_session_plant_drop;
static bool rocketnet_fuzz_session_planted;
static double rocketnet_fuzz_session_first_c2s_time;
static bool rocketnet_fuzz_session_witness;
static bool rocketnet_fuzz_session_witness_failed;
static double rocketnet_fuzz_session_script_end;     // when the script's ops ended and the quiet window began
static bool rocketnet_fuzz_session_in_script;        // the script's ops are running, not the quiet window
static bool rocketnet_fuzz_session_drop_in_script;   // the drop, if any, came while the script's ops ran

// client -> server deliveries after connect, inside the script and before any
// drop, by the path that made them: the controls require the path they test
enum
{
    ROCKETNET_FUZZ_SESSION_C2S_CLEAN,          // heard_from: a clean step, op 4/5/6/7, op 8 on the other way
    ROCKETNET_FUZZ_SESSION_C2S_FAULTY,         // op 3's deliver or duplicate choice
    ROCKETNET_FUZZ_SESSION_C2S_CORRUPTING,     // op 8 corrupting the client -> server way
    ROCKETNET_FUZZ_SESSION_C2S_PATHS
};
static uint64_t rocketnet_fuzz_session_c2s_by_path[ROCKETNET_FUZZ_SESSION_C2S_PATHS];

// whether a client -> server datagram can wind the server's receive clock for
// a connected slot: a session type (keep-alive, payload, disconnect, ack,
// probe). A connection response cannot: the server leaves a connected slot's
// receive time where it is on a retransmitted response
// (rocketnet_server_protocol.cpp, "A response retransmission is not fresh
// session activity"; proofs/tla/ServerConnection.tla
// RefreshConnectedOnResponse), and the client's last responses are still on
// the wire in the step it connects. The type byte is in the clear
// (rocketnet_prefilter_check).
static bool rocketnet_fuzz_session_winds_server( const struct rocketnet_fuzz_datagram_t * d )
{
    if ( d->bytes < 1 )
    {
        return false;
    }
    const uint8_t type = d->data[0];
    return type == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET || type == ROCKETNET_CONNECTION_PAYLOAD_PACKET ||
           type == ROCKETNET_CONNECTION_DISCONNECT_PACKET || type == ROCKETNET_CONNECTION_ACK_PACKET ||
           type == ROCKETNET_CONNECTION_PROBE_PACKET;
}

// a client -> server session datagram (rocketnet_fuzz_session_winds_server)
// delivered after connect, by any path (clean, faulty, corrupting): the server
// may have wound its receive clock, so a drop no longer measures the client
// -> server silence from the slot coming up. Every path that delivers client
// -> server session traffic calls this.
static void rocketnet_fuzz_session_c2s_delivered( const struct rocketnet_fuzz_pair_t * pair, int path )
{
    if ( !rocketnet_fuzz_session_ever_up || rocketnet_fuzz_session_went_down )
    {
        return;
    }
    if ( rocketnet_fuzz_session_in_script )
    {
        rocketnet_fuzz_session_c2s_by_path[path]++;
    }
    if ( !rocketnet_fuzz_session_c2s_since_connect )
    {
        rocketnet_fuzz_session_c2s_since_connect = true;
        rocketnet_fuzz_session_first_c2s_time = pair->time;
    }
}

// the silence one way (0 client -> server, 1 server -> client) up to now, kept
// when it is the longest so far; compared by hand, since windows.h defines max
static void rocketnet_fuzz_session_note_silence( const struct rocketnet_fuzz_pair_t * pair, int direction )
{
    const double silence = pair->time - rocketnet_fuzz_session_heard[direction];
    if ( silence > rocketnet_fuzz_session_dark )
    {
        rocketnet_fuzz_session_dark = silence;
    }
}

static int rocketnet_fuzz_session_stream_index( int session, int channel )
{
    return rocketnet_dst_check_stream_index( session, channel, channel );
}

// the checks' state, reset for the streams this target uses only: the full
// table is tens of megabytes, and two sessions of eight streams are in play
static void rocketnet_fuzz_session_checks_reset()
{
    struct rocketnet_dst_check_state_t * st = &rocketnet_fuzz_session_checks;
    memset( st, 0, offsetof( struct rocketnet_dst_check_state_t, stream ) );

    const size_t tail = offsetof( struct rocketnet_dst_check_state_t, slot_client_id );
    memset( (uint8_t *) st + tail, 0, sizeof( *st ) - tail );

    for ( int channel = 0; channel < ROCKETNET_FUZZ_NUM_CHANNELS; channel++ )
    {
        memset( &st->stream[rocketnet_fuzz_session_stream_index( ROCKETNET_FUZZ_SESSION_SERVER, channel )], 0, sizeof( st->stream[0] ) );
        memset( &st->stream[rocketnet_fuzz_session_stream_index( ROCKETNET_FUZZ_SESSION_CLIENT, channel )], 0, sizeof( st->stream[0] ) );
    }

    memset( rocketnet_fuzz_session_next, 0, sizeof( rocketnet_fuzz_session_next ) );
    rocketnet_fuzz_session_tainted = false;
    rocketnet_fuzz_session_step = 0;
}

static void rocketnet_fuzz_session_fill( uint8_t * out, int bytes, int direction, int channel, uint32_t sequence )
{
    out[0] = ROCKETNET_FUZZ_SESSION_MAGIC;
    out[1] = (uint8_t) direction;
    out[2] = (uint8_t) channel;
    out[3] = (uint8_t) channel;         // the type: channel c carries reliability c
    memcpy( out + 4, &sequence, 4 );

    for ( int i = ROCKETNET_FUZZ_SESSION_HEADER; i < bytes; i++ )
    {
        out[i] = (uint8_t) ( sequence * 31u + (uint32_t) i );
    }
}

// direction 0: client -> server; 1: server -> client
static void rocketnet_fuzz_session_send( struct rocketnet_fuzz_pair_t * pair, int direction, int channel, int bytes )
{
    channel %= ROCKETNET_FUZZ_NUM_CHANNELS;

    if ( bytes < ROCKETNET_FUZZ_SESSION_HEADER )
    {
        bytes = ROCKETNET_FUZZ_SESSION_HEADER;
    }

    if ( bytes > ROCKETNET_FUZZ_MAX_MESSAGE_BYTES )
    {
        bytes = ROCKETNET_FUZZ_MAX_MESSAGE_BYTES;
    }

    if ( direction == 0 && rocketnet_message_client_state( pair->client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return;
    }
    if ( direction == 1 && !rocketnet_message_server_client_connected( pair->server, 0 ) )
    {
        return;
    }

    const uint32_t sequence = rocketnet_fuzz_session_next[direction][channel];

    uint8_t * out = direction == 0 ? rocketnet_message_client_start( pair->client, channel, channel, bytes )
                                   : rocketnet_message_server_start( pair->server, 0, channel, channel, bytes );
    if ( !out )
    {
        return;     // a full send queue refuses; nothing was sent
    }
    rocketnet_fuzz_session_fill( out, bytes, direction, channel, sequence );
    const uint32_t id = direction == 0 ? rocketnet_message_client_finish( pair->client, bytes )
                                       : rocketnet_message_server_finish( pair->server, 0, bytes );
    if ( id == 0 )
    {
        return;
    }
    rocketnet_fuzz_session_next[direction][channel] = sequence + 1;

    const int session = direction == 0 ? ROCKETNET_FUZZ_SESSION_SERVER : ROCKETNET_FUZZ_SESSION_CLIENT;
    rocketnet_dst_check_sent( &rocketnet_fuzz_session_checks, pair->time, session, channel, channel, sequence, 1, 1, 0, bytes );
}

// ordered and sequenced types are delivered on their send's channel; the
// others ignore the channel and are delivered on channel 0 (rocketnet.h)
static int rocketnet_fuzz_session_delivery_channel( int type )
{
    const bool channelled = type == ROCKETNET_RELIABILITY_UNRELIABLE_SEQUENCED || type == ROCKETNET_RELIABILITY_RELIABLE_ORDERED ||
                            type == ROCKETNET_RELIABILITY_RELIABLE_SEQUENCED || type == ROCKETNET_RELIABILITY_RELIABLE_ORDERED_WITH_ACK_RECEIPT;
    return channelled ? type : 0;
}

static void rocketnet_fuzz_session_delivered( struct rocketnet_fuzz_pair_t * pair, int direction, int delivered_channel, const uint8_t * data, int bytes )
{
    struct rocketnet_dst_check_state_t * st = &rocketnet_fuzz_session_checks;

    rocketnet_fuzz_pair_require( delivered_channel >= 0 && delivered_channel < ROCKETNET_FUZZ_NUM_CHANNELS, "a delivery names a configured channel" );
    rocketnet_fuzz_pair_require( bytes >= 0 && bytes <= ROCKETNET_FUZZ_MAX_MESSAGE_BYTES, "a delivery is within max_message_bytes" );

    const int channel = bytes >= ROCKETNET_FUZZ_SESSION_HEADER ? data[2] : -1;

    const bool ours = bytes >= ROCKETNET_FUZZ_SESSION_HEADER && data[0] == ROCKETNET_FUZZ_SESSION_MAGIC && data[1] == direction &&
                      channel < ROCKETNET_FUZZ_NUM_CHANNELS && data[3] == channel &&
                      delivered_channel == rocketnet_fuzz_session_delivery_channel( channel );

    if ( !ours )
    {
        // only an authenticated injection can put a message on the wire that
        // the script did not send

        rocketnet_fuzz_pair_require( rocketnet_fuzz_session_tainted, "every delivery was sent" );
        return;
    }

    uint32_t sequence = 0;
    memcpy( &sequence, data + 4, 4 );

    bool intact = sequence < rocketnet_fuzz_session_next[direction][channel];
    for ( int i = ROCKETNET_FUZZ_SESSION_HEADER; i < bytes && intact; i++ )
    {
        intact = data[i] == (uint8_t) ( sequence * 31u + (uint32_t) i );
    }

    if ( !intact )
    {
        rocketnet_fuzz_pair_require( rocketnet_fuzz_session_tainted, "every delivery is a message that was sent, byte for byte" );
        return;
    }

    if ( rocketnet_fuzz_session_tainted )
    {
        return;     // a forged sender can repeat a real message's bytes; the safety rows assume an honest one
    }

    const int session = direction == 0 ? ROCKETNET_FUZZ_SESSION_SERVER : ROCKETNET_FUZZ_SESSION_CLIENT;

    st->step = rocketnet_fuzz_session_step;
    rocketnet_fuzz_session_delivered_tally[direction][channel]++;
    rocketnet_dst_check_delivery( st, pair->time, session, channel, channel, sequence, 1, 0, 1, 0, bytes, 1, 0 );
    if ( st->failed )
    {
        fprintf( stderr, "fuzz oracle failed: dst check %s: %s\n", st->check, st->detail );
        abort();
    }
}

static void rocketnet_fuzz_session_receive( struct rocketnet_fuzz_pair_t * pair )
{
    const uint8_t * data = NULL;
    int bytes = 0;
    int channel = 0;
    int client_index = 0;
    while ( rocketnet_message_server_receive( pair->server, &client_index, &channel, &data, &bytes ) )
    {
        rocketnet_fuzz_pair_require( client_index == 0, "a delivery names the one client slot" );
        rocketnet_fuzz_session_delivered( pair, 0, channel, data, bytes );
        rocketnet_message_server_release( pair->server, data );
    }

    while ( rocketnet_message_client_receive( pair->client, &channel, &data, &bytes ) )
    {
        rocketnet_fuzz_session_delivered( pair, 1, channel, data, bytes );
        rocketnet_message_client_release( pair->client, data );
    }
}

// one step without the wire delivering: the caller decides what moves
static void rocketnet_fuzz_session_update( struct rocketnet_fuzz_pair_t * pair, double dt )
{
    rocketnet_fuzz_session_step++;
    pair->time += dt;
    rocketnet_fuzz_pair_server_update( pair );
    rocketnet_fuzz_pair_client_update( pair );
    rocketnet_fuzz_session_receive( pair );
    rocketnet_fuzz_pair_send( pair );
    rocketnet_fuzz_pair_check_no_allocation( pair );

    const int client_state = rocketnet_message_client_state( pair->client );
    if ( !rocketnet_fuzz_session_tainted && !rocketnet_fuzz_session_ever_up &&
         client_state < ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        rocketnet_fuzz_pair_require( pair->time - ROCKETNET_FUZZ_START_TIME >= ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS,
                                     "an untainted handshake never fails before timeout_seconds" );
    }

    bool up[2] = { client_state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED, rocketnet_message_server_client_connected( pair->server, 0 ) != 0 };
    if ( !rocketnet_fuzz_session_ever_up && up[1] && !rocketnet_fuzz_session_was_up[1] )
    {
        rocketnet_fuzz_session_server_up_time = pair->time;
    }
    if ( !rocketnet_fuzz_session_ever_up && up[0] && up[1] )
    {
        rocketnet_fuzz_session_ever_up = true;
        rocketnet_fuzz_session_connect_time = pair->time;
        rocketnet_fuzz_session_heard[0] = pair->time;
        rocketnet_fuzz_session_heard[1] = pair->time;
        rocketnet_fuzz_session_dark = 0.0;
    }

    if ( rocketnet_fuzz_session_plant_drop && !rocketnet_fuzz_session_planted && !rocketnet_fuzz_session_went_down &&
         rocketnet_fuzz_session_c2s_since_connect && pair->time >= rocketnet_fuzz_session_first_c2s_time + 1.0 )
    {
        rocketnet_fuzz_session_planted = true;
        rocketnet_server_transport_disconnect_client( pair->transport, 0 );
        up[1] = rocketnet_message_server_client_connected( pair->server, 0 ) != 0;
    }

    // an established side dropping (the client leaving CONNECTED, the server
    // freeing slot 0): the longest silence either way since connect is the one
    // that has to account for it, so it is taken here and frozen
    const bool dropped = rocketnet_fuzz_session_ever_up &&
                         ( ( rocketnet_fuzz_session_was_up[0] && !up[0] ) || ( rocketnet_fuzz_session_was_up[1] && !up[1] ) );
    if ( dropped && !rocketnet_fuzz_session_went_down )
    {
        rocketnet_fuzz_session_went_down = true;
        rocketnet_fuzz_session_drop_in_script = rocketnet_fuzz_session_in_script;

        // the server's receive clock was set when its slot came up, which
        // can be long before the client connected: with no client -> server
        // datagram delivered since connect, nothing has wound it since, so
        // that is where the client -> server silence starts
        if ( !rocketnet_fuzz_session_c2s_since_connect )
        {
            rocketnet_fuzz_session_heard[0] = rocketnet_fuzz_session_server_up_time;
        }
        for ( int direction = 0; direction < 2; direction++ )
        {
            rocketnet_fuzz_session_note_silence( pair, direction );
        }
    }
    rocketnet_fuzz_session_was_up[0] = up[0];
    rocketnet_fuzz_session_was_up[1] = up[1];
}

// the wire delivering everything captured one way (0 client -> server, 1
// server -> client), at least one datagram: the receiver hears the sender now.
// The time since the last such delivery is a silence, measured only until a
// drop (rocketnet_fuzz_session_update), so a drop cannot excuse itself with
// the quiet it causes; the longest is kept. Client -> server, the server hears
// only a session datagram: connection responses alone leave that way silent
static void rocketnet_fuzz_session_heard_from( const struct rocketnet_fuzz_pair_t * pair, int direction )
{
    const struct rocketnet_fuzz_ring_t * ring = direction == 0 ? &pair->c2s : &pair->s2c;
    if ( ring->count == 0 || !rocketnet_fuzz_session_ever_up || rocketnet_fuzz_session_went_down )
    {
        return;
    }
    bool heard = direction == 1;
    for ( int i = 0; i < ring->count && !heard; i++ )
    {
        heard = rocketnet_fuzz_session_winds_server( &ring->packet[i] );
    }
    if ( !heard )
    {
        return;
    }
    rocketnet_fuzz_session_note_silence( pair, direction );
    rocketnet_fuzz_session_heard[direction] = pair->time;
    if ( direction == 0 )
    {
        rocketnet_fuzz_session_c2s_delivered( pair, ROCKETNET_FUZZ_SESSION_C2S_CLEAN );
    }
}

// every captured datagram delivered both ways, clean
static void rocketnet_fuzz_session_deliver_all( struct rocketnet_fuzz_pair_t * pair )
{
    rocketnet_fuzz_session_heard_from( pair, 0 );
    rocketnet_fuzz_session_heard_from( pair, 1 );
    rocketnet_fuzz_pair_deliver_all( pair );
}

static void rocketnet_fuzz_session_clean_step( struct rocketnet_fuzz_pair_t * pair )
{
    rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
    rocketnet_fuzz_session_deliver_all( pair );
}

static void rocketnet_fuzz_session_faulty_step( struct rocketnet_fuzz_pair_t * pair, struct rocketnet_fuzz_cursor_t * cursor )
{
    rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );

    // client -> server, then server -> client: each datagram takes one decision

    for ( int pass = 0; pass < 2; pass++ )
    {
        struct rocketnet_fuzz_ring_t * ring = pass == 0 ? &pair->c2s : &pair->s2c;
        int i = 0;
        const int count = ring->count;
        for ( int k = 0; k < count && i < ring->count; k++ )
        {
            const uint8_t decision = rocketnet_fuzz_u8( cursor ) & 3;
            if ( pass == 0 && ( decision == 0 || decision == 2 ) && rocketnet_fuzz_session_winds_server( &ring->packet[i] ) )
            {
                rocketnet_fuzz_session_c2s_delivered( pair, ROCKETNET_FUZZ_SESSION_C2S_FAULTY );
            }
            if ( decision == 0 )            // deliver
            {
                pass == 0 ? rocketnet_fuzz_pair_deliver_c2s( pair, i ) : rocketnet_fuzz_pair_deliver_s2c( pair, i );
            }
            else if ( decision == 1 )       // drop
            {
                rocketnet_fuzz_ring_remove( ring, i );
            }
            else if ( decision == 2 )       // duplicate: one copy now, the other stays for a later step
            {
                struct rocketnet_fuzz_datagram_t copy = ring->packet[i];

                pass == 0 ? rocketnet_fuzz_pair_deliver_c2s( pair, i ) : rocketnet_fuzz_pair_deliver_s2c( pair, i );
                rocketnet_fuzz_ring_push( ring, &copy.from, copy.data, copy.bytes );
            }
            else                            // hold back: it is delivered after what comes later
            {
                i++;
            }
        }
    }
}

static void rocketnet_fuzz_session_duplicate_all( struct rocketnet_fuzz_pair_t * pair )
{
    for ( int pass = 0; pass < 2; pass++ )
    {
        struct rocketnet_fuzz_ring_t * ring = pass == 0 ? &pair->c2s : &pair->s2c;
        const int count = ring->count;
        for ( int i = 0; i < count; i++ )
        {
            struct rocketnet_fuzz_datagram_t copy = ring->packet[i];
            rocketnet_fuzz_ring_push( ring, &copy.from, copy.data, copy.bytes );
        }
    }
}

static void rocketnet_fuzz_session_reverse( struct rocketnet_fuzz_ring_t * ring )
{
    for ( int i = 0, j = ring->count - 1; i < j; i++, j-- )
    {
        struct rocketnet_fuzz_datagram_t t = ring->packet[i];

        ring->packet[i] = ring->packet[j];
        ring->packet[j] = t;
    }
}

static const uint8_t rocketnet_fuzz_session_sealed_types[] = {
    ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_CONNECTION_DISCONNECT_PACKET,
    ROCKETNET_CONNECTION_ACK_PACKET
};

static uint64_t rocketnet_fuzz_session_run( const uint8_t * data, size_t size )
{
    if ( size < 1 )
    {
        return 0;
    }

    struct rocketnet_fuzz_cursor_t cursor = { data, size, 0 };
    const uint8_t selector = rocketnet_fuzz_u8( &cursor );

    struct rocketnet_fuzz_pair_t * pair = &rocketnet_fuzz_session_pair;
    rocketnet_fuzz_pair_acquire( pair, ( selector & 0x10 ) == 0 );
    rocketnet_fuzz_session_checks_reset();
    rocketnet_fuzz_session_heard[0] = pair->time;
    rocketnet_fuzz_session_heard[1] = pair->time;
    rocketnet_fuzz_session_dark = 0.0;
    rocketnet_fuzz_session_was_up[0] = rocketnet_message_client_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED;
    rocketnet_fuzz_session_was_up[1] = rocketnet_message_server_client_connected( pair->server, 0 ) != 0;
    rocketnet_fuzz_session_ever_up = rocketnet_fuzz_session_was_up[0] && rocketnet_fuzz_session_was_up[1];
    rocketnet_fuzz_session_server_up_time = pair->time;
    rocketnet_fuzz_session_c2s_since_connect = false;
    rocketnet_fuzz_session_connect_time = pair->time;
    rocketnet_fuzz_session_first_c2s_time = pair->time;
    rocketnet_fuzz_session_planted = false;
    rocketnet_fuzz_session_witness_failed = false;
    rocketnet_fuzz_session_in_script = true;
    rocketnet_fuzz_session_drop_in_script = false;
    memset( rocketnet_fuzz_session_c2s_by_path, 0, sizeof( rocketnet_fuzz_session_c2s_by_path ) );
    rocketnet_fuzz_session_handshake_faulted = false;
    rocketnet_fuzz_session_went_down = false;

    static uint8_t buffer[ROCKETNET_RECEIVE_CEILING];
    static uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    for ( int ops = 0; ops < 1024 && rocketnet_fuzz_more( &cursor ); ops++ )
    {
        const int op = rocketnet_fuzz_u8( &cursor ) % 12;
        // a silence (op 11) drops everything both ways, so in the handshake it
        // is a wire fault like ops 3 to 9: the server's half-open mapping keeps
        // its fixed handshake deadline (TRANSPORT.md t12 rule 14,
        // handshake_deadline_seconds 5 by default; proofs/tla/ServerConnection.tla
        // Expired), and a silence across it leaves the client answering a
        // challenge no server holds until its own timeout
        if ( !rocketnet_fuzz_session_ever_up && ( ( op >= 3 && op <= 9 ) || op == 11 ) )
        {
            rocketnet_fuzz_session_handshake_faulted = true;
        }
        switch ( op )
        {
            case 0:
                rocketnet_fuzz_session_clean_step( pair );
                break;

            case 1:
            case 2:
            {
                const int direction = op == 1 ? 0 : 1;
                const int channel = rocketnet_fuzz_u8( &cursor );
                const int bytes = rocketnet_fuzz_u16( &cursor ) % ( ROCKETNET_FUZZ_MAX_MESSAGE_BYTES + 1 );
                rocketnet_fuzz_session_send( pair, direction, channel, bytes );
                break;
            }

            case 3:
                rocketnet_fuzz_session_faulty_step( pair, &cursor );
                break;

            case 4:
                rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
                pair->c2s.count = 0;
                rocketnet_fuzz_session_deliver_all( pair );
                break;

            case 5:
                rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
                pair->s2c.count = 0;
                rocketnet_fuzz_session_deliver_all( pair );
                break;

            case 6:
                rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
                rocketnet_fuzz_session_duplicate_all( pair );
                rocketnet_fuzz_session_deliver_all( pair );
                break;

            case 7:
                rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
                rocketnet_fuzz_session_reverse( &pair->c2s );
                rocketnet_fuzz_session_reverse( &pair->s2c );
                rocketnet_fuzz_session_deliver_all( pair );
                break;

            case 8:
            {
                const uint8_t direction = rocketnet_fuzz_u8( &cursor );
                const uint16_t position = rocketnet_fuzz_u16( &cursor );
                const uint8_t mask = rocketnet_fuzz_u8( &cursor );

                rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );

                struct rocketnet_fuzz_ring_t * ring = ( direction & 1 ) ? &pair->s2c : &pair->c2s;
                if ( ring->count > 0 )
                {
                    struct rocketnet_fuzz_datagram_t * d = &ring->packet[( direction >> 1 ) % ring->count];
                    d->data[position % d->bytes] ^= mask;
                }

                // the corrupted way counts as silent this step, but what it
                // carries is still delivered client -> server when that is
                // the corrupted way. Only an intact datagram can wind the
                // server's receive clock: the corrupted one fails
                // authentication, so only a session datagram other than the
                // one under a nonzero mask can wind it
                rocketnet_fuzz_session_heard_from( pair, ( direction & 1 ) ? 0 : 1 );
                if ( ( direction & 1 ) == 0 )
                {
                    bool winds = false;
                    for ( int i = 0; i < pair->c2s.count && !winds; i++ )
                    {
                        winds = ( mask == 0 || i != ( direction >> 1 ) % pair->c2s.count ) &&
                                rocketnet_fuzz_session_winds_server( &pair->c2s.packet[i] );
                    }
                    if ( winds )
                    {
                        rocketnet_fuzz_session_c2s_delivered( pair, ROCKETNET_FUZZ_SESSION_C2S_CORRUPTING );
                    }
                }
                rocketnet_fuzz_pair_deliver_all( pair );
                break;
            }

            case 9:
            {
                const uint8_t where = rocketnet_fuzz_u8( &cursor );
                int length = rocketnet_fuzz_u16( &cursor ) % ( ROCKETNET_RECEIVE_CEILING + 1 );
                for ( int i = 0; i < length; i++ )
                {
                    buffer[i] = rocketnet_fuzz_u8( &cursor );
                }

                // a zero length injects one zero byte, never a byte a previous
                // input left in the static buffer: an input replays the same
                // whatever ran before it
                if ( length < 1 )
                {
                    buffer[0] = 0;
                    length = 1;
                }

                switch ( where % 3 )
                {
                    case 0: rocketnet_fuzz_pair_inject_c2s( pair, false, buffer, length ); break;
                    case 1: rocketnet_fuzz_pair_inject_c2s( pair, true, buffer, length ); break;
                    case 2: rocketnet_fuzz_pair_inject_s2c( pair, buffer, length ); break;
                }

                rocketnet_fuzz_session_clean_step( pair );
                break;
            }

            case 10:
            {
                const uint8_t direction = rocketnet_fuzz_u8( &cursor );
                const uint8_t type = rocketnet_fuzz_session_sealed_types[rocketnet_fuzz_u8( &cursor ) % sizeof( rocketnet_fuzz_session_sealed_types )];
                const int skip = rocketnet_fuzz_u8( &cursor ) % 64;
                int length = rocketnet_fuzz_u16( &cursor ) % ( ROCKETNET_MAX_PACKET_PAYLOAD_BYTES + 1 );
                for ( int i = 0; i < length; i++ )
                {
                    buffer[i] = rocketnet_fuzz_u8( &cursor );
                }

                rocketnet_fuzz_session_tainted = true;
                const int bytes = ( direction & 1 ) ? rocketnet_fuzz_pair_seal_s2c( pair, type, skip, buffer, length, packet )
                                                    : rocketnet_fuzz_pair_seal_c2s( pair, type, skip, buffer, length, packet );

                if ( bytes > 0 )
                {
                    if ( direction & 1 )
                    {
                        rocketnet_fuzz_pair_inject_s2c( pair, packet, bytes );
                    }
                    else
                    {
                        rocketnet_fuzz_pair_inject_c2s( pair, true, packet, bytes );
                    }
                }

                rocketnet_fuzz_session_clean_step( pair );
                break;
            }

            case 11:
            {
                const int ticks = 1 + rocketnet_fuzz_u8( &cursor ) % 64;
                for ( int t = 0; t < ticks; t++ )
                {
                    rocketnet_fuzz_session_update( pair, ROCKETNET_FUZZ_DT );
                    pair->c2s.count = 0;
                    pair->s2c.count = 0;
                }

                break;
            }
        }
    }

    // the quiet window: a clean wire, both sides still sending, and every
    // reliable message sent in it due by the end

    const double before_quiet = pair->time;
    rocketnet_fuzz_session_script_end = before_quiet;
    rocketnet_fuzz_session_in_script = false;

    rocketnet_dst_check_settle( &rocketnet_fuzz_session_checks );

    for ( int step = 0; step < ROCKETNET_FUZZ_SESSION_QUIET_STEPS; step++ )
    {
        if ( step < ROCKETNET_FUZZ_SESSION_QUIET_STEPS - 100 )
        {
            rocketnet_fuzz_session_send( pair, 0, step % ROCKETNET_FUZZ_NUM_CHANNELS, 16 + step % 64 );
            rocketnet_fuzz_session_send( pair, 1, ( step + 3 ) % ROCKETNET_FUZZ_NUM_CHANNELS, 16 + step % 64 );
        }

        rocketnet_fuzz_session_clean_step( pair );
    }

    // the longest silence either way since connect, to the end of the quiet
    // window; when an established connection dropped, the silence that counts
    // is the one before the drop (rocketnet_fuzz_session_update), not the quiet
    // the drop itself caused
    for ( int direction = 0; direction < 2 && rocketnet_fuzz_session_ever_up && !rocketnet_fuzz_session_went_down; direction++ )
    {
        rocketnet_fuzz_session_note_silence( pair, direction );
    }

    // an untainted script that either connected (and never went silent either
    // way for half the token's timeout before any drop) or started in an
    // unfaulted handshake with timeout room left must end connected, so an
    // unexpected disconnect cannot switch the liveness check below off
    const bool live = rocketnet_fuzz_pair_connected( pair );
    const bool unfaulted_handshake_due = !rocketnet_fuzz_session_ever_up && !rocketnet_fuzz_session_handshake_faulted &&
                                         before_quiet <= ROCKETNET_FUZZ_START_TIME + ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS - 0.5;
    if ( !rocketnet_fuzz_session_tainted &&
         ( unfaulted_handshake_due || ( rocketnet_fuzz_session_ever_up && rocketnet_fuzz_session_dark < 0.5 * ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS ) ) )
    {
        if ( rocketnet_fuzz_session_witness )
        {
            rocketnet_fuzz_session_witness_failed = !live;
        }
        else
        {
            rocketnet_fuzz_pair_require( live, "a script that never silenced the wire for half the timeout ends connected" );
        }
    }
    if ( live && !rocketnet_fuzz_session_tainted )
    {
        int session_live[ROCKETNET_DST_CHECK_MAX_SESSIONS];
        uint64_t live_identity[ROCKETNET_DST_CHECK_MAX_SESSIONS];
        memset( session_live, 0, sizeof( session_live ) );
        memset( live_identity, 0, sizeof( live_identity ) );
        session_live[ROCKETNET_FUZZ_SESSION_SERVER] = 1;
        session_live[ROCKETNET_FUZZ_SESSION_CLIENT] = 1;
        live_identity[ROCKETNET_FUZZ_SESSION_SERVER] = 1;
        live_identity[ROCKETNET_FUZZ_SESSION_CLIENT] = 1;
        rocketnet_dst_check_end( &rocketnet_fuzz_session_checks, pair->time, session_live, live_identity );
        if ( rocketnet_fuzz_session_checks.failed )
        {
            fprintf( stderr, "fuzz oracle failed: dst check %s: %s\n", rocketnet_fuzz_session_checks.check, rocketnet_fuzz_session_checks.detail );
            abort();
        }
    }

    char report[240];
    rocketnet_fuzz_pair_require( rocketnet_counters_conserved( &pair->transport->counters, report, sizeof( report ) ) != 0, "the server transport's counters are conserved" );
    rocketnet_fuzz_pair_require( rocketnet_counters_conserved( rocketnet_message_server_counters( pair->server ), report, sizeof( report ) ) != 0, "the message server's counters are conserved" );
    rocketnet_fuzz_pair_require( rocketnet_counters_conserved( rocketnet_message_client_counters( pair->client ), report, sizeof( report ) ) != 0, "the message client's counters are conserved" );
    rocketnet_fuzz_pair_require( rocketnet_counters_conserved( rocketnet_fuzz_pair_client_counters( pair ), report, sizeof( report ) ) != 0, "the client transport's counters are conserved" );
    rocketnet_fuzz_pair_check_no_allocation( pair );
    return rocketnet_fuzz_pair_fingerprint( pair );
}

// -----------------------------------------------------------------------
//  the seed generator (ROCKETNET_FUZZ_SEED_DIR=<dir>, rocketnet_fuzz_pair.h)
//
// Scripts, not packets: every op of the script language at least once, each
// with legitimate traffic around it -- every reliability type on its channel
// both ways, small and block-fragmented sizes, each wire fault, a silence,
// and garbage injected from each of the three places, the garbage being the
// committed wire corpus (ROCKETNET_FUZZ_SEED_FROM=tests/fuzz/corpus) rather than
// anything written here. Every script must replay clean through this target,
// and together they must deliver every reliability type in both directions.
// -----------------------------------------------------------------------

static void rocketnet_fuzz_session_op_send( std::vector<uint8_t> & s, int direction, int channel, int bytes )
{
    s.push_back( (uint8_t) ( direction == 0 ? 1 : 2 ) );
    s.push_back( (uint8_t) channel );
    s.push_back( (uint8_t) ( bytes & 0xFF ) );
    s.push_back( (uint8_t) ( bytes >> 8 ) );
}

static void rocketnet_fuzz_session_traffic( std::vector<uint8_t> & s, int bytes )
{
    for ( int channel = 0; channel < ROCKETNET_FUZZ_NUM_CHANNELS; channel++ )
    {
        rocketnet_fuzz_session_op_send( s, 0, channel, bytes + channel );
        rocketnet_fuzz_session_op_send( s, 1, channel, bytes + 2 * channel );
        s.push_back( 0 );
    }
}

// the late connect's start: in the handshake, clean steps until the server's
// slot is up, then silence both ways for 9 * 64 steps (5.76 s)
static void rocketnet_fuzz_session_late_prefix( std::vector<uint8_t> & s, int clean )
{
    s.assign( 1, 0x10 );

    for ( int i = 0; i < clean; i++ )
    {
        s.push_back( 0 );
    }

    for ( int i = 0; i < 9; i++ )
    {
        s.push_back( 11 );
        s.push_back( 63 );
    }
}

// a negative control: the script run with the server freeing slot 0 one
// second after the first client -> server delivery past connect, on a clean
// wire. It must be a real late connect (connect at least half the timeout
// after the slot came up) whose client -> server traffic after connect, inside
// the script and before the planted drop, went only by the path under test
// (at least one delivery by it, none by any other), or it proves nothing; then
// the end-connected check must fail. False, with the reason printed,
// otherwise: each precondition has its own message, apart from the verdict's.
static bool rocketnet_fuzz_session_planted_drop_fails( const char * name, const std::vector<uint8_t> & script, int path )
{
    static const char * const path_names[ROCKETNET_FUZZ_SESSION_C2S_PATHS] = { "clean", "faulty (op 3)", "corrupting (op 8)" };

    rocketnet_fuzz_session_plant_drop = true;
    rocketnet_fuzz_session_witness = true;
    rocketnet_fuzz_session_run( script.data(), script.size() );
    rocketnet_fuzz_session_plant_drop = false;
    rocketnet_fuzz_session_witness = false;

    bool ok = true;
    const double lateness = rocketnet_fuzz_session_connect_time - rocketnet_fuzz_session_server_up_time;
    if ( !rocketnet_fuzz_session_ever_up )
    {
        fprintf( stderr, "seed generator: %s: control precondition: the pair never connected\n", name );
        return false;
    }
    if ( lateness < 0.5 * ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS )
    {
        fprintf( stderr, "seed generator: %s: control precondition: connect came %.2f s after the slot, not a late connect\n", name, lateness );
        ok = false;
    }
    for ( int p = 0; p < ROCKETNET_FUZZ_SESSION_C2S_PATHS; p++ )
    {
        const uint64_t count = rocketnet_fuzz_session_c2s_by_path[p];
        if ( p == path && count == 0 )
        {
            fprintf( stderr, "seed generator: %s: control precondition: no %s client -> server delivery after connect in the script\n", name, path_names[p] );
            ok = false;
        }
        if ( p != path && count != 0 )
        {
            fprintf( stderr, "seed generator: %s: control precondition: %llu %s client -> server deliveries after connect, where only %s may deliver\n",
                     name, (unsigned long long) count, path_names[p], path_names[path] );
            ok = false;
        }
    }
    if ( !rocketnet_fuzz_session_planted || !rocketnet_fuzz_session_went_down )
    {
        fprintf( stderr, "seed generator: %s: control precondition: the planted drop did not happen (planted %d, dropped %d)\n",
                 name, (int) rocketnet_fuzz_session_planted, (int) rocketnet_fuzz_session_went_down );
        ok = false;
    }
    else if ( !rocketnet_fuzz_session_drop_in_script )
    {
        // a drop in the quiet window follows its clean steps, which would
        // record a delivery by another path first
        fprintf( stderr, "seed generator: %s: control precondition: the planted drop came after the script, in the quiet window\n", name );
        ok = false;
    }
    if ( !ok )
    {
        return false;
    }
    if ( !rocketnet_fuzz_session_witness_failed )
    {
        fprintf( stderr, "seed generator: %s: the end-connected check passed an early drop after a late connect and %s traffic\n", name, path_names[path] );
        return false;
    }
    return true;
}

static bool rocketnet_fuzz_session_generate( const char * dir )
{
    struct named_t
    {
        std::string name;
        std::vector<uint8_t> script;
    };

    std::vector<named_t> seeds;

    {
        named_t n = { "every_type_small", { 0x00 } };
        rocketnet_fuzz_session_traffic( n.script, 16 );
        seeds.push_back( n );
    }
    {
        named_t n = { "every_type_blocks", { 0x00 } };
        rocketnet_fuzz_session_traffic( n.script, 6000 );
        seeds.push_back( n );
    }
    {
        named_t n = { "handshake_start", { 0x10 } };

        for ( int i = 0; i < 40; i++ )
        {
            n.script.push_back( 0 );
        }

        rocketnet_fuzz_session_traffic( n.script, 64 );
        seeds.push_back( n );
    }
    {
        // the faulty tick, each decision in turn: deliver, drop, duplicate, hold

        named_t n = { "faulty_ticks", { 0x00 } };

        for ( int round = 0; round < 8; round++ )
        {
            rocketnet_fuzz_session_traffic( n.script, 200 * round + 16 );
            n.script.push_back( 3 );

            for ( int d = 0; d < 32; d++ )
            {
                n.script.push_back( (uint8_t) ( ( d + round ) & 3 ) );
            }
        }

        seeds.push_back( n );
    }
    {
        const uint8_t ops[] = { 4, 5, 6, 7 };
        const char * names[] = { "drop_c2s", "drop_s2c", "duplicate", "reverse" };

        for ( int k = 0; k < 4; k++ )
        {
            named_t n = { names[k], { 0x00 } };

            for ( int round = 0; round < 6; round++ )
            {
                rocketnet_fuzz_session_traffic( n.script, 300 * round + 16 );
                n.script.push_back( ops[k] );
            }

            seeds.push_back( n );
        }
    }
    {
        named_t n = { "corrupt", { 0x00 } };

        for ( int round = 0; round < 6; round++ )
        {
            rocketnet_fuzz_session_traffic( n.script, 100 * round + 16 );

            const uint8_t corrupt[] = { 8, (uint8_t) round, (uint8_t) ( 7 + round ), 0, 0x5a };
            n.script.insert( n.script.end(), corrupt, corrupt + sizeof( corrupt ) );
        }

        seeds.push_back( n );
    }
    {
        named_t n = { "silence", { 0x00 } };
        rocketnet_fuzz_session_traffic( n.script, 64 );
        n.script.push_back( 11 );
        n.script.push_back( 40 );
        rocketnet_fuzz_session_traffic( n.script, 64 );
        seeds.push_back( n );
    }

    // the end-connected check's controls, a late connect: the server's slot
    // comes up, the client hears nothing back for over half the timeout, then
    // connects and both sides carry traffic. The silence before connect
    // excuses nothing after it: the script must end connected, and with an
    // early drop planted it must fail the check (below). The handshake steps
    // before the server's slot comes up are the protocol's, so the clean steps
    // before the silence are found, not guessed: the fewest that bring the
    // slot up without the client connecting. Not a seed: the planted drop is
    // not in the script language, so the fuzzer cannot use it.

    bool late_connect_ends_connected = false;
    int late_connect_clean = 0;
    named_t late_connect = { "late_connect", {} };
    {
        named_t & n = late_connect;

        for ( int clean = 1; clean <= 16; clean++ )
        {
            rocketnet_fuzz_session_late_prefix( n.script, clean );
            late_connect_clean = clean;

            for ( int i = 0; i < 40; i++ )
            {
                n.script.push_back( 0 );
            }

            // about 2.6 s of steps after the silence, so the planted drop
            // (a second after the first delivery past connect) comes inside
            // the script
            for ( int round = 0; round < 8; round++ )
            {
                rocketnet_fuzz_session_traffic( n.script, 64 + 100 * round );

                for ( int i = 0; i < 20; i++ )
                {
                    n.script.push_back( 0 );
                }
            }

            rocketnet_fuzz_session_witness = true;
            rocketnet_fuzz_session_run( n.script.data(), n.script.size() );
            rocketnet_fuzz_session_witness = false;

            if ( rocketnet_fuzz_session_ever_up &&
                 rocketnet_fuzz_session_connect_time - rocketnet_fuzz_session_server_up_time >= 0.5 * ROCKETNET_FUZZ_SESSION_TIMEOUT_SECONDS )
            {
                late_connect_ends_connected = !rocketnet_fuzz_session_witness_failed && !rocketnet_fuzz_session_went_down &&
                                              rocketnet_fuzz_pair_connected( &rocketnet_fuzz_session_pair );
                break;
            }
        }
    }

    // garbage from each of the three places: the committed wire corpus

    char from[1024];
    if ( rocketnet_test_getenv( "ROCKETNET_FUZZ_SEED_FROM", from, sizeof( from ) ) )
    {
        int count = 0;

        // the first twelve by name: directory order is the filesystem's, so
        // taking the first twelve the iterator yields wrote a different seed
        // set on each platform (VERIFY-5 W3)

        std::vector<std::filesystem::path> prefilter;
        for ( const auto & entry : std::filesystem::directory_iterator( from ) )
        {
            if ( entry.is_regular_file() && entry.path().filename().string().rfind( "prefilter_", 0 ) == 0 )
            {
                prefilter.push_back( entry.path() );
            }
        }
        std::sort( prefilter.begin(), prefilter.end() );

        for ( const std::filesystem::path & path : prefilter )
        {
            const std::string file = path.filename().string();
            if ( count >= 12 )
            {
                break;
            }

            static uint8_t body[ROCKETNET_RECEIVE_CEILING + 2];
            FILE * f = rocketnet_test_fopen( path.string().c_str(), "rb" );
            if ( !f )
            {
                continue;
            }

            const int got = (int) fread( body, 1, sizeof( body ), f );

            fclose( f );
            if ( got < 2 )
            {
                continue;
            }

            const int datagram = got - 1 > ROCKETNET_RECEIVE_CEILING ? ROCKETNET_RECEIVE_CEILING : got - 1;
            named_t n = { "garbage_" + file.substr( strlen( "prefilter_" ) ), { 0x00 } };
            rocketnet_fuzz_session_traffic( n.script, 32 );
            n.script.push_back( 9 );
            n.script.push_back( (uint8_t) ( count % 3 ) );
            n.script.push_back( (uint8_t) ( datagram & 0xFF ) );
            n.script.push_back( (uint8_t) ( datagram >> 8 ) );
            n.script.insert( n.script.end(), body + 1, body + 1 + datagram );
            rocketnet_fuzz_session_traffic( n.script, 32 );
            seeds.push_back( n );
            count++;
        }
    }

    memset( rocketnet_fuzz_session_delivered_tally, 0, sizeof( rocketnet_fuzz_session_delivered_tally ) );

    bool complete = true;

    for ( const named_t & n : seeds )
    {
        rocketnet_fuzz_session_run( n.script.data(), n.script.size() );
        complete = rocketnet_fuzz_seed_write( dir, n.name.c_str(), n.script.data(), (int) n.script.size() ) && complete;
    }

    // the positive control: unplanted, the late connect ends connected
    if ( !late_connect_ends_connected )
    {
        fprintf( stderr, "seed generator: no late connect (slot up, then silence for half the timeout) that ends connected was found\n" );
        complete = false;
    }

    // the negative controls for the end-connected check. An oracle that let
    // the silence before connect count against what follows (measuring it
    // from the slot coming up once traffic flows) would excuse these drops,
    // and so would one that missed a path delivering client -> server
    // traffic. First the late connect with clean traffic after connect.
    complete = rocketnet_fuzz_session_planted_drop_fails( late_connect.name.c_str(), late_connect.script, ROCKETNET_FUZZ_SESSION_C2S_CLEAN ) && complete;

    // Then the same late connect with every client -> server datagram after
    // the silence delivered only by the faulty tick's deliver choice (op 3,
    // decision 0): no clean step, so only that path can record the delivery.
    // Each faulty tick is followed by ten bytes of 4: decision 0 for the
    // datagrams it takes, and any it does not take run as op 4 steps, which
    // drop client -> server and so deliver nothing that way. The control
    // counts deliveries by path, so a parse that slipped into a clean step
    // is reported, not passed.
    {
        named_t n = { "late_connect_faulty_deliver", {} };
        rocketnet_fuzz_session_late_prefix( n.script, late_connect_clean );

        for ( int round = 0; round < 60; round++ )
        {
            rocketnet_fuzz_session_op_send( n.script, 0, round % ROCKETNET_FUZZ_NUM_CHANNELS, 64 );
            rocketnet_fuzz_session_op_send( n.script, 1, round % ROCKETNET_FUZZ_NUM_CHANNELS, 64 );
            n.script.push_back( 3 );

            for ( int i = 0; i < 10; i++ )
            {
                n.script.push_back( 4 );
            }
        }

        complete = rocketnet_fuzz_session_planted_drop_fails( n.name.c_str(), n.script, ROCKETNET_FUZZ_SESSION_C2S_FAULTY ) && complete;
    }

    // And with every client -> server datagram after the silence delivered
    // only by op 8 on the client -> server way. The mask is 0, so the
    // "corrupted" datagram arrives intact: the path is under test, not the
    // server's refusal of a corrupt packet.
    {
        named_t n = { "late_connect_corrupting_deliver", {} };
        rocketnet_fuzz_session_late_prefix( n.script, late_connect_clean );

        for ( int round = 0; round < 200; round++ )
        {
            rocketnet_fuzz_session_op_send( n.script, 0, round % ROCKETNET_FUZZ_NUM_CHANNELS, 64 );
            rocketnet_fuzz_session_op_send( n.script, 1, round % ROCKETNET_FUZZ_NUM_CHANNELS, 64 );

            const uint8_t corrupt[] = { 8, 0, 0, 0, 0 };
            n.script.insert( n.script.end(), corrupt, corrupt + sizeof( corrupt ) );
        }

        complete = rocketnet_fuzz_session_planted_drop_fails( n.name.c_str(), n.script, ROCKETNET_FUZZ_SESSION_C2S_CORRUPTING ) && complete;
    }

    for ( int direction = 0; direction < 2; direction++ )
    {
        for ( int channel = 0; channel < ROCKETNET_FUZZ_NUM_CHANNELS; channel++ )
        {
            if ( rocketnet_fuzz_session_delivered_tally[direction][channel] == 0 )
            {
                fprintf( stderr, "seed generator: no seed delivers reliability %d %s\n", channel, direction == 0 ? "client -> server" : "server -> client" );
                complete = false;
            }
        }
    }

    printf( "seed generator: %d scripts; %s\n", (int) seeds.size(),
            complete ? "every reliability type is delivered both ways" : "INCOMPLETE" );
    return complete;
}

ROCKETNET_FUZZ_PAIR_TARGET( rocketnet_fuzz_session_run, rocketnet_fuzz_session_generate )
