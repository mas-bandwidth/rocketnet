/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// One core of the gateway, its sessions and its relay, between the stand-ins for the kernel and for QUIC.
// No socket, no system call, and a clock that moves when the test says.

#include "fake_kernel.h"
#include "plain_quic.h"

#include <algorithm>
#include <arpa/inet.h>
#include <stdio.h>
#include <string>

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

static const int64_t Second = 1000000000;
static const int64_t Millisecond = 1000000;

static GatewayTime now_is;

static void sleep_for( int64_t nanoseconds )
{
    now_is.steady += nanoseconds;
    now_is.wall += nanoseconds;
}

static PacketIoConfig io_config( const GatewayConfig & config )
{
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 64;
    io.players = config.players;
    io.player_tick_bytes = 6000;
    io.train_bytes = 6000;
    io.player_tick_trains = 1;
    io.spare_trains = 64;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 64;
    io.player_inputs = 4;
    io.server_bundle_port = config.bundles ? 47999 : 0;
    return io;
}

struct GatewayCoreTest
{
    GatewayConfig config;
    FakeKernel kernel;
    Admission admission;
    GatewayCore core;
    PlainQuic quic;
    int next_grant = 1;

    explicit GatewayCoreTest( const GatewayConfig & with )
        : config( with ), kernel( io_config( with ) ), admission( 1000, "192.0.2.1:40000" ), core( with, kernel.core, &admission, []()
                                                                                                   { return now_is; } ),
          quic( &core, kernel.core, 0, 1, 2000 )
    {
        core.SetQuic( &quic );
        update();
    }

    void update( int times = 1 )
    {
        for ( int i = 0; i < times; i++ )
        {
            CHECK( core.Update( 0 ) );
            check();
        }
    }

    uint64_t count( GatewayCounter counter ) const { return core.Counter( counter ); }

    // nothing is lost or held twice

    void check()
    {
        std::vector<int> slots( (size_t) core.m_numSlots ), seats( (size_t) config.players ), sockets( (size_t) config.sockets );
        int hellos = 0, playing = 0;
        for ( int i = 0; i < core.m_numFreeSlots; i++ )
        {
            slots[(size_t) core.m_freeSlots[i]]++;
        }
        for ( int i = 0; i < core.m_numFreeSeats; i++ )
        {
            seats[(size_t) core.m_freeSeats[i]]++;
        }
        for ( int i = 0; i < core.m_numResting; i++ )
        {
            sockets[(size_t) core.m_resting[( core.m_firstResting + i ) % config.sockets].socket]++;
        }
        for ( int i = 0; i < core.m_numSlots; i++ )
        {
            const GatewayCore::Session & s = core.m_sessions[i];
            if ( s.state == SessionState::Free )
            {
                continue;
            }
            slots[(size_t) i]++;
            hellos += s.state == SessionState::Hello;
            if ( s.state != SessionState::Playing )
            {
                continue;
            }
            playing++;
            seats[(size_t) s.seat]++;
            sockets[(size_t) s.socket]++;
            CHECK( core.m_socketSlot[s.socket] == i );
        }
        const auto once = []( const std::vector<int> & counts )
        { return std::all_of( counts.begin(), counts.end(), []( int n )
                              { return n == 1; } ); };
        CHECK( once( slots ) && once( seats ) && once( sockets ) );
        CHECK( hellos == core.m_hellos && playing == core.m_playing && playing == admission.Players() );
    }

    TransportHandle grant()
    {
        GrantHandles handles;
        const uint64_t n = (uint64_t) next_grant++ * 4;
        handles.wt = { 0, n };
        handles.multi = { 0, n + 1 };
        handles.single = { 0, n + 2 };
        handles.http = { 0, n + 3 };
        CHECK( admission.Install( handles, 64, now_is.wall, now_is.wall + 30 * Second ) == 204 );
        return handles.wt;
    }

    static std::string query( const TransportHandle & handle )
    {
        char text[64];
        snprintf( text, sizeof( text ), "group=%016llx%016llx", (unsigned long long) handle.high, (unsigned long long) handle.low );
        return text;
    }

    void from_client( uint16_t port, const std::vector<uint8_t> & bytes, int segment_bytes = 0 )
    {
        FakeRun run;
        run.payload = bytes;
        run.segment_bytes = segment_bytes;
        run.port = port;
        run.arrived = now_is.wall;
        kernel.network.push_back( run );
    }

    void connect( uint16_t port, const std::string & query )
    {
        std::vector<uint8_t> packet = { 0xC0, 0, 0, 0, 1, 8, 1, 2, 3, 4, 5, 6, 7, 8 };
        packet.insert( packet.end(), query.begin(), query.end() );
        from_client( port, packet );
    }

    // the answer to a connect: the status and the id

    int answer( uint16_t port, std::vector<uint8_t> * id )
    {
        for ( size_t i = kernel.sent.size(); i-- > 0; )
        {
            const FakeSend & sent = kernel.sent[i];
            if ( sent.channel == 0 && sent.to.ipv4.sin_port == htons( port ) && sent.bytes[0] == 0xC0 )
            {
                id->assign( sent.bytes.begin() + 6, sent.bytes.begin() + 14 );
                return sent.bytes[14] | sent.bytes[15] << 8;
            }
        }
        return -1;
    }

    int join( uint16_t port, std::vector<uint8_t> * id )
    {
        connect( port, query( grant() ) );
        update( 2 );
        return answer( port, id );
    }

    void input( uint16_t port, const std::vector<uint8_t> & id, int bytes, uint8_t fill )
    {
        std::vector<uint8_t> packet( (size_t) ( PLAIN_SHORT_BYTES + bytes ), fill );
        packet[0] = 0x40;
        std::copy( id.begin(), id.end(), packet.begin() + 1 );
        from_client( port, packet );
    }

    // each packet's first byte is its type: a payload, unless a test says what the game sends to a stranger

    void from_game( int socket, int bytes, int segment_bytes, uint8_t fill, int64_t age = 0, uint8_t type = 5 )
    {
        FakeRun run;
        run.payload.assign( (size_t) bytes, fill );
        for ( int at = 0; at < bytes; at += segment_bytes ? segment_bytes : bytes )
        {
            run.payload[(size_t) at] = type;
        }
        run.segment_bytes = segment_bytes;
        run.socket = socket;
        run.arrived = now_is.wall - age;
        kernel.game.push_back( run );
    }

    int socket_of( int slot ) const { return core.m_sessions[slot].socket; }

    // the game takes everybody who is here

    void all_in_the_game()
    {
        for ( int socket : sockets_in_use() )
        {
            from_game( socket, 500, 0, 1 );
            update();
        }
    }

    std::vector<uint64_t> playing() const
    {
        std::vector<uint64_t> sessions;
        for ( int i = 0; i < core.m_numSlots; i++ )
        {
            if ( core.m_sessions[i].state == SessionState::Playing )
            {
                sessions.push_back( (uint64_t) core.m_sessions[i].generation << 32 | (uint32_t) i );
            }
        }
        return sessions;
    }

    std::vector<int> sockets_in_use() const
    {
        std::vector<int> sockets;
        for ( int i = 0; i < core.m_numSlots; i++ )
        {
            if ( core.m_sessions[i].state == SessionState::Playing )
            {
                sockets.push_back( core.m_sessions[i].socket );
            }
        }
        return sockets;
    }

    std::vector<FakeSend> take( int channel, bool answers = false )
    {
        std::vector<FakeSend> out;
        for ( const FakeSend & sent : kernel.sent )
        {
            if ( sent.channel == channel && ( answers || sent.bytes[0] != 0xC0 ) )
            {
                out.push_back( sent );
            }
        }
        kernel.sent.clear();
        return out;
    }
};

static GatewayConfig small( int players, int sockets )
{
    GatewayConfig config;
    config.players = players;
    config.sockets = sockets;
    config.hellos = 8;
    config.first_answer = 16 * Second;
    return config;
}

