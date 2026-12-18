/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_client_protocol.h"
#include "rocketnet_platform.h"
#include "rocketnet_read_write.h"
#include "rocketnet_replay.h"
#include "rocketnet_internal.h"
#include "rocketnet_crypto_tally.h"
#include "rocketnet_connection_reset.h"
#include "rocketnet_memory.h"
#include "rocketnet_counters.h"
#include "rocketnet_test_seams.h"

#include <sodium.h>
#if !ROCKETNET_FIXED_POINT
#include <math.h>
#endif // #if !ROCKETNET_FIXED_POINT
#include <string.h>

void rocketnet_client_protocol_pick_server_address( const struct rocketnet_connect_data_t * token_fields,
                                                    bool ipv6_available,
                                                    struct rocketnet_address_t * address );

const char * rocketnet_client_transport_state_name( int state )
{
    switch ( state )
    {
        case ROCKETNET_CLIENT_TRANSPORT_STATE_MTU_PROBE_FAILED:              return "mtu probe failed";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_PROTOCOL_VIOLATION:            return "protocol violation";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED:         return "connect token expired";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN:         return "invalid connect token";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT:          return "connection timed out";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT: return "connection response timed out";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_REQUEST_TIMED_OUT:  return "connection request timed out";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT:      return "cookie request timed out";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED:             return "connection denied";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED:                  return "disconnected";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE:             return "requesting cookie";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST:    return "sending connection request";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE:   return "sending connection response";
        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED:                     return "connected";
        default:
            rocketnet_assert( 0 );
            return "???";
    }
}

// proofs/tla/RNClientIoDecrypt.tla RetireKeys: a terminal state runs the connection
// reset, whose retire_keys hook retires the I/O thread's open copy.

static void rocketnet_client_set_state( struct rocketnet_client_protocol_t * client, int state )
{
    if ( client->state == state )
    {
        return;
    }

    rocketnet_info( "client changed state from '%s' to '%s'", rocketnet_client_transport_state_name( client->state ), rocketnet_client_transport_state_name( state ) );

    client->state = state;

    // A terminal state ends the attempt: the derived session keys, the
    // token's keys and the ephemeral secret are no longer needed and MUST be
    // zeroed. TRANSPORT.md t7 rule 10: both sides MUST erase their own
    // ephemeral secret when no handshake that needs it remains, and MUST
    // erase the four keys and the token keys when the attempt that owns them
    // ends; t13.4 says the same for a client reset.
    // proofs/tla/ClientConnection.tla's KeysErasedWhenDown pins cKeys = NoKeys at
    // state <= 0. Every automatic terminal transition passes through here,
    // after the state is stored, so the reason, the state-change report and
    // any packets already written keep their order.

    if ( state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        rocketnet_client_connection_reset( client );
    }
}

// The AEAD integrity limit, per TRANSPORT.md t14 Replay protection: one
// more sealed packet that did not open this attempt, across its handshake
// and session keys. On reaching ROCKETNET_INTEGRITY_LIMIT the attempt ends
// in disconnected with its keys and ephemeral secret zeroed -- the zeroing
// rocketnet_client_protocol_disconnect does at the end of every attempt,
// done here at once rather than left to the caller -- and
// INTEGRITY_LIMIT_REACHED emits once. Disconnected is terminal, so nothing
// counts past it. This is the read path, so the check runs in every build.

static void rocketnet_client_integrity_failure( struct rocketnet_client_protocol_t * client )
{
    client->integrity_failures++;

    if ( client->integrity_failures < ROCKETNET_INTEGRITY_LIMIT )
    {
        return;
    }

    rocketnet_debug( "client disconnected. integrity limit reached" );

    client->counters->values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED]++;
    rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
}

void rocketnet_client_protocol_zero_state( struct rocketnet_client_protocol_t * client )
{
    typedef rocketnet_client_protocol_t T;

    const rocketnet_span_t skip[] = {
        { offsetof( T, ack ) + offsetof( rocketnet_ack_endpoint_t, sent ), offsetof( T, ack_storage ) + sizeof( rn_full_history_t ) - offsetof( T, ack ) - offsetof( rocketnet_ack_endpoint_t, sent ) },
        { offsetof( T, acked_packet_ids ), sizeof( ( (T *) 0 )->acked_packet_ids ) },
    };

    static_assert( offsetof( T, acked_packet_ids ) > offsetof( T, ack ), "the skipped spans are in their order in the struct" );

    rocketnet_zero_except( client, sizeof( T ), skip, (int) ( sizeof( skip ) / sizeof( skip[0] ) ) );
}

void rocketnet_client_protocol_init( struct rocketnet_client_protocol_t * client, struct rocketnet_counters_t * counters )
{
    rocketnet_assert( client );
    rocketnet_assert( counters );

    rocketnet_client_protocol_zero_state( client );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( client->packet_filter, tag, ROCKETNET_FILTER_VALUE_BYTES );
    client->send_rate = ROCKETNET_DEFAULT_SEND_RATE;
    client->counters = counters;
    client->state = ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED;
    client->client_index = -1;
    client->state_first_send_time = -ROCKETNET_TIME_ONE;
    client->link_mtus[0] = ROCKETNET_LINK_MTU_MAX;
    client->num_link_mtus = 1;
    rocketnet_ack_endpoint_reset( &client->ack, &client->ack_storage, client->low_bandwidth );
}

// proofs/tla/RNPathProbe.tla ClientSendData: after connect, every session
// packet the client seals is at most this size, P0 at connect and raised only
// by an authenticated large reply (ClientRecvLarge, PNeverDecreases); the
// server's packets to it are at the slot's size, never above it
// (ServerNeverAhead)

int rocketnet_client_protocol_packet_bytes( const struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );
    return client->packet_bytes > 0 ? client->packet_bytes : ROCKETNET_MAX_PACKET_BYTES;
}

// The path probe (standard/TRANSPORT.md t11.4; proofs/tla/RNPathProbe.tla;
// the pacing and its numbers in sdk/rocketnet_link_mtu.h).
//
// A connection starts at P0, the smallest candidate its link MTU list gives
// the server's family, which the response carries: it joins as fast as the
// default list. Once connected, a client whose list gives more than one
// candidate probes upward, one step at a time, smallest first, a pair at
// connect and then at the paced interval: a small probe and a large one at
// the candidate, the next size up, under one pair number. The pair resolves
// when the next is due: a large reply raised the size already; a small
// reply with no large one is a strike against the candidate, at the same
// pace; no small reply is loss, which sets the candidate's strikes back to
// zero and doubles the interval, so loss alone never rules a size out.
// ROCKETNET_LINK_MTU_PROBE_STRIKES strikes in a row rule the candidate out,
// and the walk waits, then re-tries the same size on the re-try schedule
// (sdk/rocketnet_link_mtu.h), for as long as the connection lasts: the sizes
// above it are never tried before it is raised to. An authenticated large
// reply above P raises P at once and the client confirms it to the server,
// which raises its own sends only on the confirm. P never decreases. The
// walk ends for good at the largest candidate. When the first step up is
// ruled out at P0 for the first time, P0 itself is checked before the wait:
// its counted strikes end the connection in mtu probe failed (-14), small
// probes coming back but packets of the connection's own size never doing
// so. A one-candidate list (the default) never probes.

// the connection response, built once: its padding opens with the
// connection's packet size (0 for the ceiling, so the default list's
// response is byte-identical to a build without the list), and it is
// retransmitted byte for byte -- one ciphertext, never a second encryption

static void rocketnet_client_build_response( struct rocketnet_client_protocol_t * client )
{
    const int packet_bytes = rocketnet_client_protocol_packet_bytes( client );
    const int field = packet_bytes == ROCKETNET_MAX_PACKET_BYTES ? 0 : packet_bytes;

    uint8_t response_padding[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };
    response_padding[0] = (uint8_t) ( field & 0xFF );
    response_padding[1] = (uint8_t) ( field >> 8 );

    int response_bytes = rocketnet_write_sealed_packet( client->stored_response, ROCKETNET_CONNECTION_RESPONSE_PACKET,
                                                        client->packet_filter, client->send_sequence_handshake,
                                                        NULL, response_padding, ROCKETNET_RESPONSE_PADDING_BYTES,
                                                        client->token_fields.protocol_id, client->connection_salt,
                                                        client->client_ephemeral_public_key,
                                                        client->keys.handshake_client_to_server );
    rocketnet_assert( response_bytes == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );

    (void) response_bytes;

    client->send_sequence_handshake++;
}

// one probe of wire_bytes: its 8-byte header (kind, the size field, the pair
// number) and zero padding, sealed under the session client-to-server key on
// the session sequence -- authenticated as every packet after the challenge
// is (proofs/tla/RNPathProbe.tla ClientSendPair, ClientSendConfirm)

static const uint8_t rocketnet_client_probe_zeros[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES] = { 0 };

static int rocketnet_client_write_probe( struct rocketnet_client_protocol_t * client, int wire_bytes, int kind, int size_field, uint32_t pair, uint8_t * out_packet )
{
    rocketnet_assert( wire_bytes >= ROCKETNET_CONNECTION_PROBE_MIN_WIRE_BYTES && wire_bytes <= ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES );

    uint8_t plaintext[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    const int plaintext_bytes = wire_bytes - ROCKETNET_PACKET_OVERHEAD_BYTES;
    memcpy( plaintext, rocketnet_client_probe_zeros, (size_t) plaintext_bytes );
    uint8_t * p = plaintext;
    rocketnet_write_uint8( &p, (uint8_t) kind );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, (uint16_t) size_field );
    rocketnet_write_uint32( &p, pair );

    const uint64_t sequence = rocketnet_session_sequence_take( &client->send_sequence_session );
    const int bytes = rocketnet_write_sealed_packet( out_packet, ROCKETNET_CONNECTION_PROBE_PACKET,
                                                     client->packet_filter, sequence,
                                                     NULL, plaintext, plaintext_bytes,
                                                     client->token_fields.protocol_id, client->connection_salt,
                                                     NULL, client->keys.session_client_to_server );
    rocketnet_assert( bytes == wire_bytes );

    return bytes;
}

// the first pairs' interval: FIRST_INTERVAL, or twice the handshake's round
// trip when that is longer, never above MAX_INTERVAL

static rocketnet_time_t rocketnet_client_probe_first_interval( const struct rocketnet_client_protocol_t * client )
{
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t interval = 2 * client->rtt_estimate;
#else // #if ROCKETNET_FIXED_POINT
    double interval = 2.0 * client->rtt_estimate;
#endif // #if ROCKETNET_FIXED_POINT
    if ( interval < ROCKETNET_LINK_MTU_PROBE_FIRST_INTERVAL_SECONDS )
    {
        interval = ROCKETNET_LINK_MTU_PROBE_FIRST_INTERVAL_SECONDS;
    }
    if ( interval > ROCKETNET_LINK_MTU_PROBE_MAX_INTERVAL_SECONDS )
    {
        interval = ROCKETNET_LINK_MTU_PROBE_MAX_INTERVAL_SECONDS;
    }
    return interval;
}

// the walk's end, for good, at the largest candidate: no pair is sent again
// on this connection (proofs/tla/RNPathProbe.tla NoProbeAfterDone)

