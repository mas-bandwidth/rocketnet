/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// TLC follows the walk through proofs/tla/GatewaySessionsTrace.tla

// Players come and go at random on one core, written out event by event for TLC to hold to
// proofs/tla/GatewaySessions.tla (gateway/test/trace_gateway_sessions.sh). 3 seats, 2 hellos, 4 sockets, time in seconds.
//
//   GatewaySessionsWalk <steps> <seed> > trace.ndjson

#include "fake_kernel.h"
#include "gateway_core.h"

#include <algorithm>
#include <map>
#include <stdio.h>
#include <string>

static const int64_t Second = 1000000000;
static const int64_t Begun = 1000 * Second;
static int64_t now_is = Begun;

struct NoQuic : public Quic
{
    std::function<void( int )> closed;
    void Receive( const PacketIoDatagram *, int, int64_t ) override {}
    int Seal( int, const PlayerDatagram *, int, uint8_t *, int, QuicPackets * ) override { return 0; }
    void Close( int connection, int, const char * ) override { closed( connection ); }
    int64_t Update( int64_t ) override { return Second; }
};

struct GatewayCoreTest
{
    static void print( const GatewayCore & core, const std::string & op )
    {
        const auto list = []( const char * name, int count, auto get )
        {
            printf( ", \"%s\": [", name );
            for ( int i = 0; i < count; i++ )
            {
                printf( "%s%s", i ? ", " : "", get( i ).c_str() );
            }
            printf( "]" );
        };
        const auto number = []( int64_t n )
        { return std::to_string( n ); };
        const auto playing = [&core]( int i )
        { return core.m_sessions[i].state == SessionState::Playing; };
        const auto rest = [&core]( int i )
        { return core.m_resting[( core.m_firstResting + i ) % core.m_config.sockets]; };
        printf( "{\"op\": %s", op.c_str() );
        list( "state", core.m_numSlots, [&]( int i )
              { return std::string( core.m_sessions[i].state == SessionState::Free ? "\"free\"" : playing( i ) ? "\"playing\""
                                                                                                               : "\"hello\"" ); } );
        list( "generation", core.m_numSlots, [&]( int i )
              { return number( core.m_sessions[i].generation ); } );
        list( "seat", core.m_numSlots, [&]( int i )
              { return number( playing( i ) ? core.m_sessions[i].seat : -1 ); } );
        list( "socket", core.m_numSlots, [&]( int i )
              { return number( playing( i ) ? core.m_sessions[i].socket : -1 ); } );
        list( "freeSlots", core.m_numFreeSlots, [&]( int i )
              { return number( core.m_freeSlots[i] ); } );
        list( "freeSeats", core.m_numFreeSeats, [&]( int i )
              { return number( core.m_freeSeats[i] ); } );
        list( "resting", core.m_numResting, [&]( int i )
              { return number( rest( i ).socket ); } );
        list( "until", core.m_numResting, [&]( int i )
              { return number( rest( i ).until ? ( rest( i ).until - Begun ) / Second : 0 ); } );
        printf( ", \"first\": %d, \"count\": %d}\n", core.m_firstResting, core.m_numResting );
    }

    static int slot_of( const GatewayCore & core, int connection )
    {
        for ( int i = 0; i < core.m_numSlots; i++ )
        {
            if ( core.m_sessions[i].state != SessionState::Free && core.m_sessions[i].connection == connection )
            {
                return i;
            }
        }
        return -1;
    }
};