static void test_play()
{
    GatewayCoreTest t( small( 4, 6 ) );
    std::vector<uint8_t> a, b;
    CHECK( t.join( 1001, &a ) == 200 );
    CHECK( t.join( 1002, &b ) == 200 );
    CHECK( t.count( GatewayCounter::Playing ) == 2 );
    t.take( 0 );

    // a tick is one run, and leaves as one train in the same update

    t.from_game( t.socket_of( 0 ), 3500, 1000, 7 );
    t.update();
    CHECK( t.kernel.core->channel[0].tail - t.kernel.core->channel[0].sent == 1 );
    t.update();
    std::vector<FakeSend> down = t.take( 0 );
    CHECK( down.size() == 1 );
    CHECK( down[0].bytes.size() == 3500 + 4 * 27 && down[0].segment_bytes == 1027 );
    CHECK( down[0].to.ipv4.sin_port == htons( 1001 ) );
    CHECK( down[0].bytes[12] == 7 && down[0].bytes[1027] == 0x40 && down[0].bytes[1027 + 12] == 7 );
    CHECK( t.count( GatewayCounter::DownDatagrams ) == 4 && t.count( GatewayCounter::DownBytes ) == 3500 );

    // one larger than a train takes the next

    t.from_game( t.socket_of( 1 ), 9000, 1000, 8 );
    t.update( 2 );
    down = t.take( 0 );
    CHECK( down.size() == 2 );
    CHECK( down[0].bytes.size() == 5 * 1027 && down[1].bytes.size() == 4 * 1027 );

    // A tick of several runs leaves in as few trains as its sizes allow, with another player's between them

    t.from_game( t.socket_of( 0 ), 2000, 1000, 1 );
    t.from_game( t.socket_of( 1 ), 500, 0, 9 );
    t.from_game( t.socket_of( 0 ), 1000, 0, 2 );
    t.from_game( t.socket_of( 0 ), 400, 0, 3 );
    t.update( 2 );
    down = t.take( 0 );
    CHECK( down.size() == 2 );
    CHECK( down[0].bytes.size() == 3 * 1027 + 427 && down[0].segment_bytes == 1027 && down[0].bytes[2 * 1027 + 12] == 2 && down[0].bytes[3 * 1027 + 12] == 3 );
    CHECK( down[1].bytes.size() == 527 );

    // inputs go to the player's own socket. Those of one size that came together go together

    t.input( 1001, a, 60, 1 );
    t.input( 1002, b, 60, 2 );
    t.input( 1002, b, 60, 3 );
    t.input( 1002, b, 20, 4 );
    t.input( 1002, b, 60, 5 );
    t.update( 2 );
    const std::vector<FakeSend> up = t.take( 1 );
    CHECK( up.size() == 3 );
    CHECK( up[0].file == 1 + t.socket_of( 0 ) && up[0].bytes.size() == 60 && up[0].bytes[0] == 1 );
    CHECK( up[1].file == 1 + t.socket_of( 1 ) && up[1].bytes.size() == 140 && up[1].segment_bytes == 60 && up[1].bytes[60] == 3 && up[1].bytes[120] == 4 );
    CHECK( up[2].bytes.size() == 60 && up[2].bytes[0] == 5 );
    CHECK( t.count( GatewayCounter::UpDatagrams ) == 5 );

    // a player whose address changes keeps playing

    t.input( 2002, b, 60, 6 );
    t.from_game( t.socket_of( 1 ), 100, 0, 9 );
    t.update( 2 );
    CHECK( t.take( 0 )[0].to.ipv4.sin_port == htons( 2002 ) );

    // goodbye

    t.input( 1001, a, 0, 0 );
    t.update();
    CHECK( t.count( GatewayCounter::EndedByPlayer ) == 1 && t.count( GatewayCounter::Playing ) == 1 );
    t.input( 1001, a, 60, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::UpDatagrams ) == 6 );
}

// packets of several players in one datagram, both ways (server_bundle.h)

static void add_record( std::vector<uint8_t> * bundle, int player, int bytes, uint8_t fill )
{
    const size_t at = bundle->size();
    bundle->resize( at + SERVER_BUNDLE_RECORD_BYTES + (size_t) bytes, fill );
    server_bundle_write_record( bundle->data() + at, player, bytes );
}

static FakeRun hello_run( const GatewayConfig & config, int version, uint32_t run, uint32_t heard )
{
    ServerBundleHello hello;
    hello.version = version;
    hello.run = run;
    hello.heard = heard;
    FakeRun out;
    out.socket = config.sockets;
    out.payload.resize( SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES );
    server_bundle_write_hello( out.payload.data(), hello );
    return out;
}

// What the core says to the server and hears from it. Inputs go in bundles only while the server is confirmed, whatever comes

static void test_bundle_hello()
{
    GatewayConfig config = small( 4, 12 );
    config.bundles = 77;
    GatewayCoreTest t( config );
    std::vector<uint8_t> a;
    CHECK( t.join( 1001, &a ) == 200 );
    t.take( 1 );

    const auto passes = [&]( int64_t time )             // and the hellos of it
    {
        std::vector<ServerBundleHello> said;
        for ( int64_t end = now_is.steady + time; now_is.steady < end; )
        {
            sleep_for( 10 * Millisecond );
            t.input( 1001, a, 60, 1 );
            t.update( 2 );
            for ( const FakeSend & one : t.take( 1 ) )
            {
                ServerBundleHello hello;
                if ( server_bundle_read_hello( one.bytes.data(), (int) one.bytes.size(), &hello ) )
                {
                    CHECK( one.file == 1 + config.sockets );
                    said.push_back( hello );
                }
            }
        }
        return said;
    };
    const auto bundled = [&]()                          // how an input goes
    {
        t.update( 2 );
        t.take( 1 );
        sleep_for( Millisecond );
        t.input( 1001, a, 60, 1 );
        t.update( 2 );
        int plain = 0, bundles = 0;
        for ( const FakeSend & one : t.take( 1 ) )
        {
            ServerBundleHello hello;
            if ( server_bundle_read_hello( one.bytes.data(), (int) one.bytes.size(), &hello ) )
            {
                continue;
            }
            ( one.file <= config.sockets ? plain : bundles )++;
            CHECK( one.bytes.size() == ( one.file <= config.sockets ? 60u : 64u ) );
        }
        CHECK( plain + bundles == 1 );
        return bundles == 1;
    };
    const auto hears = [&]( int version, uint32_t run, uint32_t heard )
    {
        t.kernel.game.push_back( hello_run( config, version, run, heard ) );
        t.update( 2 );
    };

    // a server without bundles, or none: it is asked four times a second, and plain packets go

    std::vector<ServerBundleHello> said = passes( 2 * Second );
    CHECK( said.size() == 8 && said[0].run == 77 && said[0].heard == 0 && said[0].version == SERVER_BUNDLE_VERSION && !bundled() );

    // it answers somebody else, or of another version: heard, but not confirmed

    hears( SERVER_BUNDLE_VERSION, 5, 76 );
    CHECK( !bundled() );
    hears( SERVER_BUNDLE_VERSION + 1, 5, 77 );
    CHECK( !bundled() );
    said = passes( Second );
    CHECK( said.size() == 4 && said[0].heard == 5 );

    // confirmed: bundles, and one question a second. Three seconds without an answer: plain packets

    hears( SERVER_BUNDLE_VERSION, 5, 77 );
    CHECK( bundled() );
    CHECK( passes( 2900 * Millisecond ).size() == 2 && bundled() );
    CHECK( passes( 200 * Millisecond ).size() == 1 && !bundled() && t.count( GatewayCounter::BundleLost ) == 1 );
    CHECK( passes( Second ).size() == 4 );

    // each thing that ends it: another version, an answer that is not ours, nobody at the port. Its first word ends that

    hears( SERVER_BUNDLE_VERSION, 5, 77 );
    CHECK( bundled() );
    hears( SERVER_BUNDLE_VERSION + 1, 5, 77 );
    CHECK( !bundled() );
    hears( SERVER_BUNDLE_VERSION, 6, 77 );
    CHECK( bundled() );
    hears( SERVER_BUNDLE_VERSION, 6, 0 );
    CHECK( !bundled() );
    hears( SERVER_BUNDLE_VERSION, 6, 77 );
    CHECK( bundled() );
    FakeRun refused;
    refused.socket = config.sockets;
    refused.error = ECONNREFUSED;
    t.kernel.game.push_back( refused );
    t.update( 2 );
    CHECK( !bundled() && t.count( GatewayCounter::BundleLost ) == 4 && t.count( GatewayCounter::BundleConfirmed ) == 4 );

    // nobody was dropped for any of it. What the server sends in bundles is read all the while

    CHECK( t.count( GatewayCounter::Playing ) == 1 );
    t.take( 0 );
    FakeRun run;
    run.socket = config.sockets + 3;
    add_record( &run.payload, t.socket_of( 0 ), 100, 6 );
    t.kernel.game.push_back( run );
    t.update( 2 );
    CHECK( t.take( 0 ).size() == 1 );
}

