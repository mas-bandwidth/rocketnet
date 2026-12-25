/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// 1,000 clients whose packets of 120 bytes all come in the same millisecond, 60 times a second, to one core that
// is busy sending all the while, on socket buffers of the size a rented machine may give. A functional test: real sockets on
// the loopback, and real time.
//
//   PacketIoBurstTest [seconds] [public sockets] [first cpu]
//
// A client is a connection id: that is what picks the socket, so eight threads send for all of them. The core never
// rests: each update is given 32 more trains of 10 packets, as when a tick from the game is going out. Every packet
// is numbered, so what is lost is known without asking the kernel. No loss is the pass on Linux 6. On 7, which
// does less receive work a call, the number is reported and is no failure.

#include "packet_io.h"
#include "packet_steering.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <netinet/udp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/utsname.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

static const int Clients = 1000;
static const int Senders = 8;
static const int PacketBytes = 120;
static const int64_t Period = 1000000000 / 60;

static int64_t nanoseconds()
{
    struct timespec now;
    clock_gettime( CLOCK_MONOTONIC, &now );
    return (int64_t) now.tv_sec * 1000000000 + now.tv_nsec;
}

static void pin( int cpu )
{
    if ( cpu < 0 )
    {
        return;
    }
    cpu_set_t set;
    CPU_ZERO( &set );
    CPU_SET( (size_t) cpu, &set );
    if ( sched_setaffinity( 0, sizeof( set ), &set ) != 0 )
    {
        perror( "sched_setaffinity" );
    }
}

