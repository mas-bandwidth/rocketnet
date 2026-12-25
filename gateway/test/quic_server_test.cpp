/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The gateway's QUIC and WebTransport against a real client, over a network made here: no socket, no thread, no clock.

#include "packet_steering.h"
#include "quic_server.h"
#include "quic_test_client.h"
#include "web_transport.h"

#include <algorithm>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <stdio.h>
#include <stdlib.h>

static int failures;

#define CHECK( condition )                                                  \
    do                                                                      \
    {                                                                       \
        if ( !( condition ) )                                               \
        {                                                                   \
            printf( "FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition ); \
            failures++;                                                     \
        }                                                                   \
    } while ( 0 )

// Everything the process takes from the heap is counted

static uint64_t allocations;

extern "C"
{
void * __real_malloc( size_t );
void * __wrap_malloc( size_t bytes )
{
    allocations++;
    return __real_malloc( bytes );
}
}

static const int64_t Millisecond = 1000000, Second = 1000 * Millisecond;

struct Sent
{
    int player, segment;
    PacketIoAddress to;
    std::vector<uint8_t> bytes;
};

struct World
{
    int64_t now = 1000 * Second;
    QuicServer * quic = nullptr;
    QuicCertificate * certificate = nullptr;
    std::vector<Sent> out;
    uint8_t buffer[65000];
    int trains = 1 << 30;                       // that it may still take
    int capacity = 24000;
    size_t carries = 1500;                      // the path: a larger packet does not arrive
    std::vector<size_t> sizes;                  // of every packet sent
    size_t crowdedProbes = 0;                  // trains with something behind a packet larger than was proven
    int status = 200, nextPlayer = 0;
    bool quiet = false;                         // keep nothing of what is sent
    bool strangers = false;                     // nobody has a grant: a page that only asks for an echo
    bool away = false, crowded = false;
    int welcome = 100;
    std::set<QuicSession> begun;
    std::map<QuicSession, int> open;
    std::vector<QuicClose> closed;
    std::string path, origin;
    std::vector<std::string> heard, log;
    std::mt19937 random{ 1 };

    explicit World( const QuicConfig & given = QuicConfig() )
    {
        QuicConfig config = given;
        memset( config.secret, 7, sizeof( config.secret ) );
        PacketIoAddress address = {};
        address.ipv4.sin_family = AF_INET;
        address.ipv4.sin_addr.s_addr = htonl( 0x0A000001 );
        char error[QUIC_ERROR_BYTES];
        certificate = quic_certificate_create( address, 1800000000, error );
        QuicEvents events;
        events.context = this;
        events.begin = []( void * context, QuicSession session, const PacketIoAddress & )
        {
            World * w = static_cast<World *>( context );
            CHECK( session && w->begun.insert( session ).second );
            if ( w->away )
            {
                w->begun.erase( session );
            }
            return !w->away;
        };
        events.crowded = []( void * context, const PacketIoAddress & )
        { return static_cast<World *>( context )->crowded; };
        events.welcome = []( void * context )
        { return static_cast<World *>( context )->welcome; };
        events.open = []( void * context, QuicSession session, const char * page, int pageBytes, const char * site, int siteBytes, int * player )
        {
            World * w = static_cast<World *>( context );
            w->path.assign( page, size_t( pageBytes ) );
            w->origin.assign( site, size_t( siteBytes ) );
            *player = w->strangers ? -1 : w->nextPlayer++;
            CHECK( w->begun.count( session ) );
            if ( w->status == 200 )
            {
                w->open[session] = *player;
            }
            return w->status;
        };
        events.datagram = []( void * context, QuicSession session, int player, const uint8_t * data, int bytes )
        {
            World * w = static_cast<World *>( context );
            CHECK( w->open.count( session ) && w->open[session] == player );
            if ( !w->quiet )
            {
                w->heard.emplace_back( (const char *) data, size_t( bytes ) );
            }
        };
        events.log = []( void * context, const char * line )
        { static_cast<World *>( context )->log.push_back( line ); };
        events.close = []( void * context, QuicSession session, QuicClose reason )
        {
            World * w = static_cast<World *>( context );
            CHECK( w->begun.erase( session ) == 1 );
            if ( w->open.erase( session ) )
            {
                w->closed.push_back( reason );
            }
        };
        QuicOutput output;
        output.context = this;
        output.begin = []( void * context, int, PacketIoTrain * train )
        {
            World * w = static_cast<World *>( context );
            if ( w->trains <= 0 )
            {
                return false;
            }
            *train = PacketIoTrain();
            train->data = w->buffer;
            train->capacity = w->capacity;
            return true;
        };
        output.commit = []( void * context, PacketIoTrain * train, const PacketIoAddress & to, int bytes, int segment, int64_t )
        {
            World * w = static_cast<World *>( context );
            CHECK( bytes > 0 && bytes <= w->capacity && segment > 0 && segment <= 1452 && ( bytes + segment - 1 ) / segment <= PACKET_IO_MAX_TRAIN_PACKETS );
            w->trains--;
            if ( !w->quiet )
            {
                w->out.push_back( { 0, segment, to, std::vector<uint8_t>( train->data, train->data + bytes ) } );
            }
            return true;
        };
        output.abort = []( void *, PacketIoTrain * ) {};
        quic = quic_server_create( config, certificate, events, output, error );
        CHECK( quic );
    }

    ~World()
    {
        quic_server_destroy( quic );
        quic_certificate_destroy( certificate );
    }

    uint64_t counter( QuicCounter c ) const { return quic_server_counter( quic, c ); }

    PacketIoAddress address( const QuicTestClient & client ) const
    {
        PacketIoAddress a = {};
        a.ipv4 = client.from;
        return a;
    }

    void toServer( const QuicTestClient & client, const uint8_t * data, size_t bytes )
    {
        std::vector<uint8_t> copy( data, data + bytes );
        quic_server_receive( quic, copy.data(), int( bytes ), address( client ), now );
    }

    // One round trip without delay, for each client: what it has goes over, and what comes back. lost says
    // which packets do not arrive

    void exchange( std::vector<QuicTestClient *> clients, const std::string * payload = nullptr, const std::function<bool()> & lost = []
                                                                                                 { return false; } )
    {
        for ( QuicTestClient * client : clients )
        {
            client->now = now;
            client->write( [&]( const uint8_t * data, size_t bytes )
                           { if ( !lost() ){ toServer( *client, data, bytes );
} }, payload );
        }
        quic_server_answer( quic, now );
        quic_server_update( quic, now );
        deliver( clients, lost );
    }

    void deliver( std::vector<QuicTestClient *> clients, const std::function<bool()> & lost = []
                                                         { return false; } )
    {
        std::vector<Sent> arriving;
        arriving.swap( out );
        for ( const Sent & train : arriving )
        {
            crowdedProbes += size_t( train.segment ) > std::max<size_t>( 1200, size_t( quic_server_payload_limit( quic, session() ) ) + 25 ) && train.bytes.size() > size_t( train.segment );
        }
        for ( const Sent & train : arriving )
        {
            for ( QuicTestClient * client : clients )
            {
                if ( packet_io_same_address( train.to, address( *client ) ) )
                {
                    for ( size_t at = 0; at < train.bytes.size(); at += size_t( train.segment ) )
                    {
                        const size_t bytes = std::min( size_t( train.segment ), train.bytes.size() - at );
                        sizes.push_back( bytes );
                        if ( bytes <= carries && !lost() )
                        {
                            client->receive( train.bytes.data() + at, bytes );
                        }
                    }
                }
            }
        }
    }

    bool connect( QuicTestClient & client, int rounds = 40 )
    {
        for ( int i = 0; i < rounds && !client.status && !client.error; i++ )
        {
            exchange( { &client } );
            now += 5 * Millisecond;
        }
        for ( int i = 0; i < 40; i++ )          // the path's size is measured
        {
            exchange( { &client } );
            now += 5 * Millisecond;
        }
        return client.status == 200;
    }

    QuicSession session() const { return open.empty() ? 0 : open.begin()->first; }

    int send( QuicSession to, const std::vector<std::string> & payloads )
    {
        std::vector<QuicPayload> list;
        for ( const std::string & p : payloads )
        {
            list.push_back( { (const uint8_t *) p.data(), int( p.size() ) } );
        }
        return quic_server_send( quic, to, list.data(), int( list.size() ), now, now );
    }

    std::string noise( size_t bytes )
    {
        std::string s( bytes, 0 );
        for ( char & c : s )
        {
            c = char( random() );
        }
        return s;
    }
};

// A browser's hello takes two packets. The later one may come first, and the first may be lost: he is in after one more
// round trip, not when his browser asks again by itself. 25 ms each way

enum class Hello
{
    InOrder,
    LaterFirst,
    FirstLost,
    LaterFirstAlways
};

static int64_t join_time( World & w, uint32_t address, Hello way, int * retries, size_t * largestAnswer )
{
    struct Flying
    {
        int64_t at;
        bool up;
        std::vector<uint8_t> bytes;
    };
    std::vector<Flying> flying;
    QuicTestClient client( address, 4000, w.now );
    const int64_t start = w.now;
    bool first = true;
    while ( client.status != 200 && !client.error && w.now - start < 8 * Second )
    {
        client.now = w.now;
        std::vector<Flying> sent;
        client.write( [&]( const uint8_t * data, size_t bytes )
                      { sent.push_back( { w.now + 25 * Millisecond, true, std::vector<uint8_t>( data, data + bytes ) } ); } );
        if ( first )
        {
            CHECK( sent.size() == 2 );
        }
        if ( sent.size() > 1 && ( ( first && way == Hello::LaterFirst ) || ( way == Hello::LaterFirstAlways && !client.status ) ) )
        {
            sent[0].at += 2 * Millisecond;
            std::swap( sent[0], sent[1] );
        }
        if ( first && way == Hello::FirstLost )
        {
            sent.erase( sent.begin() );
        }
        first = false;
        flying.insert( flying.end(), sent.begin(), sent.end() );
        for ( size_t i = 0; i < flying.size(); )
        {
            if ( flying[i].at > w.now )
            {
                i++;
                continue;
            }
            const Flying one = flying[i];
            flying.erase( flying.begin() + long( i ) );
            if ( !one.up )
            {
                client.receive( one.bytes.data(), one.bytes.size() );
                continue;
            }
            const size_t before = w.out.size();
            w.toServer( client, one.bytes.data(), one.bytes.size() );
            for ( size_t k = before; k < w.out.size(); k++ )
            {
                *largestAnswer = std::max( *largestAnswer, w.out[k].bytes.size() );
            }
        }
        quic_server_answer( w.quic, w.now );
        quic_server_update( w.quic, w.now );
        for ( const Sent & train : w.out )
        {
            for ( size_t at = 0; packet_io_same_address( train.to, w.address( client ) ) && at < train.bytes.size(); at += size_t( train.segment ) )
            {
                flying.push_back( { w.now + 25 * Millisecond, false, std::vector<uint8_t>( train.bytes.begin() + long( at ), train.bytes.begin() + long( std::min( at + size_t( train.segment ), train.bytes.size() ) ) ) } );
            }
        }
        w.out.clear();
        w.now += Millisecond;
    }
    *retries = client.retries;
    return client.status == 200 ? ( w.now - start ) / Millisecond : -1;
}

static void test_hello_out_of_order()
{
    const struct
    {
        Hello way;
        const char * name;
        int64_t limit;
    } cases[] = {
        { Hello::InOrder, "in order", 110 }, { Hello::LaterFirst, "the later first", 170 }, { Hello::FirstLost, "the first lost", 170 }, { Hello::LaterFirstAlways, "the later first, always", 170 }
    };
    for ( const auto & c : cases )
    {
        World w;
        int retries = 0;
        size_t largest = 0;
        const int64_t ms = join_time( w, 0x0A000002, c.way, &retries, &largest );
        if ( ms < 0 || ms > c.limit )
        {
            printf( "%s: in after %lld ms, %d retries\n", c.name, (long long) ms, retries );
        }
        CHECK( ms > 0 && ms <= c.limit );
        CHECK( retries == ( c.way != Hello::InOrder ) && w.counter( QuicCounter_Retries ) == uint64_t( retries ) && largest <= 200 );
        CHECK( quic_server_connections( w.quic ) == 1 && w.begun.size() == 1 );         // the one he left is gone
        CHECK( w.log.empty() );                                                         // nobody was kept out
    }

    // everybody at once, each with the later part first: nobody's left connection takes another's place

    QuicConfig config;
    config.max_connections = 1512;
    config.max_handshakes = 512;
    config.retry_handshakes = 128;                  // as main.cpp has them
    World w( config );
    std::vector<std::unique_ptr<QuicTestClient>> crowd;
    std::vector<QuicTestClient *> all;
    for ( int i = 0; i < 600; i++ )
    {
        crowd.push_back( std::make_unique<QuicTestClient>( 0x0C000000u + uint32_t( i ), 4000, w.now ) );
        all.push_back( crowd.back().get() );
    }
    int in = 0, trips = 0;
    for ( ; trips < 600 && in < int( all.size() ); trips++ )
    {
        for ( QuicTestClient * client : all )
        {
            client->now = w.now;
            std::vector<std::vector<uint8_t>> sent;
            client->write( [&]( const uint8_t * data, size_t bytes )
                           { sent.emplace_back( data, data + bytes ); } );
            if ( trips == 0 )
            {
                std::reverse( sent.begin(), sent.end() );
            }
            for ( const std::vector<uint8_t> & packet : sent )
            {
                w.toServer( *client, packet.data(), packet.size() );
            }
        }
        quic_server_answer( w.quic, w.now );
        quic_server_update( w.quic, w.now );
        w.deliver( all );
        w.now += 5 * Millisecond;
        in = int( std::count_if( all.begin(), all.end(), []( const QuicTestClient * client )
                                 { return client->status == 200; } ) );
    }
    if ( in != int( all.size() ) || trips == 600 )
    {
        printf( "%d of %zu joined after %d ms\n", in, all.size(), trips * 5 );
    }
    CHECK( in == int( all.size() ) && quic_server_connections( w.quic ) == in );
}

// two round trips from nothing to an open session: the handshake, and the session. The browser asks for its session with
// what it says last in the handshake

static void test_round_trips()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    client.path = "/game?group=0123456789abcdef0123456789abcdef";
    int trips = 0;
    for ( ; trips < 10 && !client.status; trips++ )
    {
        w.exchange( { &client } );
        w.now += 50 * Millisecond;
    }
    CHECK( trips == 2 && client.status == 200 );
}

static void test_session()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    client.path = "/game?group=0123456789abcdef0123456789abcdef";
    CHECK( w.connect( client ) );
    CHECK( w.path == client.path && w.origin == client.origin );
    CHECK( quic_server_sessions( w.quic ) == 1 && quic_server_connections( w.quic ) == 1 && w.counter( QuicCounter_SessionsOpened ) == 1 );
    uint8_t pin[32];
    quic_certificate_sha256( w.certificate, pin );
    CHECK( memcmp( pin, client.certificate, 32 ) == 0 );

    // both names of stream resets with partial delivery are announced, empty: Safari opens nothing without
    const uint8_t * told;
    size_t toldBytes;
    SSL_get_peer_quic_transport_params( client.ssl, &told, &toldBytes );
    const std::string announced( (const char *) told, toldBytes );
    CHECK( announced.find( std::string( "\x1d\x00", 2 ) ) != std::string::npos && announced.find( std::string( "\xc0\x17\xf7\x58\x6d\x2c\xb5\x71\x00", 9 ) ) != std::string::npos );
    CHECK( quic_server_payload_limit( w.quic, w.session() ) > 1400 );

    // both ways, whole and in order, whatever the sizes
    std::vector<std::string> got, given;
    client.datagram = [&]( const uint8_t * data, size_t bytes )
    { got.emplace_back( (const char *) data, bytes ); };
    for ( size_t bytes : { 962, 961, 1010, 1013, 1005, 594, 81, 1011, 800, 1, 1, 990, 1001, 1013, 300, 301, 302, 1400 } )
    {
        given.push_back( w.noise( bytes ) );
    }
    w.out.clear();
    CHECK( w.send( w.session(), given ) == int( given.size() ) );
    size_t packets = 0;
    for ( const Sent & train : w.out )
    {
        packets += ( train.bytes.size() + size_t( train.segment ) - 1 ) / size_t( train.segment );
    }
    CHECK( packets == given.size() && w.out.size() <= 9 );
    w.deliver( { &client } );
    CHECK( got == given );

    const std::string up = w.noise( 318 );
    w.exchange( { &client }, &up );
    CHECK( w.heard.size() == 1 && w.heard[0] == up );

    // too big, and to nobody
    CHECK( w.send( w.session(), { w.noise( 1500 ), "x" } ) == 1 && w.counter( QuicCounter_SendDropTooBig ) == 1 );
    CHECK( w.send( w.session() + 1, { "x" } ) == 0 && w.send( 0, { "x" } ) == 0 && quic_server_payload_limit( w.quic, 0 ) == 0 );
    w.deliver( { &client } );

    // it closes
    const QuicSession gone = w.session();
    client.close( [&]( const uint8_t * data, size_t bytes )
                  { w.toServer( client, data, bytes ); } );
    CHECK( w.closed == std::vector<QuicClose>{ QuicClose::Client } && w.open.empty() && quic_server_connections( w.quic ) == 0 && quic_server_sessions( w.quic ) == 0 );
    CHECK( w.send( gone, { "x" } ) == 0 );
}

static void test_refused()
{
    for ( int kind = 0; kind < 5; kind++ )
    {
        World w;
        QuicTestClient client( 0x0A000002, 5000, w.now );
        int want = 404;
        switch ( kind )
        {
            case 0: w.status = want = 403; break;
            case 1: client.protocol = "websocket"; break;
            case 2:
                client.path = "/" + std::string( 600, 'x' );
                want = 400;
                break;
            case 3:
                client.origin = std::string( 300, 'x' );
                want = 400;
                break;
            case 4:
                w.status = 7;
                want = 500;
                break;
        }
        w.connect( client );
        CHECK( client.status == want );
        CHECK( w.open.empty() && w.counter( QuicCounter_SessionsRefused ) == 1 );
        w.now += 11 * Second;
        w.exchange( { &client } );
        CHECK( quic_server_connections( w.quic ) == 0 && w.closed.empty() );
    }

    // no page is served here
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    client.method = "GET";
    client.protocol = "";
    CHECK( !w.connect( client ) && client.error == NGTCP2_ERR_DRAINING && w.path.empty() );
    CHECK( quic_server_connections( w.quic ) == 0 && w.counter( QuicCounter_ClosedByClient ) == 1 );
}

// A client pours bytes into streams that mean nothing, and opens and drops streams, for as long as it goes. Without a grant he
// has what he was given at the start. One who plays is given more, as before: his answers leave in his own trains

static void pour( World & w, QuicTestClient & client, size_t * poured, int * opened )
{
    const std::vector<uint8_t> junk( 1000, 0x21 );                      // 0x21 at the start: a type that says nothing (RFC 9114 7.2.8)
    int64_t stream = -1;
    for ( int round = 0; round < 600 && !client.error; round++ )
    {
        client.now = w.now;
        if ( stream < 0 )
        {
            if ( ngtcp2_conn_open_uni_stream( client.conn, &stream, nullptr ) != 0 )
            {
                stream = -1;
            }
            *opened += stream >= 0;
        }
        for ( int i = 0; i < 8 && stream >= 0; i++ )
        {
            uint8_t packet[1500];
            ngtcp2_path_storage path;
            ngtcp2_path_storage_zero( &path );
            ngtcp2_pkt_info info;
            ngtcp2_ssize taken = -1;
            const ngtcp2_vec v = { const_cast<uint8_t *>( junk.data() ), junk.size() };
            const ngtcp2_ssize bytes = ngtcp2_conn_writev_stream( client.conn, &path.path, &info, packet, sizeof( packet ), &taken, 0, stream, &v, 1, uint64_t( w.now ) );
            if ( bytes > 0 )
            {
                w.toServer( client, packet, size_t( bytes ) );
            }
            if ( taken <= 0 )
            {
                break;
            }
            *poured += size_t( taken );
        }
        if ( round % 4 == 3 && stream >= 0 )
        {
            ngtcp2_conn_shutdown_stream( client.conn, 0, stream, 0x100 );
            stream = -1;
        }
        w.exchange( { &client } );
        w.now += 5 * Millisecond;
    }
}

static void test_streams_without_end()
{
    for ( const bool stranger : { true, false } )
    {
        World w;
        w.strangers = stranger;
        QuicTestClient client( 0x0A000002, 5000, w.now );
        if ( stranger )
        {
            client.path = "/game";
        }
        CHECK( w.connect( client ) );
        size_t poured = 0;
        int opened = 0;
        pour( w, client, &poured, &opened );
        if ( stranger )
        {
            CHECK( poured > 10000 && poured <= 65536 && opened <= 8 );
        }
        else
        {
            CHECK( poured > 200000 && opened > 20 );
        }
        // the session is not hurt: only streams are at their end
        w.heard.clear();
        const std::string word = "still here";
        w.exchange( { &client }, &word );
        CHECK( !client.error && w.heard.size() == 1 && w.heard[0] == word );
    }
}

// The rate is the game's. Loss, and a client that hears nothing for a while, change nothing but what arrives

static void test_rate_under_loss()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    uint64_t arrived = 0;
    client.datagram = [&]( const uint8_t *, size_t )
    { arrived++; };
    const std::vector<std::string> burst( 50, w.noise( 1200 ) );
    int bad = 0, sent = 0, ticks = 0;
    for ( ; ticks < 400; ticks++ )              // 20 seconds at 9.6 Mbit/s
    {
        const int percent = ticks < 200 ? 5 : ticks < 300 ? 30
                                          : ticks < 310   ? 100
                                                          : 5;
        w.now += 50 * Millisecond;
        const int n = w.send( w.session(), burst );
        sent += n;
        bad += n != 50;
        w.exchange( { &client }, &burst[0], [&]
                    { return int( w.random() % 100 ) < percent; } );
    }
    CHECK( bad == 0 && sent == 50 * ticks );
    CHECK( arrived > uint64_t( sent ) * 80 / 100 && arrived < uint64_t( sent ) * 95 / 100 );
    CHECK( w.counter( QuicCounter_SendDropUnanswered ) == 0 && w.counter( QuicCounter_LostDatagrams ) > 1000 && w.open.size() == 1 );
}

