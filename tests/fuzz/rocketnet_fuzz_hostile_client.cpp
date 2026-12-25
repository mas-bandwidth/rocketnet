/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Clients that have good connect tokens and their own keys, and nothing that
// keeps them honest, against a real message server on a loopback hub, with one
// honest client beside them. What they send is sealed as it should be, so none
// of it is stopped by the encryption: what is tested is all that stands behind
// it. The honest client must not notice them.
//
// rocketnet_fuzz_server_transport feeds one connected client's datagrams to
// the server. This target adds the others: more than one client, takeover, the
// pass over the clients on threads, the update in its three calls, and an
// oracle about the client that did nothing wrong.
//
// INPUT: [how][op]...
//   how bit 0: each client's part of an update in a pass over the clients
//              (rocketnet_server_set_parallel_for)
//   how bit 1: the pass, and rocketnet_server_update_client, on threads of
//              their own
//   how bit 2: the server's update in its three calls, and short messages
//              both ways (rocketnet_server_set_short_messages)
//   how bit 3: the honest client sends blocks too
//   op bit 7 picks which of the two hostile clients acts, op & 15 what it does:
//     0       a datagram of the input's own bytes, unsealed
//     1       the input's own bytes sealed, as any packet type
//     2       a good or a made up acknowledgement, and the input's bytes sealed
//     3 to 6  records, near the numbers expected or not, one byte changed or not
//     7       its last datagram again, byte for byte
//     8       its last plaintext many times, each under a new sequence
//     9       its next sequence is moved
//     10      it connects again from the same address, with its first token's
//             client id or a new one
//     11      a block of any size, whole or with a fragment missing, either way
//             round
//     others  one tick: the honest client and the server both send
//
// ORACLES:
//   - every delivery is within the config, and each byte of it is readable;
//   - the honest client's reliable ordered messages come once each and in
//     order, and as they were sent;
//   - at the end it is still connected, and its messages still arrive.
//
// DETERMINISM. libsodium's randombytes is a fixed stream that starts again
// with every input, and time is counted in ticks from 1000 seconds. With how
// bit 1 the threads of one pass may run in any order, as a game's do.
//
// THE SEED GENERATOR: ROCKETNET_FUZZ_SEED_DIR=<dir> writes one script for each
// op, with the pass and the split update and without. Each is replayed first.
// It prints INCOMPLETE and exits 1 unless a hostile client's records and a
// hostile client's block have reached the server's application, and a hostile
// client has taken over its own silent connection.

#include "rocketnet.h"
#include "rocketnet_ack.h"
#include "rocketnet_base64.h"
#include "rocketnet_channel.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_counters.h"
#include "rocketnet_driver.h"
#include "rocketnet_layers.h"
#include "rocketnet_link_mtu.h"
#include "rocketnet_message.h"
#include "rocketnet_protocol.h"
#include "rocketnet_wire.h"

#include "rocketnet_fuzz_input.h"
#include "rocketnet_fuzz_quiet.h"

#if defined( ROCKETNET_USE_SYSTEM_SODIUM )
#include <sodium.h>
#else
#include "sodium.h"
#endif // #if defined( ROCKETNET_USE_SYSTEM_SODIUM )

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <thread>

#if defined( __has_feature )
#if __has_feature( address_sanitizer )
#define FZ_ASAN 1
#endif // #if __has_feature( address_sanitizer )
#endif // #if defined( __has_feature )
#if !defined( FZ_ASAN ) && defined( __SANITIZE_ADDRESS__ )
#define FZ_ASAN 1
#endif // #if !defined( FZ_ASAN ) && defined( __SANITIZE_ADDRESS__ )

#if defined( FZ_ASAN )
#include <sanitizer/asan_interface.h>
#define FZ_POISON( p, n ) __asan_poison_memory_region( ( p ), ( n ) )
#define FZ_UNPOISON( p, n ) __asan_unpoison_memory_region( ( p ), ( n ) )
#else // #if defined( FZ_ASAN )
#define FZ_POISON( p, n ) ( (void) ( p ), (void) ( n ) )
#define FZ_UNPOISON( p, n ) ( (void) ( p ), (void) ( n ) )
#endif // #if defined( FZ_ASAN )

extern const rocketnet_transport_backend_t rocketnet_loopback_transport;

#define FZ_EPOCH UINT64_C( 1700000000 )
#define FZ_ADDRESS "127.0.0.1:40000"
#define FZ_PROTOCOL_ID UINT64_C( 0x1122334455667788 )
#define FZ_TICKS_PER_SECOND 60
#define FZ_SLOTS 3
#define FZ_HOSTILE 2
#define FZ_HONEST_ID 1
#define FZ_FIRST_HOSTILE_ID 100
#define FZ_CHANNELS 2
#define FZ_MESSAGES_IN_FLIGHT 1024
#define FZ_RECEIVE_BUFFER_BYTES ( 1024 * 1024 )
#define FZ_MAX_MESSAGE_BYTES ( 256 * 1024 )
#define FZ_MAX_OPS 600
#define FZ_MAX_TICKS 150
#define FZ_MAX_BLOCKS 16

#define FZ_HOW_PASS 1
#define FZ_HOW_THREADS 2
#define FZ_HOW_SPLIT 4
#define FZ_HOW_BLOCKS 8

