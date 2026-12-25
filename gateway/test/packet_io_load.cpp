/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Load for the gateway's packet I/O, and the plain socket calls it is measured against. By hand:
//
//   PacketIoLoad serve  --io uring|mmsg|gso --job echo|fan --port P --cores N [--cpus a,b] [--fan PACKETS] --seconds S
//   PacketIoLoad client --to ADDRESS --port P --job echo|fan --threads T [--cpus a,b] --flows F --size B --train K
//                       --rate PACKETS_PER_SECOND --cores N --seconds S
//
//   PacketIoLoad blast  --io uring|mmsg|gso --to ADDRESS --port P --cores N [--cpus a,b] --flows F --fan PACKETS
//                       --rate TICKS_PER_SECOND --seconds S
//
// blast needs no other side: each core sends PACKETS to each of F ports every tick, for what a network
// interface does when it is offered more than it carries. A tick it is too late for is skipped and counted.
// echo sends every packet back. fan is one in, many out: a tick packet makes a core send PACKETS to each client
// it has heard from. mmsg is recvmmsg and sendmmsg of single packets. gso is the same calls with runs of
// packets (UDP_GRO, UDP_SEGMENT), as this code uses them through io_uring.
//
// A client flow is a socket and a connection. It measures the time from sending a packet to its return, or
// from the tick to each packet it caused. cpu is the server thread's own, and includes what the kernel does
// for the network on its account.

#include "packet_io.h"
#include "packet_steering.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <map>
#include <netinet/udp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif // #ifndef UDP_SEGMENT

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

static std::map<std::string, std::string> options;
static std::atomic<bool> quit;

static int number( const char * name, int otherwise )
{
    const auto found = options.find( name );
    return found == options.end() ? otherwise : atoi( found->second.c_str() );
}

static std::string text( const char * name, const char * otherwise )
{
    const auto found = options.find( name );
    return found == options.end() ? otherwise : found->second;
}

static std::vector<int> cpu_list()
{
    std::vector<int> cpus;
    const std::string list = text( "cpus", "" );
    for ( size_t at = 0; at < list.size(); )
    {
        cpus.push_back( atoi( list.c_str() + at ) );
        const size_t comma = list.find( ',', at );
        at = comma == std::string::npos ? list.size() : comma + 1;
    }
    return cpus;
}

static void pin( int cpu )
{
    cpu_set_t set;
    CPU_ZERO( &set );
    CPU_SET( (size_t) cpu, &set );
    if ( sched_setaffinity( 0, sizeof( set ), &set ) != 0 )
    {
        perror( "sched_setaffinity" );
    }
}

static int64_t nanoseconds()
{
    struct timespec now;
    clock_gettime( CLOCK_MONOTONIC, &now );
    return (int64_t) now.tv_sec * 1000000000 + now.tv_nsec;
}

struct Cpu
{
    double user = 0, system = 0;
};

static Cpu thread_cpu()
{
    struct rusage usage;
    getrusage( RUSAGE_THREAD, &usage );
    return { (double) usage.ru_utime.tv_sec + (double) usage.ru_utime.tv_usec * 1e-6, (double) usage.ru_stime.tv_sec + (double) usage.ru_stime.tv_usec * 1e-6 };
}

static PacketIoAddress address_of( const std::string & name, int port )
{
    PacketIoAddress address = {};
    if ( inet_pton( AF_INET, name.c_str(), &address.ipv4.sin_addr ) == 1 )
    {
        address.ipv4.sin_family = AF_INET;
    }
    else if ( inet_pton( AF_INET6, name.c_str(), &address.ipv6.sin6_addr ) == 1 )
    {
        address.ipv6.sin6_family = AF_INET6;
    }
    address.ipv4.sin_port = htons( (uint16_t) port );
    return address;
}

static socklen_t bytes_of( const PacketIoAddress & address )
{
    return address.ipv4.sin_family == AF_INET ? sizeof( address.ipv4 ) : sizeof( address.ipv6 );
}

// a packet: a short header, 8 bytes of connection id, a mark, the time it was sent