static void rocketnet_client_probe_done( struct rocketnet_client_protocol_t * client )
{
    client->probing = 0;
    client->probe_waiting = 0;
    client->probe_ruled = 0;
    client->probe_pair_out = 0;
    client->probe_pair_small = 0;
    client->probe_pair_large = 0;
}

// the walk waits to re-try its ruled-out candidate at the next time of the
// candidate's re-try schedule after current_time (sdk/rocketnet_link_mtu.h;
// proofs/tla/RNPathProbe.tla ClientRuleOut, and ClientRecvLarge at P0's
// check): no pair is out or sent until then

static void rocketnet_client_probe_wait( struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    rocketnet_assert( client->probe_ruled );

    client->probe_waiting = 1;
    client->probe_strikes = 0;
    client->probe_next_time = rocketnet_link_mtu_retry_next( &client->probe_retries, &client->probe_retry_time, current_time );
    client->probe_pair_out = 0;
    client->probe_pair_small = 0;
    client->probe_pair_large = 0;

#if ROCKETNET_FIXED_POINT
    rocketnet_debug( "client waits " ROCKETNET_TIME_FORMAT " seconds to re-try packet size %d bytes", ROCKETNET_TIME_PRINT( client->probe_next_time - current_time ),
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_debug( "client waits %.1f seconds to re-try packet size %d bytes", client->probe_next_time - current_time,
#endif // #if ROCKETNET_FIXED_POINT
                     client->probe_candidates[client->probe_index] );
}

// raise the connection's packet size to a size an authenticated large reply
// proved carried both ways, and confirm it to the server
// (proofs/tla/RNPathProbe.tla ClientRecvLarge): P never decreases. The walk
// goes up one step at a time, so a raise moves it to the next size up, its
// first pair due now, and a raise to the largest candidate ends it

static void rocketnet_client_probe_raise( struct rocketnet_client_protocol_t * client, int packet_bytes, rocketnet_time_t current_time )
{
    rocketnet_assert( packet_bytes > rocketnet_client_protocol_packet_bytes( client ) );

    rocketnet_debug( "client raised its packet size from %d to %d bytes", rocketnet_client_protocol_packet_bytes( client ), packet_bytes );

    client->packet_bytes = packet_bytes;
    client->confirm_bytes = packet_bytes;
    client->confirm_next_time = current_time;

    if ( client->probe_index == 0 )
    {
        rocketnet_client_probe_done( client );
        return;
    }

    client->probe_index--;
    client->probe_strikes = 0;
    client->probe_ruled = 0;
    client->probe_waiting = 0;
    client->probe_retries = 0;
#if ROCKETNET_FIXED_POINT
    client->probe_retry_time = 0;
#else // #if ROCKETNET_FIXED_POINT
    client->probe_retry_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
    client->probe_interval = rocketnet_client_probe_first_interval( client );
    client->probe_next_time = current_time;
    client->probe_pair_out = 0;
    client->probe_pair_small = 0;
    client->probe_pair_large = 0;
}

// one rtt sample: first send in the current state to the first packet that
// answers it, folded as a running minimum. disarms until the next state's
// first send, so each handshake exchange contributes at most one sample.

static void rocketnet_client_rtt_sample( struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
#if ROCKETNET_FIXED_POINT
    if ( client->state_first_send_time < 0 )
#else // #if ROCKETNET_FIXED_POINT
    if ( client->state_first_send_time < 0.0 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return;
    }

    const rocketnet_time_t sample = current_time - client->state_first_send_time;

    client->state_first_send_time = -ROCKETNET_TIME_ONE;

#if ROCKETNET_FIXED_POINT
    if ( sample < 0 )
#else // #if ROCKETNET_FIXED_POINT
    if ( sample < 0.0 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return;
    }

#if ROCKETNET_FIXED_POINT
    if ( client->rtt_estimate == 0 || sample < client->rtt_estimate )
#else // #if ROCKETNET_FIXED_POINT
    if ( client->rtt_estimate == 0.0 || sample < client->rtt_estimate )
#endif // #if ROCKETNET_FIXED_POINT
    {
        client->rtt_estimate = sample;
    }
}

// the server address an accepted token selects for the attempt: the IPv6
// address when the token flags one and the host can open an IPv6 socket, else
// the IPv4 address when the token flags one, else the IPv6 address (which the
// transport refuses on a host with no IPv6). A pure function of its
// arguments (proofs/tla/ServerConnection.tla PickFamily).

void rocketnet_client_protocol_pick_server_address( const struct rocketnet_connect_data_t * token_fields,
                                                    bool ipv6_available,
                                                    struct rocketnet_address_t * address )
{
    rocketnet_assert( token_fields );
    rocketnet_assert( address );

    const uint8_t flags = token_fields->address_flags;
    const bool use_ipv6 = ( flags & ROCKETNET_ADDRESS_FLAG_IPV6 ) != 0 &&
                          ( ipv6_available || ( flags & ROCKETNET_ADDRESS_FLAG_IPV4 ) == 0 );

    memset( address, 0, sizeof( *address ) );

    if ( use_ipv6 )
    {
        address->type = ROCKETNET_ADDRESS_IPV6;

        const uint8_t * p = token_fields->ipv6_address;

        for ( int i = 0; i < 8; i++ )
        {
            address->data.ipv6[i] = rocketnet_read_uint16( &p );
        }

        address->port = rocketnet_read_uint16( &p );
    }
    else
    {
        address->type = ROCKETNET_ADDRESS_IPV4;

        const uint8_t * p = token_fields->ipv4_address;
        rocketnet_read_bytes( &p, address->data.ipv4, 4 );

        address->port = rocketnet_read_uint16( &p );
    }
}

// proofs/tla/ClientConnection.tla AppConnect; FreshAttemptFromFailure: a connect
// from any failure state carries nothing of the earlier attempt
// proofs/tla/ClientConnection.tla ClientCommitEarly: the reversed witness's commit to
// a family of its own choosing before any answer; the fixed client commits only
// on the first accepted answer.

int rocketnet_client_protocol_connect( struct rocketnet_client_protocol_t * client,
                                       const uint8_t * connect_token,
                                       rocketnet_time_t current_time,
                                       uint64_t current_timestamp )
{
    rocketnet_assert( client );
    rocketnet_assert( connect_token );
    rocketnet_assert( client->counters );

    // proofs/tla/ClientConnection.tla AppConnect permits only disconnected or failure states

    if ( client->state > ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        return 0;
    }

    // an accepted connect begins a fresh attempt from the start: fresh salt, fresh ephemeral, sequences at one. recovery is this same path.

    rocketnet_client_connection_reset( client );

    client->state = ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED;

    // the connect data's zero pad (TRANSPORT.md t1 rule 3, t6.2, t6.4) is
    // read by no field, so it is checked on the buffer before the split

    if ( !rocketnet_connect_data_pad_is_zero( connect_token ) )
    {
        rocketnet_debug( "client connect failed. connect token zero pad is not zero" );

        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN );
        return 0;
    }

    rocketnet_read_connect_token( &client->token, connect_token );

    rocketnet_read_connect_data( &client->token_fields, client->token.connect_data );

    // the pre-send token checks, from the standard (TRANSPORT.md t11 rule 2).
    // a timeout of zero or below is invalid at both ends: the server ignores
    // such a request, and a client that accepted the token would never time
    // out (the deadline check below reads only a positive timeout)

    uint8_t flags = client->token_fields.address_flags;
    if ( flags == 0 || ( flags & ~( ROCKETNET_ADDRESS_FLAG_IPV4 | ROCKETNET_ADDRESS_FLAG_IPV6 ) ) != 0 ||
         client->token_fields.create_timestamp > client->token_fields.expire_timestamp ||
         client->token_fields.timeout_seconds <= 0 ||
         client->token_fields.version != ROCKETNET_WIRE_VERSION )
    {
        rocketnet_debug( "client connect failed. invalid connect token" );

        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN );
        return 0;
    }

    if ( client->token_fields.expire_timestamp <= current_timestamp )
    {
        rocketnet_debug( "client connect failed. connect token expired" );

        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED );
        return 0;
    }

    // the server address, IPv6 preferred when both families are present.
    // the transport selects again with the host's IPv6 capability before it
    // binds (rocketnet_client_transport_create_impl).

    rocketnet_client_protocol_pick_server_address( &client->token_fields, true, &client->server_address );

    // one salt and one ephemeral keypair per attempt, sequences at one and never reset within it

    randombytes_buf( client->connection_salt, sizeof( client->connection_salt ) );

    ROCKETNET_CRYPTO_TALLY( keypair );

    if ( crypto_box_keypair( client->client_ephemeral_public_key, client->client_ephemeral_secret_key ) != 0 )
    {
        // the create path's discipline: wipe the attempt (token, keys and
        // whatever the keypair wrote) and refuse it; the client stays
        // disconnected

        rocketnet_debug( "client connect failed. ephemeral keypair failed" );

        rocketnet_client_connection_reset( client );
        client->state = ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED;
        return 0;
    }

    client->send_sequence_handshake = 1;
#if ROCKETNET_DEV
    client->send_sequence_session = rocketnet_dev_session_sequence_start();     // 1 unless the DEV seam moves it
#else // #if ROCKETNET_DEV
    client->send_sequence_session = 1;
#endif // #if ROCKETNET_DEV

    client->attempt_start_time = current_time;
    client->last_receive_time = current_time;
    client->last_send_time = current_time - ROCKETNET_TIME_SECONDS( 1000 );         // the first update sends immediately
    client->total_deadline_seconds = client->token_fields.expire_timestamp - client->token_fields.create_timestamp;
    client->timeout_seconds = client->token_fields.timeout_seconds;

    rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE );

    return 1;
}

// deadlines, in the standard's shape: each waiting state N dies to -(N+1)
// after the token's timeout with nothing received, and the whole handshake
// dies to connect token expired once the token's lifetime has elapsed

// proofs/tla/ClientConnection.tla Tick (TickRule with Erase TRUE): the deadline or the
// timeout goes through rocketnet_client_set_state, which zeroes the keys.

#if ROCKETNET_FIXED_POINT
// a token lifetime as a rocketnet_time_t: a lifetime of 2^30 seconds or more (no
// elapsed time on the clamped update clock reaches it) saturates there, so the
// conversion cannot overflow

rocketnet_time_t rocketnet_client_lifetime( uint64_t seconds )
{
    return seconds >= ( (uint64_t) 1 << 30 ) ? ROCKETNET_UPDATE_CLOCK_LIMIT : rocketnet_time_from_seconds( (int64_t) seconds );
}

#endif // #if ROCKETNET_FIXED_POINT
static void rocketnet_client_check_deadlines( struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    if ( client->state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        return;
    }

    // the token lifetime bounds the attempt until the connection response is
    // sent; from then the server may already report this client connected, so
    // only the silence timeout below (T, proofs/tla/RNEndpoint.tla Elapse) ends the wait

    if ( client->state < ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE &&
#if ROCKETNET_FIXED_POINT
         current_time - client->attempt_start_time >= rocketnet_client_lifetime( client->total_deadline_seconds ) )
#else // #if ROCKETNET_FIXED_POINT
         current_time - client->attempt_start_time >= (double) client->total_deadline_seconds )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_debug( "client connect failed. connect token expired during handshake" );

        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED );
        return;
    }

    if ( client->timeout_seconds > 0 &&
#if ROCKETNET_FIXED_POINT
         current_time - client->last_receive_time >= rocketnet_time_from_seconds( client->timeout_seconds ) )
