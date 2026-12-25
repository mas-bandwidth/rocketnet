/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// One core of the gateway's packet I/O against a stand-in for the kernel: no socket, no system call, no clock.

#include "fake_kernel.h"
#include "packet_steering.h"

#include <algorithm>
#include <stdio.h>

static int failures = 0;

#define CHECK( condition )                                                  \
    do                                                                      \
    {                                                                       \
        if ( !( condition ) )                                               \
        {                                                                   \
            printf( "FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition ); \
            failures++;                                                     \
        }                                                                   \
    } while ( 0 )

static PacketIoConfig small( int buffers, int trains )
{
    PacketIoConfig config;
    config.public_sockets = 1;
    config.receive_buffers = buffers;
    config.players = 1;
    config.player_tick_bytes = 4096;
    config.player_ticks = trains;
    config.player_tick_trains = 1;
    config.spare_trains = 0;
    config.train_bytes = 4096;
    return config;
}

// an update as most of these tests need it: what came from clients. -1 for a failed core

static int update( PacketIoCore * core, const PacketIoDatagram ** datagrams, int64_t oldest = 0 )
{
    PacketIoBatch batch;
    const bool ok = packet_io_update( core, 0, oldest, &batch );
    *datagrams = batch.datagrams;
    return ok ? batch.num_datagrams : -1;
}

static bool begin( PacketIoCore * core, PacketIoTrain * train, int owner = 0 )
{
    return packet_io_begin( core, PacketIoChannelName_Public, owner, train );
}

// a short header packet whose connection id names owner

static std::vector<uint8_t> packet( int bytes, uint8_t fill, int owner = 0, int cores = 1 )
{
    std::vector<uint8_t> data( (size_t) bytes, fill );
    if ( bytes > 0 )
    {
        data[0] = 0x40;
    }
    if ( bytes > 2 )
    {
        packet_steer_connection_id( &data[1], owner, cores, 7 );
    }
    return data;
}

static FakeRun run_of( const std::vector<uint8_t> & payload, int segment_bytes = 0 )
{
    FakeRun run;
    run.payload = payload;
    run.segment_bytes = segment_bytes;
    return run;
}

static uint64_t counter( const FakeKernel & kernel, PacketIoCounter which )
{
    return packet_io_counter( kernel.core, PacketIoChannelName_Public, which );
}

static PacketIoAddress address( uint16_t port )
{
    PacketIoAddress to = {};
    to.ipv4.sin_family = AF_INET;
    to.ipv4.sin_port = htons( port );
    to.ipv4.sin_addr.s_addr = htonl( 0x0A000002 );
    return to;
}

static bool send_train( FakeKernel & kernel, uint8_t fill, int bytes = 100, int segment_bytes = 100, int owner = 0, int64_t time = 0 )
{
    PacketIoTrain train;
    if ( !begin( kernel.core, &train, owner ) )
    {
        return false;
    }
    memset( train.data, fill, (size_t) std::clamp( bytes, 0, train.capacity ) );
    return packet_io_commit( kernel.core, &train, address( fill ), bytes, segment_bytes, time );
}

// every train is in one place

static bool trains_kept( const PacketIoCore * core, int name = PacketIoChannelName_Public )
{
    const PacketIoChannel & channel = core->channel[name];
    std::vector<int> seen( (size_t) channel.trains, 0 );
    std::vector<int> held( (size_t) channel.owners + 1, 0 );
    const auto in_use = [&]( int slot )
    {
        seen[(size_t) slot]++;
        held[(size_t) channel.sends[slot].owner]++;
    };
    for ( int i = 0; i < channel.num_free; i++ )
    {
        seen[(size_t) channel.free_slots[i]]++;
    }
    for ( uint64_t p = channel.sent; p != channel.tail; p++ )
    {
        in_use( channel.queue[p % (uint64_t) channel.trains] );
    }
    if ( core->open_slot[name] >= 0 )
    {
        in_use( core->open_slot[name] );
    }
    for ( size_t i = 0; i < held.size(); i++ )
    {
        if ( held[i] != channel.in_use[i] )
        {
            return false;
        }
    }
    return std::all_of( seen.begin(), seen.end(), []( int n )
                        { return n == 1; } );
}

static void test_receive()
{
    FakeKernel kernel( small( 4, 4 ) );
    const PacketIoDatagram * datagrams;

    CHECK( update( kernel.core, &datagrams ) == 0 );
    CHECK( kernel.armed );

    kernel.network.push_back( run_of( packet( 1200, 1 ) ) );
    kernel.network.push_back( run_of( packet( 40, 2 ) ) );
    kernel.network.push_back( run_of( packet( PACKET_IO_MAX_DATAGRAM_BYTES, 3 ) ) );

    CHECK( update( kernel.core, &datagrams ) == 2 );
    CHECK( datagrams[0].bytes == 1200 && datagrams[0].data[1199] == 1 );
    CHECK( datagrams[1].bytes == 40 && datagrams[1].data[39] == 2 );
    CHECK( datagrams[0].from->ipv4.sin_port == htons( 1000 ) );
    CHECK( packet_io_same_address( *datagrams[0].from, *datagrams[1].from ) );
    CHECK( update( kernel.core, &datagrams ) == 1 );
    CHECK( datagrams[0].bytes == PACKET_IO_MAX_DATAGRAM_BYTES && datagrams[0].data[PACKET_IO_MAX_DATAGRAM_BYTES - 1] == 3 );
    CHECK( counter( kernel, PacketIoCounter_ReceivedDatagrams ) == 3 );
    CHECK( counter( kernel, PacketIoCounter_ReceivedBytes ) == 1240 + PACKET_IO_MAX_DATAGRAM_BYTES );
    CHECK( counter( kernel, PacketIoCounter_ReceivedRuns ) == 3 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveArms ) == 1 );
}

// several public sockets share the buffers. Each has its receive, and its own count of drops

static void test_public_sockets()
{
    PacketIoConfig config = small( 8, 4 );
    config.public_sockets = 4;
    config.players = 2;
    config.game.ipv4.sin_family = AF_INET;
    config.game_sockets = 2;
    config.game_receive_buffers = 4;
    FakeKernel kernel( config );
    PacketIoBatch batch;
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( kernel.core->channel[0].num_armed == 4 && kernel.core->channel[1].num_armed == 2 );
    CHECK( kernel.armed && kernel.more_armed[1] && kernel.more_armed[2] && kernel.more_armed[3] && kernel.game_armed[0] && kernel.game_armed[1] );

    int received = 0;
    for ( int round = 1; round <= 3; round++ )
    {
        for ( int i = 0; i < 4; i++ )
        {
            FakeRun run = run_of( packet( 100, (uint8_t) i ) );
            run.socket = i;
            run.socket_drops = (uint32_t) ( round * ( i + 1 ) );
            kernel.network.push_back( run );
        }
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        CHECK( batch.num_datagrams == 4 );
        for ( int i = 0; i < batch.num_datagrams; i++ )
        {
            CHECK( batch.datagrams[i].data[99] == i );
        }
        received += batch.num_datagrams;
    }
    CHECK( received == 12 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropSocket ) == 3 * ( 1 + 2 + 3 + 4 ) );

    // the first sends, and the game's are behind them

    CHECK( send_train( kernel, 1 ) );
    PacketIoTrain train;
    CHECK( packet_io_begin( kernel.core, PacketIoChannelName_Game, 1, &train ) );
    CHECK( packet_io_commit_game( kernel.core, &train, 1, 60, 60, 0 ) );
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( kernel.sent.size() == 2 && kernel.sent[0].file == 0 && kernel.sent[1].file == 5 );

    // more than there are buffers: all come

    for ( int i = 0; i < 40; i++ )
    {
        FakeRun run = run_of( packet( 100, (uint8_t) i ) );
        run.socket = i % 4;
        kernel.network.push_back( run );
    }
    received = 0;
    for ( int i = 0; i < 100 && received < 40; i++ )
    {
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        received += batch.num_datagrams;
    }
    CHECK( received == 40 );
    packet_io_stop( kernel.core );
    packet_io_leave( kernel.core );
    CHECK( (uint16_t) ( kernel.core->channel[0].buffer_ring->tail - kernel.buffer_head ) == 8 );
}

static void test_receive_refusals()
{
    FakeKernel kernel( small( 16, 4 ), 1, 3 );
    const PacketIoDatagram * datagrams;

    kernel.network.push_back( run_of( {} ) );                                       // empty
    kernel.network.push_back( run_of( packet( 7, 1, 1, 3 ) ) );                     // short
    kernel.network.push_back( run_of( packet( 1921, 1, 1, 3 ) ) );                  // oversized
    kernel.network.push_back( run_of( packet( 65000, 1, 1, 3 ) ) );
    kernel.network.push_back( run_of( packet( 100, 1, 2, 3 ) ) );                   // another core's
    kernel.network.push_back( run_of( { 0xC0, 0, 0, 0, 1, 1, 9, 9, 9 } ) );         // a long header, an id of 1 byte

    FakeRun cut = run_of( packet( 100, 1, 1, 3 ) );
    cut.flags = MSG_TRUNC;
    kernel.network.push_back( cut );
    cut.flags = 0;
    cut.name_bytes = 0;
    kernel.network.push_back( cut );
    cut.name_bytes = 128;
    kernel.network.push_back( cut );

    kernel.network.push_back( run_of( packet( 100, 1, 1, 3 ) ) );

    int received = 0;
    for ( int i = 0; i < 4; i++ )
    {
        received += update( kernel.core, &datagrams );
    }

    CHECK( received == 1 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropShort ) == 3 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropOversized ) == 3 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropWrongCore ) == 1 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropMalformed ) == 2 );
    CHECK( kernel.core->failure == 0 );
}

