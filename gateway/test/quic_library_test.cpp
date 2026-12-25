/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The whole of one core over a stand-in kernel, with a browser's half of QUIC: how a page looks at this way and
// joins on it. No socket, and a clock that moves when the test says.

#include "fake_kernel.h"
#include "gateway_core.h"
#include "quic_library.h"
#include "quic_test_client.h"

#include <memory>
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

static const int64_t Second = 1000000000;
static const int64_t Millisecond = 1000000;
static const std::string Handle = "00000000000000770000000000000004";
static GatewayTime now_is;

static PacketIoConfig io_config( const GatewayConfig & config )
{
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 64;
    io.players = config.players;
    io.spare_trains = 64;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 64;
    return io;
}

struct World
{
    GatewayConfig config;
    FakeKernel kernel;
    Admission admission;
    GatewayCore core;
    std::unique_ptr<QuicLibrary> quic;
    std::vector<std::string> to_game, to_client;
    QuicTestClient client;
    std::vector<std::unique_ptr<QuicTestClient>> crowd;     // others, who only look

    static GatewayConfig small()
    {
        GatewayConfig c;
        c.players = 2;
        c.hellos = 4;
        c.sockets = 6;
        return c;
    }

    explicit World( const std::string & path, const char * origin = "https://play.test", const GatewayConfig & with = small() )
        : config( with ), kernel( io_config( config ) ), admission( 10, "" ), core( config, kernel.core, &admission, []()
                                                                                    { return now_is; } ),
          client( 0x0A000001, 1000, now_is.steady )
    {
        char error[QUIC_ERROR_BYTES];
        PacketIoAddress local = {};
        local.ipv4.sin_family = AF_INET;
        QuicCertificate * certificate = quic_certificate_create( local, 1700000000, error );
        QuicConfig quic_config;
        quic_config.max_connections = config.players + config.hellos;
        quic_config.max_handshakes = config.hellos;
        quic.reset( QuicLibrary::Create( quic_config, certificate, "https://other.test,https://play.test", kernel.core, &core, error ) );
        quic_certificate_destroy( certificate );
        CHECK( quic );
        core.SetQuic( quic.get() );
        CHECK( admission.Install( { { 0x77, 4 }, { 0x77, 5 }, { 0x77, 6 }, { 0x77, 7 } }, 64, now_is.wall, now_is.wall + 30 * Second ) == 204 );
        client.path = path;
        client.origin = origin;
        client.datagram = [this]( const uint8_t * data, size_t bytes )
        { to_client.emplace_back( (const char *) data, bytes ); };
        for ( int i = 0; i < 20 && !client.status && !client.error; i++ )
        {
            trip();
        }
    }

    // there and back, 10 ms

    void write( QuicTestClient & from, const std::string * payload )
    {
        from.now = now_is.steady;
        from.write( [this, &from]( const uint8_t * data, size_t bytes )
                    {
            FakeRun run;
            run.payload.assign( data, data + bytes );
            run.address = ntohl( from.from.sin_addr.s_addr );
            run.port = ntohs( from.from.sin_port );
            kernel.network.push_back( run ); }, payload );
    }

    void trip( const std::string * payload = nullptr, const std::string * crowds = nullptr )
    {
        write( client, payload );
        for ( const auto & one : crowd )
        {
            write( *one, crowds );
        }
        for ( int i = 0; i < 3; i++ )
        {
            CHECK( core.Update( 0 ) );
        }
        std::vector<FakeSend> sent;
        sent.swap( kernel.sent );
        for ( const FakeSend & one : sent )
        {
            if ( one.channel == PacketIoChannelName_Game )
            {
                to_game.emplace_back( one.bytes.begin(), one.bytes.end() );
                continue;
            }
            const size_t segment = one.segment_bytes ? size_t( one.segment_bytes ) : one.bytes.size();
            for ( size_t at = 0; at < one.bytes.size(); at += segment )
            {
                for ( const auto & other : crowd )
                {
                    if ( other->from.sin_port == one.to.ipv4.sin_port && other->from.sin_addr.s_addr == one.to.ipv4.sin_addr.s_addr )
                    {
                        other->receive( one.bytes.data() + at, std::min( segment, one.bytes.size() - at ) );
                    }
                }
                if ( client.from.sin_port == one.to.ipv4.sin_port && client.from.sin_addr.s_addr == one.to.ipv4.sin_addr.s_addr )
                {
                    client.receive( one.bytes.data() + at, std::min( segment, one.bytes.size() - at ) );
                }
            }
        }
        now_is.steady += 10 * Millisecond;
        now_is.wall += 10 * Millisecond;
    }

    // what comes back within the same trip

    std::string say( const std::string & word )
    {
        to_client.clear();
        trip( &word );
        return to_client.empty() ? "" : to_client.back();
    }