#else // #if ROCKETNET_FIXED_POINT
         current_time - client->last_receive_time >= (double) client->timeout_seconds )
#endif // #if ROCKETNET_FIXED_POINT
    {
        int timed_out_state = -( client->state + 1 );

        rocketnet_debug( "client timed out in state '%s'", rocketnet_client_transport_state_name( client->state ) );

        rocketnet_client_set_state( client, timed_out_state );
    }
}

// The ack block's reference (tla/AckBlockWrap.tla ReadBlock, highestSent;
// proofs/tla/SessionSendSequence.tla BaselineIsHighestSealed):
// the delivery bookkeeping's high-water mark, folded from the sequence each
// packet actually sealed, and the same mark the block is then applied
// against -- never the next sequence less one, which would count sequences a
// fill has taken but not sealed.

uint64_t rocketnet_client_protocol_highest_sent_session( struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );
    return rocketnet_platform_atomic_load_u64( &client->ack.highest_sequence );
}

// Builds one sealed session packet: the sealed plaintext opens with the ack
// block built from this connection's receive state, and the per-packet type
// data follows it. Every session send passes through here or through the
// payload's in-place twin, so sending any packet sends a block, and sending
// a block resets the ack debt. The sent packet is recorded in the delivery
// bookkeeping -- these sequences carry no packet id and surface nothing.

static int rocketnet_client_write_session_packet( struct rocketnet_client_protocol_t * client,
                                                  uint8_t packet_type,
                                                  const uint8_t * type_data,
                                                  int type_data_bytes,
                                                  rocketnet_time_t current_time,
                                                  uint8_t * out_packet )
{
    uint8_t plaintext[ROCKETNET_ACK_BLOCK_MAX_BYTES + 8];

    rocketnet_assert( type_data_bytes <= 8 );

    // the block truncates to the room the connection's packet size leaves --
    // the capacity arithmetic is what keeps the packet inside that size,
    // whatever the replay window's depth

    const int packet_bytes = rocketnet_client_protocol_packet_bytes( client );
    uint64_t complete_through = 0;
    const bool confirm = client->ack_of_ack;
    int block_bytes = rocketnet_session_ack_block_build( plaintext, packet_bytes, type_data_bytes, &client->accepted_session,
                                                         confirm ? client->ack.confirmed : 0, confirm ? &complete_through : NULL, client->low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT );

    if ( type_data_bytes > 0 )
    {
        memcpy( plaintext + block_bytes, type_data, (size_t) type_data_bytes );
    }

    // proofs/tla/SessionSendSequence.tla ControlTake and ControlSeal: the
    // sequence is taken in one fetch-add and is the one sealed below.
    const uint64_t sequence = rocketnet_session_sequence_take( &client->send_sequence_session );
#if ROCKETNET_DEV
    rocketnet_dev_session_sequence_taken( sequence );
#endif // #if ROCKETNET_DEV

    int bytes = rocketnet_write_sealed_packet( out_packet, packet_type,
                                               client->packet_filter, sequence,
                                               NULL, plaintext, block_bytes + type_data_bytes,
                                               client->token_fields.protocol_id, client->connection_salt,
                                               NULL, client->keys.session_client_to_server );
    if ( bytes == 0 )
    {
        return 0;
    }

    rocketnet_assert( bytes <= packet_bytes );


    rocketnet_ack_count_sent_result( rocketnet_ack_endpoint_record_sent_classified( &client->ack, sequence, bytes, 0, 0, current_time,
                                                                                    block_bytes, packet_type == ROCKETNET_CONNECTION_ACK_PACKET, complete_through ),
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_LOST],
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] );

    // TRANSPORT.md t13, connected: any session packet sent stamps the send
    // clock, the standalone ack as much as the scheduled keep-alive
    client->last_send_time = current_time;
    client->ack.ack_debt = 0;

    return bytes;
}

// The scheduled send is due once the send interval has elapsed. The clock is
// the caller's, and a game loop often adds up a fixed step in floating point:
// six steps of 1/60 s sum to just under 0.1 s, so an exact comparison waits a
// whole extra frame for every interval at 60 Hz and 30 Hz. The microsecond of
// tolerance takes that rounding out and nothing else: no real clock schedules
// an update within a microsecond of the boundary on purpose (TRANSPORT.md t17).

static bool rocketnet_client_send_due( const struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    const bool idle = client->low_bandwidth && client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED && client->timeout_seconds >= 5;
    return current_time - client->last_send_time >= ROCKETNET_TIME_ONE / ( idle ? 1 : client->send_rate ) - ROCKETNET_SEND_INTERVAL_TOLERANCE_SECONDS;
}

// the early send counts only in the two states whose advance arms it
// (proofs/tla/ClientConnection.tla ClientEarlySend; RNPathProbe.tla maySend)

static inline bool rocketnet_client_send_ready( const struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    const bool early_send = client->handshake_early_send &&
                            ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST ||
                              client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    return early_send || rocketnet_client_send_due( client, current_time );
}

bool rocketnet_client_protocol_send_ready( const struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    rocketnet_assert( client );
    return rocketnet_client_send_ready( client, current_time );
}

// proofs/tla/ClientConnection.tla ClientSend and ClientEarlySend

void rocketnet_client_protocol_update( struct rocketnet_client_protocol_t * client,
                                       rocketnet_time_t current_time,
                                       uint8_t * out_packet,
                                       int * out_packet_bytes )
{
    rocketnet_assert( client );
    rocketnet_assert( out_packet );
    rocketnet_assert( out_packet_bytes );

    *out_packet_bytes = 0;

    rocketnet_client_check_deadlines( client, current_time );

    if ( client->state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        return;
    }

    // proofs/tla/ClientConnection.tla ClientEarlySend (TRANSPORT.md t11 rule 7):
    // a reply that advanced the handshake this update -- the first cookie
    // moved requesting cookie to sending connection request, the challenge
    // moved sending connection request to sending connection response --
    // armed one send of the new state's packet, and it goes now instead of
    // waiting out the tick. The advance alone arms it, at most once per
    // advance, and this update spends it whether or not it sends: nothing
    // that arrives later, a forged cookie included, can arm a second one.
    // Retries of the same state stay on the tick, and nothing is sent from
    // the receive path itself.

    const bool send_ready = rocketnet_client_send_ready( client, current_time );     // rocketnet_client_protocol_send_ready, inline on the per-frame path
    client->handshake_early_send = 0;

    // proofs/tla/RNEndpoint.tla WriteAck: sends a packet that carries only the owed acks.
    // An owed ack goes out on this update, outside the scheduled send rate.
    // Type 8 does not add debt, so the ack cannot ping-pong.

    if ( !send_ready )
    {
        if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             client->ack.ack_debt >= ROCKETNET_ACK_DEBT_THRESHOLD )
        {
            int bytes = rocketnet_client_write_session_packet( client, ROCKETNET_CONNECTION_ACK_PACKET,
                                                               NULL, 0, current_time, out_packet );
            if ( bytes > 0 )
            {
                *out_packet_bytes = bytes;

                rocketnet_spam( "client sent standalone ack" );
            }
        }

        return;
    }

    client->last_send_time = current_time;

#if ROCKETNET_FIXED_POINT
    if ( client->state_first_send_time < 0 )
#else // #if ROCKETNET_FIXED_POINT
    if ( client->state_first_send_time < 0.0 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        client->state_first_send_time = current_time;
    }

    switch ( client->state )
    {
        case ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE:
        case ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST:
        {
            // the kept cookie goes out on at least every second request: a
            // later cookie alternates with it and never displaces it, so a
            // forged cookie cannot take the kept one off the wire
            // (proofs/tla/ClientConnection.tla ClientPacket, HandshakeNeverRewinds)

            const uint8_t * return_cookie = client->has_cookie ? client->return_cookie : NULL;

            if ( client->has_latest_cookie )
            {
                if ( client->send_latest_cookie )
                {
                    return_cookie = client->latest_cookie;
                }

                client->send_latest_cookie = !client->send_latest_cookie;
            }

            rocketnet_write_connection_request_packet( out_packet, client->packet_filter,
                                                       return_cookie,
                                                       client->connection_salt,
                                                       client->client_ephemeral_public_key,
                                                       client->token.connect_data );

            *out_packet_bytes = ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES;

            rocketnet_spam( "client sent connection request" );
            break;
        }

        case ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE:
        {
            // the stored response, byte-identical every retransmission
            memcpy( out_packet, client->stored_response, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );

            *out_packet_bytes = ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES;

            rocketnet_spam( "client sent connection response" );
            break;
        }

        case ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED:
        {
            uint8_t keep_alive_data[8];
            uint8_t * p = keep_alive_data;
            rocketnet_write_uint32( &p, (uint32_t) client->client_index );
            rocketnet_write_uint32( &p, (uint32_t) client->max_clients );

            int bytes = rocketnet_client_write_session_packet( client, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET,
                                                               keep_alive_data, 8, current_time, out_packet );
            rocketnet_assert( bytes >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

            *out_packet_bytes = bytes;

            rocketnet_spam( "client sent keep alive" );
            break;
        }
    }
}

// the client-side per-type processing: state gate first, then the mechanics,
// each in its own early-return function

// proofs/tla/ClientConnection.tla ClientRecvCookie

static int rocketnet_client_process_cookie( struct rocketnet_client_protocol_t * client,
                                            const uint8_t * packet_data,
                                            int packet_bytes )
{
    uint64_t * counters = client->counters->values;

    counters[ROCKETNET_COUNTER_CLIENT_COOKIE_RECEIVED]++;

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE &&
         client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST )
    {
        rocketnet_spam( "client ignored cookie. wrong state" );

        counters[ROCKETNET_COUNTER_CLIENT_COOKIE_WRONG_STATE]++;
        return 0;
    }

    if ( packet_bytes != ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES )
    {
        rocketnet_spam( "client ignored cookie. wrong size" );

        counters[ROCKETNET_COUNTER_CLIENT_COOKIE_WRONG_SIZE]++;
        return 0;
    }

    // the echoed salt must match this attempt, or the packet is an off-path
    // injection and is discarded -- the standard's rule, and the reason the
    // salt rides in the clear

    if ( sodium_memcmp( packet_data + ROCKETNET_PREFILTER_BYTES, client->connection_salt, ROCKETNET_CONNECTION_SALT_BYTES ) != 0 )
    {
        rocketnet_spam( "client ignored cookie. salt does not match this attempt" );

        counters[ROCKETNET_COUNTER_CLIENT_COOKIE_SALT_MISMATCH]++;
        return 0;
    }

    // the client trusts only the server: the salt rides in the clear, so
    // anyone who sees the request can echo it, and the client cannot check
    // the mac. a cookie therefore never refreshes the receive time and never
    // gives a round-trip sample; both come only from the challenge and later
    // packets that open under the attempt's keys (standard/TRANSPORT.md
    // t11.1 Cookie processing).
    //
    // for the same reason a cookie never displaces the one the attempt keeps.
    // the first accepted cookie is kept for the attempt; a later one replaces
    // only the latest cookie, which alternates with the kept one on the wire.
    // a forged cookie can cost a request, never the kept cookie: the handshake
    // moves backwards on no packet that does not open under the attempt's
    // keys (proofs/tla/ClientConnection.tla HandshakeNeverRewinds). a genuine fresh
    // cookie, after the kept one expired, still goes out on every second
    // request. nothing is sent from here: the advance below arms the one
    // early request the next protocol update sends (ClientEarlySend), and a
    // cookie that advances nothing arms nothing.

    const uint8_t * cookie_field = packet_data + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES;

    if ( !client->has_cookie )
    {
        memcpy( client->return_cookie, cookie_field, ROCKETNET_COOKIE_FIELD_BYTES );
        client->has_cookie = 1;
    }
    else
    {
        memcpy( client->latest_cookie, cookie_field, ROCKETNET_COOKIE_FIELD_BYTES );
        client->has_latest_cookie = 1;
    }

    counters[ROCKETNET_COUNTER_CLIENT_COOKIE_STORED]++;

    rocketnet_debug( "client stored cookie" );

    // leaving requesting cookie disarms the round-trip stamp without a
    // sample, so the challenge samples from the first request of sending
    // connection request, never from the first request of the attempt

    if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE )
    {
        client->state_first_send_time = -ROCKETNET_TIME_ONE;
        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST );
        client->handshake_early_send = 1;
    }

    return 1;
}