static void test_receive_overload()
{
    FakeKernel kernel( small( 4, 4 ) );
    const PacketIoDatagram * datagrams;

    // ten arrive at once and there are four buffers. Two at a time are handed up, all in order, and the
    // receive starts again whenever it ended

    for ( int i = 0; i < 10; i++ )
    {
        kernel.network.push_back( run_of( packet( 100, (uint8_t) i ) ) );
    }

    int next = 0;
    for ( int i = 0; i < 20 && next < 10; i++ )
    {
        const int n = update( kernel.core, &datagrams );
        CHECK( n >= 0 && n <= 2 );
        for ( int j = 0; j < n; j++ )
        {
            CHECK( datagrams[j].data[99] == next++ );
        }
    }
    CHECK( next == 10 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveNoBuffers ) > 0 );
    CHECK( counter( kernel, PacketIoCounter_ReceiveArms ) == counter( kernel, PacketIoCounter_ReceiveNoBuffers ) + 1 );
    CHECK( !kernel.overflowed );

    // what the socket itself dropped, a count that wraps

    kernel.core->channel[0].sockets[0].drops = 0xFFFFFFFEu;
    FakeRun run = run_of( packet( 100, 1 ) );
    run.socket_drops = 3;
    kernel.network.push_back( run );
    update( kernel.core, &datagrams );
    CHECK( counter( kernel, PacketIoCounter_ReceiveDropSocket ) == 5 );

    // the ring's 16 bit tail wraps

    for ( int i = 0; i < 70000; i++ )
    {
        kernel.network.push_back( run_of( packet( 100, (uint8_t) i ) ) );
        const int n = update( kernel.core, &datagrams );
        if ( n != 1 || datagrams[0].data[99] != (uint8_t) i )
        {
            CHECK( !"a buffer was lost at the wrap" );
            break;
        }
    }
}

