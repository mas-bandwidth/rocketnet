/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// TLC follows the walk through proofs/tla/GatewayPlacesTrace.tla

// Players of two addresses come, fall silent, speak and leave at random on two cores that share one Admission, written out
// event by event for TLC to hold to proofs/tla/GatewayPlaces.tla (gateway/test/trace_gateway_places.sh).
//
//   gateway_places_walk <sessions> <seed> > trace.ndjson

#include "fake_kernel.h"
#include "gateway_core.h"

#include <algorithm>
#include <memory>
#include <stdio.h>
#include <string>
#include <vector>

static const int64_t Second = 1000000000;
static int64_t now_is = 1000 * Second;
static const int Players = 3, PerAddress = 2;

struct Walk;

struct NoQuic : public Quic
{
    Walk * walk = nullptr;
    void Receive( const PacketIoDatagram *, int, int64_t ) override {}
    int Seal( int, const PlayerDatagram *, int, uint8_t *, int, QuicPackets * ) override { return 0; }
    void Close( int connection, int, const char * ) override;
    int64_t Update( int64_t ) override { return Second; }
};

struct One
{
    int core;
    int address;
    uint64_t session;
    const char * state;                     // as the model has it
    bool silent;
    std::string query;
};

struct GatewayCoreTest
{
    // he said something so long ago that he gives way, or a moment ago. Everybody here is in the game

    static void set( GatewayCore * core, uint64_t session, bool silent )
    {
        GatewayCore::Session * s = core->Find( session );
        s->taken = true;
        s->kept = INT64_MAX;
        s->deadline = silent ? now_is + 10 * Second : now_is + 1000000 * Second;
    }
    static void sweep( GatewayCore * core )
    {
        core->Tell();
        core->Sweep();
    }
    static void tell( GatewayCore * core ) { core->Tell(); }
};

struct Walk
{
    std::vector<One> all;
    std::vector<int> closed;                // by the core, since last asked
    void print( const std::string & op ) const
    {
        printf( "{\"op\": %s, \"state\": [", op.c_str() );
        for ( size_t i = 0; i < all.size(); i++ )
        {
            printf( "%s\"%s\"", i ? ", " : "", all[i].state );
        }
        printf( "], \"silent\": [" );
        for ( size_t i = 0; i < all.size(); i++ )
        {
            printf( "%s%s", i ? ", " : "", all[i].silent ? "true" : "false" );
        }
        printf( "]}\n" );
    }
};

void NoQuic::Close( int connection, int, const char * )
{
    walk->closed.push_back( connection );
}