int main( int argc, char ** argv )
{
    const int seconds = argc > 1 ? atoi( argv[1] ) : 10;
    const int first_cpu = argc > 3 ? atoi( argv[3] ) : -1;
    const auto cpu = [first_cpu]( int i )
    { return first_cpu < 0 ? -1 : first_cpu + i; };
    const int core_cpu = cpu( 0 );

    char error[PACKET_IO_ERROR_BYTES];
    PacketIoConfig config;
    config.address.ipv4.sin_family = AF_INET;
    config.address.ipv4.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    config.cpus = first_cpu < 0 ? nullptr : &core_cpu;
    config.receive_socket_bytes = 212992;
    if ( argc > 2 )
    {
        config.public_sockets = atoi( argv[2] );
    }
    PacketIo * io = packet_io_create( config, error );
    if ( !io )
    {
        printf( "%s\n", error );
        return 1;
    }
    struct sockaddr_in to = config.address.ipv4;
    to.sin_port = htons( (uint16_t) packet_io_port( io ) );

    // somebody to send to

    std::atomic<bool> quit = false;
    PacketIoAddress sink = config.address;
    const int sink_fd = socket( AF_INET, SOCK_DGRAM, 0 );
    socklen_t bytes = sizeof( sink );
    const int one = 1;
    struct timeval timeout = { 0, 100000 };
    setsockopt( sink_fd, IPPROTO_UDP, UDP_GRO, &one, sizeof( one ) );
    setsockopt( sink_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof( timeout ) );
    if ( bind( sink_fd, (const struct sockaddr *) &sink, sizeof( sink.ipv4 ) ) != 0 || getsockname( sink_fd, (struct sockaddr *) &sink, &bytes ) != 0 )
    {
        perror( "bind" );
        return 1;
    }
    std::thread sink_thread( [&]()
                             {
        pin( cpu( 1 ) );
        std::vector<uint8_t> memory( 65536 );
        while ( !quit ){
            (void) !recv( sink_fd, memory.data(), memory.size(), 0 );
} } );

    // the clients

    const int64_t start = nanoseconds() + 200000000;
    const int ticks = seconds * 60;
    std::atomic<uint64_t> sent = 0;
    std::vector<int64_t> spread[Senders];
    std::vector<std::thread> senders;
    for ( int s = 0; s < Senders; s++ )
    {
        senders.emplace_back( [&, s]()
                              {
            pin( cpu( 2 + s ) );
            const int each = Clients / Senders;
            const int fd = socket( AF_INET, SOCK_DGRAM, 0 );
            const int buffer = 1 << 20;
            setsockopt( fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof( buffer ) );
            std::vector<uint8_t> data( (size_t) ( each * PacketBytes ), 0x55 );
            std::vector<struct iovec> vectors( (size_t) each );
            std::vector<struct mmsghdr> messages( (size_t) each );
            uint32_t random = 12345u + (uint32_t) s;
            for ( int i = 0; i < each; i++ )
            {
                uint8_t * packet = &data[(size_t) ( i * PacketBytes )];
                packet[0] = 0x40;
                for ( int b = 1; b < 9; b++ )
                {
                    random = random * 1664525u + 1013904223u;
                    packet[b] = (uint8_t) ( random >> 24 );
                }
                const uint32_t client = (uint32_t) ( s * each + i );
                memcpy( packet + 12, &client, 4 );
                vectors[(size_t) i] = { packet, PacketBytes };
                messages[(size_t) i] = {};
                messages[(size_t) i].msg_hdr.msg_name = &to;
                messages[(size_t) i].msg_hdr.msg_namelen = sizeof( to );
                messages[(size_t) i].msg_hdr.msg_iov = &vectors[(size_t) i];
                messages[(size_t) i].msg_hdr.msg_iovlen = 1;
            }
            for ( int tick = 0; tick < ticks; tick++ )
            {
                const int64_t due = start + tick * Period;
                const struct timespec until = { ( due - 200000 ) / 1000000000, ( due - 200000 ) % 1000000000 };
                clock_nanosleep( CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr );
                while ( nanoseconds() < due )
                {
                }
                for ( int i = 0; i < each; i++ ){
                    memcpy( &data[(size_t) ( i * PacketBytes + 16 )], &tick, 4 );
}
                for ( int at = 0; at < each; )
                {
                    const int n = sendmmsg( fd, &messages[(size_t) at], (unsigned) ( each - at ), 0 );
                    if ( n <= 0 ){
                        break;
}
                    at += n;
                    sent += (uint64_t) n;
                }
                spread[s].push_back( nanoseconds() - due );
            }
            close( fd ); } );
    }

    // the core

    std::vector<int> next( (size_t) Clients, 0 );
    uint64_t received = 0, out_of_order = 0, trains = 0;
    int64_t begun = 0, ended = 0, oldest = 0;
    std::thread core_thread( [&]()
                             {
        PacketIoCore * core = packet_io_core( io, 0 );
        char why[PACKET_IO_ERROR_BYTES];
        if ( !packet_io_enter( core, why ) )
        {
            printf( "%s\n", why );
            exit( 1 );
        }
        begun = nanoseconds();
        int player = 0;
        while ( nanoseconds() < start + ticks * Period + 200000000 )
        {
            PacketIoBatch batch;
            if ( !packet_io_update( core, 0, 0, &batch ) )
            {
                printf( "the core failed: %s\n", strerror( packet_io_failure( core ) ) );
                exit( 1 );
            }
            struct timespec wall;
            clock_gettime( CLOCK_REALTIME, &wall );
            for ( int i = 0; i < batch.num_datagrams; i++ )
            {
                uint32_t client;
                int tick;
                memcpy( &client, batch.datagrams[i].data + 12, 4 );
                memcpy( &tick, batch.datagrams[i].data + 16, 4 );
                oldest = std::max<int64_t>( oldest, (int64_t) wall.tv_sec * 1000000000 + wall.tv_nsec - batch.datagrams[i].arrived );
                out_of_order += tick < next[client];
                next[client] = tick + 1;
                received++;
            }
            for ( int i = 0; i < 32; i++ )
            {
                PacketIoTrain train;
                player = ( player + 1 ) % config.players;
                if ( !packet_io_begin( core, PacketIoChannelName_Public, player, &train ) ){
                    continue;
}
                memset( train.data, 0x40, 12000 );
                trains += packet_io_commit( core, &train, sink, 12000, 1200, 0 );
            }
        }
        ended = nanoseconds();
        packet_io_leave( core ); } );
    core_thread.join();
    for ( std::thread & sender : senders )
    {
        sender.join();
    }
    quit = true;
    sink_thread.join();
    close( sink_fd );

    std::vector<int64_t> all;
    for ( const std::vector<int64_t> & s : spread )
    {
        all.insert( all.end(), s.begin(), s.end() );
    }
    std::sort( all.begin(), all.end() );
    const uint64_t dropped = packet_io_counter( packet_io_core( io, 0 ), PacketIoChannelName_Public, PacketIoCounter_ReceiveDropSocket );
    const uint64_t lost = sent - received;
    int socket_bytes, send_bytes;
    packet_io_socket_buffers( io, &socket_bytes, &send_bytes );
    struct utsname name;
    uname( &name );
    printf( "kernel %s, %d public sockets of %d bytes\n", name.release, config.public_sockets, socket_bytes );
    printf( "sent %llu, received %llu, lost %llu (%.3f%%), receive_drop_socket %llu, times out of buffers %llu\n", (unsigned long long) sent.load(), (unsigned long long) received,
            (unsigned long long) lost, 100.0 * (double) lost / (double) sent.load(), (unsigned long long) dropped,
            (unsigned long long) packet_io_counter( packet_io_core( io, 0 ), PacketIoChannelName_Public, PacketIoCounter_ReceiveNoBuffers ) );
    printf( "a burst took its senders us: median %.0f, 99%% %.0f. The longest a packet waited: %.1f ms. The core sent %.1f Gbit/s meanwhile\n", (double) all[all.size() / 2] * 1e-3,
            (double) all[all.size() * 99 / 100] * 1e-3, (double) oldest * 1e-6, (double) trains * 12000 * 8 / (double) ( ended - begun ) );
    packet_io_destroy( io );

    const bool seven = atoi( name.release ) >= 7;
    const bool passed = received > 0 && out_of_order == 0 && ( lost == 0 || seven );
    printf( "packet_io_burst_test: %s\n", passed ? ( lost ? "reported" : "passed" ) : "FAILED" );
    return passed ? 0 : 1;
}