#define MARK_ECHO       1
#define MARK_HELLO      2
#define MARK_TICK       3
#define HEADER_BYTES    24

static void write_header( uint8_t * data, const uint8_t * id, uint8_t mark, int64_t time )
{
    data[0] = 0x40;
    memcpy( data + 1, id, 8 );
    data[9] = mark;
    memcpy( data + 16, &time, 8 );
}

// ------------------------------------------------------------------------------------------------
// what a server core does with packets, over any way of moving them

struct Outgoing
{
    virtual ~Outgoing() {}
    virtual uint8_t * begin() = 0;                          // room for train_bytes, or null
    virtual void commit( const PacketIoAddress & to, int bytes, int segment_bytes ) = 0;
    int train_bytes = 0;
};

struct Job
{
    bool fan = false;
    int fan_packets = 8;
    int size = 1200;
    std::vector<PacketIoAddress> clients;
    std::vector<uint8_t> payload = std::vector<uint8_t>( 65536, 0x40 );

    void hello( const PacketIoAddress & from )
    {
        for ( const PacketIoAddress & client : clients )
        {
            if ( packet_io_same_address( client, from ) )
            {
                return;
            }
        }
        clients.push_back( from );
    }

    void tick( const uint8_t * data, Outgoing * out )
    {
        const int packets = std::min( fan_packets, out->train_bytes / size );
        for ( const PacketIoAddress & client : clients )
        {
            for ( int left = fan_packets; left > 0; )
            {
                const int n = std::min( left, packets );
                uint8_t * to = out->begin();
                if ( to )
                {
                    memcpy( to, payload.data(), (size_t) ( n * size ) );
                    for ( int i = 0; i < n; i++ )
                    {
                        memcpy( to + i * size, data, HEADER_BYTES );
                    }
                    out->commit( client, n * size, size );
                }
                left -= n;
            }
        }
    }

    // consecutive packets of one size to one address go back together

    void run( const PacketIoDatagram * datagrams, int count, Outgoing * out )
    {
        for ( int i = 0; i < count; )
        {
            const PacketIoDatagram & first = datagrams[i];
            if ( fan )
            {
                if ( first.bytes >= HEADER_BYTES && first.data[9] == MARK_TICK )
                {
                    tick( first.data, out );
                }
                else
                {
                    hello( *first.from );
                }
                i++;
                continue;
            }

            uint8_t * to = out->begin();
            int bytes = 0;
            int n = 0;
            do
            {
                if ( to )
                {
                    memcpy( to + bytes, datagrams[i].data, (size_t) datagrams[i].bytes );
                }
                bytes += datagrams[i].bytes;
                i++;
                n++;
            } while ( i < count && n < PACKET_IO_MAX_TRAIN_PACKETS && datagrams[i - 1].bytes == first.bytes && datagrams[i].bytes <= first.bytes &&
                      bytes + datagrams[i].bytes <= out->train_bytes && ( datagrams[i].from == first.from || packet_io_same_address( *datagrams[i].from, *first.from ) ) );
            if ( to )
            {
                out->commit( *first.from, bytes, first.bytes );
            }
        }
    }
};

// ticks of a blast

struct Ticks
{
    int64_t period = 0, next = 0;
    uint64_t made = 0, skipped = 0;

    void start( int64_t now )
    {
        period = text( "job", "echo" ) == "blast" ? 1000000000 / number( "rate", 60 ) : 0;
        next = now;
    }

    bool due( int64_t now )
    {
        if ( !period || now < next )
        {
            return false;
        }
        next += period;
        while ( next <= now )
        {
            next += period;
            skipped++;
        }
        made++;
        return true;
    }

    int64_t wait( int64_t now ) const { return period ? std::max<int64_t>( 1, next - now ) : 10000000; }
};

struct CoreResult
{
    uint64_t received = 0, sent = 0, sent_bytes = 0, dropped = 0;
    Ticks ticks;
    int64_t longest_block = 0;              // the longest the link kept a queue from emptying, and when it ended
    int64_t longest_block_at = 0;