static void test_bundles()
{
    GatewayConfig config = small( 4, 12 );
    config.bundles = 77;
    config.player_inputs = 4;
    GatewayCoreTest t( config );
    std::vector<uint8_t> a, b;
    CHECK( t.join( 1001, &a ) == 200 && t.join( 1002, &b ) == 200 );
    t.take( 0 );

    t.kernel.game.push_back( hello_run( config, SERVER_BUNDLE_VERSION, 5, 77 ) );
    t.update( 2 );
    t.take( 1 );

    // down: each player's own, largest first, in trains of what is alike

    FakeRun run;
    run.socket = config.sockets + 5;
    add_record( &run.payload, t.socket_of( 0 ), 1000, 1 );
    add_record( &run.payload, t.socket_of( 0 ), 50, 2 );
    add_record( &run.payload, t.socket_of( 0 ), 990, 3 );
    add_record( &run.payload, 11, 100, 9 );                             // nobody's
    add_record( &run.payload, t.socket_of( 1 ), 200, 4 );
    add_record( &run.payload, 60000, 100, 9 );                          // no such socket
    add_record( &run.payload, t.socket_of( 1 ), 1453, 9 );              // too large for a player
    add_record( &run.payload, t.socket_of( 1 ), 210, 5 );
    t.kernel.game.push_back( run );
    t.update( 2 );
    const std::vector<FakeSend> down = t.take( 0 );
    CHECK( down.size() == 3 );
    CHECK( down[0].to.ipv4.sin_port == htons( 1001 ) && down[0].segment_bytes == 1027 && down[0].bytes.size() == 2 * 1027 + 77 );
    CHECK( down[0].bytes[11] == 1 && down[0].bytes[1027 + 11] == 3 && down[0].bytes[2 * 1027 + 11] == 2 );
    CHECK( down[1].to.ipv4.sin_port == htons( 1002 ) && down[1].bytes[11] == 4 && down[2].bytes[11] == 5 );
    CHECK( t.count( GatewayCounter::DownDatagrams ) == 5 && t.count( GatewayCounter::DownDropNotPlaying ) == 2 && t.count( GatewayCounter::DownDropBundle ) == 1 );

    // cut short: what is whole goes

    run.payload.clear();
    add_record( &run.payload, t.socket_of( 0 ), 100, 6 );
    add_record( &run.payload, t.socket_of( 0 ), 100, 7 );
    run.payload.resize( run.payload.size() - 1 );
    t.kernel.game.push_back( run );
    t.update( 2 );
    CHECK( t.take( 0 ).size() == 1 && t.count( GatewayCounter::DownDropBundle ) == 2 );

    // too old: every packet in it is counted

    run.payload.clear();
    for ( int i = 0; i < 7; i++ )
    {
        add_record( &run.payload, t.socket_of( 0 ), 100, 8 );
    }
    run.arrived = now_is.wall - 101 * Millisecond;
    t.kernel.game.push_back( run );
    t.update( 2 );
    CHECK( t.take( 0 ).empty() && t.count( GatewayCounter::DownDropOld ) == 7 );

    // up: all of one update, in one send. A player has four

    for ( uint8_t i = 0; i < 6; i++ )
    {
        t.input( 1001, a, 60 + i, i );
    }
    t.input( 1002, b, 70, 100 );
    t.update( 2 );
    const std::vector<FakeSend> up = t.take( 1 );
    CHECK( up.size() == 1 && up[0].file == 1 + config.sockets && up[0].segment_bytes == 0 );
    int at = 0, player, bytes, records = 0;
    const uint8_t * packet;
    while ( server_bundle_read( up[0].bytes.data(), (int) up[0].bytes.size(), &at, &player, &packet, &bytes ) )
    {
        CHECK( records < 4 ? player == t.socket_of( 0 ) && bytes == 60 + records && packet[0] == records : player == t.socket_of( 1 ) && bytes == 70 && packet[0] == 100 );
        records++;
    }
    CHECK( records == 5 && at == (int) up[0].bytes.size() && t.count( GatewayCounter::UpDropShare ) == 2 );
    t.input( 1001, a, 60, 1 );
    t.update( 2 );
    CHECK( t.take( 1 )[0].file == 2 + config.sockets );

    // no game server: everybody's inputs go plain, and each player's own socket hears it. A connection that is not
    // playing stays

    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    const uint64_t hello = t.core.Hello( 77, from );
    CHECK( hello != GATEWAY_NO_SESSION );
    run.payload.clear();
    run.arrived = 0;
    run.error = ECONNREFUSED;
    t.kernel.game.push_back( run );
    t.update( 2 );
    CHECK( t.count( GatewayCounter::Playing ) == 2 );
    t.take( 1 );
    t.input( 1001, a, 60, 1 );
    t.input( 1002, b, 60, 1 );
    t.update( 2 );
    for ( const FakeSend & one : t.take( 1 ) )
    {
        FakeRun refused;
        refused.socket = one.file - 1;
        refused.error = ECONNREFUSED;
        if ( refused.socket < config.sockets )
        {
            t.kernel.game.push_back( refused );
        }
    }
    t.update( 2 );
    CHECK( t.count( GatewayCounter::EndedGame ) == 2 && t.count( GatewayCounter::Playing ) == 0 && t.count( GatewayCounter::Hello ) == 1 );
    t.core.Gone( hello );

    int core, number;
    CHECK( server_bundle_player( server_bundle_player_address( 63, 16383 ), &core, &number ) && core == 63 && number == 16383 );
    CHECK( !server_bundle_player( server_bundle_socket_address( 3, 63 ), &core, &number ) && !server_bundle_player( 0x7F000001, &core, &number ) );
    CHECK( server_bundle_from_gateway( server_bundle_socket_address( 3, 63 ), &core ) && core == 3 && !server_bundle_from_gateway( server_bundle_player_address( 3, 7 ), &core ) );
}

// a few datagrams each millisecond for everybody, the first at once

static void test_spread()
{
    GatewayConfig config = small( 3, 9 );
    config.bundles = 77;
    config.spread = 4;
    GatewayCoreTest t( config );
    std::vector<uint8_t> a, b;
    CHECK( t.join( 1001, &a ) == 200 && t.join( 1002, &b ) == 200 );
    t.take( 0 );
    const auto packets = [&]( uint16_t port )           // that left now
    {
        int count = 0;
        for ( const FakeSend & one : t.kernel.sent )
        {
            if ( one.channel == 0 && one.to.ipv4.sin_port == htons( port ) )
            {
                count += one.segment_bytes ? (int) ( ( one.bytes.size() + (size_t) one.segment_bytes - 1 ) / (size_t) one.segment_bytes ) : 1;
            }
        }
        return count;
    };
    FakeRun run;
    run.socket = config.sockets + 1;
    const auto from_game = [&]( int for_a, int for_b )
    {
        run.payload.clear();
        for ( int i = 0; i < for_a; i++ )
        {
            add_record( &run.payload, t.socket_of( 0 ), 1000, (uint8_t) i );
        }
        for ( int i = 0; i < for_b; i++ )
        {
            add_record( &run.payload, t.socket_of( 1 ), 1000, (uint8_t) i );
        }
        run.arrived = now_is.wall;
        t.kernel.game.push_back( run );
        t.update( 2 );
    };

    // eleven and two: four now, four and three in the next two milliseconds. The two do not wait

    from_game( 11, 2 );
    CHECK( packets( 1001 ) == 4 && packets( 1002 ) == 2 );
    for ( const int expected : { 4, 3, 0 } )
    {
        t.kernel.sent.clear();
        sleep_for( Millisecond / 2 );
        t.update( 2 );
        CHECK( packets( 1001 ) == 0 );
        sleep_for( Millisecond / 2 );
        t.update( 2 );
        CHECK( packets( 1001 ) == expected && packets( 1002 ) == 0 );
    }

    // what comes while some wait goes behind them. A late core goes round as often as it missed, players in turn

    t.kernel.sent.clear();
    from_game( 8, 8 );
    from_game( 4, 0 );
    CHECK( packets( 1001 ) == 4 && packets( 1002 ) == 4 );
    t.kernel.sent.clear();
    sleep_for( 5 * Millisecond );
    t.update( 2 );
    CHECK( packets( 1001 ) == 8 && packets( 1002 ) == 4 && t.count( GatewayCounter::DownDatagrams ) == 11 + 2 + 8 + 8 + 4 );

    // a line has an end, and an age

    from_game( 60, 0 );
    from_game( 60, 0 );
    from_game( 60, 0 );
    CHECK( t.count( GatewayCounter::DownDropLine ) == 180 - 4 - GATEWAY_LINE );
    sleep_for( 101 * Millisecond );
    t.update( 2 );
    CHECK( t.count( GatewayCounter::DownDropOld ) == GATEWAY_LINE );

    // who leaves takes his line along: the next with his seat gets nothing of it

    from_game( 60, 0 );
    t.input( 1001, a, 0, 0 );
    t.update( 2 );
    t.kernel.sent.clear();
    CHECK( t.join( 1003, &a ) == 200 );
    sleep_for( 20 * Millisecond );
    t.update( 2 );
    int to_new = 0;
    for ( const FakeSend & one : t.kernel.sent )
    {
        to_new += one.channel == 0 && one.to.ipv4.sin_port == htons( 1003 ) && one.bytes.size() > 900;
    }
    CHECK( to_new == 0 );
}