// proofs/tla/ClientConnection.tla ClientRecvChallenge

static int rocketnet_client_process_challenge( struct rocketnet_client_protocol_t * client,
                                               const uint8_t * packet_data,
                                               int packet_bytes,
                                               rocketnet_time_t current_time )
{
    uint64_t * counters = client->counters->values;

    counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_RECEIVED]++;

    // TRANSPORT.md t10 step 6: the per-type size check runs before the state gate

    if ( packet_bytes != ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES )
    {
        rocketnet_spam( "client ignored challenge. wrong size" );

        counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_WRONG_SIZE]++;
        return 0;
    }

    // processed in sending connection request only: past it the client no longer sends requests, so a genuine retransmitted challenge has no question left to answer

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST )
    {
        rocketnet_spam( "client ignored challenge. wrong state" );

        counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_WRONG_STATE]++;
        return 0;
    }

    const uint8_t * p = packet_data + ROCKETNET_PREFILTER_BYTES;
    uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), client->handshake_highest_opened );
    if ( sequence == 0 )
    {
        rocketnet_spam( "client ignored challenge. zero sequence" );

        counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_ZERO_SEQUENCE]++;
        return 0;
    }

    // derive the handshake keys from the carried nonce into temporaries, committed only after the open succeeds: a forged nonce must never overwrite anything

    uint8_t session_nonce[ROCKETNET_SESSION_NONCE_BYTES];
    memcpy( session_nonce, packet_data + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, ROCKETNET_SESSION_NONCE_BYTES );

    struct rocketnet_connection_keys_t temporary_keys;
    rocketnet_derive_handshake_keys( &temporary_keys,
                                     client->token.client_to_server_key,
                                     client->token.server_to_client_key,
                                     client->connection_salt, session_nonce );

    uint8_t server_ephemeral_public_key[ROCKETNET_KEY_BYTES];
    uint8_t nonce_out[ROCKETNET_SESSION_NONCE_BYTES];
    int opened_bytes = rocketnet_open_sealed_packet( server_ephemeral_public_key, nonce_out, ROCKETNET_KEY_BYTES,
                                                     packet_data, packet_bytes,
                                                     ROCKETNET_CONNECTION_CHALLENGE_PACKET, sequence,
                                                     client->token_fields.protocol_id, client->connection_salt,
                                                     client->client_ephemeral_public_key,
                                                     temporary_keys.handshake_server_to_client );
    if ( opened_bytes != ROCKETNET_KEY_BYTES )
    {
        sodium_memzero( &temporary_keys, sizeof( temporary_keys ) );

        rocketnet_spam( "client ignored challenge. did not open" );

        counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_DID_NOT_OPEN]++;

        rocketnet_client_integrity_failure( client );
        return 0;
    }

    // the full derivation, refusing a degenerate server ephemeral outright.
    // TRANSPORT.md t7 rule 5 and t11.2 step 4: the challenge opened under the
    // handshake keys, so the server (or a holder of the token's keys) sent
    // it, and a small-order key is what the protocol forbids: the attempt
    // ends here, in protocol violation (-10), not at its deadline. No
    // session key is derived; the state change resets the connection state
    // and erases every key.
    // proofs/tla/ClientConnection.tla ClientRecvSmallOrder.

    if ( !rocketnet_derive_connection_keys( &client->keys,
                                            client->token.client_to_server_key,
                                            client->token.server_to_client_key,
                                            client->connection_salt, session_nonce,
                                            client->client_ephemeral_secret_key, server_ephemeral_public_key,
                                            client->client_ephemeral_public_key, server_ephemeral_public_key ) )
    {
        sodium_memzero( &temporary_keys, sizeof( temporary_keys ) );

        rocketnet_debug( "client abandoned the attempt. server ephemeral key is a small order point" );

        counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_SMALL_ORDER_KEY]++;
        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_PROTOCOL_VIOLATION );
        return 0;
    }

    sodium_memzero( &temporary_keys, sizeof( temporary_keys ) );

    // commit: the keys derived above, the erasure of the ephemeral secret -- from this moment the client holds only the four derived keys, exactly as the server does

    sodium_memzero( client->client_ephemeral_secret_key, sizeof( client->client_ephemeral_secret_key ) );

    // proofs/tla/RNClientIoDecrypt.tla PublishKeys: an I/O thread's open copy is published here, before the connection response below is handed off

    if ( client->publish_keys )
    {
        client->publish_keys( client->keys_context, client );
    }

    if ( sequence > client->handshake_highest_opened )
    {
        client->handshake_highest_opened = sequence;
    }

    client->last_receive_time = current_time;

    // the candidate packet sizes of the server's family: the connection
    // starts at the smallest, P0, which the response carries, so every list
    // joins as the default does; the probe raises it after connect
    // (proofs/tla/RNPathProbe.tla, the client's list)

    client->num_probe_candidates = rocketnet_link_mtu_candidates( client->link_mtus, client->num_link_mtus,
                                                                  client->server_address.type, client->probe_candidates );
    client->packet_bytes = client->num_probe_candidates > 0 ? client->probe_candidates[client->num_probe_candidates - 1] : ROCKETNET_MAX_PACKET_BYTES;
    rocketnet_client_build_response( client );

    counters[ROCKETNET_COUNTER_CLIENT_CHALLENGE_ACCEPTED]++;

    rocketnet_client_rtt_sample( client, current_time );

    rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    // the advance arms the one early response (ClientEarlySend)

    client->handshake_early_send = 1;

    return 1;
}

// proofs/tla/RNPathProbe.tla ClientRecvSmall, ClientRecvLarge,
// ClientRecvConfirmEcho and ClientRecvForged: a probe reply counts only while
// connected, at the small size or a candidate size, opened under the session
// server-to-client key, with a well-formed header and zero padding. A small
// reply marks the current pair's small partner seen; a large one above P
// raises P and moves the walk a step up (its end at the largest candidate);
// a large one at P0, checked once the first step up is ruled out, sends the
// walk to wait for that step's re-try; a large one while the walk waits is
// ignored; a confirm echo stops the confirm's resends.

static int rocketnet_client_process_probe( struct rocketnet_client_protocol_t * client,
                                           const uint8_t * packet_data,
                                           int packet_bytes,
                                           rocketnet_time_t current_time )
{
    uint64_t * counters = client->counters->values;

    counters[ROCKETNET_COUNTER_CLIENT_PROBE_RECEIVED]++;

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        rocketnet_spam( "client ignored probe reply. not connected" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_WRONG_STATE]++;
        return 0;
    }

    bool size_ok = packet_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES;
    for ( int i = 0; i < client->num_probe_candidates; i++ )
    {
        if ( client->probe_candidates[i] == packet_bytes )
        {
            size_ok = true;
        }
    }

    if ( !size_ok )
    {
        rocketnet_spam( "client ignored probe reply. size is neither the small size nor a candidate" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_SIZE_NOT_CANDIDATE]++;
        return 0;
    }

    const uint8_t * p = packet_data + ROCKETNET_PREFILTER_BYTES;
    const uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), client->replay_session.highest_opened );
    if ( sequence == 0 )
    {
        rocketnet_spam( "client ignored probe reply. zero sequence" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_ZERO_SEQUENCE]++;
        return 0;
    }

    uint8_t opened[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    const int opened_bytes = rocketnet_open_sealed_packet( opened, NULL, (int) sizeof( opened ), packet_data, packet_bytes,
                                                           ROCKETNET_CONNECTION_PROBE_PACKET, sequence,
                                                           client->token_fields.protocol_id, client->connection_salt,
                                                           NULL, client->keys.session_server_to_client );
    if ( opened_bytes < 0 )
    {
        rocketnet_spam( "client ignored probe reply. did not open" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_DID_NOT_OPEN]++;
        rocketnet_client_integrity_failure( client );
        return 0;
    }

    int kind = -1;
    int size_field = 0;
    uint32_t pair = 0;
    if ( !rocketnet_probe_header_read( opened, opened_bytes, packet_bytes, &kind, &size_field, &pair ) )
    {
        rocketnet_spam( "client ignored probe reply. header or padding malformed" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_PADDING_NOT_ZERO]++;
        return 0;
    }

    client->last_receive_time = current_time;

    if ( kind == ROCKETNET_PROBE_KIND_CONFIRM )
    {
        // the server has raised to at least this size: the confirm is done

        if ( client->confirm_bytes > 0 && size_field >= client->confirm_bytes )
        {
            client->confirm_bytes = 0;
        }
        counters[ROCKETNET_COUNTER_CLIENT_PROBE_ACCEPTED]++;
        return 1;
    }

    if ( !client->probing || pair == 0 || pair > client->probe_pair )
    {
        rocketnet_spam( "client ignored probe reply. not probing, or a pair not sent" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_WRONG_STATE]++;
        return 0;
    }

    // a small reply counts for its own pair alone; a large reply at the
    // candidate from any pair proves it carried, however late it comes

    if ( packet_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES )
    {
        if ( pair != client->probe_pair || !client->probe_pair_out )
        {
            rocketnet_spam( "client ignored probe reply. a small reply of a pair already resolved" );

            counters[ROCKETNET_COUNTER_CLIENT_PROBE_WRONG_STATE]++;
            return 0;
        }

        client->probe_pair_small = 1;
        counters[ROCKETNET_COUNTER_CLIENT_PROBE_ACCEPTED]++;
        return 1;
    }

    if ( client->probe_waiting )
    {
        rocketnet_spam( "client ignored probe reply. a large reply while the walk waits to re-try" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_WRONG_STATE]++;
        return 0;
    }

    if ( packet_bytes != client->probe_candidates[client->probe_index] )
    {
        rocketnet_spam( "client ignored probe reply. a large reply at a candidate no longer probed" );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_WRONG_STATE]++;
        return 0;
    }

    client->probe_pair_large = 1;

    if ( packet_bytes > rocketnet_client_protocol_packet_bytes( client ) )
    {
        rocketnet_client_probe_raise( client, packet_bytes, current_time );
    }
    else
    {
        // P0 itself, checked once the first step up is ruled out, is
        // carried: the connection stays at P0, which is not an error, and
        // the first step up waits for its re-try

        rocketnet_debug( "client kept its packet size %d bytes. the next size up is ruled out", packet_bytes );

        client->probe_index = client->num_probe_candidates - 2;
        rocketnet_client_probe_wait( client, current_time );
    }

    counters[ROCKETNET_COUNTER_CLIENT_PROBE_ACCEPTED]++;
    return 1;
}