static void test_batch_limit()
{
    FakeKernel kernel( small( 4096, 4 ) );
    const PacketIoDatagram * datagrams;
    for ( int i = 0; i < 2500; i++ )
    {
        kernel.network.push_back( run_of( packet( 20, (uint8_t) i ) ) );
    }
    int total = 0;
    for ( int i = 0; i < 3; i++ )
    {
        const int n = update( kernel.core, &datagrams );
        CHECK( n <= PACKET_IO_MAX_BATCH );
        for ( int j = 0; j < n; j++ )
        {
            CHECK( datagrams[j].data[19] == (uint8_t) total++ );
        }
    }
    CHECK( total == 2500 );
}

static void test_send()
{
    FakeKernel kernel( small( 4, 3 ) );
    const PacketIoDatagram * datagrams;

    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 3 );
    CHECK( send_train( kernel, 1, 1000, 300 ) );
    CHECK( send_train( kernel, 2, 100, 100 ) );
    CHECK( send_train( kernel, 3, 200, 100 ) );
    CHECK( !send_train( kernel, 4 ) );
    CHECK( counter( kernel, PacketIoCounter_SendRefused ) == 1 );
    CHECK( counter( kernel, PacketIoCounter_SendQueued ) == 3 );
    CHECK( kernel.sent.empty() );

    update( kernel.core, &datagrams );
    CHECK( kernel.sent.size() == 3 );
    CHECK( kernel.sent[0].bytes.size() == 1000 && kernel.sent[0].segment_bytes == 300 && kernel.sent[0].bytes[999] == 1 );
    CHECK( kernel.sent[1].bytes.size() == 100 && kernel.sent[1].segment_bytes == 0 );
    CHECK( kernel.sent[2].segment_bytes == 100 && packet_io_same_address( kernel.sent[2].to, address( 3 ) ) );
    CHECK( kernel.sent[2].name_bytes == sizeof( struct sockaddr_in ) );
    CHECK( counter( kernel, PacketIoCounter_SentDatagrams ) == 4 + 1 + 2 );
    CHECK( counter( kernel, PacketIoCounter_SentBytes ) == 1300 );
    CHECK( counter( kernel, PacketIoCounter_SendQueued ) == 0 );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 3 );
    CHECK( trains_kept( kernel.core ) );
}

static void test_send_refusals()
{
    FakeKernel kernel( small( 4, 3 ) );
    const PacketIoDatagram * datagrams;

    CHECK( !send_train( kernel, 1, 0, 100 ) );
    CHECK( !send_train( kernel, 1, -1, 100 ) );
    CHECK( !send_train( kernel, 1, 100, 0 ) );
    CHECK( !send_train( kernel, 1, 100, -1 ) );
    CHECK( !send_train( kernel, 1, 4097, 1200 ) );
    CHECK( !send_train( kernel, 1, 4000, 1921 ) );
    CHECK( !send_train( kernel, 1, 65, 1 ) );
    CHECK( send_train( kernel, 1, 64, 1 ) );
    CHECK( counter( kernel, PacketIoCounter_SendDropInvalid ) == 7 );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 2 );

    // one train is open at a time, and one that is not open is not taken

    PacketIoTrain train, second;
    CHECK( begin( kernel.core, &train ) );
    CHECK( !begin( kernel.core, &second ) );
    PacketIoTrain stale = train;
    packet_io_abort( kernel.core, &train );
    packet_io_abort( kernel.core, &train );
    packet_io_abort( kernel.core, &stale );
    CHECK( !packet_io_commit( kernel.core, &stale, address( 1 ), 100, 100, 0 ) );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 2 );
    CHECK( trains_kept( kernel.core ) );

    // the kernel refuses: counted by reason, and the train comes back

    kernel.fail_sends = EMSGSIZE;
    update( kernel.core, &datagrams );
    CHECK( counter( kernel, PacketIoCounter_SendDropTooBig ) == 64 );
    CHECK( send_train( kernel, 1, 200, 100 ) );
    kernel.fail_sends = ENETUNREACH;
    update( kernel.core, &datagrams );
    CHECK( counter( kernel, PacketIoCounter_SendDropError ) == 2 );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 3 );
    CHECK( packet_io_failure( kernel.core ) == 0 );
}