int main( int argc, char ** argv )
{
    if ( argc != 3 )
    {
        fprintf( stderr, "usage: GatewaySessionsWalk <steps> <seed>\n" );
        return 2;
    }
    uint64_t random = (uint64_t) atoll( argv[2] );
    const auto below = [&random]( uint32_t n )
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t) ( random >> 33 ) % n; };

    GatewayConfig config;
    config.players = 3;
    config.hellos = 2;
    config.sockets = 4;
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 4;
    io.players = config.players;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 8;
    FakeKernel kernel( io );
    Admission admission( 1000, "192.0.2.1:40000" );
    GatewayCore core( config, kernel.core, &admission, []()
                      { return GatewayTime{ now_is, now_is }; } );
    NoQuic quic;
    core.SetQuic( &quic );

    // A connection is the number of its session. The core ends one before it tells QUIC, so the slot is
    // looked up before each update

    std::vector<uint64_t> sessions = { 0 };
    std::map<int, int> slots;
    std::map<int, int> admission_of;        // the grant each session joined with
    bool late = false;                      // the join under way is a late request: the model has no end by one
    quic.closed = [&]( int connection )
    { GatewayCoreTest::print( core, ( late ? "\"end by a late request\", \"slot\": " : "\"end\", \"slot\": " ) + std::to_string( slots[connection] ) ); };

    const int grants = 200;
    core.Update( 0 );
    GatewayCoreTest::print( core, "\"init\"" );
    PacketIoAddress from = {};
    from.ipv4.sin_family = AF_INET;

    const int steps = atoi( argv[1] );
    for ( int step = 0; step < steps; step++ )
    {
        const uint32_t what = below( 12 );
        if ( step == steps - 20 )
        {
            core.Drain( INT64_MAX );
            GatewayCoreTest::print( core, "\"drain\"" );
        }
        else if ( what < 4 )
        {
            const int number = (int) sessions.size();
            const uint64_t session = core.Hello( number, from );
            if ( session != GATEWAY_NO_SESSION )
            {
                sessions.push_back( session );
                GatewayCoreTest::print( core, "\"hello\"" );
            }
        }
        else if ( what < 8 && sessions.size() > 1 )
        {
            // one of the last few sessions, ended or not, with a grant that is good, spent or none. Or with one that a
            // player already plays on: his browser gave up on this request, and it comes all the same

            const int number = (int) sessions.size() - 1 - (int) below( std::min<uint32_t>( 4, (uint32_t) sessions.size() - 1 ) );
            int grant = (int) below( 4 ) == 0 ? 0 : 1 + (int) below( grants );
            late = false;
            const uint32_t again = below( 3 );
            for ( const auto & [player, theirs] : admission_of )
            {
                if ( again == 0 && player != number && GatewayCoreTest::slot_of( core, player ) >= 0 )
                {
                    grant = theirs;
                    late = true;
                }
            }
            GrantHandles handles;
            const uint64_t h = (uint64_t) grant * 4;
            handles = { { 0, h }, { 0, h + 1 }, { 0, h + 2 }, { 0, h + 3 } };
            static bool installed[grants + 1];
            if ( grant && !installed[grant] )
            {
                installed[grant] = admission.Install( handles, 64, now_is, INT64_MAX ) == 204;
            }
            char query[64];
            const int length = snprintf( query, sizeof( query ), "group=%016llx%016llx", 0ull, (unsigned long long) h );
            slots.clear();
            for ( int n = 1; n < (int) sessions.size(); n++ )
            {
                slots[n] = GatewayCoreTest::slot_of( core, n );
            }
            const int status = core.Join( sessions[(size_t) number], query, (size_t) length, true );
            late = false;
            if ( status == 200 )
            {
                admission_of[number] = grant;
            }
            GatewayCoreTest::print( core, "\"join\", \"session\": " + std::to_string( number ) + ", \"grant\": " + std::to_string( grant ) + ", \"status\": " + std::to_string( status ) );
        }
        else if ( what < 10 && sessions.size() > 1 )
        {
            const int number = (int) sessions.size() - 1 - (int) below( std::min<uint32_t>( 6, (uint32_t) sessions.size() - 1 ) );
            const int slot = GatewayCoreTest::slot_of( core, number );
            core.Gone( sessions[(size_t) number] );
            if ( slot >= 0 )
            {
                GatewayCoreTest::print( core, "\"end\", \"slot\": " + std::to_string( slot ) );
            }
        }
        else
        {
            const int d = 1 + (int) below( 4 );
            now_is += d * Second;
            GatewayCoreTest::print( core, "\"tick\", \"d\": " + std::to_string( d ) );
            slots.clear();
            for ( int number = 1; number < (int) sessions.size(); number++ )
            {
                slots[number] = GatewayCoreTest::slot_of( core, number );
            }
            core.Update( 0 );
        }
    }
    return 0;
}