// proofs/tla/RNPathProbe.tla ClientSendPair, ClientResolvePair, ClientRuleOut,
// ClientFail, ClientRetry and ClientSendConfirm

void rocketnet_client_protocol_probe_update( struct rocketnet_client_protocol_t * client,
                                             rocketnet_time_t current_time,
                                             uint8_t * out_small,
                                             int * out_small_bytes,
                                             uint8_t * out_large,
                                             int * out_large_bytes )
{
    rocketnet_assert( client );
    rocketnet_assert( out_small_bytes );
    rocketnet_assert( out_large_bytes );

    *out_small_bytes = 0;
    *out_large_bytes = 0;

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return;
    }

    uint64_t * counters = client->counters->values;

    // a raise is confirmed until the server echoes it. The walk goes on
    // after a raise, so a confirm and a pair can be due together: the
    // confirm goes first, and the pair in the next update

    if ( client->confirm_bytes > 0 && current_time >= client->confirm_next_time )
    {
        *out_small_bytes = rocketnet_client_write_probe( client, ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES, ROCKETNET_PROBE_KIND_CONFIRM,
                                                         client->confirm_bytes, 0, out_small );
        client->confirm_next_time = current_time + ROCKETNET_LINK_MTU_CONFIRM_INTERVAL_SECONDS;
        counters[ROCKETNET_COUNTER_CLIENT_PROBE_SENT]++;
        return;
    }

    if ( !client->probing || current_time < client->probe_next_time )
    {
        return;
    }

    rocketnet_client_protocol_probe_resolve( client );

    if ( rocketnet_client_protocol_probe_rule_out( client, current_time ) < 0 || !client->probing )
    {
        return;
    }

    // a rule-out just now sets the wait, which ends in a later update

    if ( client->probe_waiting )
    {
        if ( current_time < client->probe_next_time )
        {
            return;
        }
        rocketnet_client_protocol_probe_retry( client );
    }

    rocketnet_client_protocol_probe_send_pair( client, current_time, out_small, out_small_bytes, out_large, out_large_bytes );
}

// the previous pair resolves without success (a large reply moves the walk
// on at once). A small reply with no large one is evidence about the size, not
// loss: a strike, and the pace holds. No small reply is loss: the
// candidate's strikes go back to zero, so only an unbroken run of pairs
// whose small probes came back rules a size out, and the next pair waits
// twice as long, up to MAX_INTERVAL (proofs/tla/RNPathProbe.tla
// ClientResolvePair, Strike)

int rocketnet_client_protocol_probe_resolve( struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );
    rocketnet_assert( client->probing );

    if ( !client->probe_pair_out )
    {
        return 0;
    }

    if ( client->probe_pair_small && !client->probe_pair_large )
    {
        client->probe_strikes++;
        client->counters->values[ROCKETNET_COUNTER_CLIENT_PROBE_STRIKE]++;
    }
    else if ( !client->probe_pair_small )
    {
        client->probe_strikes = 0;
#if ROCKETNET_FIXED_POINT
        client->probe_interval *= 2;
#else // #if ROCKETNET_FIXED_POINT
        client->probe_interval *= 2.0;
#endif // #if ROCKETNET_FIXED_POINT
        if ( client->probe_interval > ROCKETNET_LINK_MTU_PROBE_MAX_INTERVAL_SECONDS )
        {
            client->probe_interval = ROCKETNET_LINK_MTU_PROBE_MAX_INTERVAL_SECONDS;
        }
    }

    client->probe_pair_out = 0;
    client->probe_pair_small = 0;
    client->probe_pair_large = 0;

    return 1;
}

// the candidate's counted strikes rule it out, and the walk waits to re-try
// it on its schedule, measured from its first rule-out: the sizes above a
// ruled-out size are never tried before it is raised to (ClientRuleOut). At
// the first rule-out of the first step up, the connection still at P0, P0
// itself is checked first, its first pair now: its counted strikes end the
// connection in mtu probe failed, small probes being carried while packets
// of the connection's size are not (ClientFail); its large reply sends the
// walk to the wait (rocketnet_client_process_probe)

int rocketnet_client_protocol_probe_rule_out( struct rocketnet_client_protocol_t * client, rocketnet_time_t current_time )
{
    rocketnet_assert( client );
    rocketnet_assert( client->probing );

    if ( client->probe_strikes < ROCKETNET_LINK_MTU_PROBE_STRIKES )
    {
        return 0;
    }

    uint64_t * counters = client->counters->values;

    counters[ROCKETNET_COUNTER_CLIENT_PROBE_RULED_OUT]++;

    if ( client->probe_index == client->num_probe_candidates - 1 )
    {
        rocketnet_debug( "client failed. packet size %d bytes is not carried", client->probe_candidates[client->probe_index] );

        counters[ROCKETNET_COUNTER_CLIENT_PROBE_FAILED]++;
        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_MTU_PROBE_FAILED );
        return -1;
    }

    rocketnet_debug( "client ruled out packet size %d bytes", client->probe_candidates[client->probe_index] );

    client->probe_strikes = 0;

    // the size's schedule starts at its first rule-out; a re-try ruled out
    // again goes on with it

    const bool first = !client->probe_ruled;
    if ( first )
    {
        client->probe_ruled = 1;
        client->probe_retries = 0;
        client->probe_retry_time = current_time;
    }

    // probe_index stays at the ruled-out size while the walk waits for it

    const int p0 = client->probe_candidates[client->num_probe_candidates - 1];

    if ( !first || rocketnet_client_protocol_packet_bytes( client ) != p0 )
    {
        rocketnet_client_probe_wait( client, current_time );
        return 1;
    }

    client->probe_index = client->num_probe_candidates - 1;
    client->probe_interval = rocketnet_client_probe_first_interval( client );
    return 1;
}

// the wait is over: the ruled-out size is probed again, as a fresh step at
// the first interval with its strikes at zero, its first pair now
// (ClientRetry)

int rocketnet_client_protocol_probe_retry( struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );
    rocketnet_assert( client->probing );

    if ( !client->probe_waiting )
    {
        return 0;
    }

    rocketnet_debug( "client re-tries packet size %d bytes", client->probe_candidates[client->probe_index] );

    client->probe_waiting = 0;
    client->probe_strikes = 0;
    client->probe_interval = rocketnet_client_probe_first_interval( client );
    return 1;
}

// the next pair: the small probe and the large one at the walk's candidate,
// one new pair number (ClientSendPair)

void rocketnet_client_protocol_probe_send_pair( struct rocketnet_client_protocol_t * client,
                                                rocketnet_time_t current_time,
                                                uint8_t * out_small,
                                                int * out_small_bytes,
                                                uint8_t * out_large,
                                                int * out_large_bytes )
{
    rocketnet_assert( client );
    rocketnet_assert( client->probing );
    rocketnet_assert( !client->probe_waiting );
    rocketnet_assert( !client->probe_pair_out );
    rocketnet_assert( client->probe_strikes < ROCKETNET_LINK_MTU_PROBE_STRIKES );

    const int candidate = client->probe_candidates[client->probe_index];

    client->probe_pair++;
    if ( client->probe_pair == 0 )
    {
        client->probe_pair = 1;
    }
    client->probe_pair_out = 1;
    client->probe_pair_small = 0;
    client->probe_pair_large = 0;
    client->probe_next_time = current_time + client->probe_interval;

    *out_small_bytes = rocketnet_client_write_probe( client, ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES, ROCKETNET_PROBE_KIND_PROBE,
                                                     ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES, client->probe_pair, out_small );
    *out_large_bytes = rocketnet_client_write_probe( client, candidate, ROCKETNET_PROBE_KIND_PROBE,
                                                     candidate, client->probe_pair, out_large );
    client->counters->values[ROCKETNET_COUNTER_CLIENT_PROBE_SENT] += 2;
}

// proofs/tla/ClientConnection.tla ClientRecvDenied

static int rocketnet_client_process_denied( struct rocketnet_client_protocol_t * client,
                                            const uint8_t * packet_data,
                                            int packet_bytes,
                                            rocketnet_time_t current_time )
{
    uint64_t * counters = client->counters->values;

    (void) current_time;

    counters[ROCKETNET_COUNTER_CLIENT_DENIED_RECEIVED]++;

    // TRANSPORT.md t10 step 6: the per-type size check runs before the state gate

    if ( packet_bytes != ROCKETNET_CONNECTION_DENIED_WIRE_BYTES )
    {
        rocketnet_spam( "client ignored denied. wrong size" );

        counters[ROCKETNET_COUNTER_CLIENT_DENIED_WRONG_SIZE]++;
        return 0;
    }

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST &&
         client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
    {
        rocketnet_spam( "client ignored denied. wrong state" );

        counters[ROCKETNET_COUNTER_CLIENT_DENIED_WRONG_STATE]++;
        return 0;
    }

    const uint8_t * p = packet_data + ROCKETNET_PREFILTER_BYTES;
    uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), client->handshake_highest_opened );
    if ( sequence == 0 )
    {
        rocketnet_spam( "client ignored denied. zero sequence" );

        counters[ROCKETNET_COUNTER_CLIENT_DENIED_ZERO_SEQUENCE]++;
        return 0;
    }

    // a client that holds handshake keys opens with them and ignores the
    // carried nonce; one that does not derives temporaries from it. either
    // way an off-path attacker cannot deny: without the token keys, nothing
    // it sends opens.

    uint8_t opened[ROCKETNET_CONNECTION_DENIED_WIRE_BYTES];
    uint8_t nonce_out[ROCKETNET_SESSION_NONCE_BYTES];
    int opened_bytes;

    if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
    {
        opened_bytes = rocketnet_open_sealed_packet( opened, nonce_out, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES,
                                                     packet_data, packet_bytes,
                                                     ROCKETNET_CONNECTION_DENIED_PACKET, sequence,
                                                     client->token_fields.protocol_id, client->connection_salt,
                                                     NULL, client->keys.handshake_server_to_client );
    }
    else
    {
        uint8_t carried_nonce[ROCKETNET_SESSION_NONCE_BYTES];
        memcpy( carried_nonce, packet_data + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, ROCKETNET_SESSION_NONCE_BYTES );

        struct rocketnet_connection_keys_t temporary_keys;
        rocketnet_derive_handshake_keys( &temporary_keys,
                                         client->token.client_to_server_key,
                                         client->token.server_to_client_key,
                                         client->connection_salt, carried_nonce );

        opened_bytes = rocketnet_open_sealed_packet( opened, nonce_out, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES,
                                                     packet_data, packet_bytes,
                                                     ROCKETNET_CONNECTION_DENIED_PACKET, sequence,
                                                     client->token_fields.protocol_id, client->connection_salt,
                                                     NULL, temporary_keys.handshake_server_to_client );

        sodium_memzero( &temporary_keys, sizeof( temporary_keys ) );
    }

    if ( opened_bytes != 0 )
    {
        rocketnet_spam( "client ignored denied. did not open" );

        counters[ROCKETNET_COUNTER_CLIENT_DENIED_DID_NOT_OPEN]++;

        rocketnet_client_integrity_failure( client );
        return 0;
    }

    counters[ROCKETNET_COUNTER_CLIENT_DENIED_ACCEPTED]++;

    rocketnet_debug( "client connection denied by server" );

    rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED );

    return 1;
}

