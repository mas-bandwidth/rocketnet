/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// TLC follows the walk through proofs/tla/QuicConnectionsTrace.tla

// Real clients come, play and go at random on one QuicServer of 3 places, and the layer above refuses and closes as it
// likes, with old names too. Each step is written out for TLC to hold to proofs/tla/QuicConnections.tla
// (gateway/test/trace_quic_connections.sh). One call of the server can be several steps. The state is that of the last.
//
//   QuicConnectionsWalk <calls> <seed> > trace.ndjson

#include "../core/quic_server.cpp"            // its private state is what is compared
#include "quic_test_client.h"

#include <map>
#include <memory>
#include <set>

static uint64_t seed;
static uint32_t below( uint32_t n )
{
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return uint32_t( seed >> 33 ) % n;
}

static const int Places = 3;
static QuicServer * quic;
static std::vector<std::string> steps;                  // of the call in progress
static std::vector<QuicSession> names;                  // given to the layer above, numbered from 1
static std::vector<std::vector<uint8_t>> to_clients;
static std::vector<PacketIoAddress> to_address;
static uint8_t train_bytes[24000];

static int number_of( QuicSession session )
{
    return int( std::find( names.begin(), names.end(), session ) - names.begin() ) + 1;
}

static void step( const std::string & text ) { steps.push_back( text ); }

static void close_one( QuicSession session )
{
    quic_server_close( quic, session );
    step( "\"close\", \"connection\": " + std::to_string( number_of( session ) ) );
}

static void print()
{
    for ( size_t i = 0; i < steps.size(); i++ )
    {
        printf( "{\"op\": %s, \"last\": %s, \"places\": [", steps[i].c_str(), i + 1 == steps.size() ? "true" : "false" );
        std::vector<bool> used( Places );
        for ( int j = 0; j < quic->numActive; j++ )
        {
            used[size_t( quic->activeList[j] )] = true;
        }
        for ( int s = 0; s < Places; s++ )
        {
            const Connection & c = quic->connections[s];
            printf( "%s[", s ? ", " : "" );
            if ( used[size_t( s )] )
            {
                printf( "%d, %d, %d, %d", c.handshake, c.opened, c.counted, c.forgotten );
            }
            printf( "]" );
        }
        const auto list = []( const char * name, const int * values, int count )
        {
            printf( ", \"%s\": [", name );
            for ( int j = 0; j < count; j++ )
            {
                printf( "%s%d", j ? ", " : "", values[j] );
            }
            printf( "]" );
        };
        printf( "]" );
        list( "generation", (const int *) quic->generations, Places );
        list( "free", quic->freeList, quic->numFree );
        list( "active", quic->activeList, quic->numActive );
        printf( ", \"handshakes\": %d, \"sessions\": %d, \"closing\": %d}\n", quic->numHandshakes, quic->numSessions, quic->numClosing );
    }
    steps.clear();
}

// One call of the server can end some connections, begin others and more. Ends are seen by the generations, in the order
// the places came to the free stack, whenever the layer above hears something and when the call is over

static std::map<int, uint32_t> living;                  // places and generations, as the steps so far have it
static std::set<int> shaking;

static void note_ends( int taken )
{
    std::vector<int> stack( quic->freeList, quic->freeList + quic->numFree );
    if ( taken >= 0 )
    {
        stack.push_back( taken );
    }
    for ( const int s : stack )
    {
        if ( living.count( s ) && quic->generations[s] != living[s] )
        {
            step( "\"end\", \"place\": " + std::to_string( s ) );
            living.erase( s );
            shaking.erase( s );
        }
    }
}

static void note_shaken( int s )
{
    if ( shaking.erase( s ) )
    {
        step( "\"shaken\", \"place\": " + std::to_string( s ) );
    }
}

static void call( const std::function<void()> & what )
{
    what();
    note_ends( -1 );
    for ( const auto & [s, generation] : std::map<int, uint32_t>( living ) )
    {
        if ( !quic->connections[s].handshake )
        {
            note_shaken( s );
        }
    }
    print();
}

