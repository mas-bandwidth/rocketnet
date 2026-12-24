/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// One connection's receive half, without the sockets, the cipher and the
// handshake: the record reader, the reliable window, blocks put together,
// channels, holds and deliveries. rocketnet_fuzz_endpoint drives the same
// code. This target differs in three ways: every message a real sender sent
// must come in the end, records are made up near the numbers the receiver
// expects next, so that they pass its first checks, and the connection is
// made again in the same memory after a hostile one ended it.
//
// INPUT: [packet size][op]...
//   packet size: % 3 picks the link's packet, the largest or a narrower one
//   op & 15, and where a payload is meant, the byte after it that picks one:
//     0 to 2  a small message of any reliability on either channel
//     3       a block, reliable or reliable ordered, up to the largest message
//     4, 5    the sender's write pass: its payloads join the wire
//     6       all of the wire arrives, forwards or backwards
//     7, 8    one payload arrives, again if it came before
//     9       one payload is lost
//     10, 11  one payload arrives damaged or cut
//     12      a payload of the input's own bytes arrives
//     13      after an error, the next connection in the same memory
//     15      a payload of whole records arrives, with a few numbers changed
//     14      the receiver's next update
//
// ORACLES:
//   - every delivery is within the config, and each byte of it is readable
//     until the update that ends it;
//   - as long as nothing was damaged or made up: each delivery is whole and as
//     it was sent, reliable ordered messages come once each and in order, the
//     receiver never ends the connection, and after the script every reliable
//     ordered message arrives, whatever was lost on the way;
//   - the receiver holds no more messages than its window.
//
// THE SEED GENERATOR: ROCKETNET_FUZZ_SEED_DIR=<dir> writes the scripts of
// fz_seeds below. Each is replayed first. It prints INCOMPLETE and exits 1
// unless the seeds together have delivered every reliability, delivered a
// block, and had a connection ended and made again.

#include "rocketnet.h"
#include "rocketnet_allocator.h"
#include "rocketnet_channel.h"
#include "rocketnet_counters.h"
#include "rocketnet_endpoint.h"
#include "rocketnet_message.h"
#include "rocketnet_send_budget.h"
#include "rocketnet_wire.h"

#include "rocketnet_fuzz_input.h"
#include "rocketnet_fuzz_quiet.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <utility>
#include <vector>

#define FZ_CHANNELS 2
#define FZ_MAX_MESSAGE_BYTES ( 256 * 1024 )
#define FZ_MAX_SMALL_BYTES 1008
#define FZ_MAX_WIRE 600
#define FZ_MAX_BLOCKS 12
#define FZ_MAX_OPS 2000

typedef std::vector<uint8_t> fz_payload_t;

// what the seed generator holds its seeds to

struct fz_reached_t
{
    uint64_t delivered[5];
    uint64_t blocks;
    uint64_t again;
};

static fz_reached_t fz_reached;

struct fz_pair_t
{
    rocketnet_message_config_t config;
    rocketnet_counters_t counters;
    rn_arena_t * arena;
    rn_endpoint_t sender;
    rn_endpoint_t receiver;
    rocketnet_time_t now;
    uint64_t packet;
    std::vector<fz_payload_t> wire;             // what was written and may arrive, more than once too
    std::vector<uint64_t> ids;                  // its packet
    std::vector<fz_payload_t> arrived;          // of this update: deliveries point into them
    uint32_t sent[FZ_CHANNELS];                 // reliable ordered messages
    uint32_t heard[FZ_CHANNELS];
    uint32_t looked;
    uint64_t sum;
    bool honest;
};

static uint8_t fz_pattern( uint32_t value, int at )
{
    return (uint8_t) ( value * 7 + (uint32_t) at + ( (uint32_t) at >> 8 ) );
}

