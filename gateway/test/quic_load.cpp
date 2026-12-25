/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// QUIC and WebTransport over the real packet I/O, by hand:
//
//   quic_load serve <ip> <port> --seconds S [--cpu N] [--burst DATAGRAMS] [--bytes B] [--wait SESSIONS]
//   quic_load client <ip> <port> --seconds S --sessions N [--threads T] [--grants 1] [--step 1] [--links 1]
//   quic_load grants <any> <any> --sessions N
//
// The whole gateway goes between gateway_load game and this client (gateway_soak.sh): rocketnet_gateway_core_lab, whose
// standard input takes what grants prints. With --grants a client uses its grant, with --step all send at the same instant.
//
// serve is one core of a gateway. It prints the certificate's SHA-256 for a browser to accept, sends each session a
// burst of datagrams 20 times a second, and sends back what it hears. From when it has --wait sessions
// it measures the core's CPU for each packet. The client is QuicTestClient, 60 datagrams a second each way in.

#include "packet_io.h"
#include "quic_server.h"
#include "quic_test_client.h"

#include <atomic>
#include <map>
#include <memory>
#include <netinet/udp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif // #ifndef UDP_SEGMENT

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

static std::map<std::string, std::string> options;

static int number( const char * name, int otherwise )
{
    const auto found = options.find( name );
    return found == options.end() ? otherwise : atoi( found->second.c_str() );
}

static int64_t clock_of( clockid_t which )
{
    timespec t;
    clock_gettime( which, &t );
    return int64_t( t.tv_sec ) * 1000000000 + t.tv_nsec;
}

static int64_t nanoseconds()
{
    return clock_of( CLOCK_MONOTONIC );
}

static PacketIoAddress address_of( const char * ip, int port )
{
    PacketIoAddress address = {};
    address.ipv4.sin_family = AF_INET;
    address.ipv4.sin_port = htons( uint16_t( port ) );
    inet_pton( AF_INET, ip, &address.ipv4.sin_addr );
    return address;
}

struct Server
{
    std::vector<QuicSession> sessions;
    std::vector<std::pair<QuicSession, std::string>> back;
    uint64_t heard = 0;
};

