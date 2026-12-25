/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The gateway between a stand-in game server and stand-in players, on one machine or two. By hand, three programs:
//
//   GatewayLoad game    --port G --threads 2 [--cpus a,b] --rate 60 --packets 10 --size 1000 --seconds S
//               [--mix 1: seven tenths of a tick of SIZE, two of 6/10 of it, one of 3/10, each its own send]
//               [--sizes burst_sizes.txt: 20 of its bursts a second for each player, a third of the players
//               each tick, packets of one size in a send as the server's transport does]
//               [--keep PERCENT: of each burst's packets. 76 for 1,000 players is 4.7 Gbit/s on the wire]
//               [--bundle PORT: bundles (server_bundle.h) and not a send for each run]
//   GatewayLoad gateway --port P --game-port G --cores 1 [--cpus a] --players 1000 --seconds S
//               [--bundle PORT] [--pad BYTES] [--share 1: see plain_quic.h]
//   GatewayLoad players --to ADDRESS --port P --threads 4 [--cpus a,b,c,d] --players 1000 --input 100 --seconds S
//
// Every tick the game sends each player it has heard from PACKETS datagrams of SIZE bytes, together. A player sends
// 60 inputs a second. PlainQuic stands in for QUIC: the sizes are right and nothing is encrypted. The gateway's cpu is
// its threads' own, and includes the kernel's work for the network on their account. Latency is from the game's
// clock to the player's, so it means something on one machine only.

#include "gateway_core.h"
#include "plain_quic.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <netinet/udp.h>
#include <sched.h>
#include <signal.h>
#include <sstream>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <sys/epoll.h>
#include <sys/resource.h>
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
static std::atomic<bool> quit;

static std::string text( const char * name, const char * otherwise )
{
    const auto found = options.find( name );
    return found == options.end() ? otherwise : found->second;
}

static int number( const char * name, int otherwise )
{
    return atoi( text( name, std::to_string( otherwise ).c_str() ).c_str() );
}

static std::vector<int> cpu_list()
{
    std::vector<int> cpus;
    const std::string list = text( "cpus", "" );
    for ( size_t at = 0; at < list.size(); at = std::min( list.find( ',', at ), list.size() - 1 ) + 1 )
    {
        cpus.push_back( atoi( list.c_str() + at ) );
    }
    return cpus;
}

static void pin( int index )
{
    const std::vector<int> cpus = cpu_list();
    if ( cpus.empty() )
    {
        return;
    }
    cpu_set_t set;
    CPU_ZERO( &set );
    CPU_SET( (size_t) cpus[(size_t) index % cpus.size()], &set );
    if ( sched_setaffinity( 0, sizeof( set ), &set ) != 0 )
    {
        perror( "sched_setaffinity" );
    }
}

static int64_t clock_ns( clockid_t id )
{
    struct timespec now;
    clock_gettime( id, &now );
    return (int64_t) now.tv_sec * 1000000000 + now.tv_nsec;
}

static int64_t steady() { return clock_ns( CLOCK_MONOTONIC ); }

static void sleep_until( int64_t time )
{
    const struct timespec until = { time / 1000000000, time % 1000000000 };
    clock_nanosleep( CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr );
}

static double cpu_seconds( bool system )
{
    struct rusage usage;
    getrusage( RUSAGE_THREAD, &usage );
    const struct timeval & t = system ? usage.ru_stime : usage.ru_utime;
    return (double) t.tv_sec + (double) t.tv_usec * 1e-6;
}

static PacketIoAddress address_of( const char * name, int port )
{
    PacketIoAddress address = {};
    address.ipv4.sin_family = AF_INET;
    inet_pton( AF_INET, name, &address.ipv4.sin_addr );
    address.ipv4.sin_port = htons( (uint16_t) port );
    return address;
}

static GrantHandles grant_of( int player )
{
    const uint64_t n = (uint64_t) player * 4;
    return { { 77, n }, { 77, n + 1 }, { 77, n + 2 }, { 77, n + 3 } };
}