    void blocked( int64_t since, int64_t now )
    {
        if ( now - since > longest_block )
        {
            longest_block = now - since;
            longest_block_at = now;
        }
    }
    Cpu cpu;
    double seconds = 0;
};

static void configure( Job * job )
{
    job->fan = text( "job", "echo" ) == "fan";
    job->fan_packets = number( "fan", 8 );
    job->size = number( "size", 1200 );
    if ( text( "job", "echo" ) == "blast" )
    {
        for ( int i = 0; i < number( "flows", 8 ); i++ )
        {
            job->clients.push_back( address_of( text( "to", "127.0.0.1" ), number( "port", 47100 ) + i ) );
        }
    }
}

struct UringOutgoing : Outgoing
{
    PacketIoCore * core = nullptr;
    PacketIoTrain train;
    uint8_t * begin() override { return packet_io_begin( core, PacketIoChannelName_Public, PACKET_IO_NO_OWNER, &train ) ? train.data : nullptr; }
    void commit( const PacketIoAddress & to, int bytes, int segment_bytes ) override { packet_io_commit( core, &train, to, bytes, segment_bytes, 0 ); }
};

static void serve_uring( PacketIoCore * core, int train_bytes, CoreResult * result )
{
    char error[PACKET_IO_ERROR_BYTES];
    if ( !packet_io_enter( core, error ) )
    {
        printf( "%s\n", error );
        exit( 1 );
    }
    Job job;
    configure( &job );
    UringOutgoing out;
    out.core = core;
    out.train_bytes = train_bytes;
    const int64_t start = nanoseconds();
    result->ticks.start( start );
    int64_t empty_at = start;
    const Cpu before = thread_cpu();
    PacketIoBatch batch;
    while ( !quit )
    {
        const bool ok = packet_io_update( core, result->ticks.wait( nanoseconds() ), 0, &batch );
        if ( packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_SendQueued ) == 0 )
        {
            empty_at = nanoseconds();
        }
        else
        {
            result->blocked( empty_at, nanoseconds() );
        }
        if ( result->ticks.due( nanoseconds() ) )
        {
            job.tick( job.payload.data(), &out );
        }
        if ( !ok )
        {
            printf( "core failed: %s\n", strerror( packet_io_failure( core ) ) );
            exit( 1 );
        }
        job.run( batch.datagrams, batch.num_datagrams, &out );
    }
    const Cpu after = thread_cpu();
    result->cpu = { after.user - before.user, after.system - before.system };
    result->seconds = (double) ( nanoseconds() - start ) * 1e-9;
    packet_io_stop( core );
    for ( int i = 0; i < 1000 && !packet_io_stopped( core ); i++ )
    {
        packet_io_update( core, 1000000, 0, &batch );
    }
    if ( !packet_io_stopped( core ) )
    {
        printf( "core did not drain\n" );
    }
    packet_io_leave( core );
    result->received = packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_ReceivedDatagrams );
    result->sent = packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_SentDatagrams );
    result->sent_bytes = packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_SentBytes );
}

// the baseline: recvmmsg and sendmmsg on a blocking SO_REUSEPORT socket, 64 messages a call

struct MmsgOutgoing : Outgoing
{
    static constexpr int Messages = 64;
    int fd = -1;
    bool segments = false;
    CoreResult * result = nullptr;
    std::vector<uint8_t> memory;
    int slots = 0, used = 0, messages = 0, capacity = 0;
    std::vector<struct mmsghdr> message;
    std::vector<struct iovec> vector;
    std::vector<PacketIoAddress> to;
    std::vector<uint64_t> control;
    std::vector<int> packets;

    void open( int socket, bool gso, int bytes, CoreResult * counted )
    {
        fd = socket;
        segments = gso;
        train_bytes = bytes;
        result = counted;
        slots = 64;
        capacity = gso ? slots : slots * PACKET_IO_MAX_TRAIN_PACKETS;
        memory.resize( (size_t) ( slots * bytes ) );
        message.resize( (size_t) capacity );
        vector.resize( (size_t) capacity );
        to.resize( (size_t) capacity );
        control.resize( (size_t) capacity * 4 );
        packets.resize( (size_t) capacity );
    }