static int serve( const char * ip, int port )
{
    const int cpu = number( "cpu", -1 ), burst = number( "burst", 30 ), bytes = number( "bytes", 800 ), seconds = number( "seconds", 10 ), wait = number( "wait", 1 );
    char error[QUIC_ERROR_BYTES];
    PacketIoConfig io;
    io.address = address_of( ip, port );
    io.receive_buffers = 512;
    io.players = 1000;
    io.spare_trains = 256;
    PacketIo * packets = packet_io_create( io, error );
    PacketIoCore * core = packets ? packet_io_core( packets, 0 ) : nullptr;
    if ( cpu >= 0 )
    {
        cpu_set_t set;
        CPU_ZERO( &set );
        CPU_SET( size_t( cpu ), &set );
        sched_setaffinity( 0, sizeof( set ), &set );
    }
    if ( !core || !packet_io_enter( core, error ) )
    {
        printf( "%s\n", error );
        return 1;
    }

    Server server;
    QuicConfig config;
    config.max_connections = 1000;
    config.handshakes_per_second = 2000;
    config.max_handshakes = 500;
    config.retry_handshakes = 400;
    RAND_bytes( config.secret, sizeof( config.secret ) );
    QuicCertificate * certificate = quic_certificate_create( io.address, time( nullptr ), error );
    const QuicEvents events = {
        &server,
        []( void *, QuicSession, const PacketIoAddress & )
        { return true; },
        []( void *, const PacketIoAddress & )
        { return false; },
        []( void * )
        { return 100; },
        []( void * context, QuicSession session, const char * path, int pathBytes, const char * origin, int originBytes, int * player )
        {
            Server * s = static_cast<Server *>( context );
            if ( s->sessions.empty() )
            {
                printf( "session %.*s from %.*s\n", pathBytes, path, originBytes, origin );
            }
            *player = quic_session_index( session ) % 1000;
            s->sessions.push_back( session );
            fflush( stdout );
            return 200;
        },
        []( void * context, QuicSession session, int, const uint8_t * data, int size )
        {
            Server * s = static_cast<Server *>( context );
            s->heard++;
            if ( size < 64 )
            {
                s->back.emplace_back( session, std::string( (const char *) data, size_t( size ) ) );
            }
        },
        []( void * context, QuicSession session, QuicClose reason )
        {
            std::vector<QuicSession> & list = static_cast<Server *>( context )->sessions;
            for ( QuicSession & s : list )
            {
                if ( s == session )
                {
                    s = list.back();
                    list.pop_back();
                    break;
                }
            }
            printf( "closed: %d\n", int( reason ) );
            fflush( stdout );
        },
    };
    const QuicOutput output = {
        core,
        []( void * context, int player, PacketIoTrain * train )
        { return packet_io_begin( static_cast<PacketIoCore *>( context ), PacketIoChannelName_Public, player < 0 ? PACKET_IO_NO_OWNER : player, train ); },
        []( void * context, PacketIoTrain * train, const PacketIoAddress & to, int size, int segment, int64_t time )
        { return packet_io_commit( static_cast<PacketIoCore *>( context ), train, to, size, segment, time ); },
        []( void * context, PacketIoTrain * train )
        { packet_io_abort( static_cast<PacketIoCore *>( context ), train ); },
    };
    QuicServer * quic = certificate ? quic_server_create( config, certificate, events, output, error ) : nullptr;
    if ( !quic )
    {
        printf( "%s\n", error );
        return 1;
    }
    uint8_t pin[32];
    quic_certificate_sha256( certificate, pin );
    printf( "sha256 " );
    for ( uint8_t b : pin )
    {
        printf( "%02x", b );
    }
    printf( "\n" );
    fflush( stdout );

    std::vector<uint8_t> data( size_t( bytes ) * size_t( burst ) );
    RAND_bytes( data.data(), data.size() );
    std::vector<QuicPayload> payloads;
    for ( int i = 0; i < burst; i++ )
    {
        payloads.push_back( { data.data() + i * bytes, bytes } );
    }

    int64_t next = nanoseconds(), begun = 0, cpu0 = 0, until = nanoseconds() + 60000000000;
    uint64_t base[QuicCounter_Count] = {}, late = 0, ticks = 0;
    const auto pump = [&]( int64_t patience )
    {
        for ( int round = 0; round < 32; round++, patience = 0 )
        {
            PacketIoBatch batch;
            if ( !packet_io_update( core, patience, nanoseconds() - 100000000, &batch ) || !batch.num_datagrams )
            {
                break;
            }
            const int count = batch.num_datagrams;
            const PacketIoDatagram * in = batch.datagrams;
            const int64_t now = nanoseconds();
            for ( int i = 0; i < count; i++ )
            {
                quic_server_receive( quic, in[i].data, in[i].bytes, *in[i].from, now );
            }
            quic_server_answer( quic, now );
            for ( auto & [session, text] : server.back )
            {
                const QuicPayload one = { (const uint8_t *) text.data(), int( text.size() ) };
                quic_server_send( quic, session, &one, 1, now, now );
            }
            server.back.clear();
        }
    };
    for ( ;; )
    {
        int64_t now = nanoseconds();
        if ( now >= until )
        {
            break;
        }
        if ( !begun && int( server.sessions.size() ) >= wait )
        {
            begun = now + 2000000000;
            until = begun + seconds * 1000000000ll;
        }
        if ( begun && !cpu0 && now >= begun )
        {
            cpu0 = clock_of( CLOCK_THREAD_CPUTIME_ID );
            begun = now;
            late = 0;
            for ( int i = 0; i < QuicCounter_Count; i++ )
            {
                base[i] = quic_server_counter( quic, QuicCounter( i ) );
            }
        }
        const int64_t timers = quic_server_update( quic, now );
        if ( now >= next )
        {
            next += 1000000000 / 60;
            if ( now > next )
            {
                next = now;
                late++;
            }
            int since = 0;
            for ( size_t i = ticks++ % 3; i < server.sessions.size(); i += 3 )
            {
                quic_server_send( quic, server.sessions[i], payloads.data(), burst, now, nanoseconds() );
                if ( ( since += burst ) >= 1000 )
                {
                    since = 0;
                    pump( 0 );
                }
            }
            pump( 0 );
            continue;
        }
        pump( std::min( next - now, timers ) );
    }
    const double cpuUsed = double( clock_of( CLOCK_THREAD_CPUTIME_ID ) - cpu0 ), wall = double( nanoseconds() - begun );
    const auto since = [&]( QuicCounter c )
    { return double( quic_server_counter( quic, c ) - base[c] ); };
    if ( cpu0 )
    {
        printf( "sessions %d: %.0f datagrams/s out, %.0f in, %.1f packets a train, core %.0f%%, %.0f ns a packet sent, %llu late ticks\n", int( server.sessions.size() ),
                since( QuicCounter_SentDatagrams ) / wall * 1e9, since( QuicCounter_ReceivedDatagrams ) / wall * 1e9, since( QuicCounter_SentPackets ) / since( QuicCounter_SentTrains ),
                cpuUsed / wall * 100, cpuUsed / since( QuicCounter_SentPackets ), (unsigned long long) late );
    }
    for ( int i = 0; i < QuicCounter_Count; i++ )
    {
        if ( const uint64_t value = quic_server_counter( quic, QuicCounter( i ) ) )
        {
            printf( "  %-24s %llu\n", quic_server_counter_name( QuicCounter( i ) ), (unsigned long long) value );
        }
    }
    fflush( stdout );
    _exit( 0 );
}