static void test_socket_full()
{
    FakeKernel kernel( small( 4, 8 ) );
    const PacketIoDatagram * datagrams;

    // room for two of five: three stay, in order, and nothing is tried until there is room

    kernel.make_room( 2 );
    for ( uint8_t i = 0; i < 5; i++ )
    {
        CHECK( send_train( kernel, i ) );
    }
    update( kernel.core, &datagrams );
    CHECK( kernel.sent.size() == 2 );
    CHECK( counter( kernel, PacketIoCounter_SendSocketFull ) == 3 );
    CHECK( counter( kernel, PacketIoCounter_SendQueued ) == 3 );

    update( kernel.core, &datagrams );
    update( kernel.core, &datagrams );
    CHECK( kernel.polls == 1 );
    CHECK( counter( kernel, PacketIoCounter_SendSocketFull ) == 3 );

    CHECK( send_train( kernel, 5 ) );
    kernel.make_room( 100 );
    update( kernel.core, &datagrams );
    update( kernel.core, &datagrams );
    CHECK( kernel.sent.size() == 6 );
    for ( size_t i = 0; i < kernel.sent.size(); i++ )
    {
        CHECK( kernel.sent[i].bytes[0] == i );
    }
    CHECK( trains_kept( kernel.core ) );
}

static void test_submission_limits()
{
    // half the socket's buffer at a time: 1000 bytes is two trains of 500. One larger than that still goes

    FakeKernel kernel( small( 4, 8 ), 0, 1, 2000 );
    const PacketIoDatagram * datagrams;
    for ( uint8_t i = 0; i < 3; i++ )
    {
        CHECK( send_train( kernel, i, 500, 500 ) );
    }
    CHECK( send_train( kernel, 3, 3000, 1500 ) );
    update( kernel.core, &datagrams );
    CHECK( kernel.sent.size() == 4 );
    CHECK( kernel.enters == 3 );

    PacketIoConfig large = small( 4, 60 );
    large.players = 10;
    FakeKernel many( large );
    for ( int i = 0; i < 600; i++ )
    {
        CHECK( send_train( many, (uint8_t) i, 10, 10, i % 10 ) );
    }
    update( many.core, &datagrams );
    CHECK( many.sent.size() == 600 );
    CHECK( many.enters == 3 );

    // a full socket ends it

    many.enters = 0;
    many.make_room( 300 );
    for ( int i = 0; i < 600; i++ )
    {
        CHECK( send_train( many, (uint8_t) i, 10, 10, i % 10 ) );
    }
    update( many.core, &datagrams );
    CHECK( many.sent.size() == 900 );
    CHECK( many.enters == 3 );

    // and that update asks to be woken before it waits: the third enter is the one that waits

    CHECK( many.polls == 1 );
    CHECK( many.polling );
    many.make_room( 1000 );
    update( many.core, &datagrams );
    update( many.core, &datagrams );
    CHECK( many.sent.size() == 1200 );
    CHECK( packet_io_failure( many.core ) == 0 );
}

static void test_batch_between_answers()
{
    // a full batch stops an update between the answers of one submission. Trains sent meanwhile must not
    // take the places of those still to be settled (proofs/tla/PacketIoSendLayout.tla, FreeRule "answer")

    FakeKernel kernel( small( 4, 4 ) );
    const PacketIoDatagram * datagrams;
    update( kernel.core, &datagrams );
    CHECK( send_train( kernel, 0 ) );
    CHECK( send_train( kernel, 1 ) );
    CHECK( send_train( kernel, 2 ) );

    // the answers of the first two come before four runs, the third's after

    kernel.deliver = false;
    kernel.make_room( 2 );
    int answers = 0;
    kernel.log = [&]( const char * what )
    {
        if ( strcmp( what, "ok" ) == 0 && ++answers == 2 )
        {
            for ( int i = 0; i < 4; i++ )
            {
                kernel.network.push_back( run_of( packet( 60, (uint8_t) i ) ) );
            }
            kernel.receive_some( 4 );
        }
    };
    CHECK( update( kernel.core, &datagrams ) == 2 );
    CHECK( kernel.core->channel[0].unanswered == 1 );
    uint8_t next = 3;
    while ( send_train( kernel, next ) )
    {
        next++;
    }
    CHECK( trains_kept( kernel.core ) );
    kernel.make_room( 100 );
    for ( int i = 0; i < 6; i++ )
    {
        update( kernel.core, &datagrams );
    }
    CHECK( kernel.sent.size() == next );
    for ( size_t i = 0; i < kernel.sent.size(); i++ )
    {
        CHECK( kernel.sent[i].bytes[0] == i );
    }
    CHECK( trains_kept( kernel.core ) );
}

// each owner has its own trains, and nobody can take another's