int main( int argc, char ** argv )
{
    if ( argc != 3 )
    {
        fprintf( stderr, "usage: QuicConnectionsWalk <calls> <seed>\n" );
        return 2;
    }
    seed = uint64_t( atoll( argv[2] ) );

    char error[QUIC_ERROR_BYTES];
    PacketIoAddress local = {};
    local.ipv4.sin_family = AF_INET;
    QuicCertificate * certificate = quic_certificate_create( local, 1700000000, error );
    QuicConfig config;
    config.max_connections = Places;
    config.max_handshakes = config.retry_handshakes = 2;
    config.idle_seconds = 3;
    config.handshake_seconds = 2;
    QuicEvents events = {};
    events.begin = []( void *, QuicSession session, const PacketIoAddress & )
    {
        const bool yes = below( 6 ) != 0;
        const int place = quic_session_index( session );
        note_ends( place );
        if ( yes )
        {
            living[place] = quic->generations[place];
            shaking.insert( place );
        }
        names.push_back( session );
        step( std::string( "\"accept\", \"yes\": " ) + ( yes ? "true" : "false" ) );
        return yes;
    };
    events.crowded = []( void *, const PacketIoAddress & )
    { return false; };
    events.welcome = []( void * )
    { return 100; };
    events.open = []( void *, QuicSession session, const char *, int, const char *, int, int * )
    {
        const uint32_t what = below( 9 );
        note_ends( -1 );
        note_shaken( quic_session_index( session ) );
        if ( what == 8 )
        {
            return 0;                   // no place yet
        }
        if ( what == 0 )
        {
            return 403;
        }
        if ( what == 1 )
        {
            close_one( session );
        }
        else if ( what == 2 )
        {
            close_one( names[below( uint32_t( names.size() ) )] );             // the quietest gives way to one who joins
        }
        step( "\"open\", \"place\": " + std::to_string( quic_session_index( session ) ) );
        return 200;
    };
    events.datagram = []( void *, QuicSession session, int, const uint8_t *, int )
    {
        if ( below( 60 ) == 0 )
        {
            close_one( session );
        }
    };
    events.close = []( void *, QuicSession, QuicClose ) {};
    QuicOutput output = {};
    output.begin = []( void *, int, PacketIoTrain * train )
    { train->data = train_bytes; train->capacity = sizeof( train_bytes ); return true; };
    output.commit = []( void *, PacketIoTrain *, const PacketIoAddress & to, int bytes, int segment, int64_t )
    {
        for ( int i = 0; i < bytes; i += segment )
        {
            to_clients.emplace_back( train_bytes + i, train_bytes + std::min( bytes, i + segment ) );
            to_address.push_back( to );
        }
        return true;
    };
    output.abort = []( void *, PacketIoTrain * ) {};
    quic = quic_server_create( config, certificate, events, output, error );
    if ( !quic )
    {
        return 1;
    }

    step( "\"init\"" );
    print();
    int64_t now = 1000 * SECOND;
    std::vector<std::unique_ptr<QuicTestClient>> clients;
    uint16_t port = 1000;
    const std::string input( 60, 'i' );
    const int calls = atoi( argv[1] );
    for ( int i = 0; i < calls; i++ )
    {
        const uint32_t what = below( 40 );
        if ( i == calls - calls / 20 )
        {
            quic_server_drain( quic );
            step( "\"drain\"" );
            print();
        }
        else if ( what < 4 && clients.size() < 5 )
        {
            clients.push_back( std::make_unique<QuicTestClient>( 0x0A000002, port++, now ) );
        }
        else if ( what == 4 && !clients.empty() )
        {
            clients.erase( clients.begin() + below( uint32_t( clients.size() ) ) );             // without a word
        }
        else if ( what == 5 && !clients.empty() )
        {
            QuicTestClient & leaving = *clients[below( uint32_t( clients.size() ) )];
            leaving.now = now;
            leaving.close( [&]( const uint8_t * data, size_t bytes )
                           {
                std::vector<uint8_t> copy( data, data + bytes );
                PacketIoAddress from = {};
                from.ipv4 = leaving.from;
                call( [&]() { quic_server_receive( quic, copy.data(), int( bytes ), from, now ); } ); } );
        }
        else if ( what == 6 && !names.empty() )
        {
            const QuicSession session = names[names.size() - 1 - below( std::min<uint32_t>( 5, uint32_t( names.size() ) ) )];
            for ( uint32_t times = 1 + below( 2 ); times > 0; times-- )
            {
                close_one( session );
                print();
            }
        }
        else
        {
            now += what == 7 ? 700 * NGTCP2_MILLISECONDS : 5 * NGTCP2_MILLISECONDS;
            for ( const auto & client : clients )
            {
                client->now = now;
                client->write( [&]( const uint8_t * data, size_t bytes )
                               {
                    std::vector<uint8_t> copy( data, data + bytes );
                    PacketIoAddress from = {};
                    from.ipv4 = client->from;
                    call( [&]() { quic_server_receive( quic, copy.data(), int( bytes ), from, now ); } ); }, client->status == 200 && !client->sessionEnded ? &input : nullptr );
            }
            call( [&]()
                  { quic_server_answer( quic, now ); } );
            call( [&]()
                  { quic_server_update( quic, now ); } );
            std::vector<std::vector<uint8_t>> packets;
            std::vector<PacketIoAddress> addresses;
            packets.swap( to_clients );
            addresses.swap( to_address );
            for ( size_t p = 0; p < packets.size(); p++ )
            {
                for ( const auto & client : clients )
                {
                    if ( client->from.sin_port == addresses[p].ipv4.sin_port )
                    {
                        client->receive( packets[p].data(), packets[p].size() );
                    }
                }
            }
        }
    }
    quic_server_destroy( quic );
    quic_certificate_destroy( certificate );
    return 0;
}