static void test_refusals()
{
    GatewayConfig config = small( 2, 3 );
    config.hellos_per_address = 3;
    GatewayCoreTest t( config );
    std::vector<uint8_t> id;

    t.connect( 1, "group=00000000000000000000000000000009" );
    t.connect( 2, "group=" );
    t.connect( 3, "" );
    t.update( 2 );
    CHECK( t.answer( 1, &id ) == 403 && t.answer( 2, &id ) == 403 && t.answer( 3, &id ) == 403 );

    // a grant is good once

    const std::string query = GatewayCoreTest::query( t.grant() );
    t.connect( 4, query );
    t.connect( 5, query );
    t.update( 2 );
    CHECK( t.answer( 4, &id ) == 200 && t.answer( 5, &id ) == 403 );

    // and not after its deadline

    const std::string late = GatewayCoreTest::query( t.grant() );
    sleep_for( 10 * Second );
    t.kernel.sent.clear();
    t.input( 4, std::vector<uint8_t>( t.quic.closes, t.quic.closes ), 0, 0 );
    sleep_for( 21 * Second );
    t.connect( 6, late );
    t.update( 2 );
    CHECK( t.answer( 6, &id ) == 403 );
    CHECK( t.count( GatewayCounter::EndedIdle ) == 1 && t.quic.closes[0] == 1 );

    // two seats

    CHECK( t.join( 7, &id ) == 200 && t.join( 8, &id ) == 200 && t.join( 9, &id ) == 0 );
    CHECK( t.count( GatewayCounter::JoinRefusedFull ) == 0 );

    // connections that never ask to join: some for each address, and for a time

    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    from.ipv4.sin_addr.s_addr = htonl( 0x01010101 );
    const uint64_t first = t.core.Hello( 100, from );
    CHECK( first != GATEWAY_NO_SESSION && t.core.Hello( 101, from ) != GATEWAY_NO_SESSION && t.core.Hello( 102, from ) != GATEWAY_NO_SESSION );
    CHECK( t.core.Hello( 103, from ) == GATEWAY_NO_SESSION && t.count( GatewayCounter::HelloRefusedAddress ) == 1 );
    PacketIoAddress mapped = {};
    mapped.ipv6.sin6_family = AF_INET6;
    CHECK( inet_pton( AF_INET6, "::ffff:1.1.1.1", &mapped.ipv6.sin6_addr ) == 1 );
    CHECK( t.core.Hello( 103, mapped ) == GATEWAY_NO_SESSION );
    for ( int i = 0; i < 5; i++ )
    {
        PacketIoAddress one = {};
        one.ipv6.sin6_family = AF_INET6;
        inet_pton( AF_INET6, "2001:db8::1", &one.ipv6.sin6_addr );
        one.ipv6.sin6_addr.s6_addr[7] = (uint8_t) ( i < 2 ? 0 : i );             // two from one network, then one from each
        one.ipv6.sin6_addr.s6_addr[15] = (uint8_t) i;
        CHECK( t.core.Hello( 104 + i, one ) != GATEWAY_NO_SESSION );
    }
    CHECK( t.core.Crowded() && t.core.Welcome() == 0 );
    from.ipv4.sin_addr.s_addr = htonl( 0x02020202 );
    CHECK( t.core.Hello( 110, from ) == GATEWAY_NO_SESSION && t.count( GatewayCounter::HelloRefusedFull ) == 1 );
    CHECK( t.core.Seat( first ) == PACKET_IO_NO_OWNER );
    t.core.FromPlayer( first, (const uint8_t *) "x", 1, 0 );
    CHECK( t.count( GatewayCounter::UpDropNotPlaying ) == 1 );
}

static void test_hello_time()
{
    GatewayCoreTest t( small( 2, 3 ) );
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    const uint64_t session = t.core.Hello( 5, from );
    sleep_for( GATEWAY_HELLO_TIME - 100 * Millisecond );
    t.update();
    CHECK( t.count( GatewayCounter::EndedHelloTime ) == 0 );
    sleep_for( 200 * Millisecond );

    // the stand-in frees a connection it never made: give it one

    std::vector<uint8_t> id;
    CHECK( t.join( 1, &id ) == 200 );
    CHECK( t.count( GatewayCounter::EndedHelloTime ) == 1 );
    CHECK( t.core.Join( session, "", 0, true ) == 403 );
    t.core.Gone( session );
    t.check();
}

// a socket is not used again until the game server has forgotten who had it

static void test_socket_rest()
{
    GatewayCoreTest t( small( 1, 2 ) );
    std::vector<uint8_t> id;
    CHECK( t.join( 1, &id ) == 200 );
    const int first = t.socket_of( 0 );
    t.input( 1, id, 0, 0 );
    t.update();
    t.from_game( first, 100, 0, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::DownDropNotPlaying ) == 1 );

    CHECK( t.join( 2, &id ) == 200 );
    CHECK( t.socket_of( 0 ) != first );
    t.kernel.sent.clear();
    t.from_game( first, 100, 0, 1 );
    t.update( 2 );
    CHECK( t.take( 0 ).empty() );
    t.input( 2, id, 0, 0 );
    t.update();
    CHECK( t.join( 3, &id ) == 0 );
    sleep_for( 12 * Second );
    CHECK( t.join( 4, &id ) == 200 && t.socket_of( 0 ) == first );
}

static void test_ends()
{
    GatewayCoreTest t( small( 4, 8 ) );
    std::vector<uint8_t> id;

    // the sizes the Go gateway ends a session for

    CHECK( t.join( 1, &id ) == 200 );
    t.input( 1, id, 1452, 1 );
    t.update( 2 );
    CHECK( t.take( 1 ).size() == 1 );
    t.input( 1, id, 1453, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::EndedSize ) == 1 && t.quic.closes[1] == 1 );
    CHECK( t.join( 2, &id ) == 200 );
    t.from_game( t.socket_of( 0 ), 1453, 0, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::EndedSize ) == 2 );
    CHECK( t.join( 3, &id ) == 200 );
    t.from_game( t.socket_of( 0 ), 0, 0, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::EndedSize ) == 3 );

    // no game server

    CHECK( t.join( 4, &id ) == 200 );
    t.from_game( t.socket_of( 0 ), 0, 0, 1 );
    t.kernel.game.back().error = ECONNREFUSED;
    t.update();
    CHECK( t.count( GatewayCounter::EndedGame ) == 1 && t.quic.closes[1] == 4 );

    // Silence, from the player's side: what the game says does not count. Setting the wall clock ends nobody

    CHECK( t.join( 5, &id ) == 200 );
    now_is.wall += 3600 * Second;
    sleep_for( 14 * Second );
    t.from_game( t.socket_of( 0 ), 100, 0, 1 );
    t.update();
    CHECK( t.count( GatewayCounter::Playing ) == 1 );
    t.input( 5, id, 60, 1 );
    t.update();
    sleep_for( 14 * Second );
    t.update();
    CHECK( t.count( GatewayCounter::Playing ) == 1 );
    sleep_for( 2 * Second );
    t.update();
    CHECK( t.count( GatewayCounter::EndedIdle ) == 1 && t.count( GatewayCounter::Playing ) == 0 );
}

// A place is the game's to give. One byte now and then kept it for ever, with no game behind it