static void signals()
{
    signal( SIGTERM, []( int )
            { quit = true; } );
    signal( SIGINT, []( int )
            { quit = true; } );
}

struct Stamp                                // the start of every datagram from the game
{
    int64_t time;
    uint32_t sequence;
};

// ------------------------------------------------------------------------------------------------

// the sizes of packets in a game's bursts, a line for each

static std::vector<std::vector<int>> read_sizes( const std::string & path )
{
    std::vector<std::vector<int>> all;
    std::ifstream file( path );
    std::string line;
    while ( std::getline( file, line ) )
    {
        std::istringstream in( line );
        std::vector<int> sizes;
        for ( int size; in >> size; )
        {
            sizes.push_back( size );
        }
        all.push_back( sizes );
    }
    return all;
}

// one game thread's way out: sends that are gathered and go together, as the server's transport hands
// them to the kernel

struct GameSender
{
    static constexpr int Most = 256;
    int fd;
    std::vector<uint8_t> memory = std::vector<uint8_t>( Most * 65536 );
    struct mmsghdr messages[Most];
    struct iovec vectors[Most];
    struct sockaddr_in to[Most];
    alignas( 8 ) uint8_t control[Most][CMSG_SPACE( sizeof( uint16_t ) )];
    int packets[Most];
    int count = 0;
    uint64_t sent = 0;
    uint64_t sends = 0;

    explicit GameSender( int socket ) : fd( socket ) {}
    uint8_t * Next() { return &memory[(size_t) count * 65536]; }

    void Add( const struct sockaddr_in & address, int bytes, int segment, int number )
    {
        const int i = count++;
        to[i] = address;
        vectors[i] = { &memory[(size_t) i * 65536], (size_t) bytes };
        packets[i] = number;
        messages[i] = {};
        struct msghdr * header = &messages[i].msg_hdr;
        header->msg_name = &to[i];
        header->msg_namelen = sizeof( to[i] );
        header->msg_iov = &vectors[i];
        header->msg_iovlen = 1;
        if ( segment && segment < bytes )
        {
            header->msg_control = control[i];
            header->msg_controllen = sizeof( control[i] );
            struct cmsghdr * c = CMSG_FIRSTHDR( header );
            c->cmsg_level = IPPROTO_UDP;
            c->cmsg_type = UDP_SEGMENT;
            c->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );
            const uint16_t stride = (uint16_t) segment;
            memcpy( CMSG_DATA( c ), &stride, sizeof( stride ) );
        }
        if ( count == Most )
        {
            Flush();
        }
    }

    void Flush()
    {
        for ( int at = 0; at < count; )
        {
            const int n = sendmmsg( fd, messages + at, (unsigned) std::min( 64, count - at ), 0 );
            for ( int i = at; i < at + n; i++ )
            {
                sent += (uint64_t) packets[i];
            }
            sends += n > 0 ? (uint64_t) n : 0;
            at += n > 0 ? n : 1;
        }
        count = 0;
    }
};