    uint8_t * begin() override
    {
        if ( used == slots )
        {
            flush();
        }
        return memory.data() + used * train_bytes;
    }

    void add( uint8_t * data, int bytes, int segment_bytes, const PacketIoAddress & address )
    {
        const size_t i = (size_t) messages++;
        to[i] = address;
        vector[i] = { data, (size_t) bytes };
        packets[i] = ( bytes + segment_bytes - 1 ) / segment_bytes;
        struct msghdr * header = &message[i].msg_hdr;
        *header = {};
        header->msg_name = &to[i];
        header->msg_namelen = bytes_of( address );
        header->msg_iov = &vector[i];
        header->msg_iovlen = 1;
        if ( packets[i] > 1 )
        {
            header->msg_control = &control[i * 4];
            header->msg_controllen = CMSG_SPACE( sizeof( uint16_t ) );
            struct cmsghdr * c = CMSG_FIRSTHDR( header );
            c->cmsg_level = IPPROTO_UDP;
            c->cmsg_type = UDP_SEGMENT;
            c->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );
            const uint16_t segment = (uint16_t) segment_bytes;
            memcpy( CMSG_DATA( c ), &segment, sizeof( segment ) );
        }
    }

    void commit( const PacketIoAddress & address, int bytes, int segment_bytes ) override
    {
        uint8_t * data = memory.data() + used * train_bytes;
        used++;
        if ( segments )
        {
            add( data, bytes, segment_bytes, address );
        }
        else
        {
            for ( int offset = 0; offset < bytes; offset += segment_bytes )
            {
                add( data + offset, std::min( segment_bytes, bytes - offset ), segment_bytes, address );
            }
        }
    }

    void flush()
    {
        for ( int at = 0; at < messages; )
        {
            const int n = sendmmsg( fd, &message[(size_t) at], (unsigned) std::min( Messages, messages - at ), 0 );
            if ( n <= 0 )
            {
                result->dropped++;
                at++;
                continue;
            }
            for ( int i = 0; i < n; i++ )
            {
                result->sent += (uint64_t) packets[(size_t) ( at + i )];
                result->sent_bytes += message[(size_t) ( at + i )].msg_len;
            }
            at += n;
        }
        messages = 0;
        used = 0;
    }
};

static void serve_mmsg( int fd, bool gso, int train_bytes, int cpu, CoreResult * result )
{
    if ( cpu >= 0 )
    {
        pin( cpu );
    }
    Job job;
    configure( &job );
    MmsgOutgoing out;
    out.open( fd, gso, train_bytes, result );

    const int messages = 64;
    const size_t bytes = gso ? 65536 : 2048;
    std::vector<uint8_t> memory( (size_t) messages * bytes );
    std::vector<uint64_t> control( (size_t) messages * 8 );
    std::vector<PacketIoAddress> from( (size_t) messages );
    std::vector<struct iovec> vector( (size_t) messages );
    std::vector<struct mmsghdr> message( (size_t) messages );
    std::vector<PacketIoDatagram> datagrams;

    const int64_t start = nanoseconds();
    result->ticks.start( start );
    const Cpu before = thread_cpu();
    while ( !quit && result->ticks.period )
    {
        const int64_t now = nanoseconds();
        if ( result->ticks.due( now ) )
        {
            job.tick( job.payload.data(), &out );
            out.flush();
            result->blocked( now, nanoseconds() );
            continue;
        }
        const int64_t wait = result->ticks.wait( now );
        const struct timespec sleep = { wait / 1000000000, wait % 1000000000 };
        nanosleep( &sleep, nullptr );
    }
    while ( !quit )
    {
        for ( size_t i = 0; i < (size_t) messages; i++ )
        {
            vector[i] = { &memory[i * bytes], bytes };
            message[i] = {};
            message[i].msg_hdr.msg_name = &from[i];
            message[i].msg_hdr.msg_namelen = sizeof( PacketIoAddress );
            message[i].msg_hdr.msg_iov = &vector[i];
            message[i].msg_hdr.msg_iovlen = 1;
            message[i].msg_hdr.msg_control = &control[i * 8];
            message[i].msg_hdr.msg_controllen = gso ? 64 : 0;
        }
        const int n = recvmmsg( fd, message.data(), (unsigned) messages, MSG_WAITFORONE, nullptr );
        if ( n <= 0 )
        {
            continue;
        }
        datagrams.clear();
        for ( size_t i = 0; i < (size_t) n; i++ )
        {
            int segment = (int) message[i].msg_len;
            for ( struct cmsghdr * c = gso ? CMSG_FIRSTHDR( &message[i].msg_hdr ) : nullptr; c; c = CMSG_NXTHDR( &message[i].msg_hdr, c ) )
            {
                if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
                {
                    memcpy( &segment, CMSG_DATA( c ), sizeof( segment ) );
                }
            }
            for ( int offset = 0; offset < (int) message[i].msg_len; offset += segment )
            {
                datagrams.push_back( { &memory[i * bytes] + offset, std::min( segment, (int) message[i].msg_len - offset ), &from[i], 0 } );
            }
        }
        result->received += datagrams.size();
        job.run( datagrams.data(), (int) datagrams.size(), &out );
        out.flush();
    }
    const Cpu after = thread_cpu();
    result->cpu = { after.user - before.user, after.system - before.system };
    result->seconds = (double) ( nanoseconds() - start ) * 1e-9;
}