static const uint8_t fz_packet_filter[ROCKETNET_PACKET_FILTER_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

// what the seed generator holds its seeds to

static uint64_t fz_hostile_records;
static uint64_t fz_hostile_blocks;
static uint64_t fz_takeovers;               // ticks that saw a connection end as timed out: an input is shorter than a timeout, so it gave way

// -----------------------------------------------------------------------
//  deterministic randombytes, from any thread
// -----------------------------------------------------------------------

#define FZ_RANDOM_SEED UINT64_C( 0x726f636b65746e65 )

static std::atomic<uint64_t> fz_random_state( FZ_RANDOM_SEED );

static uint64_t fz_random_next()
{
    const uint64_t step = UINT64_C( 0x9e3779b97f4a7c15 );
    uint64_t z = fz_random_state.fetch_add( step, std::memory_order_relaxed ) + step;
    z = ( z ^ ( z >> 30 ) ) * UINT64_C( 0xbf58476d1ce4e5b9 );
    z = ( z ^ ( z >> 27 ) ) * UINT64_C( 0x94d049bb133111eb );
    return z ^ ( z >> 31 );
}

static const char * fz_random_name() { return "rocketnet_fuzz_hostile_client"; }
static uint32_t fz_random_u32() { return (uint32_t) fz_random_next(); }
static void fz_random_stir() {}
static uint32_t fz_random_uniform( const uint32_t upper_bound ) { return upper_bound < 2 ? 0 : (uint32_t) ( fz_random_next() % upper_bound ); }

static void fz_random_buf( void * const buf, const size_t size )
{
    uint8_t * out = (uint8_t *) buf;
    for ( size_t i = 0; i < size; i++ )
    {
        out[i] = (uint8_t) fz_random_next();
    }
}

static int fz_random_close() { return 0; }

static randombytes_implementation fz_random_implementation = {
    fz_random_name, fz_random_u32, fz_random_stir, fz_random_uniform, fz_random_buf, fz_random_close
};

// -----------------------------------------------------------------------
//  large blocks, kept from one input to the next
// -----------------------------------------------------------------------

// The system takes longer to give and take back a server's memory than an
// input runs. What is not in use, and what stands behind a block, is poisoned.

#define FZ_LARGE_BYTES 32768
#define FZ_HEAD_BYTES 64
#define FZ_TAIL_BYTES 64

#define FZ_MAX_FREE 1024

struct fz_memory_t
{
    size_t bytes;
};

static fz_memory_t * fz_free_memory[FZ_MAX_FREE];
static int fz_num_free;

static void * fz_malloc( void * context, size_t bytes )
{
    (void) context;
    int at = fz_num_free - 1;
    while ( at >= 0 && fz_free_memory[at]->bytes != bytes )
    {
        at--;
    }
    fz_memory_t * memory = NULL;
    if ( at >= 0 )
    {
        memory = fz_free_memory[at];
        fz_free_memory[at] = fz_free_memory[--fz_num_free];
    }
    else
    {
        memory = (fz_memory_t *) malloc( FZ_HEAD_BYTES + bytes + FZ_TAIL_BYTES );
        if ( memory == NULL )
        {
            return NULL;
        }
        memory->bytes = bytes;
    }
    uint8_t * data = (uint8_t *) memory + FZ_HEAD_BYTES;
    FZ_UNPOISON( data, bytes );
    FZ_POISON( data + ( ( bytes + 7 ) & ~(size_t) 7 ), FZ_TAIL_BYTES - 8 );
    return data;
}

static void fz_free( void * context, void * p )
{
    (void) context;
    if ( p == NULL )
    {
        return;
    }
    fz_memory_t * memory = (fz_memory_t *) (void *) ( (uint8_t *) p - FZ_HEAD_BYTES );
    if ( memory->bytes < FZ_LARGE_BYTES || fz_num_free == FZ_MAX_FREE )
    {
        FZ_UNPOISON( p, memory->bytes + FZ_TAIL_BYTES );
        free( memory );
        return;
    }
    FZ_POISON( p, memory->bytes );
    fz_free_memory[fz_num_free++] = memory;
}

// -----------------------------------------------------------------------
//  the hostile client
// -----------------------------------------------------------------------

static uint64_t fz_unix( int64_t tick )
{
    return FZ_EPOCH + (uint64_t) ( tick / FZ_TICKS_PER_SECOND );
}

static rocketnet_time_t fz_now( int64_t tick )
{
    return rocketnet_fuzz_time( tick, FZ_TICKS_PER_SECOND );
}

static void fz_make_token( char * text, uint64_t id, int64_t tick )
{
    rocketnet_connect_token_config_t token;
    rocketnet_connect_token_default_config( &token );
    memcpy( token.server_key, rocketnet_dev_server_key, sizeof( token.server_key ) );
    token.server_address_ipv4 = FZ_ADDRESS;
    token.client_id = id;
    token.protocol_id = FZ_PROTOCOL_ID;
    token.expire_seconds = 30;
    token.timeout_seconds = 10;
    token.unix_timestamp = fz_unix( tick );
    rocketnet_fuzz_require( rocketnet_create_connect_token( &token, text ) == ROCKETNET_STATUS_OK, "a connect token is made" );
}

// The client's half of the protocol, which sends whatever it is told to.

struct fz_attacker_t
{
    rocketnet_client_protocol_t protocol;
    rocketnet_counters_t counters;
    void * endpoint;
    rocketnet_address_t to;
    uint8_t last[ROCKETNET_RECEIVE_CEILING];
    int last_bytes;
    uint8_t last_plain[ROCKETNET_RECEIVE_CEILING];
    int last_plain_bytes;
    uint32_t number;                        // of the next reliable record
    uint32_t ordering[FZ_CHANNELS];
    uint64_t ring;                          // of the next block, in the server's receive buffer
    bool configured;
};

static bool fz_connected( const fz_attacker_t * a )
{
    return a->protocol.state == ROCKETNET_CLIENT_STATE_CONNECTED;
}

static void fz_send( fz_attacker_t * a, const uint8_t * data, int bytes )
{
    if ( bytes <= 0 )
    {
        return;
    }
    if ( data != a->last )
    {
        memcpy( a->last, data, (size_t) bytes );
        a->last_bytes = bytes;
    }
    rocketnet_loopback_transport.client->send( a->endpoint, &a->to, a->last, bytes );
}

// Any plaintext, sealed with the session's key under the next sequence.

static void fz_seal( fz_attacker_t * a, uint8_t type, const uint8_t * plain, int bytes )
{
    if ( bytes > ROCKETNET_RECEIVE_CEILING - ROCKETNET_PACKET_OVERHEAD_BYTES )
    {
        bytes = ROCKETNET_RECEIVE_CEILING - ROCKETNET_PACKET_OVERHEAD_BYTES;
    }
    uint8_t wire[ROCKETNET_RECEIVE_CEILING];
    const int size = rocketnet_write_sealed_packet( wire, type, a->protocol.packet_filter, a->protocol.send_sequence_session++, NULL, plain, bytes,
                                                    a->protocol.token_fields.protocol_id, a->protocol.connection_salt, NULL, a->protocol.keys.session_client_to_server );
    memmove( a->last_plain, plain, (size_t) bytes );
    a->last_plain_bytes = bytes;
    fz_send( a, wire, size );
}

static void fz_attacker_connect( fz_attacker_t * a, uint64_t id, int64_t tick )
{
    char text[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    fz_make_token( text, id, tick );
    rocketnet_fuzz_require( rocketnet_base64_decode_data( text, token, sizeof( token ) ) == ROCKETNET_CONNECT_TOKEN_BYTES, "a connect token decodes" );
    rocketnet_client_protocol_init( &a->protocol, &a->counters );
    memcpy( a->protocol.packet_filter, fz_packet_filter, sizeof( a->protocol.packet_filter ) );
    rocketnet_fuzz_require( rocketnet_client_protocol_connect( &a->protocol, token, fz_now( tick ), fz_unix( tick ) ) != 0, "a hostile client starts its connect" );
    a->to = a->protocol.server_address;
    a->number = 0;
    a->ordering[0] = 0;
    a->ordering[1] = 0;
    a->ring = 0;
    a->configured = false;
}

static int fz_stride( const fz_attacker_t * a )
{
    return rocketnet_link_mtu_block_stride( rocketnet_client_protocol_packet_bytes( &a->protocol ) );
}

// An honest acknowledgement, which is how every payload packet starts.

static int fz_acknowledge( const fz_attacker_t * a, uint8_t * out )
{
    return rocketnet_session_ack_block_build( out, ROCKETNET_SEND_BUDGET, 0, &a->protocol.accepted_session );
}

// The first reliable record of every connection. Without it the server ends
// the connection after a while.

static void fz_configure( fz_attacker_t * a )
{
    rocketnet_message_config_body_t body;
    memset( &body, 0, sizeof( body ) );
    body.version = ROCKETNET_MESSAGE_CONFIG_VERSION;
    body.enabled = ROCKETNET_CHANNEL_ENABLED_FIRST_VERSION;
    body.num_channels = FZ_CHANNELS;
    body.reliable_messages_in_flight = FZ_MESSAGES_IN_FLIGHT;
    body.receive_message_buffer_bytes = FZ_RECEIVE_BUFFER_BYTES;
    body.max_message_bytes = FZ_MAX_MESSAGE_BYTES;
    body.fragment_bytes = (uint32_t) fz_stride( a );
    uint8_t data[ROCKETNET_MESSAGE_CONFIG_BYTES];
    rocketnet_message_write_config_body( data, &body );

    rocketnet_message_record_t record;
    memset( &record, 0, sizeof( record ) );
    record.code = ROCKETNET_MESSAGE_CODE_RELIABLE;
    record.control = 1;
    record.number = a->number++;
    record.data = data;
    record.bytes = sizeof( data );

    uint8_t plain[ROCKETNET_RECEIVE_CEILING];
    int size = fz_acknowledge( a, plain );
    rocketnet_message_writer_t writer;
    rocketnet_message_writer_begin( &writer, plain + size, 200 );
    rocketnet_fuzz_require( rocketnet_message_writer_add( &writer, &record ), "the CONFIG record is written" );
    size += rocketnet_message_writer_finish( &writer );
    fz_seal( a, ROCKETNET_CONNECTION_PAYLOAD_PACKET, plain, size );
    a->configured = true;
}

// One fragment of the block that starts at the connection's next number, in a
// packet of its own.

static void fz_fragment( fz_attacker_t * a, int channel, int index, int count, int bytes )
{
    static uint8_t data[ROCKETNET_RECEIVE_CEILING];
    const int stride = fz_stride( a );
    memset( data, index, sizeof( data ) );
    rocketnet_message_record_t record;
    memset( &record, 0, sizeof( record ) );
    record.code = ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED;
    record.block = 1;
    record.number = ( a->number + (uint32_t) index ) & ROCKETNET_MESSAGE_U24_MASK;
    record.ordering = a->ordering[channel] & ROCKETNET_MESSAGE_U24_MASK;
    record.channel = (uint32_t) channel;
    record.ring = (uint32_t) ( ( a->ring + (uint64_t) index * (uint64_t) stride ) / 16 );
    record.fragment = (uint32_t) index;
    record.fragments = (uint32_t) ( count - 1 );
    record.data = data;
    record.bytes = index + 1 < count ? stride : bytes - ( count - 1 ) * stride;

    uint8_t plain[ROCKETNET_RECEIVE_CEILING];
    int size = fz_acknowledge( a, plain );
    rocketnet_message_writer_t writer;
    rocketnet_message_writer_begin( &writer, plain + size, ROCKETNET_RECEIVE_CEILING - ROCKETNET_PACKET_OVERHEAD_BYTES - size );
    if ( rocketnet_message_record_valid( &record ) )
    {
        rocketnet_message_writer_add( &writer, &record );
    }
    size += rocketnet_message_writer_finish( &writer );
    fz_seal( a, ROCKETNET_CONNECTION_PAYLOAD_PACKET, plain, size );
}

// A block placed as a real sender places it. skip names a fragment that is
// left out, or -1.

static void fz_block( fz_attacker_t * a, int channel, int bytes, bool backwards, int skip )
{
    const int stride = fz_stride( a );
    const int count = ( bytes + stride - 1 ) / stride;
    if ( count < 2 )
    {
        return;
    }
    const uint64_t span = ( (uint64_t) bytes + 15 ) & ~UINT64_C( 15 );
    if ( a->ring + span > FZ_RECEIVE_BUFFER_BYTES )
    {
        a->ring = 0;
    }
    for ( int i = 0; i < count; i++ )
    {
        const int index = backwards ? count - 1 - i : i;
        if ( index != skip )
        {
            fz_fragment( a, channel, index, count, bytes );
        }
    }
    a->number += (uint32_t) count;
    a->ordering[channel]++;
    a->ring += span;
}

static void fz_attacker_update( fz_attacker_t * a, rocketnet_time_t now )
{
    rocketnet_address_t from;
    uint8_t data[ROCKETNET_RECEIVE_CEILING];
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int size = 0;
    for ( ;; )
    {
        const int bytes = rocketnet_loopback_transport.client->receive( a->endpoint, &from, data, sizeof( data ) );
        if ( bytes <= 0 )
        {
            break;
        }
        rocketnet_client_protocol_process_packet( &a->protocol, data, bytes, now, payload, sizeof( payload ), &size );
    }
    rocketnet_client_protocol_update( &a->protocol, now, data, &size );
    fz_send( a, data, size );
    if ( fz_connected( a ) && !a->configured )
    {
        fz_configure( a );
    }
}

// -----------------------------------------------------------------------
//  the server, the honest client and the two hostile ones
// -----------------------------------------------------------------------

struct fz_world_t
{
    int64_t tick;
    rocketnet_loopback_hub_t * hub;
    rocketnet_server_t * server;
    rocketnet_client_t * honest;
    fz_attacker_t attackers[FZ_HOSTILE];
    uint64_t next_id;
    uint32_t said;
    uint32_t heard;
    uint64_t sum;
    uint8_t how;
};

static fz_world_t fz_world;

// Every slot once, in parts and out of order, as a job system may.

static void fz_run_slots( void * context, rocketnet_parallel_task_function_t task, void * data, int count )
{
    const fz_world_t * w = (const fz_world_t *) context;
    if ( ( w->how & FZ_HOW_THREADS ) == 0 )
    {
        for ( int slot = count - 1; slot >= 0; slot-- )
        {
            task( data, slot, slot + 1 );
        }
        return;
    }
    std::thread others[FZ_SLOTS];
    rocketnet_fuzz_require( count <= FZ_SLOTS, "a pass has one item for each client slot" );
    for ( int slot = 1; slot < count; slot++ )
    {
        others[slot] = std::thread( task, data, slot, slot + 1 );
    }
    task( data, 0, 1 );
    for ( int slot = 1; slot < count; slot++ )
    {
        others[slot].join();
    }
}

static rocketnet_time_t fz_clock( void * context )
{
    return fz_now( ( (const fz_world_t *) context )->tick );
}

// The honest client's reliable message. With blocks, every fourth is one.

static int fz_honest_bytes( const fz_world_t * w, uint32_t value )
{
    return ( w->how & FZ_HOW_BLOCKS ) != 0 && value % 4 == 3 ? 4000 + (int) ( value % 997 ) : 8;
}

static void fz_say( fz_world_t * w, int channel, rocketnet_reliability_t reliability, uint32_t value )
{
    const int bytes = channel == 1 ? fz_honest_bytes( w, value ) : 8;
    uint8_t * out = rocketnet_client_start_message( w->honest, channel, reliability, bytes );
    if ( out == NULL )
    {
        return;
    }
    const uint32_t words[2] = { value, value ^ 0x5A5A5A5Au };
    memcpy( out, words, sizeof( words ) );
    for ( int i = 8; i < bytes; i++ )
    {
        out[i] = (uint8_t) ( value + (uint32_t) i );
    }
    rocketnet_fuzz_require( rocketnet_client_finish_message( w->honest, bytes ) != 0, "the honest client's message is sent" );
}

static void fz_take( fz_world_t * w, const rocketnet_message_batch_t * batch )
{
    for ( int i = 0; i < batch->num_messages; i++ )
    {
        const int slot = batch->client_index[i];
        const int bytes = batch->bytes[i];
        const int channel = batch->channel[i];
        const uint8_t * data = batch->data[i];
        rocketnet_fuzz_require( slot >= 0 && slot < FZ_SLOTS && channel >= 0 && channel < FZ_CHANNELS && bytes > 0 && bytes <= FZ_MAX_MESSAGE_BYTES && data != NULL, "a delivery is within the config" );
        for ( int k = 0; k < bytes; k++ )
        {
            w->sum = w->sum * 31 + data[k];
        }
        if ( rocketnet_server_client_id( w->server, slot ) != FZ_HONEST_ID )
        {
            fz_hostile_records++;
            fz_hostile_blocks += bytes > ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ? 1 : 0;
            continue;
        }
        uint32_t words[2];
        rocketnet_fuzz_require( bytes >= 8, "the honest client's message is as it was sent" );
        memcpy( words, data, sizeof( words ) );
        rocketnet_fuzz_require( words[1] == ( words[0] ^ 0x5A5A5A5Au ) && bytes == ( channel == 1 ? fz_honest_bytes( w, words[0] ) : 8 ), "the honest client's message is as it was sent" );
        for ( int k = 8; k < bytes; k++ )
        {
            rocketnet_fuzz_require( data[k] == (uint8_t) ( words[0] + (uint32_t) k ), "the honest client's message is as it was sent" );
        }
        if ( channel == 1 )
        {
            rocketnet_fuzz_require( words[0] == w->heard, "the honest client's reliable messages come once each and in order" );
            w->heard++;
        }
    }
}

static void fz_update_clients( void * data, int begin, int end )
{
    for ( int slot = begin; slot < end; slot++ )
    {
        rocketnet_server_update_client( (rocketnet_server_t *) data, slot );
    }
}

static void fz_update_server( fz_world_t * w )
{
    if ( ( w->how & FZ_HOW_SPLIT ) == 0 )
    {
        rocketnet_server_update( w->server, fz_now( w->tick ) );
        return;
    }
    rocketnet_server_update_receive( w->server, fz_now( w->tick ) );
    fz_run_slots( w, fz_update_clients, w->server, FZ_SLOTS );
    rocketnet_server_update_finish( w->server );
}

static void fz_server_say( fz_world_t * w, int slot, int channel, rocketnet_reliability_t reliability, int bytes )
{
    uint8_t * out = rocketnet_server_start_message( w->server, (uint64_t) slot, channel, reliability, bytes );
    if ( out != NULL )
    {
        memset( out, slot, (size_t) bytes );
        rocketnet_server_finish_message( w->server, bytes );
    }
}

static void fz_tick( fz_world_t * w )
{
    w->tick++;
    rocketnet_client_update( w->honest, fz_now( w->tick ) );
    for ( ;; )
    {
        const rocketnet_message_batch_t * batch = rocketnet_client_receive_messages( w->honest );
        if ( batch == NULL || batch->num_messages == 0 )
        {
            break;
        }
    }
    if ( rocketnet_client_state( w->honest ) == ROCKETNET_CLIENT_STATE_CONNECTED )
    {
        fz_say( w, 1, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, w->said++ );
        fz_say( w, 0, ROCKETNET_RELIABILITY_UNRELIABLE, 7 );
    }
    rocketnet_client_send_packets( w->honest );

    for ( int i = 0; i < FZ_HOSTILE; i++ )
    {
        fz_attacker_update( &w->attackers[i], fz_now( w->tick ) );
    }

    fz_update_server( w );
    for ( ;; )
    {
        const rocketnet_message_batch_t * batch = rocketnet_server_receive_messages( w->server );
        if ( batch == NULL || batch->num_messages == 0 )
        {
            break;
        }
        fz_take( w, batch );
    }
    for ( int slot = 0; slot < FZ_SLOTS; slot++ )
    {
        if ( rocketnet_server_client_connected( w->server, slot ) )
        {
            fz_server_say( w, slot, 1, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 40 );
            fz_server_say( w, slot, 0, ROCKETNET_RELIABILITY_UNRELIABLE_WITH_ACK_RECEIPT, 1000 );
        }
        else if ( rocketnet_server_disconnect_reason( w->server, slot ) == ROCKETNET_DISCONNECT_REASON_TIMED_OUT )
        {
            fz_takeovers++;
        }
    }
    rocketnet_server_send_packets( w->server );
}

static void fz_create( fz_world_t * w, uint8_t how )
{
    fz_random_state.store( FZ_RANDOM_SEED, std::memory_order_relaxed );
    memset( static_cast<void *>( w ), 0, sizeof( *w ) );
    w->how = how;
    w->tick = 1000 * FZ_TICKS_PER_SECOND;
    w->next_id = FZ_FIRST_HOSTILE_ID;

    rocketnet_status_t status = ROCKETNET_STATUS_OK;
    w->hub = rocketnet_loopback_hub_create( NULL, FZ_HOSTILE + 1, &status );
    rocketnet_fuzz_require( w->hub != NULL, "the hub creates" );

    rocketnet_server_config_t server;
    rocketnet_server_default_config( &server );
    server.max_clients = FZ_SLOTS;
    server.max_timeout_seconds = 10;
    server.reliable_message_timeout_ms = 20000;
    server.num_channels = FZ_CHANNELS;
    server.reliable_messages_in_flight = FZ_MESSAGES_IN_FLIGHT;
    server.packets_in_flight = 1024;
    server.max_message_receipts = 1024;
    server.receive_message_buffer_bytes = FZ_RECEIVE_BUFFER_BYTES;
    server.max_message_bytes = FZ_MAX_MESSAGE_BYTES;
    server.protocol_id = FZ_PROTOCOL_ID;
    server.token_epoch_unix_seconds = FZ_EPOCH;
    server.transport = "loopback";
    server.loopback_hub = w->hub;
    memcpy( server.packet_filter, fz_packet_filter, sizeof( server.packet_filter ) );
    memcpy( server.server_key, rocketnet_dev_server_key, sizeof( server.server_key ) );
    w->server = rocketnet_server_create( NULL, FZ_ADDRESS, NULL, &server, &status );
    rocketnet_fuzz_require( w->server != NULL, "the server creates" );
    rocketnet_fuzz_require( rocketnet_server_start( w->server ) == ROCKETNET_STATUS_OK, "the server starts" );
    rocketnet_server_set_takeover( w->server, 500 );
    rocketnet_server_set_short_messages( w->server, ( how & FZ_HOW_SPLIT ) != 0 );
    if ( ( how & FZ_HOW_PASS ) != 0 )
    {
        rocketnet_server_set_parallel_for( w->server, fz_run_slots, w );
    }

    rocketnet_client_config_t client;
    rocketnet_client_default_config( &client );
    client.num_channels = FZ_CHANNELS;
    client.reliable_messages_in_flight = FZ_MESSAGES_IN_FLIGHT;
    client.packets_in_flight = 1024;
    client.max_message_receipts = 1024;
    client.receive_message_buffer_bytes = FZ_RECEIVE_BUFFER_BYTES;
    client.max_message_bytes = FZ_MAX_MESSAGE_BYTES;
    client.transport = "loopback";
    client.loopback_hub = w->hub;
    client.step_driven = true;
    client.time_callback = fz_clock;
    client.token_epoch_unix_seconds = FZ_EPOCH;
    memcpy( client.packet_filter, fz_packet_filter, sizeof( client.packet_filter ) );
    w->honest = rocketnet_client_create( w, &client, &status );
    rocketnet_fuzz_require( w->honest != NULL, "the honest client creates" );
    rocketnet_client_set_short_messages( w->honest, ( how & FZ_HOW_SPLIT ) != 0 );
    char text[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    fz_make_token( text, FZ_HONEST_ID, w->tick );
    rocketnet_fuzz_require( rocketnet_client_connect( w->honest, text ) == ROCKETNET_STATUS_OK, "the honest client starts its connect" );

    for ( int i = 0; i < FZ_HOSTILE; i++ )
    {
        rocketnet_client_transport_config_t transport;
        rocketnet_client_transport_default_config( &transport );
        transport.loopback_hub = w->hub;
        int io_status = 0;
        const rocketnet_client_transport_io_config_t io = { "loopback", &transport, &io_status };
        rocketnet_address_t bind_address;
        memset( &bind_address, 0, sizeof( bind_address ) );
        bind_address.type = ROCKETNET_ADDRESS_IPV4;
        w->attackers[i].endpoint = rocketnet_loopback_transport.client->create( NULL, &io, &bind_address );
        rocketnet_fuzz_require( w->attackers[i].endpoint != NULL, "a hostile client's endpoint creates" );
        fz_attacker_connect( &w->attackers[i], w->next_id++, w->tick );
    }

    for ( int i = 0; i < FZ_TICKS_PER_SECOND && !( w->heard > 0 && fz_connected( &w->attackers[0] ) && fz_connected( &w->attackers[1] ) ); i++ )
    {
        fz_tick( w );
    }
    rocketnet_fuzz_require( w->heard > 0 && fz_connected( &w->attackers[0] ) && fz_connected( &w->attackers[1] ), "all three clients connect" );
}

static void fz_destroy( fz_world_t * w )
{
    rocketnet_client_disconnect( w->honest );
    for ( int i = 0; i < 100 && !rocketnet_client_disconnected( w->honest ); i++ )
    {
        w->tick++;
        rocketnet_client_update( w->honest, fz_now( w->tick ) );
    }
    rocketnet_client_destroy( w->honest );
    for ( int i = 0; i < FZ_HOSTILE; i++ )
    {
        rocketnet_loopback_transport.client->destroy( w->attackers[i].endpoint );
    }
    rocketnet_server_stop( w->server );
    rocketnet_server_destroy( w->server );
    rocketnet_fuzz_require( rocketnet_loopback_hub_destroy( w->hub ) == ROCKETNET_STATUS_OK, "nothing holds the hub" );
}

// -----------------------------------------------------------------------
//  the ops
// -----------------------------------------------------------------------

static uint32_t fz_about( rocketnet_fuzz_input_t * in, uint32_t expected, bool other )
{
    return (uint32_t) ( other ? in->extreme( expected ) : expected ) & ROCKETNET_MESSAGE_U24_MASK;
}

// A record as the wire has it, near what is expected or not at all.

static void fz_add_record( rocketnet_fuzz_input_t * in, fz_attacker_t * a, rocketnet_message_writer_t * writer )
{
    static const uint8_t data[ROCKETNET_RECEIVE_CEILING] = { 0 };
    const uint8_t shape = in->byte();
    const uint8_t odd = in->byte();
    rocketnet_message_record_t record;
    memset( &record, 0, sizeof( record ) );
    record.code = shape % 5;
    record.block = ( shape & 0x20 ) != 0 && record.code >= 2;
    record.control = ( shape & 0x40 ) != 0 && record.code == 2 && !record.block;
    record.data = data;
    record.bytes = ( odd & 1 ) != 0 ? 1 + (int) ( in->number( 2 ) % sizeof( data ) ) : 1 + ( in->byte() & 31 );
    if ( record.code >= 2 )
    {
        record.number = fz_about( in, a->number, ( odd & 2 ) != 0 );
        a->number += ( odd & 2 ) != 0 ? 0 : 1;
    }
    if ( record.code >= 3 || record.block )
    {
        record.ring = (uint32_t) in->number( 2 );
    }
    if ( record.code == 1 || record.code == 4 )
    {
        record.sequencing = fz_about( in, 1, ( odd & 4 ) != 0 );
    }
    if ( record.code == 1 || record.code >= 3 )
    {
        record.channel = ( odd & 8 ) != 0 ? (uint32_t) in->number( 2 ) : (uint32_t) ( shape >> 7 );
        uint32_t * next = &a->ordering[record.channel & 1];
        record.ordering = fz_about( in, *next, ( odd & 16 ) != 0 );
        *next += ( odd & 16 ) == 0 && record.code == 3 ? 1 : 0;
    }
    if ( record.block )
    {
        record.fragments = ( odd & 32 ) != 0 ? (uint32_t) in->number( 2 ) : 1 + (uint32_t) ( in->byte() & 7 );
        record.fragment = (uint32_t) in->number( 2 );
        if ( ( odd & 64 ) == 0 )
        {
            record.fragment %= record.fragments + 1;
        }
    }
    if ( rocketnet_message_record_valid( &record ) )
    {
        rocketnet_message_writer_add( writer, &record );
    }
}

static int fz_any_acknowledgement( rocketnet_fuzz_input_t * in, const fz_attacker_t * a, uint8_t * out )
{
    const uint8_t kind = in->byte();
    if ( ( kind & 1 ) == 0 )
    {
        return fz_acknowledge( a, out );
    }
    rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = in->extreme( a->protocol.accepted_session.highest_opened );
    block.first_range_length = (uint32_t) in->number( 2 );
    block.num_ranges = ( kind & 2 ) != 0 ? in->byte() : in->byte() & 3;
    for ( int i = 0; i < block.num_ranges; i++ )
    {
        block.range_gap[i] = (uint16_t) ( ( kind & 4 ) != 0 ? in->number( 2 ) : 1 );
        block.range_length[i] = (uint16_t) ( ( kind & 8 ) != 0 ? in->number( 2 ) : 1 );
    }
    return rocketnet_ack_block_write( out, &block );
}

static void fz_run( const uint8_t * data, size_t size )
{
    rocketnet_fuzz_input_t in = { data, size };
    fz_world_t * w = &fz_world;
    fz_create( w, in.byte() );

    int ticks = 0;
    int blocks = 0;
    for ( int op = 0; op < FZ_MAX_OPS && !in.empty(); op++ )
    {
        const uint8_t what = in.byte();
        fz_attacker_t * a = &w->attackers[what >> 7];
        uint8_t plain[ROCKETNET_RECEIVE_CEILING];
        const int most = (int) sizeof( plain );
        int bytes = 0;
        switch ( what & 15 )
        {
            case 0:
                bytes = in.take( plain, (int) ( in.number( 2 ) % sizeof( plain ) ) );
                if ( ( what & 16 ) != 0 && bytes >= 2 + ROCKETNET_PACKET_FILTER_BYTES )
                {
                    plain[1] = 0;
                    memcpy( plain + 2, fz_packet_filter, ROCKETNET_PACKET_FILTER_BYTES );
                }
                fz_send( a, plain, bytes );
                break;

            case 1:
            {
                const uint8_t type = ( what & 16 ) != 0 ? (uint8_t) ROCKETNET_CONNECTION_PAYLOAD_PACKET : (uint8_t) ( in.byte() % 12 );
                bytes = in.take( plain, (int) ( in.number( 2 ) % sizeof( plain ) ) );
                fz_seal( a, type, plain, bytes );
                break;
            }

            case 2:
            {
                const uint8_t type = ( what & 16 ) != 0 ? (uint8_t) ROCKETNET_CONNECTION_PAYLOAD_PACKET : (uint8_t) ( 4 + in.byte() % 6 );
                bytes = fz_any_acknowledgement( &in, a, plain );
                bytes += in.take( plain + bytes, (int) in.number( 2 ) % ( most - bytes ) );
                fz_seal( a, type, plain, bytes );
                break;
            }

            case 3:
            case 4:
            case 5:
            case 6:
            {
                bytes = fz_any_acknowledgement( &in, a, plain );
                const int room = most - ROCKETNET_PACKET_OVERHEAD_BYTES - bytes;
                if ( room < 32 )
                {
                    break;
                }
                rocketnet_message_writer_t writer;
                rocketnet_message_writer_begin( &writer, plain + bytes, room );
                for ( int count = 1 + ( ( what >> 4 ) & 7 ); count > 0; count-- )
                {
                    fz_add_record( &in, a, &writer );
                }
                bytes += rocketnet_message_writer_finish( &writer );
                if ( ( what & 1 ) != 0 && bytes > 0 )
                {
                    plain[in.number( 2 ) % (uint64_t) bytes] ^= in.byte();
                }
                fz_seal( a, ROCKETNET_CONNECTION_PAYLOAD_PACKET, plain, bytes );
                break;
            }

            case 7:
                fz_send( a, a->last, a->last_bytes );
                break;

            case 8:
                for ( int count = in.byte() * 2; count > 0; count-- )
                {
                    fz_seal( a, ROCKETNET_CONNECTION_PAYLOAD_PACKET, a->last_plain, a->last_plain_bytes );
                }
                break;

            case 9:
                // no client seals under sequence zero
                a->protocol.send_sequence_session = ( in.extreme( a->protocol.send_sequence_session ) & INT64_MAX ) | 1;
                break;

            case 10:
                fz_attacker_connect( a, ( what & 16 ) != 0 ? FZ_FIRST_HOSTILE_ID + (uint64_t) ( what >> 7 ) : w->next_id++, w->tick );
                break;

            case 11:
            {
                const uint8_t shape = in.byte();
                const int block_bytes = ( shape & 1 ) != 0 ? FZ_MAX_MESSAGE_BYTES - (int) in.number( 2 ) : 1 + (int) ( in.number( 3 ) % FZ_MAX_MESSAGE_BYTES );
                const int skip = ( shape & 8 ) != 0 ? in.byte() : -1;
                if ( blocks++ < FZ_MAX_BLOCKS )
                {
                    fz_block( a, ( shape >> 1 ) & 1, block_bytes, ( shape & 4 ) != 0, skip );
                }
                break;
            }

            default:
                if ( ticks++ < FZ_MAX_TICKS )
                {
                    fz_tick( w );
                }
                break;
        }
    }

    const uint32_t before = w->heard;
    for ( int i = 0; i < 12; i++ )
    {
        fz_tick( w );
    }
    rocketnet_fuzz_require( rocketnet_client_state( w->honest ) == ROCKETNET_CLIENT_STATE_CONNECTED, "the honest client stays connected" );
    rocketnet_fuzz_require( w->heard >= before + 8, "the honest client's messages still arrive" );
    fz_destroy( w );
}

// -----------------------------------------------------------------------
//  the seed generator
// -----------------------------------------------------------------------

struct fz_seed_t
{
    const char * name;
    const char * script;
    size_t bytes;
};

#define FZ_SEED( name, script ) { name, script, sizeof( script ) - 1 }

// each without its first byte, which says how the server is driven

static const fz_seed_t fz_seeds[] = {
    FZ_SEED( "quiet", "\x0c\x0c\x0c\x0c" ),
    FZ_SEED( "raw", "\x10\x20\x00\x05\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\x01\x02\x03\x04\x05\x06\x07\x08\x0c" ),
    FZ_SEED( "sealed_noise", "\x11\x08\x00\x01\x02\x03\x04\x05\x06\x07\x01\x01\x06\x04\x00\xff\xff\xff\xff\x0c" ),
    FZ_SEED( "good_ack_then_noise", "\x12\x00\x06\x00\x41\x42\x43\x44\x45\x01\x0c" ),
    FZ_SEED( "made_up_ack", "\x12\x0f\x09\x10\x00\x04\x01\x00\x02\x00\x03\x00\x04\x00\x05\x00\x06\x00\x07\x00\x08\x00\x00\x00\x0c" ),
    FZ_SEED( "records", "\x24\x00\x00\x00\x07\x02\x00\x07\x03\x00\x07\x00\x00\x0c\x84\x00\x02\x00\x1f\x0c\x0c" ),
    FZ_SEED( "changed_record", "\x13\x00\x02\x00\x07\x00\x00\x07\x05\x00\x80\x0c" ),
    FZ_SEED( "far_number", "\x04\x00\x02\x02\x07\x07\xff\xff\xff\xff\x00\x00\x00\x00\x0c\x0c\x0c" ),
    FZ_SEED( "again", "\x04\x00\x02\x00\x07\x07\x07\x0c\x08\x20\x0c" ),
    FZ_SEED( "sequence_moved", "\x09\x03\x00\x10\x04\x00\x02\x00\x07\x0c\x09\x06\x04\x00\x02\x00\x07\x0c" ),
    FZ_SEED( "comes_again", "\x1a\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x8a\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c" ),
    FZ_SEED( "takes_over", "\x1a\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c"
                           "\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x0c\x04\x00\x02\x00\x07\x0c\x0c" ),
    FZ_SEED( "block", "\x0b\x02\x00\x20\x00\x0c\x0c\x8b\x06\x00\x40\x00\x0c\x0c" ),
    FZ_SEED( "largest_block", "\x0b\x01\x00\x00\x0c\x0c\x0c\x0c" ),
    FZ_SEED( "block_with_a_gap", "\x0b\x08\x00\x40\x00\x03\x0c\x0b\x00\x00\x40\x00\x0c\x0c" ),
};

static bool fz_generate( const char * dir )
{
    static const uint8_t hows[3] = { 0, FZ_HOW_PASS | FZ_HOW_SPLIT | FZ_HOW_BLOCKS, FZ_HOW_PASS | FZ_HOW_THREADS | FZ_HOW_SPLIT };
    static const char * const how_names[3] = { "plain", "pass", "threads" };
    bool complete = true;
    for ( size_t i = 0; i < sizeof( fz_seeds ) / sizeof( fz_seeds[0] ); i++ )
    {
        for ( int how = 0; how < 3; how++ )
        {
            uint8_t seed[64];
            char name[64];
            seed[0] = hows[how];
            memcpy( seed + 1, fz_seeds[i].script, fz_seeds[i].bytes );
            snprintf( name, sizeof( name ), "%s_%s", fz_seeds[i].name, how_names[how] );
            fz_run( seed, 1 + fz_seeds[i].bytes );
            if ( !rocketnet_fuzz_write_seed( dir, name, seed, 1 + fz_seeds[i].bytes ) )
            {
                complete = false;
            }
        }
    }
    if ( fz_hostile_records == 0 || fz_hostile_blocks == 0 || fz_takeovers == 0 )
    {
        fprintf( stderr, "seed generator: the application was given %d messages and %d blocks of a hostile client, and %d ticks saw a connection give way\n", (int) fz_hostile_records,
                 (int) fz_hostile_blocks, (int) fz_takeovers );
        complete = false;
    }
    printf( "seed generator: %s\n", complete ? "a hostile client's messages and blocks reach the application, and the honest client keeps playing" : "INCOMPLETE" );
    return complete;
}

// -----------------------------------------------------------------------

extern "C" int LLVMFuzzerInitialize( int * argc, char *** argv )
{
    (void) argc;
    (void) argv;
    randombytes_set_implementation( &fz_random_implementation );
    rocketnet_fuzz_require( rocketnet_init( NULL, fz_malloc, fz_free ) == ROCKETNET_STATUS_OK, "the library starts" );
    rocketnet_fuzz_quiet_log();
    rocketnet_quiet( true );

    char seed_dir[1024];
    if ( rocketnet_test_getenv( "ROCKETNET_FUZZ_SEED_DIR", seed_dir, sizeof( seed_dir ) ) && seed_dir[0] != '\0' )
    {
        exit( fz_generate( seed_dir ) ? 0 : 1 );
    }

    return 0;
}

extern "C" int LLVMFuzzerTestOneInput( const uint8_t * data, size_t size )
{
    fz_run( data, size );
    return 0;
}