static void test_shares()
{
    PacketIoConfig config = small( 4, 2 );
    config.players = 3;
    config.spare_trains = 1;
    FakeKernel kernel( config );
    const PacketIoDatagram * datagrams;
    CHECK( packet_io_player_trains( config ) == 2 );
    kernel.make_room( 0 );

    CHECK( send_train( kernel, 1, 100, 100, 0 ) );
    CHECK( send_train( kernel, 2, 100, 100, 0 ) );
    CHECK( !send_train( kernel, 3, 100, 100, 0 ) );
    CHECK( send_train( kernel, 4, 100, 100, PACKET_IO_NO_OWNER ) );
    CHECK( !send_train( kernel, 5, 100, 100, PACKET_IO_NO_OWNER ) );
    CHECK( !send_train( kernel, 5, 100, 100, 77 ) );
    for ( int owner = 1; owner < 3; owner++ )
    {
        CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, owner ) == 2 );
        CHECK( send_train( kernel, 6, 100, 100, owner ) );
        CHECK( send_train( kernel, 7, 100, 100, owner ) );
    }
    CHECK( kernel.core->channel[0].num_free == 0 );
    CHECK( trains_kept( kernel.core ) );
    update( kernel.core, &datagrams );
    CHECK( trains_kept( kernel.core ) );
    kernel.make_room( 100 );
    update( kernel.core, &datagrams );
    update( kernel.core, &datagrams );
    CHECK( kernel.sent.size() == 7 );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 2 );

    // a tick larger than a train takes several

    config.player_tick_bytes = 4097;
    CHECK( packet_io_player_trains( config ) == 4 );
    config.player_tick_trains = 3;
    CHECK( packet_io_player_trains( config ) == 6 );
}

// what waited too long is dropped, wherever in the queue it is, whether the socket is full or not

static void test_old()
{
    FakeKernel kernel( small( 4, 8 ) );
    const PacketIoDatagram * datagrams;
    kernel.make_room( 0 );
    const int64_t times[] = { 10, 50, 20, 60, 30 };
    for ( uint8_t i = 0; i < 5; i++ )
    {
        CHECK( send_train( kernel, i, 200, 100, 0, times[i] ) );
    }
    update( kernel.core, &datagrams, 5 );
    CHECK( counter( kernel, PacketIoCounter_SendDropOld ) == 0 );
    CHECK( kernel.core->channel[0].socket_full );
    update( kernel.core, &datagrams, 40 );
    CHECK( counter( kernel, PacketIoCounter_SendDropOld ) == 2 );
    CHECK( trains_kept( kernel.core ) );
    kernel.make_room( 100 );
    update( kernel.core, &datagrams, 40 );
    update( kernel.core, &datagrams, 40 );
    CHECK( kernel.sent.size() == 2 );
    CHECK( kernel.sent[0].bytes[0] == 1 && kernel.sent[1].bytes[0] == 3 );
    CHECK( counter( kernel, PacketIoCounter_SendDropOld ) == 6 );
    CHECK( packet_io_send_room( kernel.core, PacketIoChannelName_Public, 0 ) == 8 );
    CHECK( trains_kept( kernel.core ) );
}

static void test_game_sockets()
{
    PacketIoConfig config = small( 4, 2 );
    config.players = 600;
    config.game.ipv4.sin_family = AF_INET;
    config.game_sockets = 600;
    config.game_receive_buffers = 8;
    config.player_inputs = 2;
    FakeKernel kernel( config );
    PacketIoBatch batch;

    // every socket's receive is started, no more an update than there are buffers

    CHECK( packet_io_update( kernel.core, 1000, 0, &batch ) );
    CHECK( kernel.core->channel[1].num_armed == 8 );
    for ( int i = 1; i < 75; i++ )
    {
        CHECK( packet_io_update( kernel.core, 1000, 0, &batch ) );
    }
    CHECK( kernel.core->channel[1].num_armed == 600 && kernel.core->channel[1].num_to_arm == 0 );

    FakeRun run = run_of( std::vector<uint8_t>( 2500, 9 ), 1000 );
    run.socket = 599;
    run.arrived = 1234567890123;
    kernel.game.push_back( run );
    run.payload.clear();
    run.segment_bytes = 0;
    run.socket = 3;
    kernel.game.push_back( run );
    kernel.network.push_back( run_of( packet( 100, 1 ) ) );
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( batch.num_runs == 2 && batch.num_datagrams == 1 );
    CHECK( batch.runs[0].socket == 599 && batch.runs[0].bytes == 2500 && batch.runs[0].segment_bytes == 1000 && batch.runs[0].arrived == 1234567890123 );
    CHECK( batch.runs[1].socket == 3 && batch.runs[1].bytes == 0 );
    CHECK( packet_io_counter( kernel.core, PacketIoChannelName_Game, PacketIoCounter_ReceivedDatagrams ) == 4 );

    // many at once over few buffers: all come, each socket's in order

    for ( int i = 0; i < 40; i++ )
    {
        run.payload.assign( 10, (uint8_t) i );
        run.socket = i % 5;
        kernel.game.push_back( run );
    }
    int next[5] = { 0, 1, 2, 3, 4 };
    int received = 0;
    for ( int i = 0; i < 100 && received < 40; i++ )
    {
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        for ( int j = 0; j < batch.num_runs; j++ )
        {
            CHECK( batch.runs[j].data[0] == next[batch.runs[j].socket] );
            next[batch.runs[j].socket] += 5;
            received++;
        }
    }
    CHECK( received == 40 );
    CHECK( !kernel.overflowed );

    // to the server, by socket

    PacketIoTrain train;
    CHECK( packet_io_begin( kernel.core, PacketIoChannelName_Game, 7, &train ) );
    train.data[0] = 42;
    CHECK( !packet_io_commit( kernel.core, &train, address( 1 ), 60, 60, 0 ) );
    CHECK( packet_io_commit_game( kernel.core, &train, 7, 60, 60, 0 ) );
    CHECK( packet_io_begin( kernel.core, PacketIoChannelName_Game, 7, &train ) );
    CHECK( !packet_io_commit_game( kernel.core, &train, 600, 60, 60, 0 ) );
    CHECK( packet_io_begin( kernel.core, PacketIoChannelName_Game, 7, &train ) );
    CHECK( packet_io_commit_game( kernel.core, &train, 8, 60, 60, 0 ) );
    CHECK( !packet_io_begin( kernel.core, PacketIoChannelName_Game, 7, &train ) );
    CHECK( !packet_io_begin( kernel.core, PacketIoChannelName_Game, PACKET_IO_NO_OWNER, &train ) );

    // a full public socket does not hold up the game's

    kernel.make_room( 0 );
    CHECK( send_train( kernel, 1 ) );
    kernel.sent.clear();
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( kernel.sent.size() == 2 && kernel.sent[0].channel == 1 && kernel.sent[0].file == 8 && kernel.sent[0].bytes[0] == 42 && kernel.sent[0].name_bytes == 0 && kernel.sent[1].file == 9 );
    CHECK( trains_kept( kernel.core, PacketIoChannelName_Game ) );

    // the server is not there: said for that socket, and it receives again

    for ( int i = 0; i < 40; i++ )
    {
        FakeRun refused;
        refused.socket = 5;
        refused.error = ECONNREFUSED;
        kernel.game.push_back( refused );
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        CHECK( batch.num_runs == 1 && batch.runs[0].socket == 5 && batch.runs[0].bytes == -ECONNREFUSED );
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        CHECK( kernel.game_armed[5] != 0 );
    }
    packet_io_stop( kernel.core );
    packet_io_leave( kernel.core );
    CHECK( packet_io_stopped( kernel.core ) );
    CHECK( (uint16_t) ( kernel.core->channel[1].buffer_ring->tail - kernel.game_head ) == 8 );
}

