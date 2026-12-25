/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The gateway's packet I/O on this machine's kernel, over the loopback: a functional test, with real
// sockets and real time. It also prints what the kernel and its limits are, so that a run on a new
// machine is evidence about that machine.

#include "packet_io.h"
#include "packet_steering.h"

#include <arpa/inet.h>
#include <atomic>
#include <errno.h>
#include <linux/seccomp.h>
#include <netinet/udp.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif // #ifndef UDP_SEGMENT

static std::atomic<int> failures;

#define CHECK( condition )                                                  \
    do                                                                      \
    {                                                                       \
        if ( !( condition ) )                                               \
        {                                                                   \
            printf( "FAILED %s:%d: %s\n", __FILE__, __LINE__, #condition ); \
            failures++;                                                     \
        }                                                                   \
    } while ( 0 )

static const int Cores = 3;

static std::string file_line( const char * path )
{
    char text[128] = "?";
    if ( FILE * file = fopen( path, "r" ) )
    {
        if ( fgets( text, sizeof( text ), file ) )
        {
            text[strcspn( text, "\n" )] = 0;
        }
        fclose( file );
    }
    return text;
}

static void print_machine()
{
    struct utsname name;
    uname( &name );
    struct rlimit memlock;
    getrlimit( RLIMIT_MEMLOCK, &memlock );
    printf( "kernel %s %s, uid %d, io_uring_disabled %s, rmem_max %s, wmem_max %s, memlock %lld, cpus %ld\n", name.release, name.machine, (int) getuid(),
            file_line( "/proc/sys/kernel/io_uring_disabled" ).c_str(), file_line( "/proc/sys/net/core/rmem_max" ).c_str(), file_line( "/proc/sys/net/core/wmem_max" ).c_str(),
            (long long) memlock.rlim_cur, sysconf( _SC_NPROCESSORS_ONLN ) );
}

static PacketIoAddress loopback( bool ipv6, int port )
{
    PacketIoAddress address = {};
    if ( ipv6 )
    {
        address.ipv6.sin6_family = AF_INET6;
        address.ipv6.sin6_port = htons( (uint16_t) port );
        address.ipv6.sin6_addr = in6addr_loopback;
    }
    else
    {
        address.ipv4.sin_family = AF_INET;
        address.ipv4.sin_port = htons( (uint16_t) port );
        address.ipv4.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    }
    return address;
}

static int client_socket( bool ipv6, int port )
{
    const int fd = socket( ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM, 0 );
    const PacketIoAddress to = loopback( ipv6, port );
    CHECK( connect( fd, (const struct sockaddr *) &to, ipv6 ? sizeof( to.ipv6 ) : sizeof( to.ipv4 ) ) == 0 );
    return fd;
}

// echoes every datagram with the core that got it in byte 3

struct Server
{
    PacketIo * io = nullptr;
    std::vector<std::thread> threads;
    std::atomic<bool> stop = false;

    bool start( const PacketIoAddress & address )
    {
        char error[PACKET_IO_ERROR_BYTES];
        PacketIoConfig config;
        config.address = address;
        config.cores = Cores;
        config.receive_buffers = 64;
        config.players = 8;
        io = packet_io_create( config, error );
        if ( !io )
        {
            printf( "FAILED create: %s\n", error );
            failures++;
            return false;
        }
        for ( int i = 0; i < Cores; i++ )
        {
            threads.emplace_back( [this, i]()
                                  { run( i ); } );
        }
        return true;
    }

    void run( int index )
    {
        char error[PACKET_IO_ERROR_BYTES];
        PacketIoCore * core = packet_io_core( io, index );
        if ( !packet_io_enter( core, error ) )
        {
            printf( "FAILED enter: %s\n", error );
            failures++;
            return;
        }
        while ( !stop )
        {
            PacketIoBatch batch;
            const bool ok = packet_io_update( core, 5000000, 0, &batch );
            CHECK( ok );
            if ( !ok )
            {
                break;
            }
            const PacketIoDatagram * datagrams = batch.datagrams;
            for ( int i = 0; i < batch.num_datagrams; i++ )
            {
                PacketIoTrain train;
                if ( !packet_io_begin( core, PacketIoChannelName_Public, PACKET_IO_NO_OWNER, &train ) )
                {
                    break;
                }
                memcpy( train.data, datagrams[i].data, (size_t) datagrams[i].bytes );
                train.data[3] = (uint8_t) index;
                packet_io_commit( core, &train, *datagrams[i].from, datagrams[i].bytes, datagrams[i].bytes, 0 );
            }
        }
        packet_io_stop( core );
        PacketIoBatch batch;
        for ( int i = 0; i < 100 && !packet_io_stopped( core ); i++ )
        {
            packet_io_update( core, 1000000, 0, &batch );
        }
        CHECK( packet_io_stopped( core ) );
        packet_io_leave( core );
    }

    uint64_t total( PacketIoCounter counter )
    {
        uint64_t sum = 0;
        for ( int i = 0; i < Cores; i++ )
        {
            sum += packet_io_counter( packet_io_core( io, i ), PacketIoChannelName_Public, counter );
        }
        return sum;
    }

    // waits for a counter to reach a value, a second at most

    bool reaches( PacketIoCounter counter, uint64_t value )
    {
        for ( int i = 0; i < 1000 && total( counter ) < value; i++ )
        {
            usleep( 1000 );
        }
        return total( counter ) == value;
    }

    void finish()
    {
        stop = true;
        for ( std::thread & thread : threads )
        {
            thread.join();
        }
        packet_io_destroy( io );
    }
};

static int echo( int fd, int owner, int bytes )
{
    uint8_t data[4096] = { 0x40 };
    packet_steer_connection_id( data + 1, owner, Cores, (uint16_t) ( bytes * 77 ) );
    CHECK( send( fd, data, (size_t) bytes, 0 ) == bytes );
    struct pollfd wait = { fd, POLLIN, 0 };
    uint8_t answer[4096] = {};
    if ( poll( &wait, 1, 1000 ) != 1 || recv( fd, answer, sizeof( answer ), 0 ) != bytes )
    {
        return -1;
    }
    return answer[3];
}

static void test_echo( const char * name, const PacketIoAddress & bound, bool client_ipv6 )
{
    Server server;
    if ( !server.start( bound ) )
    {
        return;
    }
    const int port = packet_io_port( server.io );

    // one connection whose client changes address with every packet stays on its core

    int wrong = 0;
    for ( int i = 0; i < 300; i++ )
    {
        const int fd = client_socket( client_ipv6, port );
        const int owner = i % Cores;
        wrong += echo( fd, owner, 100 + i ) != owner;
        close( fd );
    }
    CHECK( wrong == 0 );
    CHECK( server.total( PacketIoCounter_ReceiveDropWrongCore ) == 0 );
    CHECK( server.reaches( PacketIoCounter_ReceivedDatagrams, 300 ) );
    CHECK( server.reaches( PacketIoCounter_SentDatagrams, 300 ) );

    // what is not QUIC, dropped by name

    const int fd = client_socket( client_ipv6, port );
    std::vector<uint8_t> junk( 60000, 0x40 );
    CHECK( send( fd, junk.data(), 0, 0 ) == 0 );
    CHECK( send( fd, junk.data(), 1, 0 ) == 1 );
    CHECK( send( fd, junk.data(), 7, 0 ) == 7 );
    junk[0] = 0xC0;
    junk[5] = 2;
    CHECK( send( fd, junk.data(), 1200, 0 ) == 1200 );
    CHECK( server.reaches( PacketIoCounter_ReceiveDropShort, 4 ) );
    junk[0] = 0x40;
    CHECK( send( fd, junk.data(), 1921, 0 ) == 1921 );
    CHECK( send( fd, junk.data(), 60000, 0 ) == 60000 );
    CHECK( server.reaches( PacketIoCounter_ReceiveDropOversized, 2 ) );

    // connections of every core from one address: each reaches its own

    uint8_t mixed[400] = {};
    for ( int i = 0; i < 4; i++ )
    {
        mixed[i * 100] = 0x40;
        packet_steer_connection_id( mixed + i * 100 + 1, i % Cores, Cores, 5 );
    }
    for ( int i = 0; i < 4; i++ )
    {
        CHECK( send( fd, mixed + i * 100, 100, 0 ) == 100 );
    }
    CHECK( server.reaches( PacketIoCounter_ReceivedDatagrams, 304 ) );
    CHECK( server.total( PacketIoCounter_ReceiveDropWrongCore ) == 0 );
    close( fd );

    // the port is taken: refused, not shared

    char error[PACKET_IO_ERROR_BYTES];
    PacketIoConfig second;
    second.address = bound;
    second.address.ipv4.sin_port = htons( (uint16_t) port );
    CHECK( packet_io_create( second, error ) == nullptr );
    CHECK( strstr( error, "port" ) != nullptr );

    int receive_bytes, send_bytes;
    packet_io_socket_buffers( server.io, &receive_bytes, &send_bytes );
    server.finish();
    printf( "%-28s ok, socket buffers %d %d\n", name, receive_bytes, send_bytes );
}

static void test_refusals()
{
    char error[PACKET_IO_ERROR_BYTES];
    const auto refused = [&error]( const PacketIoConfig & config, const char * reason )
    {
        PacketIo * io = packet_io_create( config, error );
        const bool ok = !io && strstr( error, reason );
        if ( !ok )
        {
            printf( "FAILED: wanted '%s', got '%s'\n", reason, io ? "a server" : error );
        }
        packet_io_destroy( io );
        return ok;
    };

    PacketIoConfig config;
    CHECK( refused( config, "address" ) );
    config.address = loopback( false, 0 );
    config.cores = 65;
    CHECK( refused( config, "cores" ) );
    config.cores = 1;
    config.receive_buffers = 100;
    CHECK( refused( config, "power of two" ) );
    config.receive_buffers = 64;
    config.train_bytes = 100;
    CHECK( refused( config, "train_bytes" ) );
    config.train_bytes = 24000;
    config.player_ticks = 0;
    CHECK( refused( config, "a whole tick for every player" ) );
    config.player_ticks = 2;
    config.players = 60000;
    config.player_tick_bytes = 200000;
    CHECK( refused( config, "2 ticks of 200000 bytes for 60000 players" ) );
    config.players = 1000;
    config.player_tick_bytes = 21000;
    config.game_sockets = 10;
    CHECK( refused( config, "loopback" ) );
    config.game = loopback( false, 1 );
    config.game.ipv4.sin_addr.s_addr = htonl( 0x0A000001 );
    CHECK( refused( config, "loopback" ) );
    config.game = {};
    config.game_sockets = 0;
    config.min_socket_bytes = 2000000000;
    CHECK( refused( config, "rmem_max" ) );
    config.min_socket_bytes = 0;

    const int cpu = 1000000;
    config.cpus = &cpu;
    PacketIo * io = packet_io_create( config, error );
    CHECK( io != nullptr );
    if ( io )
    {
        CHECK( !packet_io_enter( packet_io_core( io, 0 ), error ) );
        CHECK( strstr( error, "cannot run on cpu" ) != nullptr );
        packet_io_destroy( io );
    }
}

// Sockets to a game server: it sees each player at an address of its own, and what it sends one player
// comes back as a run, with the time it arrived

static void test_game()
{
    const int server = socket( AF_INET, SOCK_DGRAM, 0 );
    PacketIoAddress address = {};
    address.ipv4.sin_family = AF_INET;                  // every address, as a game server in the cloud
    socklen_t bytes = sizeof( address );
    CHECK( bind( server, (const struct sockaddr *) &address, sizeof( address.ipv4 ) ) == 0 && getsockname( server, (struct sockaddr *) &address, &bytes ) == 0 );

    char error[PACKET_IO_ERROR_BYTES];
    PacketIoConfig config;
    config.address = loopback( false, 0 );
    config.players = 300;
    config.game = loopback( false, ntohs( address.ipv4.sin_port ) );
    config.game_sockets = 300;
    config.game_receive_buffers = 256;
    PacketIo * io = packet_io_create( config, error );
    if ( !io )
    {
        printf( "FAILED create: %s\n", error );
        failures++;
        return;
    }
    PacketIoCore * core = packet_io_core( io, 0 );
    CHECK( packet_io_enter( core, error ) );
    PacketIoBatch batch;
    for ( int i = 0; i < 3; i++ )
    {
        CHECK( packet_io_update( core, 1000000, 0, &batch ) );
    }

    std::vector<PacketIoAddress> seen;
    for ( int i = 0; i < 300; i++ )
    {
        if ( i % 50 == 0 )                  // no more than the server's socket holds
        {
            for ( int j = i; j < i + 50; j++ )
            {
                PacketIoTrain train;
                CHECK( packet_io_begin( core, PacketIoChannelName_Game, j, &train ) );
                memset( train.data, j & 0xFF, 60 );
                CHECK( packet_io_commit_game( core, &train, j, 60, 60, 1 ) );
            }
            CHECK( packet_io_update( core, 1000000, 0, &batch ) );
        }
        uint8_t data[100];
        PacketIoAddress from = {};
        socklen_t from_bytes = sizeof( from );
        struct pollfd wait = { server, POLLIN, 0 };
        CHECK( poll( &wait, 1, 1000 ) == 1 && recvfrom( server, data, sizeof( data ), 0, (struct sockaddr *) &from, &from_bytes ) == 60 );
        CHECK( data[0] == ( i & 0xFF ) );
        CHECK( ntohl( from.ipv4.sin_addr.s_addr ) == 0x7F400000u + (uint32_t) i + 1 );
        seen.push_back( from );
    }

    const int segment = 1000;
    CHECK( setsockopt( server, IPPROTO_UDP, UDP_SEGMENT, &segment, sizeof( segment ) ) == 0 );
    std::vector<uint8_t> tick( 9500 );
    for ( const PacketIoAddress & to : seen )
    {
        CHECK( sendto( server, tick.data(), tick.size(), 0, (const struct sockaddr *) &to, sizeof( to.ipv4 ) ) == 9500 );
    }
    struct timespec now;
    clock_gettime( CLOCK_REALTIME, &now );
    const int64_t sent = (int64_t) now.tv_sec * 1000000000 + now.tv_nsec;
    std::vector<int> got( 300 );
    int runs = 0;
    for ( int i = 0; i < 1000 && runs < 300; i++ )
    {
        CHECK( packet_io_update( core, 1000000, 0, &batch ) );
        for ( int j = 0; j < batch.num_runs; j++ )
        {
            const PacketIoRun & run = batch.runs[j];
            CHECK( run.bytes == 9500 && run.segment_bytes == 1000 && run.arrived <= sent && run.arrived > sent - 1000000000 );
            got[(size_t) run.socket]++;
            runs++;
        }
    }
    for ( const int n : got )
    {
        CHECK( n == 1 );
    }

    // no server any more

    close( server );
    PacketIoTrain train;
    CHECK( packet_io_begin( core, PacketIoChannelName_Game, 5, &train ) );
    CHECK( packet_io_commit_game( core, &train, 5, 60, 60, 1 ) );
    int refused = 0;
    for ( int i = 0; i < 100 && !refused; i++ )
    {
        CHECK( packet_io_update( core, 10000000, 0, &batch ) );
        for ( int j = 0; j < batch.num_runs; j++ )
        {
            refused += batch.runs[j].bytes == -ECONNREFUSED && batch.runs[j].socket == 5;
        }
    }
    CHECK( refused == 1 );
    packet_io_stop( core );
    packet_io_leave( core );
    packet_io_destroy( io );
    printf( "%-28s ok\n", "game sockets" );
}

// a server that ends leaves its port free at once, whether its cores ran or not

static void test_restart()
{
    int port = 0;
    for ( int i = 0; i < 20; i++ )
    {
        Server server;
        if ( !server.start( loopback( false, port ) ) )
        {
            return;
        }
        port = packet_io_port( server.io );
        const int fd = client_socket( false, port );
        CHECK( echo( fd, i % Cores, 200 ) == i % Cores );
        close( fd );
        server.finish();

        char error[PACKET_IO_ERROR_BYTES];
        PacketIoConfig config;
        config.address = loopback( false, port );
        config.cores = Cores;
        PacketIo * idle = packet_io_create( config, error );
        CHECK( idle != nullptr );
        packet_io_destroy( idle );
    }
}

// a system that answers one call with an error: the refusal names what is missing. In a child, for good

static void test_missing( const char * name, int call, int argument, uint32_t value, int answer, const char * reason )
{
    fflush( stdout );
    const pid_t child = fork();
    if ( child == 0 )
    {
        struct sock_filter code[] = {
            { BPF_LD | BPF_W | BPF_ABS, 0, 0, offsetof( struct seccomp_data, nr ) },
            { BPF_JMP | BPF_JEQ | BPF_K, 0, 3, (uint32_t) call },
            { BPF_LD | BPF_W | BPF_ABS, 0, 0, (uint32_t) offsetof( struct seccomp_data, args ) + 8 * (uint32_t) ( argument < 0 ? 0 : argument ) },
            { BPF_JMP | BPF_JEQ | BPF_K, 0, 1, value },
            { BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ERRNO | (uint32_t) answer },
            { BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW },
        };
        if ( argument < 0 )
        {
            code[3] = { BPF_JMP | BPF_JA, 0, 0, 0 };
        }
        struct sock_fprog program = { sizeof( code ) / sizeof( code[0] ), code };
        if ( prctl( PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0 ) != 0 || prctl( PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program ) != 0 )
        {
            _exit( 2 );
        }
        char error[PACKET_IO_ERROR_BYTES];
        PacketIoConfig config;
        config.address = loopback( false, 0 );
        PacketIo * io = packet_io_create( config, error );
        const bool ok = !io && strstr( error, reason );
        printf( "without %-20s %s\n", name, io ? "STARTED" : error );
        fflush( stdout );
        _exit( ok ? 0 : 1 );
    }
    int status = 0;
    waitpid( child, &status, 0 );
    CHECK( WIFEXITED( status ) && WEXITSTATUS( status ) == 0 );
}

int main()
{
    print_machine();

    PacketIoAddress any = {};
    any.ipv4.sin_family = AF_INET;
    test_echo( "IPv4", any, false );
    any = {};
    any.ipv6.sin6_family = AF_INET6;
    test_echo( "IPv6", any, true );
    test_echo( "IPv4 on an IPv6 socket", any, false );
    test_refusals();
    test_restart();
    test_game();

    test_missing( "io_uring (policy)", __NR_io_uring_setup, -1, 0, EPERM, "forbids io_uring" );
    test_missing( "io_uring", __NR_io_uring_setup, -1, 0, ENOSYS, "has no io_uring" );
    test_missing( "Linux 6.1", __NR_io_uring_setup, -1, 0, EINVAL, "older than Linux 6.1" );
    test_missing( "ring registration", __NR_io_uring_register, -1, 0, EINVAL, "registering the receive buffers" );
    test_missing( "UDP_GRO", __NR_setsockopt, 2, 104, ENOPROTOOPT, "UDP_GRO" );
    test_missing( "SO_TIMESTAMPNS", __NR_setsockopt, 2, SO_TIMESTAMPNS, ENOPROTOOPT, "SO_TIMESTAMPNS" );
    test_missing( "steering", __NR_setsockopt, 2, SO_ATTACH_REUSEPORT_CBPF, EPERM, "each connection to its core" );

    if ( failures )
    {
        printf( "packet_io_socket_test: %d FAILED\n", failures.load() );
        return 1;
    }
    printf( "packet_io_socket_test: passed\n" );
    return 0;
}