    uint64_t count( GatewayCounter c ) const { return core.Counter( c ); }
};

static void test_joins_at_once()
{
    World w( "/game?group=" + Handle );
    CHECK( w.client.status == 200 && w.count( GatewayCounter::Playing ) == 1 );
    CHECK( w.say( "from a player" ).empty() );
    CHECK( w.to_game == std::vector<std::string>{ "from a player" } );
}

static void test_looks_then_joins()
{
    World w( "/game" );
    CHECK( w.client.status == 200 && w.count( GatewayCounter::Playing ) == 0 && w.count( GatewayCounter::Hello ) == 1 );
    CHECK( w.say( "NP 1234" ) == "NP 1234" );
    CHECK( w.say( "NP" + std::string( 62, 'x' ) ).size() == 64 );

    // nobody's packets go nowhere, and no answer is larger than its question

    CHECK( w.say( "a packet for the game" ).empty() && w.say( "NP" + std::string( 63, 'x' ) ).empty() && w.say( "NJ" ).empty() && w.say( "N" ).empty() );
    CHECK( w.to_game.empty() );

    CHECK( w.say( "NJ" + std::string( 32, '1' ) ) == "NJ403" && w.count( GatewayCounter::Playing ) == 0 );
    CHECK( w.say( "NJ" + Handle ) == "NJ200" && w.count( GatewayCounter::Playing ) == 1 && w.count( GatewayCounter::Hello ) == 0 );
    CHECK( w.say( "NJ" + Handle ) == "NJ200" && w.count( GatewayCounter::Joins ) == 1 );            // the answer was lost
    CHECK( w.say( "NP again" ) == "NP again" );
    CHECK( w.to_game.empty() );
    CHECK( w.say( "hello, game" ).empty() && w.to_game == std::vector<std::string>{ "hello, game" } );

    // and the game's packets come back, in the player's own trains

    FakeRun run;
    run.payload.assign( 1000, 5 );            // the first byte is the type: a payload
    for ( int i = 0; i < w.config.sockets; i++ )
    {
        run.socket = i;
        w.kernel.game.push_back( run );
    }
    w.to_client.clear();
    w.trip();
    CHECK( w.to_client.size() == 1 && w.to_client[0] == std::string( 1000, 5 ) );
}

// While players speak, whoever has to prove his address is still asked to: his answer and their inputs leave in the
// same update. It was lost before

static void test_answers_beside_inputs()
{
    GatewayConfig config = World::small();
    config.hellos = 8;
    World w( "/game?group=" + Handle, "https://play.test", config );
    CHECK( w.count( GatewayCounter::Playing ) == 1 );
    const std::string input = "input";
    for ( int i = 0; i < 7; i++ )
    {
        w.crowd.push_back( std::make_unique<QuicTestClient>( 0x0A000010, uint16_t( 2000 + i ), now_is.steady ) );
        w.crowd.back()->path = "/game";
        w.crowd.back()->origin = "https://play.test";
        for ( int trip = 0; trip < 8; trip++ )          // one second is what a lost answer costs him
        {
            w.trip( &input );
        }
        CHECK( w.crowd.back()->status == 200 );
    }
    CHECK( w.crowd.back()->retries == 1 );
    CHECK( w.to_game.size() == 7 * 8 );
}

// a full gateway: whoever asks to join hears nothing until there is a place, and then plays

static void test_waits_for_a_place()
{
    GatewayConfig config = World::small();
    config.players = 1;
    World w( "/game?group=" + Handle, "https://play.test", config );
    CHECK( w.count( GatewayCounter::Playing ) == 1 );
    FakeRun run;
    run.payload.assign( 1000, 5 );            // the first byte is the type: a payload
    for ( int i = 0; i < w.config.sockets; i++ )
    {
        run.socket = i;
        w.kernel.game.push_back( run );             // the game has taken him
    }
    CHECK( w.admission.Install( { { 0x77, 8 }, { 0x77, 9 }, { 0x77, 10 }, { 0x77, 11 } }, 64, now_is.wall, now_is.wall + 30 * Second ) == 204 );
    w.crowd.push_back( std::make_unique<QuicTestClient>( 0x0A000010, uint16_t( 2000 ), now_is.steady ) );
    QuicTestClient & second = *w.crowd.back();
    second.path = "/game";
    second.origin = "https://play.test";
    std::vector<std::string> heard;
    second.datagram = [&heard]( const uint8_t * data, size_t bytes )
    { heard.emplace_back( (const char *) data, bytes ); };
    const std::string input = "input", join = "NJ" + std::string( "00000000000000770000000000000008" );
    for ( int i = 0; i < 10; i++ )
    {
        w.trip( &input );
    }
    CHECK( second.status == 200 );
    int asked = 0;
    for ( ; asked < 100 && heard.empty(); asked++ )
    {
        for ( int i = 0; i < 10; i++ )
        {
            w.trip( asked < 5 ? &input : nullptr, i ? nullptr : &join );         // the first falls silent after half a second
        }
    }
    CHECK( heard == std::vector<std::string>{ "NJ200" } && asked > 10 && asked < 40 && w.count( GatewayCounter::EndedQuiet ) == 1 );
}