// one player's grant. The same numbers on both sides

static std::string handle_of( int session, int choice )
{
    char text[40];
    snprintf( text, sizeof( text ), "%016x%016x", 0x77, session * 4 + choice );
    return text;
}

static int print_grants()
{
    const long long expires = (long long) time( nullptr ) + 29;
    for ( int i = 0; i < number( "sessions", 10 ); i++ )
    {
        printf( "grant %s %s %s %s %lld\n", handle_of( i, 0 ).c_str(), handle_of( i, 1 ).c_str(), handle_of( i, 2 ).c_str(), handle_of( i, 3 ).c_str(), expires );
    }
    return 0;
}

static std::atomic<uint64_t> arrived, opened, broken, refused;

// What a burst would meet on a narrow line, by the kernel's own time of each packet. The game stamps its datagrams with
// one time for all of a tick, so those of one stamp are one burst (--links 1, on one machine)

struct Links
{
    static const int Number = 6;
    static constexpr int Rate[Number] = { 8, 8, 8, 5, 5, 5 };                 // Mbit/s
    static constexpr int Queue[Number] = { 20, 30, 50, 30, 50, 100 };         // ms
    double backlog[Number] = {};                                                // bytes
    int64_t last = 0, stamp = 0, first = 0, latest = 0;
    int packets = 0, lost[Number] = {};
};
static std::atomic<uint64_t> bursts, link_whole[Links::Number], link_two[Links::Number];
static std::atomic<uint64_t> delay_first[400], delay_last[400];         // tenths of a millisecond

static void count_burst( Links * l )
{
    if ( l->packets >= 10 )                 // not a small packet that came alone
    {
        bursts++;
        for ( int i = 0; i < Links::Number; i++ )
        {
            link_whole[i] += l->lost[i] == 0;
            link_two[i] += l->lost[i] <= 2;
        }
        delay_first[std::clamp<int64_t>( ( l->first - l->stamp ) / 100000, 0, 399 )]++;
        delay_last[std::clamp<int64_t>( ( l->latest - l->stamp ) / 100000, 0, 399 )]++;
    }
    l->packets = 0;
    for ( int & lost : l->lost )
    {
        lost = 0;
    }
}

static void on_link( Links * l, int64_t time, const uint8_t * data, size_t bytes )
{
    int64_t stamp;
    if ( bytes < sizeof( stamp ) )
    {
        return;
    }
    memcpy( &stamp, data, sizeof( stamp ) );
    if ( stamp != l->stamp )
    {
        count_burst( l );
        l->stamp = stamp;
        l->first = time;
    }
    l->latest = time;
    l->packets++;
    for ( int i = 0; i < Links::Number; i++ )
    {
        const double drained = double( time - l->last ) * Links::Rate[i] / 8000;
        l->backlog[i] = std::max( 0.0, l->backlog[i] - drained );
        if ( l->backlog[i] + double( bytes + 53 ) > Links::Rate[i] * 125.0 * Links::Queue[i] )
        {
            l->lost[i]++;
        }
        else
        {
            l->backlog[i] += double( bytes + 53 );
        }
    }
    l->last = time;
}