static void test_silent_client()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    w.quiet = true;
    const std::vector<std::string> burst( 50, w.noise( 1000 ) );
    int sent = 0, seconds = 0;
    for ( ; seconds < 40 && !w.open.empty(); seconds++ )
    {
        for ( int tick = 0; tick < 20; tick++ )
        {
            w.now += 50 * Millisecond;
            sent += w.send( w.session(), burst );
            quic_server_update( w.quic, w.now );
        }
    }
    CHECK( sent == QUIC_MAX_UNANSWERED );
    CHECK( w.closed == std::vector<QuicClose>{ QuicClose::Idle } && seconds >= 15 && seconds < 20 );
    CHECK( w.counter( QuicCounter_ClosedMemory ) == 0 );
}

static void test_steady_state_allocates_nothing()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    const std::vector<std::string> burst( 30, w.noise( 1000 ) );
    std::vector<QuicPayload> list;
    for ( const std::string & p : burst )
    {
        list.push_back( { (const uint8_t *) p.data(), int( p.size() ) } );
    }
    uint64_t ours = 0;
    std::vector<std::vector<uint8_t>> up;
    for ( int tick = 0; tick < 600; tick++ )
    {
        w.now += 50 * Millisecond;
        client.now = w.now;
        w.deliver( { &client } );
        up.clear();
        client.write( [&]( const uint8_t * data, size_t bytes )
                      { up.emplace_back( data, data + bytes ); }, &burst[0] );
        const PacketIoAddress from = w.address( client );
        w.out.reserve( 64 );
        const uint64_t before = allocations;
        w.quiet = true;                         // for this part: the test's own copies would be counted
        for ( std::vector<uint8_t> & packet : up )
        {
            quic_server_receive( w.quic, packet.data(), int( packet.size() ), from, w.now );
        }
        if ( tick >= 100 )
        {
            ours += allocations - before;
        }
        w.quiet = false;
        quic_server_answer( w.quic, w.now );
        quic_server_update( w.quic, w.now );
        w.out.clear();
        w.quiet = true;
        const uint64_t middle = allocations;
        CHECK( quic_server_send( w.quic, w.session(), list.data(), int( list.size() ), w.now, w.now ) == 30 );
        if ( tick >= 100 )
        {
            ours += allocations - middle;
        }
        w.quiet = false;
        CHECK( quic_server_send( w.quic, w.session(), list.data(), 1, w.now, w.now ) == 1 );
    }
    CHECK( ours == 0 );
    CHECK( allocations > 0 );
}