static void test_looks_and_leaves()
{
    World w( "/game" );
    for ( int i = 0; i < 2100 && w.count( GatewayCounter::Hello ); i++ )
    {
        w.trip();
    }
    CHECK( w.count( GatewayCounter::EndedHelloTime ) == 1 && w.count( GatewayCounter::Hello ) == 0 );
    CHECK( w.say( "NJ" + Handle ).empty() && w.count( GatewayCounter::Playing ) == 0 );
}

// a session that has not joined costs so much and no more

static void test_words_end()
{
    World w( "/game" );
    int answers = 0;
    for ( int i = 0; i < GATEWAY_WORDS_HEARD; i++ )
    {
        answers += w.say( "NP" ) == "NP";
    }
    CHECK( answers == GATEWAY_WORDS && w.count( GatewayCounter::Hello ) == 1 );
    w.say( "x" );
    CHECK( w.count( GatewayCounter::Hello ) == 0 && w.count( GatewayCounter::EndedByPlayer ) == 1 );
    CHECK( w.say( "NJ" + Handle ).empty() && w.count( GatewayCounter::Playing ) == 0 );
}

static void test_a_crowd_that_only_looks()
{
    GatewayConfig config = World::small();
    config.hellos = 40;
    config.hellos_per_address = 8;
    World w( "/game?group=" + Handle, "https://play.test", config );
    CHECK( w.count( GatewayCounter::Playing ) == 1 );

    // 9 from each of 3 addresses: 8 of the first two come in, and of the third until half of all there may be are taken. Then
    // one from each of others until there are no more. Who is left waits at the door

    for ( int i = 0; i < 60; i++ )
    {
        w.crowd.push_back( std::make_unique<QuicTestClient>( 0x0A000010 + uint32_t( i < 27 ? i / 9 : i ), uint16_t( 2000 + i ), now_is.steady ) );
        w.crowd.back()->path = "/game";
        w.crowd.back()->origin = "https://play.test";
        for ( int j = 0; j < 4; j++ )
        {
            w.trip();
        }
    }
    int in = 0;
    for ( const auto & one : w.crowd )
    {
        in += one->status == 200;
    }
    CHECK( in == 40 && w.count( GatewayCounter::Hello ) == 40 && w.count( GatewayCounter::HelloRefusedAddress ) >= 4 );
    CHECK( quic_server_counter( w.quic->Server(), QuicCounter_Waited ) >= 9 );

    // they all talk at once, with no spare train left. The player's packets go both ways as before

    const std::string word( 64, 'N' ), probe = "NP" + word.substr( 2 );
    PacketIoChannel * channel = &w.kernel.core->channel[PacketIoChannelName_Public];
    channel->in_use[channel->owners] += channel->spare_share;
    FakeRun run;
    run.payload.assign( 1000, 5 );            // the first byte is the type: a payload
    const std::string input = "input";
    w.to_game.clear();
    w.to_client.clear();
    for ( int i = 0; i < 20; i++ )
    {
        for ( int s = 0; s < config.sockets; s++ )
        {
            run.socket = s;
            w.kernel.game.push_back( run );
        }
        w.trip( &input, &probe );
    }
    w.trip();
    CHECK( w.to_client.size() == 20 && w.to_game.size() == 20 );
    CHECK( quic_server_counter( w.quic->Server(), QuicCounter_SendDropTrain ) > 0 );
    channel->in_use[channel->owners] -= channel->spare_share;
}

static void test_other_pages()
{
    CHECK( World( "/game", "https://elsewhere.test" ).client.status == 403 );
    CHECK( World( "/game?group=" + Handle, "https://elsewhere.test" ).client.status == 403 );
    CHECK( World( "/games" ).client.status == 404 );
    CHECK( World( "/game?" ).client.status == 403 );
}

int main()
{
    now_is = { 1000 * Second, 1700000000 * Second };
    test_joins_at_once();
    test_looks_then_joins();
    test_answers_beside_inputs();
    test_waits_for_a_place();
    test_looks_and_leaves();
    test_words_end();
    test_a_crowd_that_only_looks();
    test_other_pages();
    printf( failures ? "quic_library_test: %d FAILED\n" : "quic_library_test: passed\n", failures );
    return failures != 0;
}
