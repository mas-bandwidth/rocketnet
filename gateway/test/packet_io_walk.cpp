/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// TLC follows the walk through proofs/tla/PacketIoReceiveLayoutTrace.tla and proofs/tla/PacketIoSendLayoutTrace.tla

// A random walk of one core over the stand-in kernel, written out event by event for TLC to hold to
// proofs/tla/PacketIoReceiveLayout.tla or proofs/tla/PacketIoSendLayout.tla (gateway/test/trace_packet_io.sh).
//
//   PacketIoWalk receive|send <buffers, or trains for each of 2 owners> <steps> <seed> > trace.ndjson

#include "fake_kernel.h"

#include <stdio.h>

static uint64_t random_state;

static uint32_t random_below( uint32_t below )
{
    random_state = random_state * 6364136223846793005ull + 1442695040888963407ull;
    return (uint32_t) ( random_state >> 33 ) % below;
}

static int read_id( const uint8_t * data )
{
    int id;
    memcpy( &id, data, sizeof( id ) );
    return id;
}

template <typename Get> static void print_list( const char * name, int count, Get get )
{
    printf( ", \"%s\": [", name );
    for ( int i = 0; i < count; i++ )
    {
        printf( "%s%d", i ? ", " : "", get( i ) );
    }
    printf( "]" );
}

static const int IdOffset = 8;

static void receive_event( const FakeKernel & kernel, const char * op )
{
    const PacketIoCore * core = kernel.core;
    const PacketIoChannel * channel = &core->channel[PacketIoChannelName_Public];
    printf( "{\"op\": \"%s\", \"head\": %d, \"tail\": %d", op, kernel.buffer_head, channel->buffer_ring->tail );
    print_list( "entries", channel->num_buffers, [channel]( int i )
                { return (int) channel->buffer_ring->bufs[i].bid; } );
    print_list( "content", channel->num_buffers, [channel]( int i )
                { return read_id( channel->buffers + (size_t) i * (size_t) channel->buffer_bytes + PACKET_IO_PAYLOAD_OFFSET + IdOffset ); } );
    print_list( "batch", channel->num_batch_buffers, [channel]( int i )
                { return (int) channel->batch_buffers[i]; } );
    print_list( "view", core->num_datagrams, [core]( int i )
                { return read_id( core->datagrams[i].data + IdOffset ); } );
    printf( "}\n" );
}

static void walk_receive( const PacketIoConfig & config, int steps )
{
    FakeKernel kernel( config );
    kernel.deliver = false;
    receive_event( kernel, "init" );

    kernel.log = [&kernel]( const char * what )
    {
        receive_event( kernel, strcmp( what, "enter" ) == 0 ? "begin" : what );
    };

    int arrivals = 0;
    const auto arrive = [&]()
    {
        FakeRun run;
        run.payload.assign( 16, 0x40 );
        arrivals++;
        memcpy( &run.payload[IdOffset], &arrivals, sizeof( arrivals ) );
        kernel.network.push_back( run );
        receive_event( kernel, "arrive" );
    };

    PacketIoBatch batch;
    for ( int step = 0; step < steps; step++ )
    {
        const uint32_t what = random_below( 6 );
        if ( what < 3 )
        {
            arrive();
        }
        else if ( what < 4 )
        {
            kernel.receive_some( 1 + (int) random_below( 3 ) );
        }
        else
        {
            kernel.deliver = random_below( 2 ) == 0;
            packet_io_update( kernel.core, 0, 0, &batch );
            receive_event( kernel, "take" );
        }
    }

    // the end: the kernel gives everything back

    packet_io_stop( kernel.core );
    receive_event( kernel, "stop" );
    for ( int i = 0; i < 3 + config.receive_buffers; i++ )
    {
        packet_io_update( kernel.core, 0, 0, &batch );
        receive_event( kernel, "take" );
    }
}

// what the core does inside an update, which can submit several times. The walk of the sends watches it

static std::function<void( const char * )> watch = []( const char * ) {};

void packet_io_trace( PacketIoCore *, const char * what )
{
    watch( what );
}