static void test_migration()
{
    QuicConfig config;
    config.core = 2;
    config.cores = 5;
    World w( config );
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    int got = 0;
    client.datagram = [&]( const uint8_t *, size_t )
    { got++; };
    for ( int move = 1; move <= 5; move++ )
    {
        client.moveTo( uint16_t( 5000 + move ) );
        const std::string up = "still here";
        w.heard.clear();
        for ( int i = 0; i < 40; i++ )
        {
            w.now += 20 * Millisecond;
            // every packet it sends still names this core
            client.now = w.now;
            client.write( [&]( const uint8_t * data, size_t bytes )
                          { CHECK( packet_steer( data, int( bytes ), 5 ) == 2 ); w.toServer( client, data, bytes ); }, &up );
            quic_server_answer( w.quic, w.now );
            quic_server_update( w.quic, w.now );
            w.send( w.session(), { "hello" } );
            w.deliver( { &client } );
        }
        CHECK( w.heard.size() == 40 && w.counter( QuicCounter_Migrations ) == uint64_t( move ) );
        CHECK( got > 30 * move );
    }
    CHECK( w.open.size() == 1 && w.closed.empty() );
}

// Apple's relay carries little more than the 1200 bytes every path must. Nothing larger leaves before the path has
// shown that it carries it: not the handshake, not what is sent again, not the game. Only the probes themselves do, a
// few of each size, and they carry nothing. What the game may send follows, on a new path from the beginning