// packets the machine lost after a send said it had them, or for want of a send buffer (IPv4)

static long long send_buffer_errors()
{
    long long value = 0;
    if ( FILE * file = fopen( "/proc/net/snmp", "r" ) )
    {
        char line[512];
        while ( fgets( line, sizeof( line ), file ) )
        {
            sscanf( line, "Udp: %*d %*d %*d %*d %*d %lld", &value );
        }
        fclose( file );
    }
    return value;
}

static int serve()
{
    const long long errors_before = send_buffer_errors();
    const int cores = number( "cores", 1 );
    const int seconds = number( "seconds", 5 );
    const std::string how = text( "io", "uring" );
    const std::vector<int> cpus = cpu_list();
    const int train_bytes = number( "train-bytes", 24000 );
    const PacketIoAddress address = address_of( text( "bind", "0.0.0.0" ), text( "job", "echo" ) == "blast" ? 0 : number( "port", 47100 ) );
    std::vector<CoreResult> results( (size_t) cores );
    std::vector<std::thread> threads;
    std::vector<int> sockets;
    PacketIo * io = nullptr;

    if ( how == "uring" )
    {
        char error[PACKET_IO_ERROR_BYTES];
        PacketIoConfig config;
        config.address = address;
        config.cores = cores;
        config.cpus = cpus.empty() ? nullptr : cpus.data();
        config.train_bytes = train_bytes;
        config.players = 1;                 // all trains are of no owner here
        config.spare_trains = number( "trains", 1024 );
        config.receive_buffers = number( "buffers", config.receive_buffers );
        config.public_sockets = number( "public-sockets", config.public_sockets );
        config.receive_socket_bytes = number( "socket-buffer", config.receive_socket_bytes );
        config.send_socket_bytes = number( "send-buffer", config.send_socket_bytes );
        config.min_socket_bytes = 0;
        io = packet_io_create( config, error );
        if ( !io )
        {
            printf( "%s\n", error );
            return 1;
        }
        for ( int i = 0; i < cores; i++ )
        {
            threads.emplace_back( serve_uring, packet_io_core( io, i ), train_bytes, &results[(size_t) i] );
        }
    }
    else
    {
        const bool gso = how == "gso";
        for ( int i = 0; i < cores; i++ )
        {
            const int fd = socket( address.ipv4.sin_family, SOCK_DGRAM, 0 );
            const int one = 1, buffer = number( "socket-buffer", 4 << 20 ), send_buffer = number( "send-buffer", 212992 );
            struct timeval timeout = { 0, 100000 };
            setsockopt( fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof( one ) );
            setsockopt( fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof( buffer ) );
            setsockopt( fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof( send_buffer ) );
            setsockopt( fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof( timeout ) );
            if ( gso )
            {
                setsockopt( fd, IPPROTO_UDP, UDP_GRO, &one, sizeof( one ) );
            }
            if ( i == 0 && number( "steer", 1 ) )
            {
                struct sock_filter code[PACKET_STEER_PROGRAM_LENGTH];
                packet_steer_program( code, cores, 1 );
                struct sock_fprog program = { PACKET_STEER_PROGRAM_LENGTH, code };
                setsockopt( fd, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &program, sizeof( program ) );
            }
            if ( bind( fd, (const struct sockaddr *) &address, bytes_of( address ) ) != 0 )
            {
                perror( "bind" );
                return 1;
            }
            sockets.push_back( fd );
        }
        for ( int i = 0; i < cores; i++ )
        {
            threads.emplace_back( serve_mmsg, sockets[(size_t) i], gso, train_bytes, cpus.empty() ? -1 : cpus[(size_t) i], &results[(size_t) i] );
        }
    }

    printf( "serving\n" );
    fflush( stdout );
    for ( int i = 0; i < seconds * 10 && !quit; i++ )
    {
        usleep( 100000 );
        if ( io && number( "live", 0 ) && i % ( 10 * number( "live", 0 ) ) == 0 )
        {
            for ( int c = 0; c < cores; c++ )
            {
                printf( "%4d s core %d: received %llu sent %llu queued %llu\n", i / 10, c, (unsigned long long) packet_io_counter( packet_io_core( io, c ), PacketIoChannelName_Public, PacketIoCounter_ReceivedDatagrams ),
                        (unsigned long long) packet_io_counter( packet_io_core( io, c ), PacketIoChannelName_Public, PacketIoCounter_SentDatagrams ),
                        (unsigned long long) packet_io_counter( packet_io_core( io, c ), PacketIoChannelName_Public, PacketIoCounter_SendQueued ) );
            }
            fflush( stdout );
        }
    }
    quit = true;
    for ( std::thread & thread : threads )
    {
        thread.join();
    }

    for ( int i = 0; i < cores; i++ )
    {
        const CoreResult & r = results[(size_t) i];
        const double cpu = r.cpu.user + r.cpu.system;
        const double packets = (double) ( r.received + r.sent );
        printf( "%-5s core %d: in %llu out %llu, cpu %.2f s of %.1f (user %.0f%% system %.0f%%), %.0f ns a packet moved, %.1f Gbit out per cpu second\n", how.c_str(), i,
                (unsigned long long) r.received, (unsigned long long) r.sent, cpu, r.seconds, cpu > 0 ? 100 * r.cpu.user / cpu : 0, cpu > 0 ? 100 * r.cpu.system / cpu : 0,
                packets > 0 ? cpu * 1e9 / packets : 0, cpu > 0 ? (double) r.sent_bytes * 8e-9 / cpu : 0 );
        if ( r.ticks.period )
        {
            printf( "      %.3f Gbit/s sent, ticks %llu skipped %llu, longest wait for the link %.1f ms at %.3f\n", (double) r.sent_bytes * 8e-9 / r.seconds, (unsigned long long) r.ticks.made,
                    (unsigned long long) r.ticks.skipped, (double) r.longest_block * 1e-6, (double) r.longest_block_at * 1e-9 );
        }
        if ( io )
        {
            printf( "      " );
            for ( int c = 0; c < PacketIoCounter_Count; c++ )
            {
                const uint64_t value = packet_io_counter( packet_io_core( io, i ), PacketIoChannelName_Public, (PacketIoCounter) c );
                if ( value )
                {
                    printf( " %s %llu", packet_io_counter_name( (PacketIoCounter) c ), (unsigned long long) value );
                }
            }
            printf( "\n" );
        }
    }
    if ( const long long errors = send_buffer_errors() - errors_before )
    {
        printf( "      UdpSndbufErrors %lld\n", errors );
    }
    packet_io_destroy( io );
    for ( const int fd : sockets )
    {
        close( fd );
    }
    return 0;
}