static double percentile( const std::atomic<uint64_t> * counts, double share )
{
    uint64_t all = 0, seen = 0;
    for ( int i = 0; i < 400; i++ )
    {
        all += counts[i];
    }
    for ( int i = 0; i < 400; i++ )
    {
        if ( ( seen += counts[i] ) >= uint64_t( double( all ) * share ) )
        {
            return ( i + 1 ) * 0.1;
        }
    }
    return 0;
}

static void run_clients( sockaddr_in to, int first, int count )
{
    struct One
    {
        std::unique_ptr<QuicTestClient> client;
        int fd;
        bool counted = false, refused = false;
        std::unique_ptr<Links> links = std::make_unique<Links>();
        std::unique_ptr<int64_t> time = std::make_unique<int64_t>( 0 );
    };
    std::vector<One> all;
    all.reserve( size_t( count ) );
    const int poll = epoll_create1( 0 );
    std::vector<uint8_t> buffer( 65536 );
    const std::string input( 100, 'i' );
    const int64_t period = 1000000000 / 60;
    const bool step = number( "step", 0 ) != 0, measured = number( "links", 0 ) != 0;
    timespec wall;
    clock_gettime( CLOCK_REALTIME, &wall );
    const int64_t wall_ahead = wall.tv_sec * INT64_C( 1000000000 ) + wall.tv_nsec - nanoseconds();
    int64_t next = 0, tick = ( nanoseconds() / period + 1 ) * period;
    for ( ;; )
    {
        int64_t now = nanoseconds();
        if ( int( all.size() ) < count && now >= next )
        {
            next = now + 4000000;
            One one;
            one.fd = socket( AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0 );
            connect( one.fd, (sockaddr *) &to, sizeof( to ) );
            const int on = 1, room = 1 << 20;
            setsockopt( one.fd, IPPROTO_UDP, UDP_GRO, &on, sizeof( on ) );
            setsockopt( one.fd, SOL_SOCKET, SO_RCVBUF, &room, sizeof( room ) );
            one.client = std::make_unique<QuicTestClient>( 0x0A000002, uint16_t( 1000 + all.size() ), now );
            if ( number( "grants", 0 ) )
            {
                one.client->path = "/game?group=" + handle_of( first + int( all.size() ), 0 );
            }
            one.client->datagram = [links = one.links.get(), time = one.time.get(), measured]( const uint8_t * d, size_t n )
            {
                arrived++;
                if ( measured )
                {
                    on_link( links, *time, d, n );
                }
            };
            if ( measured )
            {
                setsockopt( one.fd, SOL_SOCKET, SO_TIMESTAMPNS, &on, sizeof( on ) );
            }
            epoll_event event = {};
            event.events = EPOLLIN;
            event.data.u64 = all.size();
            epoll_ctl( poll, EPOLL_CTL_ADD, one.fd, &event );
            const int fd = one.fd;
            one.client->write( [fd]( const uint8_t * d, size_t n )
                               { send( fd, d, n, 0 ); } );
            all.push_back( std::move( one ) );
        }
        epoll_event events[64];
        const int ready = epoll_wait( poll, events, 64, tick - now > 1500000 ? 1 : 0 );
        now = nanoseconds();
        for ( int i = 0; i < ready; i++ )
        {
            One & one = all[events[i].data.u64];
            one.client->now = now;
            for ( int reads = 0; reads < 8; reads++ )
            {
                char control[128];
                iovec part = { buffer.data(), buffer.size() };
                msghdr message = {};
                message.msg_iov = &part;
                message.msg_iovlen = 1;
                message.msg_control = control;
                message.msg_controllen = sizeof( control );
                const ssize_t bytes = recvmsg( one.fd, &message, 0 );
                if ( bytes <= 0 )
                {
                    break;
                }
                int segment = int( bytes );
                for ( cmsghdr * c = CMSG_FIRSTHDR( &message ); c; c = CMSG_NXTHDR( &message, c ) )
                {
                    if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
                    {
                        memcpy( &segment, CMSG_DATA( c ), sizeof( segment ) );
                    }
                    else if ( c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS )
                    {
                        timespec t;
                        memcpy( &t, CMSG_DATA( c ), sizeof( t ) );
                        *one.time = t.tv_sec * INT64_C( 1000000000 ) + t.tv_nsec - wall_ahead;
                    }
                }
                for ( ssize_t at = 0; at < bytes; at += segment )
                {
                    one.client->receive( buffer.data() + at, size_t( std::min<ssize_t>( segment, bytes - at ) ) );
                }
            }
            const int fd = one.fd;
            one.client->write( [fd]( const uint8_t * d, size_t n )
                               { send( fd, d, n, 0 ); } );
        }
        if ( now >= tick )
        {
            tick = step ? ( now / period + 1 ) * period : std::max( tick + period, now );
            for ( One & one : all )
            {
                const int fd = one.fd;
                one.client->now = now;
                const bool open = one.client->status == 200;
                one.client->write( [fd]( const uint8_t * d, size_t n )
                                   { send( fd, d, n, 0 ); }, open ? &input : nullptr );
                if ( open && !one.counted )
                {
                    one.counted = true;
                    opened++;
                }
                refused += one.client->status > 200 && !one.refused;
                one.refused = one.client->status > 200;
                if ( one.client->error && one.fd >= 0 && one.counted )
                {
                    one.counted = false;
                    broken++;
                }
            }
        }
    }
}