static int game()
{
    const std::vector<std::vector<int>> recorded = options.count( "sizes" ) ? read_sizes( options["sizes"] ) : std::vector<std::vector<int>>();
    const int bundle_port = number( "bundle", 0 );
    const uint32_t run = (uint32_t) steady() | 1;
    std::atomic<bool> reads_bundles = false;            // the gateway, as its last hello said
    const size_t keep = (size_t) number( "keep", 100 );
    const int threads = number( "threads", 2 );
    const int packets = number( "packets", 10 );
    const int size = number( "size", 1000 );
    const bool mix = number( "mix", 0 ) != 0;
    const int64_t period = 1000000000 / number( "rate", 60 );
    const int64_t forget = (int64_t) number( "forget", 10000 ) * 1000000;       // ms a silent player is still sent to
    const int fd = socket( AF_INET, SOCK_DGRAM, 0 );
    const PacketIoAddress address = address_of( "0.0.0.0", number( "port", 47400 ) );
    const int buffer = 4 << 20;
    setsockopt( fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof( buffer ) );
    struct timeval timeout = { 0, 100000 };
    setsockopt( fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof( timeout ) );
    if ( bind( fd, (const struct sockaddr *) &address, sizeof( address.ipv4 ) ) != 0 )
    {
        perror( "bind" );
        return 1;
    }

    struct Player
    {
        struct sockaddr_in address;
        std::atomic<int64_t> heard;
    };
    static Player players[20000];
    static std::atomic<int> count;
    std::atomic<uint64_t> pauses = 0, inputs = 0, sent = 0, late = 0, sends = 0;

    std::vector<std::thread> running;
    running.emplace_back( [&]()
                          {
        std::map<uint64_t, int> known;
        std::vector<uint8_t> data( 65536 );
        const auto heard = [&]( const struct sockaddr_in & from, bool gone = false )
        {
            inputs += !gone;
            const uint64_t key = (uint64_t) from.sin_addr.s_addr << 16 | from.sin_port;
            const auto found = known.find( key );
            const int index = found == known.end() ? count.load() : found->second;
            if ( gone )
            {
                if ( found != known.end() )
                {
                    pauses += players[index].heard > 0;
                    players[index].heard = 0;                   // it is sent nothing until it is heard again
                }
                return;
            }
            players[index].heard = steady();
            if ( found == known.end() && index < 19999 )
            {
                players[index].address = from;
                known[key] = index;
                count = index + 1;
            }
        };
        while ( !quit )
        {
            struct sockaddr_in from;
            socklen_t bytes = sizeof( from );
            const int got = (int) recvfrom( fd, data.data(), data.size(), 0, (struct sockaddr *) &from, &bytes );
            if ( got <= 0 ){
                continue;
}
            ServerBundleHello hello;
            if ( bundle_port && server_bundle_read_hello( data.data(), got, &hello ) )
            {
                const ServerBundleHello answer = { SERVER_BUNDLE_VERSION, run, hello.run };
                uint8_t out[SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES];
                sendto( fd, out, (size_t) server_bundle_write_hello( out, answer ), 0, (const struct sockaddr *) &from, bytes );
                reads_bundles = hello.version == SERVER_BUNDLE_VERSION && hello.heard == run;
                continue;
            }
            int core;
            if ( !bundle_port || !server_bundle_from_gateway( ntohl( from.sin_addr.s_addr ), &core ) )
            {
                heard( from );
                continue;
            }
            int at = 0, player, length;
            const uint8_t * packet;
            while ( server_bundle_read( data.data(), got, &at, &player, &packet, &length ) )
            {
                from.sin_addr.s_addr = htonl( server_bundle_player_address( core, player ) );
                heard( from, length == 0 );
            }
        } } );

    const int64_t start = steady() + 10000000;
    for ( int t = 0; t < threads; t++ )
    {
        running.emplace_back( [&, t]()
                              {
            pin( t );
            GameSender out( fd );
            std::vector<uint32_t> sequence( 20000 );
            std::vector<int> sizes;
            struct Bundle
            {
                std::vector<uint8_t> data;
                int packets = 0;
            };
            std::map<uint32_t, Bundle> bundles;

            const auto send_bundle = [&]( uint32_t to_address, Bundle * bundle )
            {
                if ( bundle->data.empty() ){
                    return;
}
                struct sockaddr_in to = {};
                to.sin_family = AF_INET;
                to.sin_addr.s_addr = htonl( to_address );
                to.sin_port = htons( (uint16_t) bundle_port );
                memcpy( out.Next(), bundle->data.data(), bundle->data.size() );
                out.Add( to, (int) bundle->data.size(), 0, bundle->packets );
                bundle->data.clear();
                bundle->packets = 0;
            };

            uint64_t ticks = 0;
            for ( int64_t tick = start; !quit; tick += period, ticks++ )
            {
                sleep_until( tick );
                const int n = count;
                for ( int i = t; i < n; i += threads )
                {
                    Player * player = &players[i];
                    const int64_t now = steady();
                    if ( now - player->heard > forget ){
                        continue;
}
                    if ( !recorded.empty() )
                    {
                        if ( ( (uint64_t) ( i / threads ) + ticks ) % 3 ){
                            continue;
}
                        sizes = recorded[( (size_t) i * 7 + ticks / 3 ) % recorded.size()];
                        size_t kept = 0;
                        for ( size_t p = 0; p < sizes.size(); p++ ){
                            if ( ( p + 1 ) * keep / 100 > p * keep / 100 ){
                                sizes[kept++] = sizes[p];
}}
                        sizes.resize( kept );
                    }
                    else
                    {
                        sizes.assign( (size_t) packets, size );
                        for ( int p = mix ? packets * 7 / 10 : packets; p < packets; p++ ){
                            sizes[(size_t) p] = p < packets * 9 / 10 ? size * 6 / 10 : size * 3 / 10;
}
                    }

                    const auto stamp = [&]( uint8_t * to )
                    {
                        const Stamp s = { ( now & ~INT64_C( 255 ) ) | 5, sequence[(size_t) i]++ };           // its first byte is the packet's type, a payload
                        memcpy( to, &s, sizeof( s ) );
                    };

                    int core, place;
                    if ( reads_bundles && server_bundle_player( ntohl( player->address.sin_addr.s_addr ), &core, &place ) )
                    {
                        int whole = 0;
                        for ( const int bytes : sizes ){
                            whole += bytes + SERVER_BUNDLE_RECORD_BYTES;
}
                        const uint32_t to_address = server_bundle_socket_address( core, place % SERVER_BUNDLE_SOCKETS );
                        Bundle * bundle = &bundles[to_address];
                        if ( (int) bundle->data.size() + whole > SERVER_BUNDLE_MAX_BYTES ){
                            send_bundle( to_address, bundle );
}
                        for ( const int bytes : sizes )
                        {
                            // a burst larger than a bundle goes on in the next

                            if ( (int) bundle->data.size() + bytes + SERVER_BUNDLE_RECORD_BYTES > SERVER_BUNDLE_MAX_BYTES ){
                                send_bundle( to_address, bundle );
}
                            const size_t at = bundle->data.size();
                            bundle->data.resize( at + SERVER_BUNDLE_RECORD_BYTES + (size_t) bytes );
                            server_bundle_write_record( &bundle->data[at], place, bytes );
                            stamp( &bundle->data[at + SERVER_BUNDLE_RECORD_BYTES] );
                            bundle->packets++;
                        }
                        continue;
                    }

                    // runs of one size, the last packet perhaps shorter

                    for ( size_t p = 0; p < sizes.size(); )
                    {
                        const int first = sizes[p];
                        uint8_t * to = out.Next();
                        int bytes = 0;
                        int in_run = 0;
                        bool shorter = false;
                        while ( p < sizes.size() && !shorter && sizes[p] <= first && in_run < 64 && bytes + sizes[p] <= 65000 )
                        {
                            shorter = sizes[p] < first;
                            stamp( to + bytes );
                            bytes += sizes[p++];
                            in_run++;
                        }
                        out.Add( player->address, bytes, first, in_run );
                    }
                }
                for ( auto & [to_address, bundle] : bundles ){
                    send_bundle( to_address, &bundle );
}
                out.Flush();
                late += steady() - tick > period;
            }
            sent += out.sent;
            sends += out.sends; } );
    }
    for ( int i = 0; i < number( "seconds", 10 ) * 10 && !quit; i++ )
    {
        usleep( 100000 );
    }
    quit = true;
    for ( std::thread & thread : running )
    {
        thread.join();
    }
    printf( "game: players %d, inputs %llu, sent %llu in %llu sends, late ticks %llu, told that %llu had gone\n", count.load(), (unsigned long long) inputs, (unsigned long long) sent, (unsigned long long) sends, (unsigned long long) late, (unsigned long long) pauses );
    return 0;
}