// ------------------------------------------------------------------------------------------------
// client

struct ClientResult
{
    uint64_t sent = 0, received = 0, received_bytes = 0;
    std::vector<uint64_t> times = std::vector<uint64_t>( 4096, 0 );         // log buckets, 64 an octave
};

static size_t bucket_of( int64_t ns )
{
    const uint64_t value = ns < 64 ? 64 : (uint64_t) ns;
    const int octave = 63 - __builtin_clzll( value );
    return std::min<size_t>( 4095, (size_t) octave * 64 + ( ( value >> ( octave - 6 ) ) & 63 ) );
}

static double bucket_us( size_t bucket )
{
    return (double) ( ( 64 + ( bucket & 63 ) ) << ( bucket / 64 ) ) / 64 / 1000;
}

struct Flow
{
    int fd;
    uint8_t id[8];
};

static void client_receive( Flow * flow, std::vector<uint8_t> * memory, ClientResult * result )
{
    for ( int i = 0; i < 8; i++ )
    {
        alignas( 8 ) uint8_t control[64];
        struct iovec vector = { memory->data(), memory->size() };
        struct msghdr message = {};
        message.msg_iov = &vector;
        message.msg_iovlen = 1;
        message.msg_control = control;
        message.msg_controllen = sizeof( control );
        const ssize_t got = recvmsg( flow->fd, &message, MSG_DONTWAIT );
        if ( got <= 0 )
        {
            return;
        }
        int segment = (int) got;
        for ( struct cmsghdr * c = CMSG_FIRSTHDR( &message ); c; c = CMSG_NXTHDR( &message, c ) )
        {
            if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
            {
                memcpy( &segment, CMSG_DATA( c ), sizeof( segment ) );
            }
        }
        const int64_t now = nanoseconds();
        for ( int offset = 0; offset + HEADER_BYTES <= (int) got; offset += segment )
        {
            int64_t time;
            memcpy( &time, memory->data() + offset + 16, 8 );
            result->times[bucket_of( now - time )]++;
            result->received++;
        }
        result->received_bytes += (uint64_t) got;
    }
}