int main( int count, char ** arguments )
{
    if ( count < 4 )
    {
        printf( "quic_load serve|client <ip> <port> [--seconds S] ...\n" );
        return 2;
    }
    for ( int i = 4; i + 1 < count; i += 2 )
    {
        options[arguments[i] + 2] = arguments[i + 1];
    }
    const std::string mode = arguments[1];
    if ( mode == "serve" )
    {
        return serve( arguments[2], atoi( arguments[3] ) );
    }
    if ( mode == "grants" )
    {
        return print_grants();
    }

    const sockaddr_in to = address_of( arguments[2], atoi( arguments[3] ) ).ipv4;
    const int sessions = number( "sessions", 10 ), threads = number( "threads", 4 );
    for ( int i = 0; i < threads; i++ )
    {
        std::thread( run_clients, to, sessions * i / threads, sessions * ( i + 1 ) / threads - sessions * i / threads ).detach();
    }
    uint64_t best = 0;
    for ( int s = 0; s < number( "seconds", 10 ); s++ )
    {
        const uint64_t before = arrived;
        sleep( 1 );
        best = std::max<uint64_t>( best, arrived - before );
        if ( s % 5 == 4 )
        {
            printf( "client: %llu open, %llu refused, %llu broken, %llu datagrams/s\n", (unsigned long long) ( opened - broken ), (unsigned long long) refused, (unsigned long long) broken, (unsigned long long) ( arrived - before ) );
        }
    }
    printf( "client: opened %llu, at most %llu datagrams in a second\n", (unsigned long long) opened, (unsigned long long) best );
    if ( bursts )
    {
        printf( "bursts %llu. From the game to the client's socket, ms: first packet 50%% %.1f 99%% %.1f, last packet 50%% %.1f 99%% %.1f\n", (unsigned long long) bursts,
                percentile( delay_first, 0.5 ), percentile( delay_first, 0.99 ), percentile( delay_last, 0.5 ), percentile( delay_last, 0.99 ) );
        for ( int i = 0; i < Links::Number; i++ )
        {
            printf( "  %d Mbit/s with %3d ms of queue: %5.1f%% of bursts whole, %5.1f%% with at most two packets lost\n", Links::Rate[i], Links::Queue[i],
                    100.0 * double( link_whole[i] ) / double( bursts ), 100.0 * double( link_two[i] ) / double( bursts ) );
        }
    }
    fflush( stdout );
    _exit( 0 );
}