static void test_path_size()
{
    const size_t header = 25;                   // around one payload, for a client without an id of its own
    for ( const auto & [carries, proven] : std::vector<std::pair<size_t, size_t>>{ { 1200, 1200 }, { 1231, 1200 }, { 1232, 1232 }, { 1300, 1232 }, { 1350, 1342 }, { 1500, 1444 } } )
    {
        World w;
        w.carries = carries;
        QuicTestClient client( 0x0A000002, 5000, w.now, 1200 );
        int arrived = 0;
        for ( int i = 0; i < 2000 && client.status != 200 && !client.error; i++ )
        {
            // what the server says first is lost, and said again
            w.exchange( { &client }, nullptr, [&]
                        { return arrived++ < 6; } );
            w.now += 5 * Millisecond;
            if ( !w.session() )
            {
                for ( size_t bytes : w.sizes )
                {
                    CHECK( bytes <= 1200 );
                }
            }
        }
        CHECK( client.status == 200 && w.sizes.size() > 3 );

        size_t got = 0;
        client.datagram = [&]( const uint8_t *, size_t bytes )
        { got = std::max( got, bytes ); };
        const auto play = [&]( int ticks )
        {
            size_t probes = 0;
            int given = 0;
            for ( int i = 0; i < ticks; i++ )
            {
                const size_t limit = size_t( quic_server_payload_limit( w.quic, w.session() ) );
                w.sizes.clear();
                const uint64_t refused = w.counter( QuicCounter_SendDropTooBig );
                given += w.send( w.session(), { w.noise( limit ) } );
                CHECK( w.send( w.session(), { w.noise( limit + 1 ) } ) == 0 && w.counter( QuicCounter_SendDropTooBig ) == refused + 1 );
                w.deliver( { &client } );
                for ( size_t bytes : w.sizes )
                {
                    CHECK( bytes <= limit + header );
                }
                w.sizes.clear();
                const std::string up = "input";
                w.exchange( { &client }, &up );
                for ( size_t bytes : w.sizes )
                {
                    probes += bytes > limit + header;
                }
                w.now += 10 * Millisecond;
            }
            CHECK( given >= ticks - 1 );        // a new address is asked first whether it is one
            return probes;
        };
        CHECK( play( 1000 ) <= 12 );            // three of each of four sizes
        CHECK( size_t( quic_server_payload_limit( w.quic, w.session() ) ) == proven - header && got == proven - header );

        w.carries = 1200;                       // it moves to another network, and that one carries less
        client.moveTo( 5001 );
        got = 0;
        CHECK( play( 1000 ) <= 24 );
        CHECK( size_t( quic_server_payload_limit( w.quic, w.session() ) ) == 1200 - header && got == 1200 - header && w.closed.empty() );
        CHECK( w.crowdedProbes == 0 );
    }
}

static void test_key_update()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    int got = 0;
    client.datagram = [&]( const uint8_t *, size_t )
    { got++; };
    for ( int i = 0; i < 200; i++ )
    {
        w.now += 20 * Millisecond;
        client.now = w.now;
        if ( i % 50 == 10 )
        {
            CHECK( ngtcp2_conn_initiate_key_update( client.conn, uint64_t( w.now ) ) == 0 );
        }
        w.send( w.session(), { "hello" } );
        const std::string up = "up";
        w.exchange( { &client }, &up );
    }
    CHECK( got == 200 && w.heard.size() == 200 && w.open.size() == 1 );
}

static void test_flood()
{
    QuicConfig config;
    config.max_connections = 400;
    config.retry_handshakes = 8;
    config.max_handshakes = 20;
    config.handshakes_per_second = 100;
    World w( config );
    QuicTestClient player( 0x0A000002, 5000, w.now );
    CHECK( w.connect( player ) );

    // 1000 who never answer: a few take a place, the rest are asked to prove themselves
    std::vector<std::unique_ptr<QuicTestClient>> crowd;
    for ( int i = 0; i < 1000; i++ )
    {
        crowd.push_back( std::make_unique<QuicTestClient>( 0x0B000000u + uint32_t( i ), 4000, w.now ) );
        crowd.back()->write( [&]( const uint8_t * data, size_t bytes )
                             { w.toServer( *crowd.back(), data, bytes ); } );
        w.now += Millisecond;
    }
    quic_server_answer( w.quic, w.now );
    CHECK( quic_server_connections( w.quic ) == 1 + 8 );
    CHECK( w.counter( QuicCounter_Retries ) >= 900 );

    // A proof is good for its own address, once in time, and those who have one still find a limit
    w.now += 200 * Millisecond;
    QuicTestClient honest( 0x0C000001, 4000, w.now );
    CHECK( w.connect( honest ) && honest.retries == 1 );
    QuicTestClient thief( 0x0C000002, 4000, w.now ), late( 0x0C000003, 4000, w.now );
    w.exchange( { &thief } );
    w.exchange( { &late } );
    CHECK( thief.retries == 1 && late.retries == 1 );
    thief.from.sin_addr.s_addr = htonl( 0x0C000009 );
    w.exchange( { &thief } );
    CHECK( w.counter( QuicCounter_RefusedToken ) >= 1 );
    const uint64_t refused = w.counter( QuicCounter_RefusedToken );
    w.now += 11 * Second;
    // (the handshakes of the crowd are over: fill the places again, so that a proof is wanted)
    quic_server_update( w.quic, w.now );
    CHECK( w.counter( QuicCounter_ClosedHandshake ) >= 8 && quic_server_connections( w.quic ) <= 2 );
    w.exchange( { &late } );
    CHECK( w.counter( QuicCounter_RefusedToken ) > refused );
    CHECK( w.open.size() >= 1 );

    // A burst at one instant begins no more than a tenth of a second's worth. The others wait their turn, and begin
    // without having asked again

    config.retry_handshakes = 1000;
    config.max_handshakes = 1000;
    World open( config );
    for ( int i = 0; i < 90; i++ )
    {
        QuicTestClient one( 0x0D000000u + uint32_t( i ), 4000, open.now );
        one.write( [&]( const uint8_t * data, size_t bytes )
                   { open.toServer( one, data, bytes ); } );
    }
    CHECK( open.counter( QuicCounter_Accepted ) == 10 && open.counter( QuicCounter_Waited ) >= 80 && open.counter( QuicCounter_RefusedRate ) == 0 );
    for ( int i = 0; i < 850; i++ )
    {
        open.now += Millisecond;
        quic_server_update( open.quic, open.now );
    }
    CHECK( open.counter( QuicCounter_Accepted ) == 90 && open.counter( QuicCounter_RefusedRate ) == 0 );

    // not while there is no place, and not for ever

    open.welcome = 0;
    QuicTestClient patient( 0x0E000001, 4000, open.now );
    patient.write( [&]( const uint8_t * data, size_t bytes )
                   { open.toServer( patient, data, bytes ); } );
    open.now += 200 * Millisecond;
    quic_server_update( open.quic, open.now );
    CHECK( open.counter( QuicCounter_Accepted ) == 90 );
    open.welcome = 100;
    quic_server_update( open.quic, open.now );
    CHECK( open.counter( QuicCounter_Accepted ) == 91 );
    open.welcome = 0;
    QuicTestClient unlucky( 0x0E000002, 4000, open.now );
    unlucky.write( [&]( const uint8_t * data, size_t bytes )
                   { open.toServer( unlucky, data, bytes ); } );
    open.now += Second;
    quic_server_update( open.quic, open.now );
    CHECK( open.counter( QuicCounter_Accepted ) == 91 && open.counter( QuicCounter_RefusedRate ) >= 1 );
}