// the session types share one shape: size floor, state gate, sequence,
// replay check, open, replay advance, ack block -- then their own action

struct rocketnet_client_session_counters_t
{
    int received;
    int wrong_state;
    int wrong_size;
    int zero_sequence;
    int already_received;
    int did_not_open;
    int bad_ack_block;
    int wrong_opened_size;
};

// A type's own check on its type data, run after the shared ack-block and
// size checks and before any commit, per the reading order: a packet the
// type refuses here keeps only its replay-window mark. Returns 1 to accept,
// 0 to refuse (the validator counts its own reason). NULL when the size
// check is the whole check.

typedef int ( *rocketnet_client_type_data_validator_t )( struct rocketnet_client_protocol_t * client,
                                                         const uint8_t * type_data,
                                                         int type_data_bytes );

// The state rung of every session type (TRANSPORT.md t11.3): a keep-alive,
// disconnect or standalone ack is processed from sending connection response
// on, where the session keys are born; a payload only once
// connected. The keep-alive that connects the client can arrive after the
// server's first payloads, and a payload delivered before connected let the
// application reply on a connection that could not yet send. The server's
// resend carries a reliable message again after the keep-alive
// (proofs/tla/ClientConnection.tla PayloadOnlyWhenConnected; ClientRecvEarlyPayload
// under SpecEarlyPayload is the delivery before connected that it refuses).

static bool rocketnet_client_session_state_accepts( const struct rocketnet_client_protocol_t * client, uint8_t packet_type )
{
    if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return true;
    }
    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
    {
        return false;
    }

    return packet_type != ROCKETNET_CONNECTION_PAYLOAD_PACKET;
}

// proofs/tla/ClientConnection.tla ClientRecvSession (ClientRecvSessionRule with Erase
// TRUE: an accepted disconnect zeroes the keys through rocketnet_client_set_state)
// and proofs/tla/RNClientIoDecrypt.tla UpdateConsume: one session packet through the reading order -- wire
// floor, state, sequence, replay, open, replay advance, ack block, the type's
// size and own check, then the commit. The packet is either raw (opened
// here) or a record the I/O thread already worked, whose verdict takes the
// open's place at the same rung with the same counter. On success the type
// data's offset into opened lands in out_type_data_offset and its length is
// returned; -1 means refused, the reason counted.

static int rocketnet_client_open_session( struct rocketnet_client_protocol_t * client,
                                          uint8_t packet_type,
                                          const struct rocketnet_client_session_counters_t * type_counters,
                                          const uint8_t * packet_data,
                                          int packet_bytes,
                                          rocketnet_time_t current_time,
                                          uint8_t * opened,
                                          int opened_capacity,
                                          int * out_type_data_offset,
                                          rocketnet_client_type_data_validator_t type_data_validator )
{
    uint64_t * counters = client->counters->values;
    const int verdict = client->record_verdict;

    counters[type_counters->received]++;

    if ( packet_bytes < rocketnet_session_min_wire_bytes( packet_type ) || verdict == ROCKETNET_CLIENT_IO_VERDICT_WRONG_SIZE )
    {
        rocketnet_spam( "client ignored session packet. below the type's wire floor" );
        counters[type_counters->wrong_size]++;
        return -1;
    }

    // session traffic exists only from sending connection response on: the
    // keys that open it are born at the challenge

    if ( !rocketnet_client_session_state_accepts( client, packet_type ) )
    {
        rocketnet_spam( "client ignored session packet. wrong state" );
        counters[type_counters->wrong_state]++;
        return -1;
    }

    const uint8_t * p = packet_data + ROCKETNET_PREFILTER_BYTES;
    const uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), client->replay_session.highest_opened );

    // a record the I/O thread refused takes this thread's own cheap rungs
    // first, so its counter matches the packet opened here

    if ( verdict != ROCKETNET_CLIENT_IO_VERDICT_OPENED )
    {
        if ( sequence == 0 )
        {
            rocketnet_spam( "client ignored session packet. zero sequence" );
            counters[type_counters->zero_sequence]++;
            return -1;
        }

        if ( rocketnet_replay_already_received( &client->replay_session, sequence ) )
        {
            rocketnet_spam( "client ignored session packet. already received" );
            counters[type_counters->already_received]++;
            return -1;
        }
    }

    int opened_bytes = -1;

    switch ( verdict )
    {
        case ROCKETNET_CLIENT_IO_VERDICT_RAW:
            opened_bytes = rocketnet_open_sealed_packet( opened, NULL, opened_capacity, packet_data, packet_bytes, packet_type,
                                                         sequence, client->token_fields.protocol_id,
                                                         client->connection_salt, NULL,
                                                         client->keys.session_server_to_client );
            if ( opened_bytes < 0 )
            {
                rocketnet_spam( "client ignored session packet. did not open" );
                counters[type_counters->did_not_open]++;
                rocketnet_client_integrity_failure( client );
                return -1;
            }
            break;

        case ROCKETNET_CLIENT_IO_VERDICT_ZERO_SEQUENCE:
            rocketnet_spam( "client ignored session packet. zero sequence" );
            counters[type_counters->zero_sequence]++;
            return -1;

        case ROCKETNET_CLIENT_IO_VERDICT_ALREADY_RECEIVED:
            rocketnet_spam( "client ignored session packet. already received" );
            counters[type_counters->already_received]++;
            return -1;

        case ROCKETNET_CLIENT_IO_VERDICT_DID_NOT_OPEN:
            rocketnet_spam( "client ignored session packet. did not open" );
            counters[type_counters->did_not_open]++;
            rocketnet_client_integrity_failure( client );
            return -1;

        case ROCKETNET_CLIENT_IO_VERDICT_OPENED:

            // the I/O thread opened it in place behind the wire header. A
            // sequence that disagrees with the record is counted did not
            // open, with no integrity failure: the bytes were authentic.

            if ( sequence != client->record_sequence )
            {
                rocketnet_spam( "client ignored session packet. sequence disagrees with the I/O thread" );
                counters[type_counters->did_not_open]++;
                return -1;
            }

            if ( rocketnet_replay_already_received( &client->replay_session, sequence ) )
            {
                rocketnet_spam( "client ignored session packet. already received" );
                counters[type_counters->already_received]++;
                return -1;
            }

            opened_bytes = packet_bytes - ROCKETNET_PACKET_OVERHEAD_BYTES;
            if ( opened_bytes < 0 || opened_bytes > opened_capacity )
            {
                rocketnet_spam( "client ignored session packet. opened size exceeds buffer capacity" );
                counters[type_counters->wrong_size]++;
                return -1;
            }

            memcpy( opened, packet_data + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, (size_t) opened_bytes );
            break;

        default:
            rocketnet_assert( 0 );
            return -1;
    }

    // mark received and advance the high-water mark first, per the reading
    // order: no malformed or mis-sized packet has any effect beyond its
    // replay-window mark

    rocketnet_replay_advance( &client->replay_session, sequence );

    // the ack block at the front of the opened data, read against this end's
    // own highest sent session sequence (proofs/tla/AckBlockWrap.tla ReadBlock): a
    // malformed block refuses the whole packet

    struct rocketnet_ack_block_t block;
    const uint64_t highest_sent = rocketnet_client_protocol_highest_sent_session( client );
    const int block_bytes = client->low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT
                                ? rn_sparse_ack_read( &block, opened, opened_bytes, highest_sent )
                                : rocketnet_ack_block_read( &block, opened, opened_bytes, highest_sent );
    if ( block_bytes == 0 )
    {
        rocketnet_spam( "client ignored session packet. bad ack block" );
        counters[type_counters->bad_ack_block]++;
        return -1;
    }

    const int type_data_bytes = opened_bytes - block_bytes;
    if ( !rocketnet_session_type_data_fits( packet_type, type_data_bytes ) )
    {
        rocketnet_spam( "client ignored session packet. wrong opened size" );
        counters[type_counters->wrong_opened_size]++;
        return -1;
    }

    if ( type_data_validator && !type_data_validator( client, opened + block_bytes, type_data_bytes ) )
    {
        return -1;
    }

    // every check passed: only now does the packet keep the connection
    // alive, feed the trackers, apply its block and add to the ack debt

    client->last_receive_time = current_time;
    client->received_session_sequence = sequence;

    // the first session packet accepted before the connection is confirmed
    // answers the connection response: the third handshake round trip

    if ( !client->rtt_session_sampled && client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
    {
        rocketnet_client_rtt_sample( client, current_time );
        client->rtt_session_sampled = 1;
    }

    if ( rocketnet_session_ack_eligible_on_open( packet_type ) )
    {
        rocketnet_ack_endpoint_accept( &client->ack, sequence );
        rocketnet_replay_advance( &client->accepted_session, sequence );
    }

    rocketnet_ack_endpoint_record_received( &client->ack, sequence, packet_bytes, current_time );

    rocketnet_ack_endpoint_process_block( &client->ack, &block, current_time,
                                          client->acked_packet_ids, ROCKETNET_SENT_PACKET_BUFFER_SIZE, &client->num_acked,
                                          &counters[ROCKETNET_COUNTER_CLIENT_ACK_UNKNOWN_SEQUENCE],
                                          &counters[ROCKETNET_COUNTER_CLIENT_ACKED_BATCH_FULL] );

    if ( rocketnet_session_elicits_ack( packet_type ) )
    {
        client->ack.ack_debt++;
    }

    *out_type_data_offset = block_bytes;

    return type_data_bytes;
}

// The keep-alive's eight type bytes name the client index and the slot
// count: the client is in slot x of y. The slot count is at least 1 and at
// most ROCKETNET_KEEP_ALIVE_MAX_SLOT_COUNT, the most clients any server can be
// built with, and the index is below it; within that the client has no
// opinion about the server's slot count, so a client of any build connects
// to a server of any build. Checked here, as the open's type-data validator,
// so a keep-alive whose index or count is invalid is refused before the open
// commits: per the reading order it then keeps only its replay-window mark
// and does not refresh the idle timeout or feed the trackers. The refusal
// keeps its existing counter.

ROCKETNET_WIRE_STATIC_ASSERT( ROCKETNET_MAX_CLIENTS <= ROCKETNET_KEEP_ALIVE_MAX_SLOT_COUNT, "every build's slot count fits a keep-alive" );

static int rocketnet_client_validate_keep_alive( struct rocketnet_client_protocol_t * client,
                                                 const uint8_t * type_data,
                                                 int type_data_bytes )
{
    (void) type_data_bytes;         // the open sized the eight type bytes

    // both fields are u32 (t10 step 17, t13.1), compared as read, before the
    // client stores them as int: the count at most the build ceiling, the
    // index below the count, which is then at least 1. Neither can then be a
    // negative int.

    const uint8_t * p = type_data;
    const uint32_t client_index = rocketnet_read_uint32( &p );
    const uint32_t max_clients = rocketnet_read_uint32( &p );

    const uint32_t slot_limit = client->low_bandwidth ? ROCKETNET_KEEP_ALIVE_MAX_SLOT_COUNT : ROCKETNET_REGULAR_MAX_CLIENTS;
    if ( max_clients > slot_limit || client_index >= max_clients )
    {
        rocketnet_spam( "client rejected keep-alive. invalid index" );

        client->counters->values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE]++;
        return 0;
    }

    return 1;
}