static void client_thread( int index, int cpu, ClientResult * result )
{
    if ( cpu >= 0 )
    {
        pin( cpu );
    }
    const bool fan = text( "job", "echo" ) == "fan";
    const int flows = number( "flows", 8 );
    const int size = number( "size", 1200 );
    const int train = number( "train", 1 );
    const int threads = number( "threads", 1 );
    const int cores = number( "cores", 1 );
    const double rate = (double) number( "rate", 100000 ) / threads;
    const PacketIoAddress to = address_of( text( "to", "127.0.0.1" ), number( "port", 47100 ) );

    std::vector<Flow> flow( (size_t) flows );
    for ( int i = 0; i < flows; i++ )
    {
        Flow * f = &flow[(size_t) i];
        f->fd = socket( to.ipv4.sin_family, SOCK_DGRAM, 0 );
        const int one = 1, buffer = 4 << 20;
        setsockopt( f->fd, IPPROTO_UDP, UDP_GRO, &one, sizeof( one ) );
        setsockopt( f->fd, SOL_SOCKET, SO_RCVBUF, &buffer, sizeof( buffer ) );
        setsockopt( f->fd, SOL_SOCKET, SO_SNDBUF, &buffer, sizeof( buffer ) );
        if ( train > 1 )
        {
            setsockopt( f->fd, IPPROTO_UDP, UDP_SEGMENT, &size, sizeof( size ) );
        }
        if ( connect( f->fd, (const struct sockaddr *) &to, bytes_of( to ) ) != 0 )
        {
            perror( "connect" );
        }
        memset( f->id, index, 8 );
        packet_steer_connection_id( f->id, i % cores, cores, (uint16_t) ( index * 251 + i * 31 ) );
    }

    std::vector<uint8_t> out( (size_t) ( size * train ), 0x40 );
    std::vector<uint8_t> in( 65536 );
    std::vector<uint8_t> hello( 64, 0 );
    const int64_t start = nanoseconds();
    const int64_t end = start + (int64_t) number( "seconds", 3 ) * 1000000000;
    int64_t next_hello = start;
    uint64_t sends = 0;
    size_t turn = 0;

    for ( int64_t now = start; now < end + 100000000; now = nanoseconds() )
    {
        if ( fan && now >= next_hello )
        {
            for ( Flow & f : flow )
            {
                write_header( hello.data(), f.id, MARK_HELLO, now );
                (void) !send( f.fd, hello.data(), hello.size(), 0 );
            }
            next_hello = now + 1000000000;
        }

        // fan: rate is ticks a second, on the first thread, one to every core. echo: packets a second

        if ( now < end && ( !fan || index == 0 ) )
        {
            const double sends_a_second = fan ? rate * threads : rate / train;
            const uint64_t due = (uint64_t) ( (double) ( now - start ) * 1e-9 * sends_a_second );
            for ( int burst = 0; sends < due && burst < 16; burst++, sends++ )
            {
                if ( fan )
                {
                    for ( int c = 0; c < cores; c++ )
                    {
                        write_header( hello.data(), flow[(size_t) c].id, MARK_TICK, nanoseconds() );
                        (void) !send( flow[(size_t) c].fd, hello.data(), hello.size(), 0 );
                    }
                    result->sent++;
                    continue;
                }
                Flow * f = &flow[turn++ % flow.size()];
                const int64_t time = nanoseconds();
                for ( int i = 0; i < train; i++ )
                {
                    write_header( &out[(size_t) ( i * size )], f->id, MARK_ECHO, time );
                }
                if ( send( f->fd, out.data(), out.size(), MSG_DONTWAIT ) > 0 )
                {
                    result->sent += (uint64_t) train;
                }
            }
        }

        for ( Flow & f : flow )
        {
            client_receive( &f, &in, result );
        }
    }

    for ( Flow & f : flow )
    {
        close( f.fd );
    }
}