int main( int count, char ** arguments )
{
    if ( count != 3 )
    {
        fprintf( stderr, "usage: gateway_places_walk <sessions> <seed>\n" );
        return 2;
    }
    const int sessions = atoi( arguments[1] );
    uint64_t random = (uint64_t) atoll( arguments[2] );
    const auto below = [&random]( uint32_t n )
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (int) ( (uint32_t) ( random >> 33 ) % n ); };

    GatewayConfig config;
    config.players = Players;
    config.hellos = 64;
    config.hellos_per_address = 64;
    config.sockets = 9;
    config.socket_rest = 0;
    config.players_per_address = PerAddress;
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 4;
    io.players = config.players;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 8;

    Admission admission( Players, "192.0.2.1:40000" );
    Walk walk;
    FakeKernel kernels[2] = { FakeKernel( io ), FakeKernel( io ) };
    NoQuic quic[2];
    std::unique_ptr<GatewayCore> cores[2];
    for ( int i = 0; i < 2; i++ )
    {
        cores[i] = std::make_unique<GatewayCore>( config, kernels[i].core, &admission, []()
                                                  { return GatewayTime{ now_is, now_is }; } );
        quic[i].walk = &walk;
        cores[i]->SetQuic( &quic[i] );
    }
    walk.all.resize( (size_t) sessions, One{ 0, 0, 0, "new", false, "" } );
    walk.print( "\"init\"" );

    const auto number = []( int i )
    { return std::to_string( i + 1 ); };
    bool full = false;                      // somebody waits for anybody's place, not for a neighbour's
    for ( int next = 0, step = 0; step < sessions * 12; step++ )
    {
        const int what = below( 10 );
        const int recent = next ? next - 1 - below( (uint32_t) std::min( next, 7 ) ) : 0;
        One * one = &walk.all[(size_t) recent];
        GatewayCore * core = cores[one->core].get();
        if ( what < 2 && next < sessions )
        {
            One * s = &walk.all[(size_t) next];
            s->core = below( 2 );
            s->address = below( 3 ) == 0;
            PacketIoAddress from = {};
            from.ipv4.sin_family = AF_INET;
            from.ipv4.sin_addr.s_addr = htonl( 0x01010101 + (uint32_t) s->address );
            GrantHandles handles;
            const uint64_t h = (uint64_t) ( next + 1 ) * 4;
            handles = { { 0, h }, { 0, h + 1 }, { 0, h + 2 }, { 0, h + 3 } };
            now_is += Second;               // nobody asks any more who asked before, and old grants end
            walk.print( "\"tick\"" );
            full = false;
            for ( const One & other : walk.all )
            {
                if ( std::string( other.state ) == "playing" )
                {
                    GatewayCoreTest::set( cores[other.core].get(), other.session, other.silent );
                }
            }
            GatewayCoreTest::tell( cores[0].get() );
            GatewayCoreTest::tell( cores[1].get() );
            admission.Install( handles, 64, now_is, now_is + 8 * Second );
            char query[64];
            snprintf( query, sizeof( query ), "group=%016llx%016llx", 0ull, (unsigned long long) h );
            s->query = query;
            s->session = cores[s->core]->Hello( next, from );
            if ( s->session == GATEWAY_NO_SESSION )
            {
                fprintf( stderr, "a hello was refused\n" );
                return 1;
            }
            s->state = "hello";
            next++;
            walk.print( "\"hello\", \"s\": " + number( next - 1 ) + ", \"core\": \"" + ( s->core ? "two" : "one" ) + "\", \"from\": \"" + ( s->address ? "b" : "a" ) + "\"" );
        }
        else if ( what < 5 && std::string( one->state ) == "hello" )
        {
            walk.closed.clear();
            const auto neighbours = std::count_if( walk.all.begin(), walk.all.end(), [&]( const One & other )
                                                   { return std::string( other.state ) == "playing" && other.address == one->address; } );
            const int status = core->Join( one->session, one->query.data(), one->query.size(), true );
            int gone = recent;
            for ( const int i : walk.closed )
            {
                gone = i;
                walk.all[(size_t) i].state = "gone";
            }
            if ( status == 200 )
            {
                one->state = "playing";
                GatewayCoreTest::set( core, one->session, false );
            }
            else if ( status != 0 )         // he waited too long
            {
                core->Gone( one->session );
                one->state = "gone";
                walk.print( "\"leave\", \"s\": " + number( recent ) );
                continue;
            }
            full |= status == 0 && neighbours < PerAddress;
            walk.print( "\"join\", \"s\": " + number( recent ) + ", \"ok\": " + ( status == 200 ? "true" : "false" ) + ", \"gone\": " + number( gone ) );
        }
        else if ( what < 7 && std::string( one->state ) == "playing" )
        {
            one->silent = !one->silent;
            GatewayCoreTest::set( core, one->session, one->silent );
            walk.print( std::string( one->silent ? "\"quiet\"" : "\"speak\"" ) + ", \"s\": " + number( recent ) );
        }
        else if ( what == 7 && ( std::string( one->state ) == "playing" || std::string( one->state ) == "hello" ) )
        {
            core->Gone( one->session );
            one->state = "gone";
            walk.print( "\"leave\", \"s\": " + number( recent ) );
        }
        else if ( what > 7 )
        {
            walk.closed.clear();
            GatewayCoreTest::sweep( cores[below( 2 )].get() );
            for ( const int i : walk.closed )
            {
                One * gone = &walk.all[(size_t) i];
                const bool played = std::string( gone->state ) == "playing";
                gone->state = "gone";
                walk.print( std::string( !played ? "\"leave\"" : full ? "\"room\""
                                                                      : "\"meet\"" ) +
                            ", \"s\": " + number( i ) );
            }
        }
    }
    return 0;
}