static void test_places_are_the_games()
{
    GatewayCoreTest t( small( 4, 4 ) );
    std::vector<uint8_t> silence, stranger, player, late;
    CHECK( t.join( 1, &silence ) == 200 && t.join( 2, &stranger ) == 200 && t.join( 3, &player ) == 200 && t.join( 4, &late ) == 200 );
    const int sockets[4] = { t.socket_of( 0 ), t.socket_of( 1 ), t.socket_of( 2 ), t.socket_of( 3 ) };
    const auto seconds = [&]( int from, int to )
    {
        for ( int second = from; second < to; second++ )
        {
            for ( uint16_t port = 1; port <= 4; port++ )
            {
                t.input( port, port == 1 ? silence : port == 2 ? stranger
                                                 : port == 3   ? player
                                                               : late,
                         1, 0 );
            }
            const uint8_t strangers[] = { 1, 2, 3, 6, 7, 9, 0, 255 }, players[] = { 4, 5, 8 };
            t.from_game( sockets[1], 500, 0, 1, 0, strangers[second % 8] );         // whatever its size
            t.from_game( sockets[2], 40, 0, 1, 0, players[second % 3] );
            if ( second == 15 )
            {
                t.from_game( sockets[3], 500, 0, 1 );                // the slowest join there can be
            }
            t.update( 2 );
            sleep_for( Second );
        }
        t.update();
    };
    seconds( 0, 15 );
    CHECK( t.count( GatewayCounter::Playing ) == 4 );
    seconds( 15, 17 );
    CHECK( t.count( GatewayCounter::Playing ) == 2 && t.count( GatewayCounter::EndedUnanswered ) == 2 && t.quic.closes[0] == 2 );
    seconds( 17, 29 );
    CHECK( t.count( GatewayCounter::Playing ) == 2 );                // the game may stand still for as long as it remembers a client
    seconds( 29, 44 );
    CHECK( t.count( GatewayCounter::Playing ) == 1 && t.count( GatewayCounter::EndedUnanswered ) == 3 && t.count( GatewayCounter::EndedIdle ) == 0 );
}

// A game that takes a connect token until it is 10 s old and then waits 5 s for the answer to its challenge. A phone that needed five seconds to make its client and then stood still is taken at 14 s

static void test_slowest_way_in()
{
    GatewayCoreTest t( small( 4, 4 ) );
    std::vector<uint8_t> phone;
    CHECK( t.join( 1, &phone ) == 200 );
    const int socket = t.socket_of( 0 );
    for ( int second = 0; second < 20; second++ )
    {
        if ( second == 9 )
        {
            t.from_game( socket, 66, 0, 1, 0, 2 );
        }
        if ( second == 9 || second >= 14 )
        {
            t.input( 1, phone, 60, 1 );
        }
        if ( second >= 14 )
        {
            t.from_game( socket, 500, 0, 1 );
        }
        t.update( 2 );
        sleep_for( Second );
    }
    CHECK( t.count( GatewayCounter::Playing ) == 1 && t.count( GatewayCounter::EndedUnanswered ) == 0 );
}

// Full, and one more comes. Whom the game never took gives way, though he says a byte now and then, and not a player
// whose phone stood still for a second. Nor somebody who is still on his way in

static void test_strangers_give_way_first()
{
    GatewayCoreTest t( small( 4, 12 ) );
    std::vector<uint8_t> player, stranger[2], arriving, next, another, one_more;
    CHECK( t.join( 1, &player ) == 200 && t.join( 2, &stranger[0] ) == 200 && t.join( 3, &stranger[1] ) == 200 );
    const std::vector<uint64_t> before = t.playing();
    const int socket = t.socket_of( 0 );
    for ( int i = 0; i < 80; i++ )
    {
        if ( i < 48 )
        {
            t.input( 1, player, 60, 1 );
        }
        t.input( 2, stranger[0], 1, 0 );
        t.input( 3, stranger[1], 1, 0 );
        t.from_game( socket, 500, 0, 1 );
        t.update( 2 );
        sleep_for( 100 * Millisecond );
    }
    CHECK( t.join( 4, &arriving ) == 200 );
    const auto here = [&]( uint64_t session )
    { return t.core.Seat( session ) != PACKET_IO_NO_OWNER; };
    CHECK( t.join( 5, &next ) == 200 && here( before[0] ) && !here( before[1] ) && here( before[2] ) );
    CHECK( t.join( 6, &another ) == 200 && here( before[0] ) && !here( before[2] ) );
    CHECK( t.count( GatewayCounter::EndedStranger ) == 2 && t.count( GatewayCounter::EndedQuiet ) == 0 );

    // Nobody is left but the player and three who are arriving. The player has been quiet

    CHECK( t.join( 7, &one_more ) == 200 && !here( before[0] ) && t.count( GatewayCounter::EndedQuiet ) == 1 && t.count( GatewayCounter::Playing ) == 4 );
}

// A browser gave up on a request and its link delivers it later. Its admission is spent: nobody makes way for it, and
// who plays on that admission plays on

static void test_late_request()
{
    GatewayCoreTest t( small( 1, 3 ) );
    std::vector<uint8_t> player, late;
    const std::string query = GatewayCoreTest::query( t.grant() );
    t.connect( 1, query );
    t.update( 2 );
    CHECK( t.answer( 1, &player ) == 200 );
    const uint64_t playing = t.playing()[0];
    t.connect( 2, query );                                          // before the game has taken him
    t.update( 2 );
    CHECK( t.answer( 2, &late ) == 403 && t.core.Seat( playing ) != PACKET_IO_NO_OWNER );
    t.all_in_the_game();
    sleep_for( 5 * Second );                                        // and when he is the quietest of a full gateway
    t.connect( 3, query );
    t.update( 2 );
    CHECK( t.answer( 3, &late ) == 403 && t.core.Seat( playing ) != PACKET_IO_NO_OWNER && t.count( GatewayCounter::Playing ) == 1 );
}

// Full. One tab was closed without a word and has said nothing for nine seconds. A slow phone has just joined and is
// making its client, which takes up to five. One more comes: the closed tab has to go, and not the phone

static void test_phone_before_a_closed_tab()
{
    for ( int making = 1; making <= 5; making++ )
    {
        GatewayCoreTest t( small( 4, 12 ) );
        std::vector<uint8_t> tab, b, c, phone, next;
        CHECK( t.join( 1, &tab ) == 200 && t.join( 2, &b ) == 200 && t.join( 3, &c ) == 200 );
        t.all_in_the_game();
        t.input( 1, tab, 60, 1 );
        t.update();
        const uint64_t closed = t.playing()[0];
        const auto play = [&]( int tenths )
        {
            for ( int i = 0; i < tenths; i++ )
            {
                t.input( 2, b, 60, 1 );
                t.input( 3, c, 60, 1 );
                t.update( 2 );
                sleep_for( 100 * Millisecond );
            }
        };
        play( 90 - 10 * making );
        CHECK( t.join( 4, &phone ) == 200 );
        const std::vector<uint64_t> all = t.playing();
        const uint64_t slow = all[3];
        play( 10 * making );
        CHECK( t.join( 5, &next ) == 200 && t.core.Seat( slow ) != PACKET_IO_NO_OWNER && t.core.Seat( closed ) == PACKET_IO_NO_OWNER );
    }
}

// The places are all cores'. While another core has a stranger, a quiet player of this one stays, and the newcomer waits

static void test_strangers_on_another_core()
{
    GatewayCoreTest t( small( 2, 6 ) );
    while ( t.admission.Players() < 998 )
    {
        t.admission.TakePlace( 1, 1000, true );                     // the other core's
    }
    std::vector<uint8_t> a, b;
    CHECK( t.core.Join( t.core.Hello( 1, {} ), GatewayCoreTest::query( t.grant() ).c_str(), 38, true ) == 200 );
    CHECK( t.admission.TakePlace( 1, 1000, true ) == AdmissionPlace::Taken );
    const uint64_t quiet = t.playing()[0];
    t.from_game( t.socket_of( 0 ), 500, 0, 1 );
    CHECK( t.core.Update( 0 ) );
    sleep_for( 6 * Second );
    t.admission.Strangers( 1 );
    const uint64_t next = t.core.Hello( 2, {} );
    const std::string query = GatewayCoreTest::query( t.grant() );
    CHECK( t.core.Join( next, query.c_str(), query.size(), true ) == 0 );
    sleep_for( 100 * Millisecond );
    CHECK( t.core.Update( 0 ) && t.core.Seat( quiet ) != PACKET_IO_NO_OWNER );
    t.admission.Strangers( -1 );                                    // he left by himself
    CHECK( t.core.Join( next, query.c_str(), query.size(), true ) == 200 && t.core.Seat( quiet ) == PACKET_IO_NO_OWNER );
}