// ------------------------------------------------------------------------------------------------

static int gateway()
{
    const int cores = number( "cores", 1 );
    const int players = number( "players", 1000 );
    const std::vector<int> cpus = cpu_list();
    char error[PACKET_IO_ERROR_BYTES];

    PacketIoConfig io_config;
    io_config.address = address_of( "0.0.0.0", number( "port", 47401 ) );
    io_config.cores = cores;
    io_config.cpus = cpus.empty() ? nullptr : cpus.data();
    io_config.players = players;
    io_config.receive_buffers = number( "buffers", io_config.receive_buffers );
    io_config.game = address_of( "127.0.0.1", number( "game-port", 47400 ) );
    io_config.game_sockets = 3 * players;
    io_config.server_bundle_port = number( "bundle", 0 );
    io_config.player_tick_bytes = number( "tick-bytes", 60000 );
    io_config.player_tick_trains = number( "tick-trains", 8 );
    io_config.game_receive_buffers = number( "game-buffers", io_config.game_receive_buffers );
    PacketIo * io = packet_io_create( io_config, error );
    if ( !io )
    {
        printf( "%s\n", error );
        return 1;
    }

    const auto now = []()
    { return GatewayTime{ steady(), clock_ns( CLOCK_REALTIME ) }; };
    Admission admission( players, "192.0.2.1:40000" );
    const int64_t wall = clock_ns( CLOCK_REALTIME );
    for ( int i = 0; i < players; i++ )
    {
        admission.Install( grant_of( i ), 64, wall, wall + 30000000000 );
    }

    struct Core
    {
        GatewayCore * core;
        double user = 0, system = 0, seconds = 0;
        uint64_t up = 0, down = 0;
    };
    std::vector<Core> all( (size_t) cores );
    std::vector<std::thread> running;
    for ( int i = 0; i < cores; i++ )
    {
        running.emplace_back( [&, i]()
                              {
            char why[PACKET_IO_ERROR_BYTES];
            PacketIoCore * packets = packet_io_core( io, i );
            if ( !packet_io_enter( packets, why ) )
            {
                printf( "%s\n", why );
                exit( 1 );
            }
            GatewayConfig config;
            config.players = players;
            config.sockets = io_config.game_sockets;
            config.bundles = io_config.server_bundle_port ? (uint32_t) steady() | 1 : 0;
            config.hellos_per_address = config.hellos;
            config.players_per_address = players;
            GatewayCore * core = new GatewayCore( config, packets, &admission, now );
            PlainQuic quic( core, packets, i, cores, players + config.hellos );
            core->SetQuic( &quic );
            quic.pad = number( "pad", quic.pad );
            quic.share = number( "share", 0 ) != 0;
            Core * result = &all[(size_t) i];
            result->core = core;

            // measured once everybody is there

            int64_t begun = 0;
            int64_t tenth = steady(), tenth_cpu = 0, tenth_longest = 0;
            uint64_t tenth_old = 0;
            while ( !quit )
            {
                const int64_t turn = steady();
                if ( !core->Update( 10000000 ) )
                {
                    printf( "core failed: %s\n", strerror( packet_io_failure( packets ) ) );
                    exit( 1 );
                }

                // Each tenth of a second in which something grew too old: how much of it this thread ran. The machine's
                // stolen time (/proc/stat) for the same moment says whether it was let run

                const int64_t end = steady();
                tenth_longest = std::max( tenth_longest, end - turn );
                if ( end - tenth > 100000000 )
                {
                    const int64_t cpu = clock_ns( CLOCK_THREAD_CPUTIME_ID );
                    const uint64_t old = core->Counter( GatewayCounter::DownDropOld );
                    if ( begun && old != tenth_old ){
                        printf( "late core %d at %.3f: %llu dropped, ran %.0f of %.0f ms, longest turn %.1f ms\n", i, (double) end * 1e-9, (unsigned long long) ( old - tenth_old ),
                                (double) ( cpu - tenth_cpu ) * 1e-6, (double) ( end - tenth ) * 1e-6, (double) tenth_longest * 1e-6 );
}
                    tenth = end;
                    tenth_cpu = cpu;
                    tenth_longest = 0;
                    tenth_old = old;
                }
                if ( !begun && admission.Players() >= players * 99 / 100 )
                {
                    begun = steady();
                    result->user = cpu_seconds( false );
                    result->system = cpu_seconds( true );
                    result->up = core->Counter( GatewayCounter::UpDatagrams );
                    result->down = core->Counter( GatewayCounter::DownDatagrams );
                }
            }
            result->seconds = begun ? (double) ( steady() - begun ) * 1e-9 : 0;
            result->user = cpu_seconds( false ) - result->user;
            result->system = cpu_seconds( true ) - result->system;
            result->up = core->Counter( GatewayCounter::UpDatagrams ) - result->up;
            result->down = core->Counter( GatewayCounter::DownDatagrams ) - result->down;
            packet_io_stop( packets );
            packet_io_leave( packets ); } );
    }
    for ( int i = 0; i < number( "seconds", 10 ) * 10 && !quit; i++ )
    {
        usleep( 100000 );
    }
    quit = true;
    for ( std::thread & thread : running )
    {
        thread.join();
    }

    for ( int i = 0; i < cores; i++ )
    {
        const Core & c = all[(size_t) i];
        const double cpu = c.user + c.system;
        printf( "gateway core %d: busy %.1f%% (user %.0f%% system %.0f%%) over %.1f s, down %.0f/s up %.0f/s, %.0f ns a datagram\n", i, c.seconds > 0 ? 100 * cpu / c.seconds : 0,
                cpu > 0 ? 100 * c.user / cpu : 0, cpu > 0 ? 100 * c.system / cpu : 0, c.seconds, c.seconds > 0 ? (double) c.down / c.seconds : 0, c.seconds > 0 ? (double) c.up / c.seconds : 0,
                c.up + c.down ? cpu * 1e9 / (double) ( c.up + c.down ) : 0 );
        printf( "   sessions:" );
        for ( int n = 0; n < (int) GatewayCounter::Count; n++ )
        {
            if ( const uint64_t value = c.core->Counter( (GatewayCounter) n ) )
            {
                printf( " %s %llu", gateway_counter_name( (GatewayCounter) n ), (unsigned long long) value );
            }
        }
        for ( int channel = 0; channel < PacketIoChannelName_Count; channel++ )
        {
            printf( "\n   %s:", channel ? "game" : "public" );
            for ( int n = 0; n < PacketIoCounter_Count; n++ )
            {
                if ( const uint64_t value = packet_io_counter( packet_io_core( io, i ), (PacketIoChannelName) channel, (PacketIoCounter) n ) )
                {
                    printf( " %s %llu", packet_io_counter_name( (PacketIoCounter) n ), (unsigned long long) value );
                }
            }
        }
        printf( "\n" );
        delete c.core;
    }
    packet_io_destroy( io );
    return 0;
}