static void send_event( const FakeKernel & kernel, const char * op, int owner = 0 )
{
    const PacketIoCore * core = kernel.core;
    const PacketIoChannel * channel = &core->channel[PacketIoChannelName_Public];
    const uint64_t trains = (uint64_t) channel->trains;
    printf( "{\"op\": \"%s\", \"owner\": %d, \"numFree\": %d, \"open\": %d, \"sent\": %d, \"staged\": %d, \"tail\": %d, \"unanswered\": %d, \"n\": %d, \"socketFull\": %s", op, owner,
            channel->num_free, core->open_slot[PacketIoChannelName_Public], (int) channel->sent, (int) channel->staged, (int) channel->tail, channel->unanswered, (int) ( channel->staged - channel->sent ),
            channel->socket_full ? "true" : "false" );
    print_list( "free", channel->num_free, [channel]( int i )
                { return channel->free_slots[i]; } );
    print_list( "queue", (int) ( channel->tail - channel->sent ), [channel, trains]( int i )
                { return channel->queue[( channel->sent + (uint64_t) i ) % trains]; } );
    print_list( "content", channel->trains, [channel]( int i )
                { return read_id( channel->train_memory + (size_t) i * (size_t) channel->train_bytes ); } );
    print_list( "inUse", channel->owners, [channel]( int i )
                { return channel->in_use[i]; } );
    printf( ", \"sentTrains\": %d, \"lastSent\": %d}\n", (int) kernel.sent.size(), kernel.sent.empty() ? 0 : read_id( kernel.sent.back().bytes.data() ) );
}

static void walk_send( const PacketIoConfig & config, int steps )
{
    FakeKernel kernel( config, 0, 1, 2 * 2 * 100 );       // two trains of 100 bytes a submission
    PacketIoCore * core = kernel.core;
    PacketIoChannel * channel = &core->channel[PacketIoChannelName_Public];
    send_event( kernel, "init" );

    bool answers = false;
    kernel.log = [&]( const char * what )
    {
        if ( strcmp( what, "enter" ) == 0 )
        {
            if ( channel->unanswered )                         // the last enter of an update may only wait
            {
                send_event( kernel, "stage" );
            }
            return;
        }
        answers = true;
        send_event( kernel, what );
    };

    bool was_full = false;
    watch = [&]( const char * what )
    {
        if ( strcmp( what, "old" ) == 0 )
        {
            send_event( kernel, "old" );
            return;
        }
        if ( answers )
        {
            send_event( kernel, "take" );
        }
        else if ( was_full && !channel->socket_full )
        {
            send_event( kernel, "writable" );
        }
        answers = false;
        was_full = channel->socket_full;
    };

    PacketIoAddress to = {};
    to.ipv4.sin_family = AF_INET;
    int trains = 0;
    PacketIoBatch batch;

    for ( int step = 0; step < steps; step++ )
    {
        const uint32_t what = random_below( 8 );
        if ( what < 4 )
        {
            PacketIoTrain train;
            const int owner = (int) random_below( (uint32_t) config.players );
            if ( !packet_io_begin( core, PacketIoChannelName_Public, owner, &train ) )
            {
                continue;
            }
            const int id = trains + 1;
            memcpy( train.data, &id, sizeof( id ) );
            send_event( kernel, "begin", owner );
            if ( random_below( 6 ) == 0 )
            {
                packet_io_abort( core, &train );
                send_event( kernel, "abort" );
            }
            else
            {
                packet_io_commit( core, &train, to, 100, 100, step );
                trains++;
                send_event( kernel, "commit" );
            }
        }
        else if ( what < 5 )
        {
            kernel.make_room( (int) random_below( 4 ) );
        }
        else
        {
            if ( random_below( 6 ) == 0 )
            {
                kernel.fail_sends = ENETUNREACH;
            }
            packet_io_update( core, 0, random_below( 5 ) == 0 ? step : step - 12, &batch );
        }
    }
}

int main( int argc, char ** argv )
{
    if ( argc != 5 )
    {
        fprintf( stderr, "usage: PacketIoWalk receive|send <buffers, or trains for each of 2 owners> <steps> <seed>\n" );
        return 2;
    }
    const bool receive = strcmp( argv[1], "receive" ) == 0;
    random_state = (uint64_t) atoll( argv[4] );
    PacketIoConfig config;
    config.public_sockets = 1;
    config.receive_buffers = receive ? atoi( argv[2] ) : 4;
    config.players = receive ? 1 : 2;
    config.player_ticks = receive ? 4 : atoi( argv[2] );
    config.player_tick_bytes = 2048;
    config.player_tick_trains = 1;
    config.spare_trains = 0;
    config.train_bytes = 2048;
    if ( receive )
    {
        walk_receive( config, atoi( argv[3] ) );
    }
    else
    {
        walk_send( config, atoi( argv[3] ) );
    }
    return 0;
}