static void test_age_and_shares()
{
    GatewayCoreTest t( small( 3, 3 ) );
    std::vector<uint8_t> a, b, c;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );

    // too old when it comes out of the socket

    t.from_game( t.socket_of( 0 ), 2000, 1000, 1, 101 * Millisecond );
    t.from_game( t.socket_of( 0 ), 2000, 1000, 2, 99 * Millisecond );
    t.update();
    CHECK( t.count( GatewayCounter::DownDropOld ) == 2 && t.count( GatewayCounter::DownDatagrams ) == 2 );

    // a core that late begins fewer connections for a while, but never none, and lets in who is there

    CHECK( t.core.Welcome() == GATEWAY_BUSY_WELCOME );
    t.connect( 3, GatewayCoreTest::query( t.grant() ) );
    t.update( 2 );
    CHECK( t.answer( 3, &c ) == 200 );
    sleep_for( 300 * Millisecond );
    t.update();
    CHECK( t.core.Welcome() == 100 );

    // The link is full: each player has two trains, whoever asks first. The rest is dropped, and so is what waits too long

    t.kernel.make_room( 0 );
    t.take( 0 );
    for ( uint8_t i = 0; i < 5; i++ )
    {
        t.from_game( t.socket_of( 0 ), 1000, 0, i );
        t.update();
    }
    t.from_game( t.socket_of( 1 ), 1000, 0, 100 );
    t.update();
    CHECK( t.count( GatewayCounter::DownDropShare ) == 3 );
    sleep_for( 60 * Millisecond );
    t.from_game( t.socket_of( 1 ), 1000, 0, 101 );
    t.update();
    sleep_for( 60 * Millisecond );
    t.update();
    CHECK( packet_io_counter( t.kernel.core, PacketIoChannelName_Public, PacketIoCounter_SendDropOld ) == 3 );
    t.kernel.make_room( 100 );
    t.update( 3 );
    const std::vector<FakeSend> down = t.take( 0 );
    CHECK( down.size() == 1 && down[0].bytes[12] == 101 );

    // inputs: four trains in one update

    for ( uint8_t i = 0; i < 6; i++ )
    {
        t.input( 1, a, 60 + i, i );
    }
    t.update( 2 );
    CHECK( t.take( 1 ).size() == 4 && t.count( GatewayCounter::UpDropShare ) == 2 );
}

// The game server restarts: a thousand players are back in the same second, some of whom the gateway still
// takes for playing. Twice within a minute

static void test_everybody_returns()
{
    GatewayConfig config = small( 1000, 3000 );
    config.hellos = 256;
    config.hellos_per_address = 256;
    config.players_per_address = 2000;
    GatewayCoreTest t( config );
    for ( int wave = 0; wave < 3; wave++ )
    {
        for ( int i = 0; i < 1000; i++ )
        {
            const uint64_t session = t.core.Hello( i, {} );
            CHECK( session != GATEWAY_NO_SESSION );
            const std::string query = GatewayCoreTest::query( t.grant() );
            CHECK( t.core.Join( session, query.c_str(), query.size(), true ) == 200 );
        }
        t.check();
        CHECK( t.count( GatewayCounter::Joins ) == (uint64_t) ( wave + 1 ) * 1000 );

        // half say goodbye. Of the others nothing more is heard, and the server is back in ten seconds

        std::vector<uint64_t> playing = t.playing();
        CHECK( playing.size() == 1000 );
        t.all_in_the_game();
        for ( size_t i = 0; i < 500; i++ )
        {
            t.core.Gone( playing[i] );
        }
        sleep_for( wave == 0 ? 10 * Second : 16 * Second );
        t.update();
    }
    // who gave way after 10 s, and to whom the game had said nothing for 16
    CHECK( t.count( GatewayCounter::EndedQuiet ) == 500 && t.count( GatewayCounter::EndedUnanswered ) == 1000 && t.count( GatewayCounter::JoinRefusedFull ) == 0 );
}

// full, and everybody is here: one more waits, and is turned away if that does not change. The grant is not spent

static void test_full()
{
    GatewayCoreTest t( small( 2, 6 ) );
    std::vector<uint8_t> a, b, c;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );
    t.all_in_the_game();
    const std::string query = GatewayCoreTest::query( t.grant() );
    t.connect( 3, query );
    t.update( 2 );
    CHECK( t.answer( 3, &c ) == 0 );
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    const uint64_t waiting = t.core.Hello( 77, from );
    CHECK( t.core.Join( waiting, query.data() + 1, query.size() - 1, true ) == 403 );
    for ( int i = 0; i < 8; i++ )
    {
        CHECK( t.core.Join( waiting, query.data(), query.size(), true ) == ( i < 7 ? 0 : 503 ) );
        sleep_for( 600 * Millisecond );
        t.input( 1, a, 60, 1 );
        t.input( 2, b, 60, 1 );
        t.update();
    }
    CHECK( t.count( GatewayCounter::JoinRefusedFull ) == 1 );
    t.core.Gone( waiting );
    sleep_for( 1600 * Millisecond );
    t.input( 1, a, 60, 1 );
    t.update();
    sleep_for( 1600 * Millisecond );
    t.connect( 3, "group=00000000000000000000000000000009" );       // nobody gives way to one without a grant
    t.update( 2 );
    CHECK( t.answer( 3, &c ) == 403 && t.count( GatewayCounter::EndedQuiet ) == 0 );
    t.connect( 3, query );
    t.update( 2 );
    CHECK( t.answer( 3, &c ) == 200 && t.count( GatewayCounter::EndedQuiet ) == 1 );
    t.input( 1, a, 60, 1 );
    t.input( 2, b, 60, 1 );
    t.update( 2 );
    CHECK( t.count( GatewayCounter::UpDatagrams ) == 18 );          // it was the second, who had said nothing
}

// Somebody waits on another core: as many silent players give way as are wanted, and none who just joined

static void test_wanted()
{
    GatewayCoreTest t( small( 4, 8 ) );
    std::vector<uint8_t> a, b, c, d;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 && t.join( 3, &c ) == 200 );
    t.all_in_the_game();
    t.input( 1, a, 60, 1 );
    t.input( 2, b, 60, 1 );
    t.update();
    sleep_for( 3200 * Millisecond );
    CHECK( t.join( 4, &d ) == 200 );
    t.admission.WantPlace( now_is.steady );
    sleep_for( 100 * Millisecond );
    t.update();
    CHECK( t.count( GatewayCounter::EndedQuiet ) == 1 && t.count( GatewayCounter::Playing ) == 3 );
    sleep_for( 300 * Millisecond );
    t.update();
    CHECK( t.count( GatewayCounter::EndedQuiet ) == 1 );            // the wish was met
    for ( int i = 0; i < 3; i++ )
    {
        t.admission.WantPlace( now_is.steady );
    }
    sleep_for( 100 * Millisecond );
    t.update();
    CHECK( t.count( GatewayCounter::EndedQuiet ) == 2 && t.count( GatewayCounter::Playing ) == 2 );
}

// A school's network fails and all come back from its one address. Those who were heard a moment ago stay, the silent ones
// make room for their neighbours, and nobody else has to go

static void test_neighbours_return()
{
    GatewayConfig config = small( 8, 24 );
    config.players_per_address = 3;
    GatewayCoreTest t( config );
    std::vector<uint8_t> a, b, c, d;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 && t.join( 3, &c ) == 200 );
    t.all_in_the_game();
    t.input( 1, a, 60, 1 );
    t.input( 2, b, 60, 1 );
    t.input( 3, c, 60, 1 );
    t.update();
    sleep_for( 2900 * Millisecond );        // once a second, or not for nearly three: he is here
    CHECK( t.join( 4, &d ) == 0 && t.count( GatewayCounter::Joins ) == 3 );
    t.input( 1, a, 60, 1 );
    t.input( 2, b, 60, 1 );
    t.update();
    sleep_for( 200 * Millisecond );
    CHECK( t.join( 5, &d ) == 200 && t.count( GatewayCounter::EndedQuiet ) == 1 && t.count( GatewayCounter::Joins ) == 4 );
    CHECK( t.join( 6, &d ) == 0 && t.count( GatewayCounter::EndedQuiet ) == 1 );
}

static PacketIoAddress address_of( uint32_t ipv4 )
{
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    from.ipv4.sin_addr.s_addr = htonl( ipv4 );
    return from;
}