static int rocketnet_client_process_keep_alive( struct rocketnet_client_protocol_t * client,
                                                const uint8_t * packet_data,
                                                int packet_bytes,
                                                rocketnet_time_t current_time )
{
    static const struct rocketnet_client_session_counters_t type_counters = {
        ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_RECEIVED, ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_STATE,
        ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_SIZE,
        ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_ZERO_SEQUENCE, ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_ALREADY_RECEIVED,
        ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_DID_NOT_OPEN, ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_BAD_ACK_BLOCK,
        ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE
    };

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    int type_data_offset = 0;
    int type_data_bytes = rocketnet_client_open_session( client, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET,
                                                         &type_counters,
                                                         packet_data, packet_bytes,
                                                         current_time, opened, (int) sizeof( opened ), &type_data_offset,
                                                         rocketnet_client_validate_keep_alive );
    if ( type_data_bytes < 0 )
    {
        return 0;
    }

    client->counters->values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_ACCEPTED]++;

    rocketnet_spam( "client received keep alive" );

    // the first keep-alive is how the client learns it is connected, and which slot it holds; the validator already accepted its index

    if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
    {
        const uint8_t * p = opened + type_data_offset;
        client->client_index = (int) rocketnet_read_uint32( &p );
        client->max_clients = (int) rocketnet_read_uint32( &p );
        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

        // the walk starts at connect at the next size up from P0, its first
        // pair at the next probe update; a one-candidate list never probes.
        // The walk's fields are set here, whatever the connection before
        // left; the pair's replies (probe_pair_small, probe_pair_large) and
        // the confirm (confirm_bytes, confirm_next_time) are cleared only by
        // the connect's rocketnet_client_connection_reset (proofs/tla/
        // RNPathProbe.tla Reuse)

        if ( client->num_probe_candidates > 1 )
        {
            client->probing = 1;
            client->probe_index = client->num_probe_candidates - 2;
            client->probe_strikes = 0;
            client->probe_ruled = 0;
            client->probe_waiting = 0;
            client->probe_retries = 0;
#if ROCKETNET_FIXED_POINT
            client->probe_retry_time = 0;
#else // #if ROCKETNET_FIXED_POINT
            client->probe_retry_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
            client->probe_pair = 0;
            client->probe_pair_out = 0;
            client->probe_next_time = current_time;
            client->probe_interval = rocketnet_client_probe_first_interval( client );
        }
    }

    return 1;
}

static int rocketnet_client_process_payload( struct rocketnet_client_protocol_t * client,
                                             const uint8_t * packet_data,
                                             int packet_bytes,
                                             rocketnet_time_t current_time,
                                             uint8_t * out_payload,
                                             int * out_payload_bytes )
{
    static const struct rocketnet_client_session_counters_t type_counters = {
        ROCKETNET_COUNTER_CLIENT_PAYLOAD_RECEIVED, ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_STATE,
        ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_SIZE,
        ROCKETNET_COUNTER_CLIENT_PAYLOAD_ZERO_SEQUENCE, ROCKETNET_COUNTER_CLIENT_PAYLOAD_ALREADY_RECEIVED,
        ROCKETNET_COUNTER_CLIENT_PAYLOAD_DID_NOT_OPEN, ROCKETNET_COUNTER_CLIENT_PAYLOAD_BAD_ACK_BLOCK,
        ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_OPENED_SIZE
    };

    // payloads are processed only once connected (TRANSPORT.md t11.3):
    // see rocketnet_client_session_state_accepts

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    int type_data_offset = 0;
    int type_data_bytes = rocketnet_client_open_session( client, ROCKETNET_CONNECTION_PAYLOAD_PACKET,
                                                         &type_counters,
                                                         packet_data, packet_bytes,
                                                         current_time, opened, (int) sizeof( opened ), &type_data_offset, NULL );
    if ( type_data_bytes < 0 )
    {
        return 0;
    }

    memcpy( out_payload, opened + type_data_offset, (size_t) type_data_bytes );

    *out_payload_bytes = type_data_bytes;

    if ( !client->defer_payload_acks )
    {
        rocketnet_client_protocol_accept_payload( client, client->received_session_sequence );
    }

    client->counters->values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_DELIVERED]++;

    rocketnet_spam( "client received payload (%d bytes)", type_data_bytes );

    return 1;
}

static int rocketnet_client_process_ack( struct rocketnet_client_protocol_t * client,
                                         const uint8_t * packet_data,
                                         int packet_bytes,
                                         rocketnet_time_t current_time )
{
    static const struct rocketnet_client_session_counters_t type_counters = {
        ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED, ROCKETNET_COUNTER_CLIENT_ACK_WRONG_STATE,
        ROCKETNET_COUNTER_CLIENT_ACK_WRONG_SIZE,
        ROCKETNET_COUNTER_CLIENT_ACK_ZERO_SEQUENCE, ROCKETNET_COUNTER_CLIENT_ACK_ALREADY_RECEIVED,
        ROCKETNET_COUNTER_CLIENT_ACK_DID_NOT_OPEN, ROCKETNET_COUNTER_CLIENT_ACK_BAD_ACK_BLOCK,
        ROCKETNET_COUNTER_CLIENT_ACK_WRONG_OPENED_SIZE
    };

    // the standalone ack: the block is the packet. opened, replay-marked and reported like any session packet, and never eliciting one back.

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    int type_data_offset = 0;
    int type_data_bytes = rocketnet_client_open_session( client, ROCKETNET_CONNECTION_ACK_PACKET,
                                                         &type_counters,
                                                         packet_data, packet_bytes,
                                                         current_time, opened, (int) sizeof( opened ), &type_data_offset, NULL );
    if ( type_data_bytes < 0 )
    {
        return 0;
    }

    client->counters->values[ROCKETNET_COUNTER_CLIENT_ACK_ACCEPTED]++;

    rocketnet_spam( "client received standalone ack" );

    return 1;
}

static int rocketnet_client_process_disconnect( struct rocketnet_client_protocol_t * client,
                                                const uint8_t * packet_data,
                                                int packet_bytes,
                                                rocketnet_time_t current_time )
{
    static const struct rocketnet_client_session_counters_t type_counters = {
        ROCKETNET_COUNTER_CLIENT_DISCONNECT_RECEIVED, ROCKETNET_COUNTER_CLIENT_DISCONNECT_WRONG_STATE,
        ROCKETNET_COUNTER_CLIENT_DISCONNECT_WRONG_SIZE,
        ROCKETNET_COUNTER_CLIENT_DISCONNECT_ZERO_SEQUENCE, ROCKETNET_COUNTER_CLIENT_DISCONNECT_ALREADY_RECEIVED,
        ROCKETNET_COUNTER_CLIENT_DISCONNECT_DID_NOT_OPEN, ROCKETNET_COUNTER_CLIENT_DISCONNECT_BAD_ACK_BLOCK,
        ROCKETNET_COUNTER_CLIENT_DISCONNECT_WRONG_OPENED_SIZE
    };

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    int type_data_offset = 0;
    int type_data_bytes = rocketnet_client_open_session( client, ROCKETNET_CONNECTION_DISCONNECT_PACKET,
                                                         &type_counters,
                                                         packet_data, packet_bytes,
                                                         current_time, opened, (int) sizeof( opened ), &type_data_offset, NULL );
    if ( type_data_bytes < 0 )
    {
        return 0;
    }

    client->counters->values[ROCKETNET_COUNTER_CLIENT_DISCONNECT_ACCEPTED]++;

    rocketnet_debug( "client disconnected by server" );

    rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    return 1;
}

int rocketnet_client_protocol_process_packet( struct rocketnet_client_protocol_t * client,
                                              const uint8_t * packet_data,
                                              int packet_bytes,
                                              rocketnet_time_t current_time,
                                              uint8_t * out_payload,
                                              int out_payload_capacity,
                                              int * out_payload_bytes )
{
    rocketnet_assert( client );
    rocketnet_assert( packet_data );
    rocketnet_assert( out_payload );
    rocketnet_assert( out_payload_bytes );

    uint64_t * counters = client->counters->values;

    *out_payload_bytes = 0;

    // the caller's buffer must hold the largest ordinary payload: a smaller
    // one is refused here, once per call and before the packet is read, so an
    // overrun cannot happen and the protocol state is left untouched. the
    // transport reports the same condition from its own cursor.

    if ( out_payload_capacity < ROCKETNET_RECEIVE_PAYLOAD_BYTES )
    {
        rocketnet_spam( "client dropped packet. output capacity too small" );

        counters[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL]++;
        return 0;
    }

    client->received_session_sequence = 0;

    counters[ROCKETNET_COUNTER_PACKETS_RECEIVED]++;

    int packet_type = rocketnet_prefilter_check( packet_data, packet_bytes, client->packet_filter );
    if ( packet_type < 0 )
    {
        rocketnet_spam( "client dropped packet. prefilter" );

        counters[rocketnet_prefilter_counter( packet_type )]++;
        return 0;
    }

    // types 10 through 255 are reserved and ignored by a conforming receiver

    if ( packet_type >= ROCKETNET_FIRST_RESERVED_PACKET_TYPE )
    {
        rocketnet_spam( "client dropped packet. reserved type" );

        counters[ROCKETNET_COUNTER_RESERVED_TYPE]++;
        return 0;
    }

    // a client never processes what only a client sends -- request, response, and its own session sends arriving back are junk

    if ( packet_type == ROCKETNET_CONNECTION_REQUEST_PACKET ||
         packet_type == ROCKETNET_CONNECTION_RESPONSE_PACKET )
    {
        rocketnet_spam( "client dropped packet. wrong direction" );

        counters[ROCKETNET_COUNTER_WRONG_DIRECTION]++;
        return 0;
    }

    switch ( packet_type )
    {
        case ROCKETNET_CONNECTION_COOKIE_PACKET:
            return rocketnet_client_process_cookie( client, packet_data, packet_bytes );
        case ROCKETNET_CONNECTION_CHALLENGE_PACKET:
            return rocketnet_client_process_challenge( client, packet_data, packet_bytes, current_time );
        case ROCKETNET_CONNECTION_DENIED_PACKET:
            return rocketnet_client_process_denied( client, packet_data, packet_bytes, current_time );
        case ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET:
            return rocketnet_client_process_keep_alive( client, packet_data, packet_bytes, current_time );
        case ROCKETNET_CONNECTION_PAYLOAD_PACKET:
            return rocketnet_client_process_payload( client, packet_data, packet_bytes, current_time, out_payload, out_payload_bytes );
        case ROCKETNET_CONNECTION_DISCONNECT_PACKET:
            return rocketnet_client_process_disconnect( client, packet_data, packet_bytes, current_time );
        case ROCKETNET_CONNECTION_ACK_PACKET:
            return rocketnet_client_process_ack( client, packet_data, packet_bytes, current_time );
        case ROCKETNET_CONNECTION_PROBE_PACKET:
            return rocketnet_client_process_probe( client, packet_data, packet_bytes, current_time );
    }

    return 0;
}