// Who wants in while strangers send first packets by the thousand from everywhere: noise with the right head, and real
// hellos nobody stands behind, whole or only their later part. He pays a round trip for the proof of his address, and those who play feel nothing

static void test_joins_through_a_flood()
{
    for ( const char * kind : { "noise", "hellos", "later parts" } )
    {
        const bool noise = kind[0] == 'n', later = kind[0] == 'l';
        QuicConfig config;
        config.max_connections = 1512;
        config.max_handshakes = 512;
        config.retry_handshakes = 128;                  // as main.cpp has them
        World w( config );
        QuicTestClient player( 0x0A000002, 5000, w.now );
        CHECK( w.connect( player ) );
        std::vector<std::vector<uint8_t>> hellos;
        for ( int i = 0; i < ( noise ? 64 : 3000 ); i++ )
        {
            QuicTestClient one( 0x0B000000u + uint32_t( i ), 4000, w.now );
            one.write( [&]( const uint8_t * data, size_t bytes )
                       { hellos.emplace_back( data, data + bytes ); } );
            if ( later )
            {
                hellos.erase( hellos.end() - 2 );
            }
        }
        uint32_t stranger = 0;
        int joined = 0, slowest = 0, said = 0, heard = 0;
        const auto flood = [&]( int packets )
        {
            for ( int i = 0; i < packets; i++ )
            {
                std::vector<uint8_t> hello = hellos[w.random() % hellos.size()];
                if ( noise )
                {
                    for ( size_t k = 40; k < hello.size(); k++ )
                    {
                        hello[k] = uint8_t( w.random() );
                    }
                }
                PacketIoAddress from = {};
                from.ipv4.sin_family = AF_INET;
                from.ipv4.sin_addr.s_addr = htonl( 0x20000000u + stranger++ );
                from.ipv4.sin_port = htons( 9 );
                if ( noise )
                {
                    for ( int k = 6; k < 14; k++ )      // an id of its own
                    {
                        hello[size_t( k )] = uint8_t( w.random() );
                    }
                }
                quic_server_receive( w.quic, hello.data(), int( hello.size() ), from, w.now );
            }
        };
        const std::string up = "still here";
        for ( int wave = 0; wave < 40; wave++ )
        {
            QuicTestClient honest( 0x0C000000u + uint32_t( wave ), 4000, w.now );
            int trips = 0;
            for ( ; trips < 300 && honest.status != 200 && !honest.error; trips++ )
            {
                flood( 50 );                            // 10,000 a second
                w.heard.clear();
                w.exchange( { &honest, &player }, &up );
                said++;
                heard += int( w.heard.size() );
                CHECK( !player.error );
                w.now += 5 * Millisecond;
            }
            joined += honest.status == 200;
            slowest = std::max( slowest, trips );
        }
        if ( joined != 40 || slowest > 60 )
        {
            printf( "%s: %d of 40 joined, the slowest after %d ms\n", kind, joined, slowest * 5 );
        }
        CHECK( joined == 40 && slowest <= 60 && heard == said );
    }
}

static void test_full_and_draining()
{
    QuicConfig config;
    config.max_connections = 2;
    World w( config );
    QuicTestClient a( 0x0A000002, 1, w.now ), b( 0x0A000002, 2, w.now ), c( 0x0A000002, 3, w.now );
    CHECK( w.connect( a ) && w.connect( b ) && !w.connect( c, 4 ) );
    CHECK( c.error == NGTCP2_ERR_DRAINING && w.counter( QuicCounter_RefusedFull ) >= 1 );
    const QuicSession first = w.session();
    quic_server_close( w.quic, first );
    CHECK( w.send( first, { "x" } ) == 0 );
    quic_server_close( w.quic, first );
    quic_server_update( w.quic, w.now );
    w.now += 2 * Second;                    // a says nothing more, and its connection has waited long enough
    quic_server_update( w.quic, w.now );
    w.begun.erase( first );
    CHECK( w.closed.empty() && quic_server_connections( w.quic ) == 1 && w.counter( QuicCounter_ClosedOurs ) == 1 );
    w.open.erase( w.open.begin() );
    w.deliver( { &a, &b } );
    CHECK( a.error == NGTCP2_ERR_DRAINING && !b.error );
    quic_server_drain( w.quic );
    QuicTestClient d( 0x0A000002, 4, w.now );
    CHECK( !w.connect( d, 4 ) && d.error == NGTCP2_ERR_DRAINING && !b.error );
}

static void test_turned_away()
{
    World w;
    w.away = true;
    QuicTestClient a( 0x0A000002, 1, w.now );
    CHECK( !w.connect( a, 4 ) && a.error == NGTCP2_ERR_DRAINING && w.counter( QuicCounter_RefusedAbove ) >= 1 && quic_server_connections( w.quic ) == 0 );
    w.away = false;
    w.crowded = true;
    QuicTestClient b( 0x0A000002, 2, w.now );
    CHECK( w.connect( b ) && b.retries == 1 );
    w.crowded = false;

    // no place yet: asked again, and the client waits for the one answer

    w.status = 0;
    QuicTestClient c( 0x0A000002, 3, w.now );
    CHECK( !w.connect( c ) && !c.error && c.status == 0 && w.counter( QuicCounter_SessionsRefused ) == 0 );
    w.status = 200;
    CHECK( w.connect( c ) && w.counter( QuicCounter_SessionsOpened ) == 2 );
}

// The caller's own train: equal packets back to back, and only what fits