// A client has as many grants as he likes and one address. He joins, says nothing for a while, and joins again: silent
// players count too, so he never has more places than an address may, and those he makes room in are his own

static void test_one_address_takes_all()
{
    GatewayConfig config = small( 40, 200 );
    config.hellos_per_address = 4;
    config.players_per_address = 5;
    config.socket_rest = 0;
    GatewayCoreTest t( config );
    const auto join = [&]( int connection, uint32_t from )
    {
        const uint64_t session = t.core.Hello( connection, address_of( from ) );
        const int status = session == GATEWAY_NO_SESSION ? -1 : t.core.Join( session, GatewayCoreTest::query( t.grant() ).c_str(), 38, true );
        if ( status != 200 )
        {
            t.core.Gone( session );
        }
        return status;
    };
    CHECK( join( 1, 0x02020202 ) == 200 );
    const uint64_t honest = t.playing()[0];
    int joins = 0;
    for ( int i = 0; i < 60; i++ )
    {
        joins += join( 2 + i, 0x01010101 ) == 200;
        t.all_in_the_game();
        CHECK( (int) t.playing().size() <= 1 + config.players_per_address );
        if ( i % 5 == 4 )
        {
            sleep_for( 5100 * Millisecond );        // who just joined has two seconds more
        }
        t.core.FromPlayer( honest, (const uint8_t *) "x", 1, 0 );
        t.update();
    }
    CHECK( joins > 20 && (int) t.playing().size() == 1 + config.players_per_address && t.core.Seat( honest ) != PACKET_IO_NO_OWNER );
}

// The limits by address are for all cores together: a client chooses his core

static void test_one_address_on_two_cores()
{
    GatewayConfig config = small( 8, 24 );
    config.hellos_per_address = 3;
    config.players_per_address = 3;
    GatewayCoreTest t( config );
    FakeKernel kernel( io_config( config ) );
    GatewayCore core( config, kernel.core, &t.admission, []()
                      { return now_is; } );
    PlainQuic quic( &core, kernel.core, 0, 1, 2000 );
    core.SetQuic( &quic );
    CHECK( core.Update( 0 ) );
    const PacketIoAddress from = address_of( 0x01010101 );
    const auto join = [&]( GatewayCore * at, uint64_t session )
    { return at->Join( session, GatewayCoreTest::query( t.grant() ).c_str(), 38, true ); };

    const uint64_t a = t.core.Hello( 1, from ), b = t.core.Hello( 2, from ), c = core.Hello( 1, from );
    CHECK( a && b && c && core.Hello( 2, from ) == GATEWAY_NO_SESSION && t.core.Hello( 3, from ) == GATEWAY_NO_SESSION );
    CHECK( join( &t.core, a ) == 200 && join( &t.core, b ) == 200 && join( &core, c ) == 200 );

    // full, and all are heard. The fourth waits. Then two fall silent on the first core, and one of them makes room there

    const uint64_t d = core.Hello( 2, from );
    const std::string query = GatewayCoreTest::query( t.grant() );
    CHECK( d && core.Join( d, query.c_str(), query.size(), true ) == 0 );
    for ( const int socket : t.sockets_in_use() )
    {
        t.from_game( socket, 500, 0, 1 );
        CHECK( t.core.Update( 0 ) );
    }
    t.core.FromPlayer( a, (const uint8_t *) "x", 1, 0 );
    t.core.FromPlayer( b, (const uint8_t *) "x", 1, 0 );
    sleep_for( 3100 * Millisecond );
    core.FromPlayer( c, (const uint8_t *) "x", 1, 0 );
    CHECK( core.Update( 0 ) && core.Join( d, query.c_str(), query.size(), true ) == 0 );
    CHECK( t.core.Update( 0 ) && t.count( GatewayCounter::EndedQuiet ) == 1 && t.playing().size() == 1 );
    CHECK( core.Join( d, query.c_str(), query.size(), true ) == 200 && core.Seat( c ) != PACKET_IO_NO_OWNER );
    sleep_for( 100 * Millisecond );
    CHECK( t.core.Update( 0 ) && t.count( GatewayCounter::EndedQuiet ) == 1 );                  // the wish was met
}

// Connection requests cost the server more than anything else he can send, so they have a limit of their own

static void test_one_player_asks_and_asks()
{
    GatewayCoreTest t( small( 2, 6 ) );
    std::vector<uint8_t> a, b;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );
    const std::vector<uint64_t> playing = t.playing();
    const uint8_t request[300] = { 0 };
    const uint8_t other[300] = { 5 };
    uint64_t asked = 0, others = 0;
    for ( int turn = 0; turn < 1000; turn++ )
    {
        CHECK( t.core.Update( 0 ) );
        uint64_t before = t.count( GatewayCounter::UpDatagrams );
        t.core.FromPlayer( playing[0], request, sizeof( request ), 0 );
        asked += t.count( GatewayCounter::UpDatagrams ) - before;
        before = t.count( GatewayCounter::UpDatagrams );
        t.core.FromPlayer( playing[0], other, sizeof( other ), 0 );
        others += t.count( GatewayCounter::UpDatagrams ) - before;
        sleep_for( 2 * Millisecond );
        t.kernel.sent.clear();
    }
    CHECK( asked >= 40 && asked <= 51 && others == 1000 );
}

// Somebody writes a player's address on packets of his own. After a few that nobody has proven, the address has to be proven,
// and no other has to

static void test_forged_address()
{
    GatewayConfig config = small( 4, 12 );
    config.hellos = 200;
    config.hellos_per_address = 40;
    GatewayCoreTest t( config );
    const PacketIoAddress victim = address_of( 0x01010101 ), somebody = address_of( 0x02020202 );
    int forged = 0;
    while ( !t.core.AskProof( victim ) && forged < 200 )
    {
        CHECK( t.core.Hello( forged++, victim ) != GATEWAY_NO_SESSION );
    }
    CHECK( forged == GATEWAY_UNPROVEN_HELLOS && !t.core.AskProof( somebody ) && t.core.Hello( 100, victim ) != GATEWAY_NO_SESSION );

    // and an address has a quarter of its hellos while half of all are taken

    for ( int i = 0; i < 100; i++ )
    {
        CHECK( t.core.Hello( 200 + i, address_of( 0x03000000 + (uint32_t) i ) ) != GATEWAY_NO_SESSION );
    }
    CHECK( t.core.AskProof( somebody ) );
    int more = 0;
    while ( more < 50 && t.core.Hello( 400 + more, somebody ) != GATEWAY_NO_SESSION )
    {
        more++;
    }
    CHECK( more == config.hellos_per_address / 4 );
}

// One player sends as fast as he can, small packets of one size, and the core turns as fast as they come. With a bundle port or
// without: so many in one update, so many in a second, and his neighbour's go through

static void test_one_player_floods()
{
    for ( const uint32_t bundles : { 0u, 7u } )
    {
        GatewayConfig config = small( 2, 6 );
        config.bundles = bundles;
        GatewayCoreTest t( config );
        std::vector<uint8_t> a, b;
        CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );
        t.all_in_the_game();
        const std::vector<uint64_t> playing = t.playing();
        const auto passed = [&]()
        { return t.count( GatewayCounter::UpDatagrams ); };

        uint64_t before = passed();
        for ( int i = 0; i < 1000; i++ )
        {
            t.core.FromPlayer( playing[0], (const uint8_t *) "small", 5, 0 );
        }
        CHECK( passed() - before == (uint64_t) config.player_inputs );
        t.core.FromPlayer( playing[1], (const uint8_t *) "x", 1, 0 );
        CHECK( passed() - before == (uint64_t) config.player_inputs + 1 );

        before = passed();
        for ( int turn = 0; turn < 20000; turn++ )
        {
            CHECK( t.core.Update( 0 ) );
            for ( int i = 0; i < 4; i++ )
            {
                t.core.FromPlayer( playing[0], (const uint8_t *) "small", 5, 0 );
            }
            sleep_for( Second / 10000 );
            t.kernel.sent.clear();
        }
        CHECK( passed() - before <= 2000 + 250 && passed() - before >= 1900 && t.count( GatewayCounter::UpDropRate ) > 70000 );
        CHECK( t.playing() == playing );
    }
}

// The game server is told who is gone: about three times, in time, and not of anybody who plays