// The fill-phase pair behind the client's acquire/commit send surface --
// the same phase contract as the server's: update on the main thread,
// start and seal from any game thread strictly between updates, the only
// shared words a sequence add and a timestamp store.

// proofs/tla/RNClientIoDecrypt.tla UpdateConsume
// proofs/tla/RNClientIoDecrypt.tla IoTakeKeys, IoDropKeys and IoKeepKeys: the I/O
// thread reads the epoch at the top of a drain and takes, zeroes or keeps its
// open key copy.
// proofs/tla/RNClientIoDecrypt.tla IoReceive, IoCheck and IoOpen: the I/O thread
// drains datagrams into its buffer, runs the cheap replay check and the AEAD,
// tagging each record opened, replay, forged or raw.
// proofs/tla/RNClientIoDecrypt.tla IoPublish, IoOwe, IoWait, IoWake and IoClearWake:
// the I/O thread makes its records visible to update, waits on the wake, and
// burns a wake it does not need. The model keeps the two-buffer handshake of
// RNClientIo as an abstraction of the receive handoff: IoPublish stands for
// the commit of rocketnet_receive_handoff_commit (records become visible to
// update only there, each opened before it), and IoOwe has no step in the code
// now, since the commit never owes a publish: it always makes the count
// visible, and a full buffer update has not started on waits on the wake
// (proofs/tla/RNReceiveHandoff.tla is the handoff itself).
// proofs/tla/RNClientIoDecrypt.tla Expose, Return and Done: update takes the
// committed records at its start (Expose stands for the begin of the receive
// handoff's Call); Return has no step in the code now, since update hands no
// buffer back; the behaviour ends drained.
// proofs/tla/RNClientIoDecrypt.tla Tag: each step records its thread as the writer,
// which the SingleWriter invariant reads.

int rocketnet_client_protocol_process_record( struct rocketnet_client_protocol_t * client,
                                              const uint8_t * packet_data,
                                              int packet_bytes,
                                              uint8_t verdict,
                                              uint64_t sequence,
                                              rocketnet_time_t current_time,
                                              uint8_t * out_payload,
                                              int out_payload_capacity,
                                              int * out_payload_bytes )
{
    rocketnet_assert( client );

    if ( verdict == ROCKETNET_CLIENT_IO_VERDICT_RAW )
    {
        return rocketnet_client_protocol_process_packet( client, packet_data, packet_bytes, current_time,
                                                         out_payload, out_payload_capacity, out_payload_bytes );
    }

    client->record_verdict = verdict;
    client->record_sequence = sequence;

    const int result = rocketnet_client_protocol_process_packet( client, packet_data, packet_bytes, current_time,
                                                                 out_payload, out_payload_capacity, out_payload_bytes );

    client->record_verdict = ROCKETNET_CLIENT_IO_VERDICT_RAW;
    client->record_sequence = 0;

    return result;
}

// proofs/tla/SessionSendSequence.tla FillStart: the sequence is one atomic add.
int rocketnet_client_protocol_start_payload( struct rocketnet_client_protocol_t * client, uint64_t * sequence )
{
    rocketnet_assert( client );
    rocketnet_assert( sequence );

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return 0;
    }

    *sequence = rocketnet_platform_atomic_add_u64( &client->send_sequence_session, 1 );

    return 1;
}

// proofs/tla/RNClientIoDecrypt.tla FillAckBuild: a fill thread builds the ack block
// from a receive window only update writes, and writes nothing shared.

// proofs/tla/SessionSendSequence.tla FillSeal: seals the held sequence and
// records it sent, which folds the ack baseline.
int rocketnet_client_protocol_seal_payload_frame( struct rocketnet_client_protocol_t * client,
                                                  uint64_t sequence,
                                                  uint64_t packet_id,
                                                  uint8_t * wire_start,
                                                  int payload_bytes,
                                                  rocketnet_time_t current_time )
{
    rocketnet_assert( client );
    rocketnet_assert( wire_start );

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return 0;
    }

    // the connection's payload capacity C(P) (sdk/rocketnet_link_mtu.h):
    // ROCKETNET_MAX_PACKET_PAYLOAD_BYTES at the default packet size

    const int packet_bytes = rocketnet_client_protocol_packet_bytes( client );
    if ( payload_bytes < 1 || payload_bytes > rocketnet_link_mtu_payload_bytes( packet_bytes ) )
    {
        return 0;
    }

    // the application's bytes come first: the block truncates to the room the packet size leaves, oldest entries dropped first. the 7-byte minimum always fits.

    uint8_t ack_block[ROCKETNET_ACK_BLOCK_MAX_BYTES];
    uint64_t complete_through = 0;
    const bool confirm = client->ack_of_ack;
    int ack_block_bytes = rocketnet_session_ack_block_build( ack_block, packet_bytes, payload_bytes, &client->accepted_session,
                                                             confirm ? client->ack.confirmed : 0, confirm ? &complete_through : NULL, client->low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT );

    int wire_bytes = rocketnet_write_sealed_payload_in_place( wire_start, client->packet_filter, sequence,
                                                              ack_block, ack_block_bytes,
                                                              payload_bytes, client->token_fields.protocol_id,
                                                              client->connection_salt,
                                                              client->keys.session_client_to_server );
    if ( wire_bytes == 0 )
    {
        return 0;
    }

    rocketnet_ack_count_sent_result( rocketnet_ack_endpoint_record_sent_classified( &client->ack, sequence, wire_bytes, packet_id, 1, current_time,
                                                                                    ack_block_bytes, false, complete_through ),
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_LOST],
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] );

    rocketnet_platform_atomic_store_u64( &client->ack.ack_debt, 0 );        // fill-phase threads reset concurrently

#if ROCKETNET_FIXED_POINT
    rocketnet_platform_atomic_store_time( &client->last_send_time, current_time );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_platform_atomic_store_double( &client->last_send_time, current_time );
#endif // #if ROCKETNET_FIXED_POINT

    return wire_bytes;
}

#if ROCKETNET_DEV
int rocketnet_client_protocol_write_payload( struct rocketnet_client_protocol_t * client,
                                             const uint8_t * payload_data,
                                             int payload_bytes,
                                             rocketnet_time_t current_time,
                                             uint8_t * out_packet )
{
    rocketnet_assert( client );
    rocketnet_assert( payload_data );
    rocketnet_assert( out_packet );

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        return 0;
    }

    const int packet_bytes = rocketnet_client_protocol_packet_bytes( client );
    if ( payload_bytes < 1 || payload_bytes > rocketnet_link_mtu_payload_bytes( packet_bytes ) )
    {
        return 0;
    }

    uint8_t plaintext[ROCKETNET_ACK_BLOCK_MAX_BYTES + ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];

    uint64_t complete_through = 0;
    const bool confirm = client->ack_of_ack;
    int block_bytes = rocketnet_session_ack_block_build( plaintext, packet_bytes, payload_bytes, &client->accepted_session,
                                                         confirm ? client->ack.confirmed : 0, confirm ? &complete_through : NULL, client->low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT );
    memcpy( plaintext + block_bytes, payload_data, (size_t) payload_bytes );

    // proofs/tla/SessionSendSequence.tla ControlTake and ControlSeal: the
    // sequence is taken in one fetch-add and is the one sealed below.
    const uint64_t sequence = rocketnet_session_sequence_take( &client->send_sequence_session );
#if ROCKETNET_DEV
    rocketnet_dev_session_sequence_taken( sequence );
#endif // #if ROCKETNET_DEV

    int bytes = rocketnet_write_sealed_packet( out_packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET,
                                               client->packet_filter, sequence,
                                               NULL, plaintext, block_bytes + payload_bytes,
                                               client->token_fields.protocol_id, client->connection_salt,
                                               NULL, client->keys.session_client_to_server );
    if ( bytes == 0 )
    {
        return 0;
    }


    rocketnet_ack_count_sent_result( rocketnet_ack_endpoint_record_sent_classified( &client->ack, sequence, bytes, 0, 0, current_time,
                                                                                    block_bytes, false, complete_through ),
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_LOST],
                                     &client->counters->values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] );

    client->last_send_time = current_time;
    client->ack.ack_debt = 0;

    rocketnet_spam( "client sent payload (%d bytes)", payload_bytes );

    return bytes;
}
#endif // #if ROCKETNET_DEV

// proofs/tla/ClientConnection.tla AppDisconnect
// proofs/tla/ClientConnection.tla ClientDiscCopy: seals each copy of the disconnect
// burst once; the burst is never retransmitted.

void rocketnet_client_protocol_disconnect( struct rocketnet_client_protocol_t * client,
                                           uint8_t * out_packets,
                                           int * out_packet_count,
                                           int * out_packet_bytes )
{
    rocketnet_assert( client );
    rocketnet_assert( out_packets );
    rocketnet_assert( out_packet_count );
    rocketnet_assert( out_packet_bytes );

    *out_packet_count = 0;
    *out_packet_bytes = 0;

    // before the session keys exist there is nothing to seal: the state simply resets, and the server's half-open mapping dies at its deadline

    if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE ||
         client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        // each packet of the burst opens with the same ack block -- the receive state does not move between them -- so the burst shares one wire size

        int burst_bytes = 0;

        for ( int i = 0; i < ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS; i++ )
        {
            int bytes = rocketnet_client_write_session_packet( client, ROCKETNET_CONNECTION_DISCONNECT_PACKET,
                                                               NULL, 0, client->last_send_time,
                                                               out_packets + i * ROCKETNET_SEND_BUDGET );
            rocketnet_assert( bytes >= ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES );
            rocketnet_assert( i == 0 || bytes == burst_bytes );

            burst_bytes = bytes;
        }

        *out_packet_count = ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS;
        *out_packet_bytes = burst_bytes;

        rocketnet_debug( "client sent %d redundant disconnect packets", ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS );
    }

    if ( client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        rocketnet_client_set_state( client, ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
    }
    else
    {
        rocketnet_client_connection_reset( client );
    }
}

rocketnet_time_t rocketnet_client_protocol_rtt( const struct rocketnet_client_protocol_t * client )
{
    rocketnet_assert( client );

    // the ack endpoint publishes its rtt, the minimum retained first-ack
#if ROCKETNET_FIXED_POINT
    // sample as a rocketnet_time_t (0 while there is none), on every block that
#else // #if ROCKETNET_FIXED_POINT
    // sample in milliseconds (0 while there is none), on every block that
#endif // #if ROCKETNET_FIXED_POINT
    // newly acks; the connection's reset clears it

#if ROCKETNET_FIXED_POINT
    return client->ack.rtt;
#else // #if ROCKETNET_FIXED_POINT
    return (double) client->ack.rtt / 1000.0;
#endif // #if ROCKETNET_FIXED_POINT
}

void rocketnet_client_protocol_accept_payload( struct rocketnet_client_protocol_t * client, uint64_t sequence )
{
    if ( !sequence || client->state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED ||
         rocketnet_replay_already_received( &client->accepted_session, sequence ) )
    {
        return;
    }

    rocketnet_ack_endpoint_accept( &client->ack, sequence );
    rocketnet_replay_advance( &client->accepted_session, sequence );

    client->ack.ack_debt++;
}