// a whole tick from the server does not stand in front of what a player sent

static void test_players_first()
{
    PacketIoConfig config = small( 8, 2 );
    config.players = 100;
    config.game.ipv4.sin_family = AF_INET;
    config.game_sockets = 100;
    config.game_receive_buffers = 128;
    FakeKernel kernel( config );
    PacketIoBatch batch;
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );

    for ( int i = 0; i < 100; i++ )
    {
        FakeRun run = run_of( std::vector<uint8_t>( 10, (uint8_t) i ) );
        run.socket = i;
        kernel.game.push_back( run );
    }
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( batch.num_runs == PACKET_IO_ENOUGH_RUNS && kernel.core->num_waiting == 100 - PACKET_IO_ENOUGH_RUNS );
    kernel.network.push_back( run_of( packet( 100, 1 ) ) );
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( batch.num_datagrams == 1 && batch.num_runs == PACKET_IO_ENOUGH_RUNS && batch.runs[0].data[0] == PACKET_IO_ENOUGH_RUNS );
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
    CHECK( batch.num_runs == 100 - 3 * PACKET_IO_ENOUGH_RUNS && batch.runs[batch.num_runs - 1].data[0] == 99 );

    // one player's runs stand together, in order, however they came, and are not cut in two by the count

    for ( int i = 0; i < 120; i++ )
    {
        FakeRun run = run_of( std::vector<uint8_t>( 10, (uint8_t) i ) );
        run.socket = i % 40;
        kernel.game.push_back( run );
    }
    int runs = 0;
    for ( int i = 0; i < 4; i++ )
    {
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        CHECK( batch.num_runs % 3 == 0 );
        for ( int j = 0; j < batch.num_runs; j++, runs++ )
        {
            CHECK( batch.runs[j].socket == runs / 3 && batch.runs[j].data[0] == runs / 3 + 40 * ( runs % 3 ) );
        }
    }
    CHECK( runs == 120 );

    // one with more than an update takes keeps its place

    for ( int i = 0; i < 120; i++ )
    {
        FakeRun run = run_of( std::vector<uint8_t>( 10, (uint8_t) i ) );
        run.socket = i < 100 ? 7 : 8;
        kernel.game.push_back( run );
    }
    runs = 0;
    for ( int i = 0; i < 4; i++ )
    {
        CHECK( packet_io_update( kernel.core, 0, 0, &batch ) );
        for ( int j = 0; j < batch.num_runs; j++, runs++ )
        {
            CHECK( batch.runs[j].data[0] == runs );
        }
    }
    CHECK( runs == 120 && kernel.core->num_waiting == 0 && kernel.core->num_ready == 0 );
    packet_io_stop( kernel.core );
    packet_io_leave( kernel.core );
    CHECK( (uint16_t) ( kernel.core->channel[1].buffer_ring->tail - kernel.game_head ) == 128 );
}

