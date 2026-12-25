/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The C++ gateway gives the Go gateway's answers to grants and joins: replays gateway/test/admission_cases.txt,
// which gateway/door/admission_cases_test.go writes and replays too. No clock: the cases say how it goes.
//
//   AdmissionTest <admission_cases.txt>

#include "admission.h"

#include <fstream>
#include <map>
#include <sstream>
#include <stdio.h>
#include <string>
#include <vector>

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

static std::string from_hex( const std::string & text )
{
    std::string bytes;
    for ( size_t i = 0; i + 1 < text.size(); i += 2 )
    {
        bytes += (char) std::stoi( text.substr( i, 2 ), nullptr, 16 );
    }
    return bytes;
}

static void test_cases( const char * path )
{
    std::ifstream file( path );
    Admission admission( 4, "192.0.2.1:40000" );
    int64_t now = 946684800ll * 1000000000;         // where the Go test's clock starts: 1 January 2000
    std::map<std::string, int> seen;
    std::string line;
    int number = 0;

    while ( std::getline( file, line ) )
    {
        number++;
        const size_t last = line.rfind( ' ' );
        const int expected = std::stoi( line.substr( last + 1 ) );
        std::istringstream in( line.substr( 0, last ) );
        std::string op, first;
        in >> op >> first;
        int answer = 0;

        TransportHandle handle = {};
        const bool good = transport_handle_read( first.c_str(), first.size(), &handle );

        if ( op == "sleep" )
        {
            now += std::stoll( first ) * 1000000;
        }
        else if ( op == "grant" )
        {
            const std::string body = from_hex( first.substr( 1 ) );
            answer = admission.Install( body.data(), body.size(), now );
        }
        else if ( op == "admit" )
        {
            std::string kind;
            int count, lane;
            in >> kind >> count >> lane;
            const Transport transport = kind == "wt" ? Transport::WebTransport : kind == "ws" ? Transport::WebSocket
                                                                                              : Transport::Http;
            answer = good && admission.Admit( handle, transport, count, lane, now );
        }
        else if ( op == "open" )
        {
            int lanes;
            in >> lanes;
            CHECK( good && admission.OpenGroup( handle, lanes ) );
        }
        else if ( op == "close" )
        {
            admission.CloseGroup( handle );
        }
        else
        {
            CHECK( !"an operation the test does not know" );
        }

        if ( answer != expected )
        {
            printf( "FAILED line %d: %s: got %d\n", number, line.c_str(), answer );
            failures++;
            return;
        }
        seen[op + " " + line.substr( last + 1 )]++;
    }

    // the file has every answer, many times over

    for ( const char * answer : { "grant 204", "grant 400", "grant 409", "grant 503", "admit 0", "admit 1", "open 0", "close 0" } )
    {
        CHECK( seen[answer] >= 5 );
    }
}

// every player comes back at once, twice within a minute, each with a second try

static void test_everybody_returns()
{
    const int players = 1000;
    Admission admission( players, "192.0.2.1:40000" );
    int64_t now = 1700000000ll * 1000000000;
    uint64_t next = 1;
    std::vector<TransportHandle> old;
    for ( int wave = 0; wave < 3; wave++ )
    {
        std::vector<TransportHandle> handles;
        for ( int i = 0; i < 2 * players; i++, next += 4 )
        {
            const GrantHandles grant = { { 1, next }, { 1, next + 1 }, { 1, next + 2 }, { 1, next + 3 } };
            CHECK( admission.Install( grant, 64, now, now + 30ll * 1000000000 ) == 204 );
            handles.push_back( grant.wt );
        }
        for ( const TransportHandle & handle : handles )
        {
            CHECK( admission.Check( handle, Transport::WebTransport, 1, 0, now ) );
            CHECK( admission.Admit( handle, Transport::WebTransport, 1, 0, now ) );
            CHECK( !admission.Check( handle, Transport::WebTransport, 1, 0, now ) );
            CHECK( !admission.Admit( handle, Transport::WebTransport, 1, 0, now ) );
        }
        for ( const TransportHandle & handle : old )
        {
            CHECK( !admission.Admit( handle, Transport::WebTransport, 1, 0, now ) );
        }
        old = handles;
        now += 20ll * 1000000000;
    }

    // and there is an end to it

    now += 60ll * 1000000000;
    int installed = 0;
    for ( int i = 0; i < 5 * players; i++, next += 4 )
    {
        installed += admission.Install( { { 1, next }, { 1, next + 1 }, { 1, next + 2 }, { 1, next + 3 } }, 64, now, now + 30ll * 1000000000 ) == 204;
    }
    CHECK( installed == ADMISSION_WAVES * players );
}