static void fz_create( fz_pair_t * p )
{
    memset( &p->counters, 0, sizeof( p->counters ) );
    rocketnet_message_default_config( &p->config );
    p->config.num_channels = FZ_CHANNELS;
    p->config.reliable_messages_in_flight = 1024;
    p->config.packets_in_flight = 1024;
    p->config.receive_message_buffer_bytes = 1024 * 1024;
    p->config.max_message_bytes = FZ_MAX_MESSAGE_BYTES;
    p->config.send_message_buffer_bytes = 2 * 1024 * 1024;
    p->config.send_queue_messages = 64;
    rocketnet_fuzz_require( rocketnet_message_validate_config( &p->config ) == 1, "the harness config validates" );

    p->arena = rn_arena_create( NULL, &p->config, 2, &p->counters );
    rocketnet_fuzz_require( p->arena != NULL, "the arena creates" );

    rn_endpoint_config_t endpoint;
    memset( &endpoint, 0, sizeof( endpoint ) );
    endpoint.config = &p->config;
    rn_endpoint_init( &p->sender, rn_arena_region( p->arena, 0 ), &endpoint );
    rn_endpoint_init( &p->receiver, rn_arena_region( p->arena, 1 ), &endpoint );
    p->now = rocketnet_fuzz_time( 1000, 1 );
    p->sum = 0;
}

static void fz_connect_one( fz_pair_t * p, rn_endpoint_t * endpoint, int packet_bytes )
{
    rn_endpoint_set_packet_bytes( endpoint, packet_bytes );
    rn_endpoint_reset( endpoint, p->now );
    rn_endpoint_announce_config( endpoint, p->now );
}

static void fz_connect( fz_pair_t * p, int packet_bytes )
{
    p->wire.clear();
    p->ids.clear();
    p->arrived.clear();
    fz_connect_one( p, &p->sender, packet_bytes );
    fz_connect_one( p, &p->receiver, packet_bytes );
    for ( int i = 0; i < FZ_CHANNELS; i++ )
    {
        p->sent[i] = 0;
        p->heard[i] = 0;
    }
    p->packet = 1;
    p->looked = 0;
    p->honest = true;
}

static void fz_say( fz_pair_t * p, int channel, int reliability, int bytes )
{
    static uint8_t data[FZ_MAX_MESSAGE_BYTES];
    if ( bytes < 8 )
    {
        bytes = 8;
    }
    const bool ordered = reliability == ROCKETNET_RELIABILITY_RELIABLE_ORDERED;
    const uint32_t words[2] = { ordered ? p->sent[channel] : 0xFFFFFFFFu, (uint32_t) bytes };
    memcpy( data, words, sizeof( words ) );
    for ( int i = 8; i < bytes; i++ )
    {
        data[i] = fz_pattern( words[0], i );
    }
    if ( rn_endpoint_send( &p->sender, data, bytes, reliability, ROCKETNET_PRIORITY_MEDIUM, channel, 0 ) && ordered )
    {
        p->sent[channel]++;
    }
}