static void test_failures()
{
    const PacketIoDatagram * datagrams;

    // a receive that is refused is asked again, and given up after a run of refusals

    FakeKernel kernel( small( 4, 4 ) );
    kernel.fail_receives = ENOMEM;
    for ( int i = 0; i < PACKET_IO_MAX_RECEIVE_ERRORS - 1; i++ )
    {
        CHECK( update( kernel.core, &datagrams ) == 0 );
    }
    kernel.fail_receives = 0;
    kernel.network.push_back( run_of( packet( 100, 1 ) ) );
    CHECK( update( kernel.core, &datagrams ) == 1 );
    kernel.armed = false;
    kernel.complete( kernel.receive_data, -EINVAL, 0 );
    kernel.fail_receives = EINVAL;
    int updates = 0;
    while ( update( kernel.core, &datagrams ) == 0 && updates < 100 )
    {
        updates++;
    }
    CHECK( updates < PACKET_IO_MAX_RECEIVE_ERRORS );
    CHECK( packet_io_failure( kernel.core ) == EINVAL );
    CHECK( update( kernel.core, &datagrams ) == -1 );
    packet_io_leave( kernel.core );
    CHECK( trains_kept( kernel.core ) );

    // the ring itself fails: what is queued is given up, counted

    FakeKernel dead( small( 4, 4 ) );
    CHECK( send_train( dead, 1, 300, 100 ) );
    dead.enter_result = -EBADF;
    CHECK( update( dead.core, &datagrams ) == -1 );
    CHECK( packet_io_failure( dead.core ) == EBADF );
    packet_io_leave( dead.core );
    CHECK( counter( dead, PacketIoCounter_SendDropAbandoned ) == 3 );
    CHECK( packet_io_send_room( dead.core, PacketIoChannelName_Public, 0 ) == 4 );
    CHECK( trains_kept( dead.core ) );
}

static void test_stop()
{
    const PacketIoDatagram * datagrams;

    // stop sends what is queued and receives no more

    FakeKernel kernel( small( 4, 4 ) );
    update( kernel.core, &datagrams );
    CHECK( send_train( kernel, 1 ) );
    CHECK( send_train( kernel, 2 ) );
    packet_io_stop( kernel.core );
    packet_io_stop( kernel.core );
    CHECK( !packet_io_stopped( kernel.core ) );
    update( kernel.core, &datagrams );
    CHECK( packet_io_stopped( kernel.core ) );
    CHECK( kernel.sent.size() == 2 );
    update( kernel.core, &datagrams );
    CHECK( !kernel.armed );
    packet_io_leave( kernel.core );

    // leave with a full socket, a train open and a batch up

    FakeKernel full( small( 4, 4 ) );
    full.network.push_back( run_of( packet( 100, 1 ) ) );
    full.make_room( 0 );
    CHECK( send_train( full, 1, 200, 100 ) );
    CHECK( send_train( full, 2, 100, 100 ) );
    CHECK( update( full.core, &datagrams ) == 1 );
    PacketIoTrain train;
    CHECK( begin( full.core, &train ) );
    packet_io_stop( full.core );
    CHECK( !packet_io_stopped( full.core ) );
    packet_io_leave( full.core );
    CHECK( packet_io_stopped( full.core ) );
    CHECK( !full.armed && !full.polling );
    CHECK( counter( full, PacketIoCounter_SendDropAbandoned ) == 3 );
    CHECK( packet_io_send_room( full.core, PacketIoChannelName_Public, 0 ) == 4 );
    CHECK( trains_kept( full.core ) );
    CHECK( (uint16_t) ( full.core->channel[0].buffer_ring->tail - full.buffer_head ) == 4 );
}

// the classic BPF the kernel runs, run here

static uint32_t run_program( const struct sock_filter * program, const uint8_t * data, uint32_t bytes )
{
    uint32_t a = 0, x = 0, memory = 0;
    for ( int pc = 0; pc < PACKET_STEER_PROGRAM_LENGTH; pc++ )
    {
        const struct sock_filter & op = program[pc];
        switch ( op.code )
        {
            case BPF_LD | BPF_W | BPF_LEN: a = bytes; break;
            case BPF_LD | BPF_B | BPF_ABS:
                if ( op.k >= bytes )
                {
                    return 0;
                }
                a = data[op.k];
                break;
            case BPF_LD | BPF_H | BPF_ABS:
                if ( op.k + 1 >= bytes )
                {
                    return 0;
                }
                a = ( (uint32_t) data[op.k] << 8 ) | data[op.k + 1];
                break;
            case BPF_LD | BPF_B | BPF_IND:
                if ( x + op.k >= bytes )
                {
                    return 0;
                }
                a = data[x + op.k];
                break;
            case BPF_LD | BPF_H | BPF_IND:
                if ( x + op.k + 1 >= bytes )
                {
                    return 0;
                }
                a = ( (uint32_t) data[x + op.k] << 8 ) | data[x + op.k + 1];
                break;
            case BPF_LDX | BPF_W | BPF_IMM:  x = op.k; break;
            case BPF_LDX | BPF_W | BPF_MEM:  x = memory; break;
            case BPF_ST:                     memory = a; break;
            case BPF_ALU | BPF_MUL | BPF_K:  a *= op.k; break;
            case BPF_ALU | BPF_ADD | BPF_X:  a += x; break;
            case BPF_JMP | BPF_JA:           pc += (int) op.k; break;
            case BPF_JMP | BPF_JGE | BPF_K:  pc += a >= op.k ? op.jt : op.jf; break;
            case BPF_JMP | BPF_JSET | BPF_K: pc += ( a & op.k ) ? op.jt : op.jf; break;
            case BPF_ALU | BPF_MOD | BPF_K:  a %= op.k; break;
            case BPF_RET | BPF_A:            return a;
            case BPF_RET | BPF_K:            return op.k;
            default:                         CHECK( !"an instruction the test does not know" ); return 0;
        }
    }
    CHECK( !"the program ran off its end" );
    return 0;
}