// ------------------------------------------------------------------------------------------------

struct Result
{
    int joined = 0;
    uint64_t received = 0, lost = 0, inputs = 0, bytes = 0;
    std::vector<uint32_t> latency;          // microseconds, a sample of them
};

static void player_thread( int index, int threads, Result * result )
{
    pin( index );
    struct Player
    {
        int fd = -1;
        int number = 0;
        bool joined = false;
        uint8_t id[8] = {};
        int64_t due = 0;
        uint32_t first = 0, last = 0;
        uint64_t got = 0;
        bool heard = false;
    };
    const int players = number( "players", 1000 );
    const int input = number( "input", 100 );
    const PacketIoAddress to = address_of( text( "to", "127.0.0.1" ).c_str(), number( "port", 47401 ) );
    const int64_t start = steady();
    const int64_t end = start + (int64_t) number( "seconds", 10 ) * 1000000000;
    const int64_t period = 1000000000 / 60;
    const int poll = epoll_create1( 0 );

    std::vector<Player> all;
    for ( int i = index; i < players; i += threads )
    {
        Player p;
        p.number = i;
        p.fd = socket( AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0 );
        const int one = 1, buffer = 1 << 20;
        setsockopt( p.fd, IPPROTO_UDP, UDP_GRO, &one, sizeof( one ) );
        setsockopt( p.fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof( buffer ) );
        if ( connect( p.fd, (const struct sockaddr *) &to, sizeof( to.ipv4 ) ) != 0 )
        {
            perror( "connect" );
        }
        p.due = start + (int64_t) i * 1000000;                      // a thousand joins a second
        all.push_back( p );
    }
    for ( size_t i = 0; i < all.size(); i++ )
    {
        struct epoll_event event = {};
        event.events = EPOLLIN;
        event.data.u64 = i;
        epoll_ctl( poll, EPOLL_CTL_ADD, all[i].fd, &event );
    }

    std::vector<uint8_t> memory( 65536 );
    std::vector<uint8_t> packet( (size_t) ( PLAIN_SHORT_BYTES + input ), 0x55 );
    uint64_t sample = 0;
    int64_t scan = start;
    while ( steady() < end && !quit )
    {
        struct epoll_event events[64];
        const int n = epoll_wait( poll, events, 64, 1 );
        for ( int e = 0; e < n; e++ )
        {
            Player * p = &all[events[e].data.u64];
            for ( int turn = 0; turn < 4; turn++ )
            {
                alignas( 8 ) uint8_t control[64];
                struct iovec vector = { memory.data(), memory.size() };
                struct msghdr message = {};
                message.msg_iov = &vector;
                message.msg_iovlen = 1;
                message.msg_control = control;
                message.msg_controllen = sizeof( control );
                const int got = (int) recvmsg( p->fd, &message, 0 );
                if ( got <= 0 )
                {
                    break;
                }
                int segment = got;
                for ( struct cmsghdr * c = CMSG_FIRSTHDR( &message ); c; c = CMSG_NXTHDR( &message, c ) )
                {
                    if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
                    {
                        memcpy( &segment, CMSG_DATA( c ), sizeof( segment ) );
                    }
                }
                const int64_t now = steady();
                for ( int at = 0; at < got; at += segment )
                {
                    const uint8_t * data = &memory[(size_t) at];
                    if ( data[0] & 0x80 )
                    {
                        const int status = data[PLAIN_LONG_BYTES] | data[PLAIN_LONG_BYTES + 1] << 8;
                        if ( status == 200 && !p->joined )
                        {
                            p->joined = true;
                            memcpy( p->id, data + 6, 8 );
                            result->joined++;
                            p->due = now;
                        }
                        continue;
                    }
                    const int data_end = std::min( at + segment, got ) - PLAIN_TAG_BYTES;
                    for ( int frame = at + PLAIN_SHORT_BYTES; frame + PLAIN_FRAME_BYTES < data_end; )
                    {
                        uint16_t length;
                        memcpy( &length, &memory[(size_t) frame], sizeof( length ) );
                        if ( length == 0 )
                        {
                            break;
                        }
                        Stamp stamp;
                        memcpy( &stamp, &memory[(size_t) frame + PLAIN_FRAME_BYTES], sizeof( stamp ) );
                        frame += PLAIN_FRAME_BYTES + length;
                        p->first = p->heard ? std::min( p->first, stamp.sequence ) : stamp.sequence;
                        p->last = p->heard ? std::max( p->last, stamp.sequence ) : stamp.sequence;
                        p->got++;
                        p->heard = true;
                        result->received++;
                        if ( sample++ % 32 == 0 )
                        {
                            result->latency.push_back( (uint32_t) ( ( now - stamp.time ) / 1000 ) );
                        }
                    }
                }
                result->bytes += (uint64_t) got;
            }
        }

        const int64_t now = steady();
        if ( now < scan )
        {
            continue;
        }
        scan = now + 500000;
        for ( Player & p : all )
        {
            if ( now < p.due )
            {
                continue;
            }
            if ( p.joined )
            {
                packet[0] = 0x40;
                memcpy( &packet[1], p.id, 8 );
                if ( send( p.fd, packet.data(), packet.size(), 0 ) > 0 )
                {
                    result->inputs++;
                }
                p.due += period;
                if ( p.due < now )
                {
                    p.due = now + period;
                }
                continue;
            }
            const TransportHandle handle = grant_of( p.number ).wt;
            char connect[128] = { (char) 0xC0, 0, 0, 0, 1, 8 };
            const uint16_t random = (uint16_t) ( p.number * 40503 );
            memcpy( connect + 6, &random, 2 );
            const int bytes = PLAIN_LONG_BYTES + snprintf( connect + PLAIN_LONG_BYTES, sizeof( connect ) - PLAIN_LONG_BYTES, "group=%016llx%016llx", (unsigned long long) handle.high,
                                                           (unsigned long long) handle.low );
            (void) !send( p.fd, connect, (size_t) bytes, 0 );
            p.due = now + 200000000;
        }
    }
    for ( const Player & p : all )
    {
        result->lost += p.heard ? p.last - p.first + 1 - p.got : 0;
        close( p.fd );
    }
    close( poll );
}