static void test_places()
{
    Admission admission( 2, "192.0.2.1:40000" );
    const auto take = [&]( uint64_t address, bool room = true )
    { return admission.TakePlace( address, 2, room ); };
    CHECK( take( 1, false ) == AdmissionPlace::Full && take( 1 ) == AdmissionPlace::Taken && take( 1 ) == AdmissionPlace::Taken );
    CHECK( take( 1 ) == AdmissionPlace::Address && take( 2 ) == AdmissionPlace::Full );
    admission.GivePlace( 1 );
    CHECK( admission.Players() == 1 && take( 2 ) == AdmissionPlace::Taken && take( 1 ) == AdmissionPlace::Full );

    CHECK( admission.TakeHello( 1, 2 ) && admission.TakeHello( 1, 2 ) && !admission.TakeHello( 1, 2 ) && admission.TakeHello( 3, 2 ) );
    admission.GiveHello( 1 );
    CHECK( admission.TakeHello( 1, 2 ) && !admission.TakeHello( 1, 2 ) );

    // a wish is heard for a fifth of a second and met once. There are only so many, and nobody's is lost for long

    uint64_t wanted[ADMISSION_WISHES];
    const int64_t now = 1000000000;
    CHECK( admission.NeighboursWanted( wanted, now ) == 0 );
    admission.WantNeighbour( 7, now );
    admission.WantNeighbour( 7, now + 1 );
    CHECK( admission.NeighboursWanted( wanted, now + 1 ) == 1 && wanted[0] == 7 );
    CHECK( !admission.MeetNeighbour( 8 ) && admission.MeetNeighbour( 7 ) && !admission.MeetNeighbour( 7 ) );
    for ( int i = 0; i < 2 * ADMISSION_WISHES; i++ )
    {
        admission.WantNeighbour( 100 + (uint64_t) i, now + 2 );
    }
    CHECK( admission.NeighboursWanted( wanted, now + 2 ) == ADMISSION_WISHES );
    CHECK( admission.NeighboursWanted( wanted, now + 3 + ADMISSION_WISH_TIME ) == 0 );
    admission.WantNeighbour( 9, now + 3 + ADMISSION_WISH_TIME );
    CHECK( admission.NeighboursWanted( wanted, now + 3 + ADMISSION_WISH_TIME ) == 1 && wanted[0] == 9 );
}

static void test_query()
{
    TransportHandle handle;
    const std::string good = "group=0123456789abcdef0123456789abcdef";
    CHECK( transport_handle_from_query( good.c_str(), good.size(), &handle ) );
    CHECK( handle.high == 0x0123456789abcdefull && handle.low == 0x0123456789abcdefull );
    for ( const std::string & bad : { std::string(), good + "0", good.substr( 0, 37 ), std::string( "GROUP=0123456789abcdef0123456789abcdef" ), std::string( "group=0123456789ABCDEF0123456789abcdef" ) } )
    {
        CHECK( !transport_handle_from_query( bad.c_str(), bad.size(), &handle ) );
    }
}

int main( int argc, char ** argv )
{
    test_cases( argc > 1 ? argv[1] : "gateway/test/admission_cases.txt" );
    test_everybody_returns();
    test_places();
    test_query();
    printf( failures ? "admission_test: %d FAILED\n" : "admission_test: passed\n", failures );
    return failures ? 1 : 0;
}