static void test_steering()
{
    uint64_t random = 1;
    const auto next = [&random]()
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t) ( random >> 33 ); };

    for ( const int cores : { 1, 2, 3, 7, 8, 48, 64, 256 } )
    {
        for ( const int sockets : { 1, 3, 4, 16 } )
        {
            struct sock_filter program[PACKET_STEER_PROGRAM_LENGTH];
            packet_steer_program( program, cores, sockets );

            for ( int core = 0; core < cores; core++ )
            {
                for ( const uint16_t pick : { 0, 1, 254, 255, 256, 65535 } )
                {
                    uint8_t initial[32] = { 0xC3, 0, 0, 0, 1, 8 };
                    packet_steer_connection_id( initial + 6, core, cores, pick );
                    CHECK( packet_steer( initial, 32, cores ) == core );
                    initial[8] = (uint8_t) next();
                    CHECK( run_program( program, initial, 32 ) == (uint32_t) ( core * sockets + initial[8] % sockets ) );
                    uint8_t data[32] = { 0x41 };
                    packet_steer_connection_id( data + 1, core, cores, pick );
                    CHECK( packet_steer( data, 32, cores ) == core );
                    data[3] = (uint8_t) next();
                    CHECK( run_program( program, data, 32 ) == (uint32_t) ( core * sockets + data[3] % sockets ) );
                }
            }

        // any bytes of any length: the kernel's answer and ours are the same

            for ( int i = 0; i < 20000; i++ )
            {
                uint8_t data[24];
                for ( uint8_t & byte : data )
                {
                    byte = (uint8_t) next();
                }
                if ( next() & 1 )
                {
                    data[5] &= 7;
                }
                const int bytes = (int) ( next() % 25 );
                const int ours = packet_steer( data, bytes, cores );
                const uint32_t kernels = run_program( program, data, (uint32_t) bytes );
                CHECK( ours == PACKET_STEER_NONE ? kernels == 0xFFFFFFFFu : (int) kernels / sockets == ours );
            }
        }
    }
}

// random work: nothing is lost, repeated or reordered, and every train and buffer is kept

static void test_random()
{
    uint64_t random = 99;
    const auto next = [&random]( uint32_t below )
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t) ( random >> 33 ) % below; };

    for ( const int trains : { 1, 3, 4, 7 } )
    {
        FakeKernel kernel( small( 4, trains ), 0, 1, 700 );
        const PacketIoDatagram * datagrams = nullptr;
        uint8_t next_sent = 0, next_arrival = 0, next_received = 0;
        size_t checked = 0;
        uint8_t expected = 0;
        int batch = 0;
        uint8_t batch_first = 0;

        for ( int step = 0; step < 50000; step++ )
        {
            const uint32_t what = next( 10 );
            if ( what < 4 )
            {
                if ( send_train( kernel, next_sent, 1 + (int) next( 400 ), 200 ) )
                {
                    next_sent++;
                }
            }
            else if ( what < 6 )
            {
                kernel.network.push_back( run_of( packet( 60, next_arrival++ ) ) );
            }
            else if ( what < 7 )
            {
                kernel.make_room( (int) next( 4 ) );
                kernel.receive_some( (int) next( 3 ) );
            }
            else
            {
                for ( int i = 0; i < batch; i++ )
                {
                    CHECK( datagrams[i].data[59] == (uint8_t) ( batch_first + i ) );
                }
                batch = update( kernel.core, &datagrams );
                CHECK( batch >= 0 );
                batch_first = next_received;
                next_received = (uint8_t) ( next_received + batch );
            }
            if ( failures )
            {
                return;
            }
            CHECK( trains_kept( kernel.core ) );
        }

        kernel.make_room( 1 << 30 );
        for ( int i = 0; i < 100000 && ( !kernel.network.empty() || kernel.core->channel[0].sent != kernel.core->channel[0].tail ); i++ )
        {
            const int n = update( kernel.core, &datagrams );
            next_received = (uint8_t) ( next_received + n );
        }
        next_received = (uint8_t) ( next_received + update( kernel.core, &datagrams ) );
        next_received = (uint8_t) ( next_received + update( kernel.core, &datagrams ) );
        CHECK( next_received == next_arrival );

        for ( ; checked < kernel.sent.size(); checked++ )
        {
            CHECK( kernel.sent[checked].bytes[0] == expected++ );
        }
        CHECK( expected == next_sent );
        CHECK( counter( kernel, PacketIoCounter_SentTrains ) == kernel.sent.size() );
        CHECK( !kernel.overflowed );
    }
}

int main()
{
    test_steering();
    test_receive();
    test_public_sockets();
    test_receive_refusals();
    test_receive_overload();
    test_batch_limit();
    test_send();
    test_send_refusals();
    test_socket_full();
    test_submission_limits();
    test_batch_between_answers();
    test_shares();
    test_old();
    test_game_sockets();
    test_players_first();
    test_failures();
    test_stop();
    test_random();
    if ( failures )
    {
        printf( "packet_io_test: %d FAILED\n", failures );
        return 1;
    }
    printf( "packet_io_test: passed\n" );
    return 0;
}
