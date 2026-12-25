/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// TLC follows the walk through proofs/tla/BundleHelloTrace.tla

// The gateway's end of the bundle hello, against a server that says anything at any time, written out event by event for
// TLC to hold to proofs/tla/BundleHello.tla (gateway/test/trace_bundle_hello.sh). Time in quarters of a second.
//
//   BundleHelloWalk <steps> <seed> > trace.ndjson

#include "fake_kernel.h"
#include "gateway_core.h"

#include <stdio.h>
#include <string>

static const int64_t Quarter = 250000000;
static int64_t now_is = 1000 * Quarter;

struct NoQuic : public Quic
{
    void Receive( const PacketIoDatagram *, int, int64_t ) override {}
    int Seal( int, const PlayerDatagram *, int, uint8_t *, int, QuicPackets * ) override { return 0; }
    void Close( int, int, const char * ) override {}
    int64_t Update( int64_t ) override { return Quarter; }
};

struct GatewayCoreTest
{
    static void print( const GatewayCore & core, const std::string & op, uint32_t own )
    {
        printf( "{\"op\": %s, \"own\": %u, \"sends\": %s, \"last\": %u}\n", op.c_str(), own, core.m_confirmed ? "true" : "false", core.m_serverRun );
    }
};

int main( int argc, char ** argv )
{
    if ( argc != 3 )
    {
        fprintf( stderr, "usage: BundleHelloWalk <steps> <seed>\n" );
        return 2;
    }
    uint64_t random = (uint64_t) atoll( argv[2] );
    const auto below = [&random]( uint32_t n )
    { random = random * 6364136223846793005ull + 1442695040888963407ull; return (uint32_t) ( random >> 33 ) % n; };

    const uint32_t own = 1;
    GatewayConfig config;
    config.players = 2;
    config.hellos = 2;
    config.sockets = 4;
    config.bundles = own;
    PacketIoConfig io;
    io.public_sockets = 1;
    io.receive_buffers = 4;
    io.players = config.players;
    io.game.ipv4.sin_family = AF_INET;
    io.game_sockets = config.sockets;
    io.game_receive_buffers = 8;
    io.server_bundle_port = 47999;
    FakeKernel kernel( io );
    Admission admission( 10, "" );
    GatewayCore core( config, kernel.core, &admission, []()
                      { return GatewayTime{ now_is, now_is }; } );
    NoQuic quic;
    core.SetQuic( &quic );
    GatewayCoreTest::print( core, "\"init\"", 0 );
    core.Update( 0 );
    GatewayCoreTest::print( core, "\"start\"", own );

    for ( int step = 0; step < atoi( argv[1] ); step++ )
    {
        const uint32_t what = below( 10 );
        FakeRun run;
        run.socket = config.sockets + (int) below( 3 );
        if ( what < 6 )
        {
            now_is += Quarter;
            core.Update( 0 );
            GatewayCoreTest::print( core, "\"tick\"", own );
            continue;
        }
        if ( what == 6 )
        {
            run.error = ECONNREFUSED;
            kernel.game.push_back( run );
            core.Update( 0 );
            core.Update( 0 );
            GatewayCoreTest::print( core, "\"refused\"", own );
            continue;
        }
        ServerBundleHello hello;
        hello.version = below( 8 ) ? SERVER_BUNDLE_VERSION : SERVER_BUNDLE_VERSION + 1;
        hello.run = 2 + below( 3 );
        hello.heard = below( 4 ) ? own : below( 6 ) * 7;
        run.payload.resize( SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES );
        server_bundle_write_hello( run.payload.data(), hello );
        GatewayCoreTest::print( core, "\"put\", \"version\": " + std::to_string( hello.version ) + ", \"run\": " + std::to_string( hello.run ) + ", \"heard\": " + std::to_string( hello.heard ), own );
        kernel.game.push_back( run );
        core.Update( 0 );
        core.Update( 0 );
        GatewayCoreTest::print( core, "\"hear\"", own );
    }
    return 0;
}