static int players()
{
    const int threads = number( "threads", 4 );
    std::vector<Result> results( (size_t) threads );
    std::vector<std::thread> running;
    for ( int i = 0; i < threads; i++ )
    {
        running.emplace_back( player_thread, i, threads, &results[(size_t) i] );
    }
    for ( std::thread & thread : running )
    {
        thread.join();
    }
    Result total;
    for ( const Result & r : results )
    {
        total.joined += r.joined;
        total.received += r.received;
        total.lost += r.lost;
        total.inputs += r.inputs;
        total.bytes += r.bytes;
        total.latency.insert( total.latency.end(), r.latency.begin(), r.latency.end() );
    }
    std::sort( total.latency.begin(), total.latency.end() );
    const auto at = [&]( double share )
    { return total.latency.empty() ? 0u : total.latency[(size_t) ( share * (double) ( total.latency.size() - 1 ) )]; };
    printf( "players: joined %d, received %llu, lost %llu (%.3f%%), inputs %llu, us from the game p50 %u p99 %u p99.9 %u\n", total.joined, (unsigned long long) total.received,
            (unsigned long long) total.lost, total.received ? 100.0 * (double) total.lost / (double) ( total.received + total.lost ) : 0, (unsigned long long) total.inputs, at( 0.5 ), at( 0.99 ), at( 0.999 ) );
    return 0;
}

int main( int argc, char ** argv )
{
    for ( int i = 2; i + 1 < argc; i += 2 )
    {
        if ( strncmp( argv[i], "--", 2 ) == 0 )
        {
            options[argv[i] + 2] = argv[i + 1];
        }
    }
    struct rlimit files;
    getrlimit( RLIMIT_NOFILE, &files );
    files.rlim_cur = files.rlim_max;
    setrlimit( RLIMIT_NOFILE, &files );
    signals();
    const std::string what = argc > 1 ? argv[1] : "";
    if ( what == "game" )
    {
        return game();
    }
    if ( what == "gateway" )
    {
        return gateway();
    }
    if ( what == "players" )
    {
        return players();
    }
    printf( "usage: GatewayLoad game|gateway|players --option value ... (see the top of gateway_load.cpp)\n" );
    return 2;
}