static void test_seal()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    std::vector<std::string> got, given;
    client.datagram = [&]( const uint8_t * data, size_t bytes )
    { got.emplace_back( (const char *) data, bytes ); };
    for ( int i = 0; i < 40; i++ )
    {
        given.push_back( w.noise( size_t( i % 8 == 7 ? 1141 : 1200 ) ) );
    }
    const std::string up = "up";
    size_t done = 0;
    for ( int trains = 0; done < given.size() && trains < 20; trains++ )
    {
        // something to acknowledge: that packet may only be the last
        client.now = w.now;
        client.write( [&]( const uint8_t * data, size_t bytes )
                      { w.toServer( client, data, bytes ); }, &up );
        std::vector<QuicPayload> list;
        for ( size_t i = done; i < given.size(); i++ )
        {
            list.push_back( { (const uint8_t *) given[i].data(), int( given[i].size() ) } );
        }
        std::vector<uint8_t> room( 10000 );
        QuicTrain train;
        const int n = quic_server_seal( w.quic, w.session(), list.data(), int( list.size() ), room.data(), 9000, w.now, &train );
        CHECK( n > 0 && train.bytes >= n * train.segment_bytes && train.bytes < ( n + 1 ) * train.segment_bytes && train.bytes <= 9000 && packet_io_same_address( train.to, w.address( client ) ) );
        done += size_t( n );
        for ( int at = 0; at < train.bytes; at += train.segment_bytes )
        {
            client.receive( room.data() + at, size_t( std::min( train.segment_bytes, train.bytes - at ) ) );
        }
        quic_server_answer( w.quic, w.now );
        quic_server_update( w.quic, w.now );
        w.deliver( { &client } );
        w.now += Millisecond;
    }
    CHECK( got == given && !client.error );
    QuicTrain train;
    uint8_t small[100];
    const QuicPayload one = { (const uint8_t *) given[0].data(), 1200 };
    CHECK( quic_server_seal( w.quic, w.session(), &one, 1, small, 100, w.now, &train ) == 0 && quic_server_seal( w.quic, 0, &one, 1, small, 100, w.now, &train ) == 0 );
}

// Every mix of sizes arrives whole and once, and no packet carries two datagrams

static void test_one_datagram_a_packet()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    std::vector<std::string> got;
    client.datagram = [&]( const uint8_t * data, size_t bytes )
    { got.emplace_back( (const char *) data, bytes ); };
    for ( int round = 0; round < 3000; round++ )
    {
        std::vector<std::string> given;
        const unsigned number = 1 + w.random() % 30, kind = w.random() % 4;
        for ( unsigned i = 0; i < number; i++ )
        {
            given.push_back( w.noise( kind == 0 ? 1200 : 1 + w.random() % ( kind == 1 ? 60 : kind == 2 ? 700
                                                                                                       : 1400 ) ) );
        }
        std::sort( given.begin(), given.end(), []( const std::string & a, const std::string & b )
                   { return a.size() > b.size(); } );       // as the core gives them
        got.clear();
        const std::string up = "up";
        client.now = w.now += 5 * Millisecond;
        client.write( [&]( const uint8_t * data, size_t bytes )
                      { w.toServer( client, data, bytes ); }, round % 3 ? &up : nullptr );
        w.out.clear();
        CHECK( w.send( w.session(), given ) == int( given.size() ) );
        std::vector<Sent> trains;
        trains.swap( w.out );
        for ( const Sent & train : trains )
        {
            for ( size_t at = 0; at < train.bytes.size(); at += size_t( train.segment ) )
            {
                const size_t before = got.size();
                client.receive( train.bytes.data() + at, std::min( size_t( train.segment ), train.bytes.size() - at ) );
                CHECK( got.size() <= before + 1 );
            }
        }
        CHECK( got == given );
        quic_server_answer( w.quic, w.now );
        quic_server_update( w.quic, w.now );
        w.deliver( { &client } );
    }
    CHECK( !client.error );
}

static void test_no_trains()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    w.trains = 0;
    CHECK( w.send( w.session(), { "a", "b" } ) == 0 && w.counter( QuicCounter_SendDropTrain ) == 2 );
    w.trains = 1 << 30;
    CHECK( w.send( w.session(), { "a", "b" } ) == 2 );
    w.capacity = 3000;                          // two packets to a train
    w.out.clear();
    CHECK( w.send( w.session(), std::vector<std::string>( 7, w.noise( 1200 ) ) ) == 7 && w.out.size() == 4 );
}

// Bytes nobody meant: nothing breaks, and the player beside them plays on

// The goodbye was lost, and the client plays on. Its next packet is answered so that it knows

static void test_lost_goodbye()
{
    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    quic_server_close( w.quic, w.session() );
    quic_server_update( w.quic, w.now );
    w.now += 2 * Second;
    quic_server_update( w.quic, w.now );
    CHECK( quic_server_connections( w.quic ) == 0 && !w.out.empty() );
    w.out.clear();
    const std::string input( 100, 'i' );
    w.exchange( { &client }, &input );
    CHECK( client.error == NGTCP2_ERR_DRAINING && w.counter( QuicCounter_Resets ) >= 1 );

    // always smaller than what it answers, nothing for what is too short, and so many a second at most

    uint8_t stray[60] = { 0x40, 1, 2, 3, 4, 5, 6, 7, 8 };
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;
    from.ipv4.sin_port = htons( 7 );
    for ( int bytes = 9; bytes <= 60; bytes++ )
    {
        w.now += Second / 5;
        w.out.clear();
        quic_server_receive( w.quic, stray, bytes, from, w.now );
        CHECK( w.out.size() == ( bytes > 21 ? 1u : 0u ) && ( w.out.empty() || w.out[0].bytes.size() < size_t( bytes ) ) );
    }
    w.now += Second / 5;
    w.out.clear();
    for ( int i = 0; i < 10000; i++ )
    {
        quic_server_receive( w.quic, stray, 60, from, w.now );
    }
    CHECK( w.out.size() == 200 );

    // An offer of versions, with an id of any length: only a server sends one. It gets no answer and changes nothing

    w.now += Second / 5;
    w.out.clear();
    const uint64_t resets = w.counter( QuicCounter_Resets ), invalid = w.counter( QuicCounter_ReceiveDropInvalid );
    for ( int id = 0; id <= 255; id++ )
    {
        uint8_t offer[1200] = { 0x80, 0, 0, 0, 0, uint8_t( id ) };
        quic_server_receive( w.quic, offer, id + 40, from, w.now );
        quic_server_receive( w.quic, offer, sizeof( offer ), from, w.now );
    }
    CHECK( w.out.empty() && w.counter( QuicCounter_Resets ) == resets && w.counter( QuicCounter_ReceiveDropInvalid ) == invalid + 512 );
}

// Whoever never got a session leaves a line: how far he came, who ended it, and what he is. No address and no grant

static void test_log()
{
    const auto one = []( World & w, const std::vector<std::string> & parts )
    {
        bool all = w.log.size() == 1;
        for ( const std::string & part : parts )
        {
            all = all && w.log[0].find( part ) != std::string::npos;
        }
        if ( !all )
        {
            printf( "log: %s\n", w.log.empty() ? "nothing" : w.log[0].c_str() );
        }
        return all;
    };
    {
        World w;                            // a protocol that is not ours
        QuicTestClient client( 0x0A000002, 5000, w.now );
        client.protocol = "webtransport-9";
        w.connect( client );
        client.close( [&]( const uint8_t * d, size_t n )
                      { w.toServer( client, d, n ); } );
        CHECK( one( w, { "after the answer to its CONNECT", "the client closed it", "protocol \"webtransport-9\"", "answered 404", "origin \"https://play.test\"", "datagram 65535", "idle 30000 ms" } ) );
    }
    {
        World w;                            // it goes as soon as it has seen our side
        QuicTestClient client( 0x0A000002, 5000, w.now );
        w.exchange( { &client } );
        client.now = w.now += 30 * Millisecond;
        client.close( [&]( const uint8_t * d, size_t n )
                      { w.toServer( client, d, n ); } );
        CHECK( one( w, { "in the TLS handshake, after 30 ms, by the address, the client closed it", "TLS at" } ) );
    }
    {
        World w;                            // silence
        QuicTestClient client( 0x0A000002, 5000, w.now );
        w.exchange( { &client } );
        for ( int i = 0; i < 3000 && w.log.empty(); i++ )
        {
            w.now += 5 * Millisecond;
            quic_server_update( w.quic, w.now );
        }
        CHECK( one( w, { "in the TLS handshake" } ) );
    }
    {
        World w;                            // who plays leaves none, however it ends
        QuicTestClient client( 0x0A000002, 5000, w.now );
        client.path = "/game?group=0123456789abcdef0123456789abcdef";
        CHECK( w.connect( client ) );
        client.close( [&]( const uint8_t * d, size_t n )
                      { w.toServer( client, d, n ); } );
        CHECK( w.log.empty() );

        for ( int i = 0; i < 30; i++ )      // and many leave ten a second, and say how many more
        {
            QuicTestClient other( 0x0A000003, uint16_t( 6000 + i ), w.now );
            w.exchange( { &other } );
            other.close( [&]( const uint8_t * d, size_t n )
                         { w.toServer( other, d, n ); } );
        }
        CHECK( w.log.size() == QUIC_LOG_LINES );
        w.now += 2 * Second;
        QuicTestClient last( 0x0A000003, 7000, w.now );
        w.exchange( { &last } );
        last.close( [&]( const uint8_t * d, size_t n )
                    { w.toServer( last, d, n ); } );
        CHECK( w.log.size() == QUIC_LOG_LINES + 1 && w.log.back().find( "and 20 more before it" ) != std::string::npos );
        for ( const std::string & line : w.log )
        {
            CHECK( line.find( "0123456789abcdef" ) == std::string::npos && line.find( "10.0.0" ) == std::string::npos );
        }
    }
}