static void fz_write( fz_pair_t * p, int most )
{
    p->now += rocketnet_fuzz_time( 1, 10 );
    rn_endpoint_begin_update( &p->sender );
    rn_endpoint_begin_flush( &p->sender );
    const int capacity = rn_endpoint_payload_capacity( &p->sender );
    while ( most-- > 0 && p->wire.size() < FZ_MAX_WIRE && rn_endpoint_next_packet_bytes( &p->sender, p->now ) > 0 )
    {
        uint8_t payload[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
        const int bytes = rn_endpoint_write_packet( &p->sender, payload, capacity, p->packet, p->now );
        if ( bytes <= 0 )
        {
            rn_endpoint_packet_failed( &p->sender, p->packet, p->now );
            break;
        }
        rocketnet_fuzz_require( bytes <= capacity, "a written payload is within the packet" );
        rn_endpoint_packet_sent( &p->sender, p->packet, rocketnet_send_budget_wire_bytes( ROCKETNET_ACK_BLOCK_MIN_BYTES, bytes ), p->now );
        p->wire.push_back( fz_payload_t( payload, payload + bytes ) );
        p->ids.push_back( p->packet++ );
    }
}

// What the application would be given, from where it looked last.

static void fz_look( fz_pair_t * p )
{
    const rn_region_t * region = p->receiver.region;
    const uint32_t deliveries = p->receiver.ordered.channels.deliveries;
    rocketnet_fuzz_require( deliveries <= region->delivery_entries && p->looked <= deliveries, "the deliveries fit their list" );
    for ( ; p->looked < deliveries; p->looked++ )
    {
        const rn_delivery_t * delivery = &region->deliveries[p->looked];
        rocketnet_fuzz_require( delivery->data != NULL && delivery->bytes > 0 && delivery->bytes <= p->config.max_message_bytes && delivery->channel < FZ_CHANNELS && delivery->code < 5, "a delivery is within the config" );
        for ( int i = 0; i < delivery->bytes; i++ )
        {
            p->sum = p->sum * 31 + delivery->data[i];
        }
        fz_reached.delivered[delivery->code]++;
        if ( delivery->bytes > ROCKETNET_MAX_PACKET_PAYLOAD_BYTES )
        {
            fz_reached.blocks++;
        }
        if ( !p->honest )
        {
            continue;
        }
        uint32_t words[2];
        rocketnet_fuzz_require( delivery->bytes >= 8, "clean stream: a delivery is as long as it was sent" );
        memcpy( words, delivery->data, sizeof( words ) );
        rocketnet_fuzz_require( words[1] == (uint32_t) delivery->bytes, "clean stream: a delivery is as long as it was sent" );
        for ( int i = 8; i < delivery->bytes; i++ )
        {
            rocketnet_fuzz_require( delivery->data[i] == fz_pattern( words[0], i ), "clean stream: a delivery is as it was sent" );
        }
        if ( delivery->code == ROCKETNET_MESSAGE_CODE_RELIABLE_ORDERED )
        {
            rocketnet_fuzz_require( words[0] == p->heard[delivery->channel], "clean stream: reliable ordered messages come once each and in order" );
            p->heard[delivery->channel]++;
        }
    }
    if ( p->honest )
    {
        rocketnet_fuzz_require( rn_endpoint_error( &p->receiver ) == ROCKETNET_DISCONNECT_REASON_NONE, "clean stream: the receiver never ends the connection" );
    }
}

// True when it was taken, as the transport acknowledges it. The payload's own
// allocation is exactly its size, and stays until the update that ends its
// deliveries.

static bool fz_arrive( fz_pair_t * p, fz_payload_t payload )
{
    payload.shrink_to_fit();
    p->arrived.push_back( std::move( payload ) );
    fz_payload_t & last = p->arrived.back();
    const bool taken = rn_endpoint_on_payload( &p->receiver, last.data(), (int) last.size(), NULL, 0, NULL, p->now );
    fz_look( p );
    return taken;
}

static void fz_end_update( fz_pair_t * p )
{
    const rn_region_t * region = p->receiver.region;
    for ( uint32_t i = 0; i < p->looked; i++ )
    {
        p->sum += region->deliveries[i].data[region->deliveries[i].bytes - 1];
    }
    rn_endpoint_begin_update( &p->receiver );
    p->arrived.clear();
    p->looked = 0;
    rocketnet_fuzz_require( region->held_count <= region->window, "the receiver holds no more than its window" );
}

// Nothing was damaged: whatever was lost on the way, all of it comes in the end.

static void fz_finish( fz_pair_t * p )
{
    for ( int update = 0; update < 200 && ( p->heard[0] != p->sent[0] || p->heard[1] != p->sent[1] ); update++ )
    {
        p->wire.clear();
        p->ids.clear();
        fz_write( p, 200 );
        for ( size_t i = 0; i < p->wire.size(); i++ )
        {
            if ( fz_arrive( p, p->wire[i] ) )
            {
                rn_endpoint_on_acked( &p->sender, p->ids[i], p->now );
            }
        }
        fz_end_update( p );
    }
    rocketnet_fuzz_require( p->heard[0] == p->sent[0] && p->heard[1] == p->sent[1], "clean stream: every reliable ordered message arrives" );
}

// A number near the one the receiver expects, or a far one.

static uint32_t fz_about( rocketnet_fuzz_input_t * in, uint64_t expected, bool far_away )
{
    return (uint32_t) ( far_away ? in->extreme( expected ) : expected + ( in->byte() & 7 ) );
}

// One record as a sender could write it, near what the receiver expects next.

static void fz_compose( fz_pair_t * p, rocketnet_fuzz_input_t * in, rocketnet_message_writer_t * writer )
{
    static const uint8_t data[ROCKETNET_MESSAGE_FRAGMENT_BYTES] = { 0 };
    const rn_region_t * region = p->receiver.region;
    const uint8_t shape = in->byte();
    const uint8_t odd = in->byte();
    rocketnet_message_record_t record;
    memset( &record, 0, sizeof( record ) );
    record.code = shape % 5;
    record.block = ( shape & 0x80 ) != 0 && record.code >= 2;
    if ( record.code == 1 || record.code >= 3 )
    {
        record.channel = ( shape >> 6 ) & 1;
        record.ordering = fz_about( in, region->channel_receive[record.channel].ordered_read, ( odd & 2 ) != 0 ) & ROCKETNET_MESSAGE_U24_MASK;
    }
    if ( record.code >= 2 )
    {
        record.number = fz_about( in, p->receiver.ordered.receive.R, ( odd & 1 ) != 0 ) & ROCKETNET_MESSAGE_U24_MASK;
    }
    if ( record.code == 1 || record.code == 4 )
    {
        record.sequencing = fz_about( in, region->channel_receive[record.channel].sequenced_watermark, ( odd & 4 ) != 0 ) & ROCKETNET_MESSAGE_U24_MASK;
    }
    record.data = data;
    record.bytes = 1 + in->byte();
    if ( record.code >= 3 || record.block )
    {
        record.ring = fz_about( in, ( odd & 16 ) != 0 ? region->ring_bytes / 16 - 64 : 0, ( odd & 8 ) != 0 ) & 0xFFFF;
    }
    if ( record.block )
    {
        const uint32_t most = ( odd & 128 ) != 0 ? 0xFFFF : (uint32_t) ( region->max_message_bytes / region->fragment_bytes );
        record.fragments = 1 + fz_about( in, 0, ( odd & 32 ) != 0 ) % most;
        record.fragment = ( odd & 64 ) != 0 ? record.fragments : fz_about( in, 0, ( odd & 32 ) != 0 ) % record.fragments;
        if ( record.fragment != record.fragments )
        {
            record.bytes = (int) region->fragment_bytes;
        }
    }
    if ( rocketnet_message_record_valid( &record ) )
    {
        rocketnet_message_writer_add( writer, &record );
    }
}

static fz_pair_t * fz_pair()
{
    // made once: a connection's memory is used again by the next, as a server's is

    static fz_pair_t * pair = NULL;
    if ( pair == NULL )
    {
        pair = new fz_pair_t();
        fz_create( pair );
    }
    return pair;
}

static void fz_run( const uint8_t * data, size_t size )
{
    fz_pair_t * p = fz_pair();
    rocketnet_fuzz_input_t in = { data, size };
    static const int sizes[3] = { ROCKETNET_MAX_PACKET_BYTES, 1172, 548 };
    const int packet_bytes = sizes[in.byte() % 3];
    int blocks = 0;

    fz_connect( p, packet_bytes );

    for ( int op = 0; op < FZ_MAX_OPS && !in.empty(); op++ )
    {
        const uint8_t what = in.byte();
        const size_t which = p->wire.empty() ? 0 : in.byte() % p->wire.size();
        switch ( what & 15 )
        {
            case 0:
            case 1:
            case 2:
                fz_say( p, ( what >> 4 ) & 1, ( what >> 5 ) & 3, 8 + in.byte() * 4 % FZ_MAX_SMALL_BYTES );
                break;

            case 3:
                if ( blocks++ < FZ_MAX_BLOCKS )
                {
                    const int bytes = ( what & 0x40 ) != 0 ? FZ_MAX_MESSAGE_BYTES : (int) ( in.number( 3 ) % FZ_MAX_MESSAGE_BYTES );
                    fz_say( p, ( what >> 4 ) & 1, ( what & 0x20 ) != 0 ? ROCKETNET_RELIABILITY_RELIABLE : ROCKETNET_RELIABILITY_RELIABLE_ORDERED, bytes );
                }
                break;

            case 4:
            case 5:
                fz_write( p, 1 + ( what >> 4 ) * 20 );
                break;

            case 6:
                for ( size_t i = 0; i < p->wire.size(); i++ )
                {
                    const size_t at = ( what & 16 ) != 0 ? p->wire.size() - 1 - i : i;
                    if ( fz_arrive( p, p->wire[at] ) && ( what & 32 ) != 0 )
                    {
                        rn_endpoint_on_acked( &p->sender, p->ids[at], p->now );
                    }
                }
                break;

            case 7:
            case 8:
                if ( !p->wire.empty() )
                {
                    fz_arrive( p, p->wire[which] );
                }
                break;

            case 9:
                if ( !p->wire.empty() )
                {
                    p->wire.erase( p->wire.begin() + (long) which );
                    p->ids.erase( p->ids.begin() + (long) which );
                }
                break;

            case 10:
            case 11:
                if ( !p->wire.empty() )
                {
                    p->honest = false;
                    fz_payload_t payload = p->wire[which];
                    if ( ( what & 16 ) != 0 )
                    {
                        payload.resize( 1 + (size_t) in.number( 2 ) % payload.size() );
                    }
                    for ( int count = what >> 5; count >= 0; count-- )
                    {
                        // near the front, where the headers are, or anywhere
                        const size_t at = (size_t) in.number( ( what & 1 ) != 0 ? 1 : 2 ) % payload.size();
                        payload[( what & 1 ) != 0 ? at & 31 : at] ^= in.byte();
                    }
                    if ( ( what & 16 ) != 0 )
                    {
                        payload.back() = ROCKETNET_MESSAGE_FORM_RECORDS;
                    }
                    fz_arrive( p, payload );
                }
                break;

            case 12:
            {
                p->honest = false;
                uint8_t made[ROCKETNET_RECEIVE_CEILING];
                const int bytes = in.take( made, 2 + (int) ( in.number( 2 ) % ( sizeof( made ) - 2 ) ) );
                if ( bytes > 0 )
                {
                    if ( ( what & 16 ) != 0 )
                    {
                        made[bytes - 1] = ROCKETNET_MESSAGE_FORM_RECORDS;
                    }
                    fz_arrive( p, fz_payload_t( made, made + bytes ) );
                }
                break;
            }

            case 13:
                if ( rn_endpoint_error( &p->receiver ) != ROCKETNET_DISCONNECT_REASON_NONE )
                {
                    fz_reached.again++;
                    fz_connect( p, packet_bytes );
                }
                break;

            case 15:
            {
                p->honest = false;
                uint8_t made[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
                rocketnet_message_writer_t writer;
                rocketnet_message_writer_begin( &writer, made, rn_endpoint_payload_capacity( &p->receiver ) );
                for ( int count = what >> 4; count >= 0; count-- )
                {
                    fz_compose( p, &in, &writer );
                }
                const int bytes = rocketnet_message_writer_finish( &writer );
                if ( bytes > 0 )
                {
                    fz_arrive( p, fz_payload_t( made, made + bytes ) );
                }
                break;
            }

            default:
                fz_end_update( p );
                break;
        }
    }

    fz_end_update( p );
    if ( p->honest )
    {
        fz_finish( p );
    }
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

static const fz_seed_t fz_seeds[] = {
    // one small message of each reliability, written, delivered, the update ended
    FZ_SEED( "small_unreliable", "\x00\x00\x09\x14\x06\x00\x0e" ),
    FZ_SEED( "small_unreliable_sequenced", "\x00\x20\x09\x14\x06\x00\x0e" ),
    FZ_SEED( "small_reliable", "\x00\x40\x09\x14\x06\x00\x0e" ),
    FZ_SEED( "small_reliable_ordered", "\x00\x60\x09\x14\x06\x00\x0e" ),
    FZ_SEED( "narrow_reliable_ordered", "\x02\x60\xff\x70\xff\x60\xff\x14\x06\x00\x0e" ),
    // blocks: backwards, the largest, two on two channels with a payload lost
    FZ_SEED( "block_backwards", "\x00\x03\x00\x80\x00\xf4\x16\x00\x0e" ),
    FZ_SEED( "block_largest", "\x00\x43\xf4\x00\x26\x00\x0e" ),
    FZ_SEED( "block_reliable", "\x01\x23\x40\x9c\x00\xf4\x00\x06\x00\x0e" ),
    FZ_SEED( "blocks_and_loss", "\x01\x03\x00\x40\x00\x13\x00\x50\x00\xf4\x00\x09\x03\x06\x00\x0e" ),
    FZ_SEED( "twice", "\x00\x60\x09\x14\x07\x00\x07\x00\x0e\x00\x07\x00\x0e\x00" ),
    // hostile payloads
    FZ_SEED( "damaged", "\x00\x60\x20\x60\x20\x14\x0b\x00\x03\x80\x06\x00\x0e" ),
    FZ_SEED( "cut", "\x00\x60\x20\x60\x20\x14\x1a\x00\x10\x00\x05\x00\xff\x06\x00\x0e" ),
    FZ_SEED( "made_up", "\x00\x1c\x10\x00\x03\x05\x00\x00\x00\x00\x00\x41\x42\x43\x44\x45\x01" ),
    FZ_SEED( "records", "\x00\x4f\x02\x00\x00\x04\x03\x00\x00\x00\x04\x00\x04\x00\x00\x00\x04\x00\x01\x00\x00\x00\x04\x00\x04\x00\x04\x0e" ),
    // a record far past the window ends the connection, and the next one works
    FZ_SEED( "ended_and_again", "\x00\x0f\x02\x01\x03\x10\x27\x04\x0d\x60\x09\x14\x06\x00\x0e" ),
};

static bool fz_generate( const char * dir )
{
    bool complete = true;
    for ( size_t i = 0; i < sizeof( fz_seeds ) / sizeof( fz_seeds[0] ); i++ )
    {
        const uint8_t * script = (const uint8_t *) fz_seeds[i].script;
        fz_run( script, fz_seeds[i].bytes );
        if ( !rocketnet_fuzz_write_seed( dir, fz_seeds[i].name, script, fz_seeds[i].bytes ) )
        {
            complete = false;
        }
    }
    for ( int code = 0; code < 4; code++ )
    {
        if ( fz_reached.delivered[code] == 0 )
        {
            fprintf( stderr, "seed generator: no seed delivers a message of code %d\n", code );
            complete = false;
        }
    }
    if ( fz_reached.blocks == 0 || fz_reached.again == 0 )
    {
        fprintf( stderr, "seed generator: %d blocks delivered, %d connections made again\n", (int) fz_reached.blocks, (int) fz_reached.again );
        complete = false;
    }
    printf( "seed generator: %s\n", complete ? "every reliability and a block delivered, and a connection ended and made again" : "INCOMPLETE" );
    return complete;
}

// -----------------------------------------------------------------------

extern "C" int LLVMFuzzerInitialize( int * argc, char *** argv )
{
    (void) argc;
    (void) argv;
    rocketnet_fuzz_quiet_log();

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