static void test_say_gone()
{
    GatewayConfig config = small( 4, 12 );
    config.bundles = 77;
    GatewayCoreTest t( config );
    t.kernel.game.push_back( hello_run( config, SERVER_BUNDLE_VERSION, 5, 77 ) );
    t.update( 2 );
    std::vector<uint8_t> a, b, c;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 && t.join( 3, &c ) == 200 );
    const int gone = t.socket_of( 1 );
    t.take( 1 );
    t.input( 2, b, 60, 1 );
    t.input( 2, b, 0, 0 );                                              // goodbye
    int said = 0, inputs = 0;
    for ( int i = 0; i < 80; i++ )
    {
        sleep_for( 10 * Millisecond );
        t.input( 1, a, 60, 2 );
        t.update();
        for ( const FakeSend & up : t.take( 1 ) )
        {
            CHECK( up.file >= 1 + config.sockets );                     // from a bundle socket, or it means nothing
            int at = 0, player, bytes;
            const uint8_t * packet;
            while ( server_bundle_read( up.bytes.data(), (int) up.bytes.size(), &at, &player, &packet, &bytes ) )
            {
                if ( player == SERVER_BUNDLE_NOBODY )
                {
                    continue;                                           // a hello
                }
                if ( bytes )
                {
                    inputs++;
                    CHECK( player != gone || said == 0 );
                    continue;
                }
                CHECK( player == gone && i < 32 );
                said++;
            }
            CHECK( at == (int) up.bytes.size() );
        }
    }
    CHECK( said >= 2 && said <= 4 && inputs >= 80 && t.count( GatewayCounter::UpGone ) == (uint64_t) said );
}

// A player's network pauses. After a second of silence the server is told to stop sending to him, and no more once he
// is back. His session stays

static void test_say_silent()
{
    for ( const int silence : { 800, 1500, 5000 } )
    {
        GatewayConfig config = small( 4, 12 );
        config.bundles = 77;
        GatewayCoreTest t( config );
        t.kernel.game.push_back( hello_run( config, SERVER_BUNDLE_VERSION, 5, 77 ) );
        t.update( 2 );
        std::vector<uint8_t> a, b;
        CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );
        const int silent = t.socket_of( 1 );
        t.input( 1, a, 60, 1 );
        t.input( 2, b, 60, 1 );
        t.update();
        t.take( 1 );
        int said = 0, first = 0, late = 0;
        for ( int time = 10; time < silence + 1000; time += 10 )
        {
            sleep_for( 10 * Millisecond );
            t.input( 1, a, 60, 2 );
            if ( time >= silence )
            {
                t.input( 2, b, 60, 2 );
            }
            if ( time % 500 == 0 )
            {
                t.kernel.game.push_back( hello_run( config, SERVER_BUNDLE_VERSION, 5, 77 ) );
            }
            t.update();
            for ( const FakeSend & up : t.take( 1 ) )
            {
                int at = 0, player, bytes;
                const uint8_t * packet;
                while ( server_bundle_read( up.bytes.data(), (int) up.bytes.size(), &at, &player, &packet, &bytes ) )
                {
                    if ( player == SERVER_BUNDLE_NOBODY || bytes )
                    {
                        continue;
                    }
                    CHECK( player == silent );
                    said++;
                    first = first ? first : time;
                    late += time >= silence;
                }
            }
        }
        CHECK( silence < 1000 ? said == 0 : said >= 2 && said <= 4 && first >= 1000 && first <= 1120 && late == 0 );
        CHECK( t.count( GatewayCounter::Playing ) == 2 );
    }
}

static void test_drain()
{
    GatewayCoreTest t( small( 3, 3 ) );
    std::vector<uint8_t> a, b, c;
    CHECK( t.join( 1, &a ) == 200 && t.join( 2, &b ) == 200 );
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    const uint64_t waiting = t.core.Hello( 77, from );
    t.core.Drain( now_is.steady + 5 * Second );
    CHECK( !t.core.Drained() );
    CHECK( t.core.Join( waiting, "", 0, true ) == 503 );
    t.core.Gone( waiting );
    t.connect( 3, GatewayCoreTest::query( t.grant() ) );
    t.update( 2 );
    CHECK( t.answer( 3, &c ) == 0 && t.count( GatewayCounter::HelloRefusedDrain ) == 1 );
    t.input( 1, a, 0, 0 );
    t.input( 2, b, 60, 1 );
    t.update( 2 );
    CHECK( t.take( 1 ).size() == 1 && !t.core.Drained() );
    sleep_for( 5 * Second );
    t.update();
    CHECK( t.core.Drained() && t.count( GatewayCounter::EndedDrain ) == 1 && t.quic.closes[0] == 1 );
}

// players come and go at random over a short table, and no datagram reaches anybody but its player

static void test_random()
{
    uint64_t random = 5;
    const auto below = [&random]( uint32_t n )
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t) ( random >> 33 ) % n; };

    GatewayCoreTest t( small( 5, 40 ) );
    struct Client
    {
        bool playing = false;
        std::vector<uint8_t> id;
        int socket = -1;
    };
    Client clients[10];
    int joined = 0, refused = 0, delivered = 0;

    for ( int step = 0; step < 30000 && !failures; step++ )
    {
        const uint32_t who = below( 10 );
        Client * client = &clients[who];
        const uint16_t port = (uint16_t) ( 100 + who );
        const uint32_t what = below( 20 );
        if ( !client->playing && what < 3 )
        {
            const int status = t.join( port, &client->id );
            if ( status == 200 )
            {
                client->playing = true;
                joined++;
                for ( const int socket : t.sockets_in_use() )
                {
                    if ( std::none_of( clients, clients + 10, [&]( const Client & other )
                                       { return other.playing && &other != client && other.socket == socket; } ) )
                    {
                        client->socket = socket;
                    }
                }
            }
            else
            {
                refused++;
            }
        }
        else if ( client->playing && what < 5 )
        {
            t.input( port, client->id, 0, 0 );
            client->playing = false;
            t.update();
        }
        else if ( client->playing && what < 12 )
        {
            t.input( port, client->id, 20, (uint8_t) client->socket );
            t.from_game( client->socket, 40, 0, (uint8_t) who );
        }
        else if ( what < 14 )
        {
            t.from_game( (int) below( 40 ), 1, 0, 200, 0, 200 );           // stray, one byte: to whoever has the socket now
        }
        else
        {
            sleep_for( (int64_t) below( 1500 ) * Millisecond / 10 );
        }

        if ( below( 3 ) == 0 )
        {
            t.update( 2 );
            for ( const FakeSend & sent : t.kernel.sent )
            {
                if ( sent.channel == 0 && sent.bytes[0] == 0x40 && sent.bytes[11] != 200 )
                {
                    CHECK( sent.to.ipv4.sin_port == htons( (uint16_t) ( 100 + sent.bytes[12] ) ) );
                    delivered++;
                }
                if ( sent.channel == 1 )
                {
                    CHECK( sent.bytes[0] == sent.file - 1 );
                }
            }
            t.kernel.sent.clear();
            const std::vector<int> sockets = t.sockets_in_use();
            for ( Client & c : clients )            // those the gateway ended for their silence
            {
                c.playing = c.playing && std::find( sockets.begin(), sockets.end(), c.socket ) != sockets.end();
            }
        }
    }
    if ( joined <= 100 || refused <= 100 || delivered <= 1000 )
    {
        printf( "joined %d refused %d delivered %d\n", joined, refused, delivered );
    }
    CHECK( joined > 100 && refused > 100 && delivered > 1000 );
}

int main()
{
    setvbuf( stdout, nullptr, _IONBF, 0 );
    now_is = { 5000 * Second, 1700000000 * Second };
    test_play();
    test_bundle_hello();
    test_bundles();
    test_spread();
    test_refusals();
    test_hello_time();
    test_socket_rest();
    test_ends();
    test_places_are_the_games();
    test_slowest_way_in();
    test_strangers_give_way_first();
    test_late_request();
    test_phone_before_a_closed_tab();
    test_strangers_on_another_core();
    test_age_and_shares();
    test_everybody_returns();
    test_full();
    test_wanted();
    test_neighbours_return();
    test_one_address_takes_all();
    test_one_address_on_two_cores();
    test_one_player_floods();
    test_one_player_asks_and_asks();
    test_forged_address();
    test_say_gone();
    test_say_silent();
    test_drain();
    test_random();
    printf( failures ? "gateway_core_test: %d FAILED\n" : "gateway_core_test: passed\n", failures );
    return failures ? 1 : 0;
}