// The page says why it leaves, and it may come in any pieces, after other capsules, with anything in it

static void test_farewell()
{
    const auto capsule = []( const std::string & type, const std::string & data )
    { return type + char( 0x40 | data.size() >> 8 ) + char( data.size() & 255 ) + data; };
    const std::string close( "\x68\x43", 2 );
    const std::string other = capsule( std::string( 1, 0x3F ), std::string( 300, 'x' ) ) + std::string( "\x00\x00", 2 );
    const std::string whole = other + capsule( close, std::string( "\0\0\x01\x02", 4 ) + "we moved: \"on\"\n<b> 10.0.0.2" ) + "and more";
    for ( size_t piece = 1; piece <= whole.size(); piece++ )
    {
        WebTransportFarewell f;
        for ( size_t at = 0; at < whole.size(); at += piece )
        {
            web_transport_hear( &f, (const uint8_t *) whole.data() + at, std::min( piece, whole.size() - at ) );
        }
        CHECK( f.said && f.code == 258 && std::string( f.why ) == "we moved onb 10002" );
    }
    std::mt19937 random( 7 );
    for ( int i = 0; i < 20000; i++ )
    {
        WebTransportFarewell f;
        std::string noise = i & 1 ? close : "";
        for ( size_t n = random() % 200; n; n-- )
        {
            noise += char( random() );
        }
        web_transport_hear( &f, (const uint8_t *) noise.data(), noise.size() );
        CHECK( f.whyBytes <= WEB_TRANSPORT_MAX_WHY && f.headBytes <= int( sizeof( f.head ) ) && f.why[f.whyBytes] == 0 );
    }

    World w;
    QuicTestClient client( 0x0A000002, 5000, w.now );
    CHECK( w.connect( client ) );
    client.leave( capsule( close, std::string( 3, 0 ) + "\x07" + std::string( 100, 'z' ) ) );
    for ( int i = 0; i < 20; i++, w.now += 5 * Millisecond )
    {
        w.exchange( { &client } );
    }
    CHECK( w.closed == std::vector<QuicClose>{ QuicClose::Client } );
    CHECK( w.log.size() == 1 && w.log[0].find( "the page left: after " ) == 0 && w.log[0].find( " ms, by the address, code 7, \"" + std::string( 64, 'z' ) + "\"" ) != std::string::npos );
}

// We end a session as WebTransport has it: the browser reads our code and reason, no datagram comes after them, and its
// connection waits for it to go, a second at most. Safari's page crashes when the connection just ends

static void test_our_farewell()
{
    for ( const int losses : { 0, 3 } )
    {
        for ( const bool goes : { true, false } )
        {
            World w;
            QuicTestClient client( 0x0A000002, 5000, w.now );
            CHECK( w.connect( client ) );
            const QuicSession session = w.session();
            CHECK( w.send( session, std::vector<std::string>( 20, w.noise( 1100 ) ) ) == 20 );       // on their way
            quic_server_close( w.quic, session, 7, "ended_drain" );
            CHECK( w.send( session, { "late" } ) == 0 && quic_server_payload_limit( w.quic, session ) == 0 );

            const int64_t ended = w.now;
            int lost = 0;
            bool told = false;
            while ( quic_server_connections( w.quic ) && w.now < ended + 5 * Second )
            {
                w.exchange( { &client }, nullptr, [&]
                            { return !w.out.size() && w.now > ended && lost++ < losses; } );
                CHECK( w.send( session, { "later" } ) == 0 );
                if ( client.farewell.said && !told )
                {
                    told = true;                                    // and the connection is still there
                    CHECK( !client.error && quic_server_connections( w.quic ) == 1 );
                    CHECK( client.farewell.code == 7 && std::string( client.farewell.why ) == "endeddrain" );
                    if ( goes )
                    {
                        client.close( [&]( const uint8_t * data, size_t bytes )
                                      { w.toServer( client, data, bytes ); } );
                    }
                }
                w.now += 5 * Millisecond;
            }
            CHECK( told && client.receivedAfter == 0 && client.received == 20 );
            CHECK( goes ? w.now - ended < Second : w.now - ended >= Second && w.now - ended < Second + 50 * Millisecond );
            CHECK( quic_server_sessions( w.quic ) == 0 && w.closed.empty() );                        // the layer above did it: it is not told
            w.exchange( { &client } );
            CHECK( client.error );
        }
    }

    World w;                                // one without a session has nothing to hear
    QuicTestClient client( 0x0A000002, 5000, w.now );
    w.exchange( { &client } );
    CHECK( w.begun.size() == 1 );
    quic_server_close( w.quic, *w.begun.begin(), 0, "" );
    quic_server_update( w.quic, w.now );
    CHECK( quic_server_connections( w.quic ) == 0 );
}

static void test_garbage()
{
    World w;
    QuicTestClient player( 0x0A000002, 5000, w.now );
    CHECK( w.connect( player ) );
    std::vector<std::vector<uint8_t>> seen;
    for ( int round = 0; round < 60; round++ )
    {
        w.now += 20 * Millisecond;
        QuicTestClient other( 0x0B000000u + uint32_t( round ), 4000, w.now );
        for ( int step = 0; step < 12; step++ )
        {
            other.now = w.now;
            other.write( [&]( const uint8_t * data, size_t bytes )
                         {
                seen.emplace_back( data, data + bytes );
                w.toServer( other, data, bytes );
                for ( int i = 0; i < 20; i++ )
                {
                    std::vector<uint8_t> bad = seen[w.random() % seen.size()];
                    for ( unsigned n = w.random() % 4; n; n-- ){
                        bad[w.random() % std::min<size_t>( bad.size(), w.random() % 2 ? 40 : bad.size() )] = uint8_t( w.random() );
}
                    if ( w.random() % 4 == 0 ){
                        bad.resize( 1 + w.random() % bad.size() );
}
                    w.toServer( w.random() % 2 ? other : player, bad.data(), bad.size() );
                } } );
            quic_server_answer( w.quic, w.now );
            quic_server_update( w.quic, w.now );
            w.deliver( { &other, &player } );
        }
        std::string noise = w.noise( 1 + w.random() % 1400 );
        w.toServer( other, (const uint8_t *) noise.data(), noise.size() );
        const std::string up = "still here";
        w.heard.clear();
        w.exchange( { &player }, &up );
        CHECK( w.heard.size() == 1 && !player.error );
        if ( seen.size() > 2000 )
        {
            seen.erase( seen.begin(), seen.begin() + 1000 );
        }
    }
    CHECK( w.counter( QuicCounter_ReceiveDropInvalid ) > 100 );
    w.now += 20 * Second;
    quic_server_update( w.quic, w.now );
    CHECK( quic_server_connections( w.quic ) == 0 );
}