static int client()
{
    const int threads = number( "threads", 1 );
    const std::vector<int> cpus = cpu_list();
    std::vector<ClientResult> results( (size_t) threads );
    std::vector<std::thread> running;
    for ( int i = 0; i < threads; i++ )
    {
        running.emplace_back( client_thread, i, cpus.empty() ? -1 : cpus[(size_t) i], &results[(size_t) i] );
    }
    for ( std::thread & thread : running )
    {
        thread.join();
    }

    ClientResult total;
    for ( const ClientResult & r : results )
    {
        total.sent += r.sent;
        total.received += r.received;
        total.received_bytes += r.received_bytes;
        for ( size_t i = 0; i < total.times.size(); i++ )
        {
            total.times[i] += r.times[i];
        }
    }

    double at[3] = {};
    const double shares[3] = { 0.5, 0.99, 0.999 };
    for ( int s = 0; s < 3; s++ )
    {
        uint64_t seen = 0;
        for ( size_t i = 0; i < total.times.size() && total.received; i++ )
        {
            seen += total.times[i];
            if ( (double) seen >= shares[s] * (double) total.received )
            {
                at[s] = bucket_us( i );
                break;
            }
        }
    }
    const double seconds = number( "seconds", 3 );
    printf( "client: sent %.3f Mpps, back %.3f Mpps %.2f Gbit/s (%.2f%% of sent), us p50 %.0f p99 %.0f p99.9 %.0f\n", (double) total.sent / seconds * 1e-6,
            (double) total.received / seconds * 1e-6, (double) total.received_bytes * 8e-9 / seconds, total.sent ? 100.0 * (double) total.received / (double) total.sent : 0, at[0], at[1], at[2] );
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
    if ( argc > 1 && strcmp( argv[1], "blast" ) == 0 )
    {
        options["job"] = "blast";
    }
    signal( SIGTERM, []( int )
            { quit = true; } );
    signal( SIGINT, []( int )
            { quit = true; } );
    if ( argc > 1 && ( strcmp( argv[1], "serve" ) == 0 || strcmp( argv[1], "blast" ) == 0 ) )
    {
        return serve();
    }
    if ( argc > 1 && strcmp( argv[1], "client" ) == 0 )
    {
        return client();
    }
    printf( "usage: PacketIoLoad serve|client|blast --option value ... (see the top of packet_io_load.cpp)\n" );
    return 2;
}