static void test_many()
{
    World w;
    std::vector<std::unique_ptr<QuicTestClient>> clients;
    std::vector<QuicTestClient *> all;
    for ( int i = 0; i < 60; i++ )
    {
        clients.push_back( std::make_unique<QuicTestClient>( 0x0A000100u + uint32_t( i ), 4000, w.now ) );
        all.push_back( clients.back().get() );
    }
    for ( int round = 0; round < 200; round++ )
    {
        w.now += 10 * Millisecond;
        w.exchange( all );
    }
    CHECK( w.open.size() == 60 );
    // half leave and others take their places, many times over
    for ( int turn = 0; turn < 10; turn++ )
    {
        for ( size_t i = size_t( turn % 2 ); i < 60; i += 2 )
        {
            clients[i]->close( [&]( const uint8_t * data, size_t bytes )
                               { w.toServer( *clients[i], data, bytes ); } );
            clients[i] = std::make_unique<QuicTestClient>( 0x0A000100u + uint32_t( i ), uint16_t( 4001 + turn ), w.now );
            all[i] = clients[i].get();
        }
        for ( int round = 0; round < 100; round++ )
        {
            w.now += 10 * Millisecond;
            w.exchange( all );
        }
        CHECK( w.open.size() == 60 && quic_server_connections( w.quic ) == 60 && quic_server_sessions( w.quic ) == 60 );
    }
    CHECK( w.closed.size() == 300 && w.begun.size() == 60 );
}

static void test_certificate_change()
{
    World w;
    QuicTestClient before( 0x0A000002, 1, w.now );
    CHECK( w.connect( before ) );
    PacketIoAddress address = {};
    address.ipv6.sin6_family = AF_INET6;
    address.ipv6.sin6_addr.s6_addr[15] = 1;
    char error[QUIC_ERROR_BYTES];
    QuicCertificate * next = quic_certificate_create( address, 1800000000, error );
    CHECK( next && quic_server_set_certificate( w.quic, next, error ) );
    uint8_t pin[32];
    quic_certificate_sha256( next, pin );
    quic_certificate_destroy( next );
    QuicTestClient after( 0x0A000002, 2, w.now );
    CHECK( w.connect( after ) && memcmp( pin, after.certificate, 32 ) == 0 && memcmp( pin, before.certificate, 32 ) != 0 );
    const std::string up = "up";
    w.exchange( { &before }, &up );
    CHECK( w.heard.size() == 1 && w.open.size() == 2 );
}

// As a cloud's: an RSA certificate for the machine's name, and two above it. Text, with the key

static std::string named_pem( const char * name, uint8_t sha256[32], bool otherKey = false )
{
    static EVP_PKEY * keys[2];
    for ( EVP_PKEY *& key : keys )
    {
        if ( !key )
        {
            RSA * rsa = RSA_new();
            BIGNUM * e = BN_new();
            BN_set_word( e, RSA_F4 );
            RSA_generate_key_ex( rsa, 2048, e, nullptr );
            BN_free( e );
            key = EVP_PKEY_new();
            EVP_PKEY_assign_RSA( key, rsa );
        }
    }
    BIO * out = BIO_new( BIO_s_mem() );
    for ( int i = 0; i < 3; i++ )
    {
        X509 * x509 = X509_new();
        X509_set_version( x509, X509_VERSION_3 );
        ASN1_INTEGER_set( X509_get_serialNumber( x509 ), i + 1 );
        ASN1_TIME_set( X509_getm_notBefore( x509 ), 1800000000 );
        ASN1_TIME_set( X509_getm_notAfter( x509 ), 1810000000 );
        X509_set_pubkey( x509, keys[0] );
        X509V3_CTX context;
        X509V3_set_ctx( &context, x509, x509, nullptr, nullptr, 0 );
        const std::string names = i ? std::string( "DNS:signer.test,URI:http://" ) + std::string( 700, 'a' ) : std::string( "DNS:" ) + name;
        X509_EXTENSION * extension = X509V3_EXT_nconf_nid( nullptr, &context, NID_subject_alt_name, names.c_str() );
        X509_add_ext( x509, extension, -1 );
        X509_EXTENSION_free( extension );
        X509_sign( x509, keys[0], EVP_sha256() );
        PEM_write_bio_X509( out, x509 );
        uint8_t * der = nullptr;
        const int bytes = i2d_X509( x509, &der );
        if ( i == 0 )
        {
            SHA256( der, size_t( bytes ), sha256 );
        }
        OPENSSL_free( der );
        X509_free( x509 );
    }
    PEM_write_bio_PKCS8PrivateKey( out, keys[otherKey], nullptr, nullptr, 0, nullptr, nullptr );
    const uint8_t * text;
    size_t bytes;
    BIO_mem_contents( out, &text, &bytes );
    const std::string pem( (const char *) text, bytes );
    BIO_free( out );
    return pem;
}

static void test_named_certificate()
{
    char error[QUIC_ERROR_BYTES];
    uint8_t named[32], pinned[32], other[32];
    const std::string pem = named_pem( "gateway.play.test", named );
    const auto load = [&]( const char * name, const std::string & text )
    { return quic_certificate_load( name, text.data(), int( text.size() ), error ); };
    CHECK( !load( "gateway.play.test", "" ) && strstr( error, "no certificate" ) );
    CHECK( !load( "gateway.play.test", pem.substr( 0, pem.find( "-----BEGIN PRIVATE" ) ) ) && strstr( error, "no key" ) );
    CHECK( !load( "gateway.play.test", named_pem( "gateway.play.test", other, true ) ) && strstr( error, "another certificate's" ) );
    CHECK( !load( "play.test", pem ) && strstr( error, "another name" ) );
    QuicCertificate * certificate = load( "gateway.play.test", pem );
    CHECK( certificate );

    World w;
    w.carries = 1200;
    CHECK( quic_server_set_named_certificate( w.quic, certificate, error ) );
    quic_certificate_destroy( certificate );    // the server has its own
    uint16_t port = 1;
    const auto visit = [&]( const char * name, const uint8_t * sha256, int signers )
    {
        QuicTestClient client( 0x0A000002, port++, w.now, 1200, name );
        CHECK( w.connect( client ) );
        CHECK( memcmp( client.certificate, sha256, 32 ) == 0 && client.signers == signers );
        client.close( [&]( const uint8_t * data, size_t bytes )
                      { w.toServer( client, data, bytes ); } );
    };
    quic_certificate_sha256( w.certificate, pinned );
    for ( int round = 0; round < 2; round++ )
    {
        visit( "gateway.play.test", named, 2 );
        visit( "Gateway.PLAY.test", named, 2 );
        visit( nullptr, pinned, 0 );
        visit( "play.test", pinned, 0 );

        PacketIoAddress address = {};           // and it stays when the other one is renewed
        address.ipv4.sin_family = AF_INET;
        QuicCertificate * next = quic_certificate_create( address, 1800000000, error );
        CHECK( next && quic_server_set_certificate( w.quic, next, error ) );
        quic_certificate_sha256( next, pinned );
        quic_certificate_destroy( next );
    }
    CHECK( w.counter( QuicCounter_SessionsOpened ) == 8 && w.counter( QuicCounter_SessionsNamed ) == 4 );
}

int main()
{
    const struct
    {
        const char * name;
        void ( *run )();
    } tests[] = {
        { "round trips", test_round_trips },
        { "hello out of order", test_hello_out_of_order },
        { "session", test_session },
        { "refused", test_refused },
        { "rate under loss", test_rate_under_loss },
        { "streams without end", test_streams_without_end },
        { "silent client", test_silent_client },
        { "steady state allocates nothing", test_steady_state_allocates_nothing },
        { "migration", test_migration },
        { "path size", test_path_size },
        { "key update", test_key_update },
        { "flood", test_flood },
        { "joins through a flood", test_joins_through_a_flood },
        { "full and draining", test_full_and_draining },
        { "turned away", test_turned_away },
        { "seal", test_seal },
        { "one datagram a packet", test_one_datagram_a_packet },
        { "no trains", test_no_trains },
        { "lost goodbye", test_lost_goodbye },
        { "log", test_log },
        { "farewell", test_farewell },
        { "our farewell", test_our_farewell },
        { "garbage", test_garbage },
        { "many", test_many },
        { "certificate change", test_certificate_change },
        { "named certificate", test_named_certificate },
    };
    for ( const auto & test : tests )
    {
        const int before = failures;
        test.run();
        printf( "%-32s %s\n", test.name, failures == before ? "ok" : "FAILED" );
        fflush( stdout );
    }
    return failures ? 1 : 0;
}
