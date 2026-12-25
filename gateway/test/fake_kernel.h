/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_TEST_FAKE_KERNEL_H
#define ROCKETNET_GATEWAY_TEST_FAKE_KERNEL_H

#include "../core/packet_io_core.h"

#include <deque>
#include <errno.h>
#include <functional>
#include <limits.h>
#include <netinet/udp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <vector>

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

// Built with the address sanitizer, a read past the end of a packet is seen

#if defined( __has_feature )
#if __has_feature( address_sanitizer )
#include <sanitizer/asan_interface.h>
#endif // #if __has_feature( address_sanitizer )
#endif // #if defined( __has_feature )
#ifndef ASAN_POISON_MEMORY_REGION
#define ASAN_POISON_MEMORY_REGION( at, bytes ) ( (void) ( at ), (void) ( bytes ) )
#define ASAN_UNPOISON_MEMORY_REGION( at, bytes ) ( (void) ( at ), (void) ( bytes ) )
#endif // #ifndef ASAN_POISON_MEMORY_REGION

/*
    A stand-in for the kernel behind one core: the real submission and completion rings in plain memory,
    no system call, no socket and no clock. enter does what io_uring does with each request, and gives
    arrivals to the armed receive as the kernel would.
*/

struct FakeRun
{
    std::vector<uint8_t> payload;
    int segment_bytes = 0;                  // 0: no segment size, as for a single packet
    uint32_t socket_drops = 0;              // 0: no drop count
    uint32_t flags = 0;
    uint32_t name_bytes = sizeof( struct sockaddr_in );
    uint16_t port = 1000;
    uint32_t address = 0x0A000001;
    int socket = 0;                         // which public one, or which to the game server
    int64_t arrived = 0;                    // 0: no arrival time
    int error = 0;                          // the errno the receive ends with instead
};

struct FakeSend
{
    int channel;
    int file;
    int slot;
    std::vector<uint8_t> bytes;
    int segment_bytes;
    PacketIoAddress to;
    uint32_t name_bytes;
};

struct FakeKernel
{
    unsigned sq_head = 0, sq_tail = 0, cq_head = 0, cq_tail = 0, flags = 0;
    std::vector<struct io_uring_sqe> sqes;
    std::vector<struct io_uring_cqe> cqes;
    PacketIoConfig config;
    PacketIoCore * core = nullptr;
    uint8_t * memory = nullptr;

    std::deque<FakeRun> network;            // runs waiting in the public socket
    std::deque<FakeRun> game;               // and in those to the game server
    std::vector<FakeSend> sent;             // what left
    int room = 1 << 30;                     // sends the socket takes before it is full
    int fail_sends = 0;                     // the errno the next send is refused with
    int fail_receives = 0;                  // the errno an arm is refused with, while set
    int enters = 0;
    int polls = 0;
    int enter_result = 0;
    bool deliver = true;                    // off: arrivals stay in the socket
    std::function<void( const char * )> log = []( const char * ) {};        // each thing the kernel does, once done

    bool armed = false;                     // the public socket's receive
    bool polling = false;
    uint16_t buffer_head = 0;               // the kernel's place in the public buffer ring
    uint64_t receive_data = 0, poll_data = 0;
    std::vector<uint64_t> more_armed;       // the other public sockets' receives, 0 for none
    std::vector<uint64_t> game_armed;       // each game socket's receive, 0 for none
    uint16_t game_head = 0;

    explicit FakeKernel( const PacketIoConfig & with, int index = 0, int cores = 1, int granted = 1 << 20 ) : config( with )
    {
        const unsigned completions = packet_io_completion_entries( config );
        more_armed.resize( (size_t) config.public_sockets );
        game_armed.resize( (size_t) config.game_sockets + ( config.server_bundle_port ? SERVER_BUNDLE_SOCKETS : 0 ) );
        sqes.resize( PACKET_IO_SUBMISSION_ENTRIES );
        cqes.resize( completions );

        const size_t bytes = packet_io_core_bytes( config );
        memory = (uint8_t *) mmap( nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );     // 35 MB with bundles, of which a test touches little
        if ( memory == MAP_FAILED )
        {
            abort();
        }

        core = new PacketIoCore();
        struct io_uring * ring = &core->ring;
        ring->sq.khead = &sq_head;
        ring->sq.ktail = &sq_tail;
        ring->sq.kflags = &flags;
        ring->sq.sqes = sqes.data();
        ring->sq.ring_mask = PACKET_IO_SUBMISSION_ENTRIES - 1;
        ring->sq.ring_entries = PACKET_IO_SUBMISSION_ENTRIES;
        ring->cq.khead = &cq_head;
        ring->cq.ktail = &cq_tail;
        ring->cq.cqes = cqes.data();
        ring->cq.ring_mask = completions - 1;
        ring->cq.ring_entries = completions;

        packet_io_core_init( core, memory, config, index, cores, granted );
        core->enter = enter;
        core->enter_context = this;
    }

    FakeKernel( const FakeKernel & ) = delete;
    FakeKernel & operator=( const FakeKernel & ) = delete;

    ~FakeKernel()
    {
        ASAN_UNPOISON_MEMORY_REGION( memory, packet_io_core_bytes( config ) );
        munmap( memory, packet_io_core_bytes( config ) );
        delete core;
    }

    bool overflowed = false;

    void complete( uint64_t data, int result, uint32_t cqe_flags )
    {
        if ( cq_tail - cq_head == cqes.size() )
        {
            overflowed = true;
            return;
        }
        struct io_uring_cqe * cqe = &cqes[cq_tail & ( cqes.size() - 1 )];
        cqe->user_data = data;
        cqe->res = result;
        cqe->flags = cqe_flags;
        cq_tail++;
    }

    template <typename Value> static size_t put_control( uint8_t * control, size_t at, int level, int type, Value value )
    {
        struct cmsghdr header = {};
        header.cmsg_level = level;
        header.cmsg_type = type;
        header.cmsg_len = CMSG_LEN( sizeof( value ) );
        memcpy( control + at, &header, sizeof( header ) );
        memcpy( control + at + CMSG_LEN( 0 ), &value, sizeof( value ) );
        return at + CMSG_SPACE( sizeof( value ) );
    }

    // one run into the buffer at the head of a ring. false: no buffer, and the receive has ended

    bool fill( const FakeRun & run, int channel, uint16_t * head, uint64_t data )
    {
        const PacketIoChannel & to = core->channel[channel];
        const uint16_t tail = __atomic_load_n( &to.buffer_ring->tail, __ATOMIC_ACQUIRE );
        if ( *head == tail )
        {
            complete( data, -ENOBUFS, 0 );
            return false;
        }
        const struct io_uring_buf entry = to.buffer_ring->bufs[*head & ( to.num_buffers - 1 )];
        ( *head )++;

        uint8_t * buffer = (uint8_t *) (uintptr_t) entry.addr;
        ASAN_UNPOISON_MEMORY_REGION( buffer, entry.len );
        PacketIoAddress from = {};
        from.ipv4.sin_family = AF_INET;
        from.ipv4.sin_port = htons( run.port );
        from.ipv4.sin_addr.s_addr = htonl( run.address );
        memcpy( buffer + sizeof( struct io_uring_recvmsg_out ), &from, sizeof( from ) );

        size_t control = 0;
        uint8_t * control_area = buffer + sizeof( struct io_uring_recvmsg_out ) + PACKET_IO_NAME_BYTES;
        if ( run.arrived )
        {
            struct timespec time;
            time.tv_sec = run.arrived / 1000000000;
            time.tv_nsec = run.arrived % 1000000000;
            control = put_control( control_area, control, SOL_SOCKET, SCM_TIMESTAMPNS, time );
        }
        if ( run.socket_drops )
        {
            control = put_control( control_area, control, SOL_SOCKET, SO_RXQ_OVFL, (int) run.socket_drops );
        }
        if ( run.segment_bytes )
        {
            control = put_control( control_area, control, IPPROTO_UDP, UDP_GRO, run.segment_bytes );
        }

        const size_t room_for = entry.len - PACKET_IO_PAYLOAD_OFFSET;
        const size_t payload_bytes = run.payload.size() < room_for ? run.payload.size() : room_for;
        struct io_uring_recvmsg_out header = {};
        header.namelen = run.name_bytes;
        header.controllen = (uint32_t) control;
        header.payloadlen = (uint32_t) run.payload.size();
        header.flags = run.flags | ( payload_bytes < run.payload.size() ? (uint32_t) MSG_TRUNC : 0 );
        memcpy( buffer, &header, sizeof( header ) );
        if ( !run.payload.empty() )
        {
            memcpy( buffer + PACKET_IO_PAYLOAD_OFFSET, run.payload.data(), payload_bytes );
        }
        ASAN_POISON_MEMORY_REGION( buffer + PACKET_IO_PAYLOAD_OFFSET + payload_bytes, room_for - payload_bytes );

        complete( data, PACKET_IO_PAYLOAD_OFFSET + (int) payload_bytes, IORING_CQE_F_BUFFER | IORING_CQE_F_MORE | ( (uint32_t) entry.bid << IORING_CQE_BUFFER_SHIFT ) );
        return true;
    }

    bool receive( const FakeRun & run )
    {
        uint64_t * more = run.socket ? &more_armed[(size_t) run.socket] : nullptr;
        if ( !fill( run, PacketIoChannelName_Public, &buffer_head, more ? *more : receive_data ) )
        {
            if ( more )
            {
                *more = 0;
            }
            else
            {
                armed = false;
            }
            log( "none" );
            return false;
        }
        log( "receive" );
        return true;
    }

    // what the game server sent, into the receives that are armed

    void receive_game()
    {
        std::deque<FakeRun> left;
        for ( ; !game.empty(); game.pop_front() )
        {
            const FakeRun & run = game.front();
            uint64_t * data = &game_armed[(size_t) run.socket];
            if ( !*data )
            {
                left.push_back( run );
            }
            else if ( run.error )
            {
                complete( *data, -run.error, 0 );
                *data = 0;
            }
            else if ( !fill( run, PacketIoChannelName_Game, &game_head, *data ) )
            {
                *data = 0;
                left.push_back( run );
            }
        }
        game = left;
    }

    // arrivals into the armed receive, at any time: the kernel does not wait for an enter

    void receive_some( int runs )
    {
        for ( ; runs > 0 && !network.empty() && ( network.front().socket ? more_armed[(size_t) network.front().socket] != 0 : armed ) && receive( network.front() ); runs-- )
        {
            network.pop_front();
        }
    }

    void send( const struct io_uring_sqe & sqe )
    {
        const struct msghdr * message = (const struct msghdr *) (uintptr_t) sqe.addr;
        if ( fail_sends )
        {
            complete( sqe.user_data, -fail_sends, 0 );
            fail_sends = 0;
            log( "error" );
            return;
        }
        const bool to_game = ( ( sqe.user_data >> 32 ) & 1 ) != 0;           // the loopback is never full
        if ( room == 0 && !to_game )
        {
            complete( sqe.user_data, -EAGAIN, 0 );
            log( "full" );
            return;
        }
        if ( !to_game )
        {
            room--;
        }

        FakeSend out = {};
        out.slot = (int) (uint32_t) sqe.user_data;
        out.channel = (int) ( sqe.user_data >> 32 ) & 1;
        out.file = sqe.fd;
        const uint8_t * bytes = (const uint8_t *) message->msg_iov[0].iov_base;
        out.bytes.assign( bytes, bytes + message->msg_iov[0].iov_len );
        out.segment_bytes = 0;
        out.name_bytes = message->msg_namelen;
        if ( message->msg_name )
        {
            memcpy( &out.to, message->msg_name, sizeof( out.to ) );
        }
        if ( message->msg_controllen )
        {
            uint16_t segment;
            memcpy( &segment, (const uint8_t *) message->msg_control + CMSG_LEN( 0 ), sizeof( segment ) );
            out.segment_bytes = segment;
        }
        sent.push_back( out );
        complete( sqe.user_data, (int) out.bytes.size(), 0 );
        log( "ok" );
    }

    void make_room( int sends )
    {
        room = sends;
        if ( polling && room > 0 )
        {
            polling = false;
            complete( poll_data, POLLOUT_READY, 0 );
        }
    }

    static const int POLLOUT_READY = 4;

    void submit()
    {
        struct io_uring_sq * sq = &core->ring.sq;
        for ( ; sq->sqe_head != sq->sqe_tail; sq->sqe_head++ )
        {
            const struct io_uring_sqe & sqe = sqes[sq->sqe_head & sq->ring_mask];
            if ( sqe.opcode == IORING_OP_RECVMSG && sqe.fd >= config.public_sockets )
            {
                game_armed[(size_t) ( sqe.fd - config.public_sockets )] = sqe.user_data;
            }
            else if ( sqe.opcode == IORING_OP_RECVMSG && sqe.fd > 0 )
            {
                more_armed[(size_t) sqe.fd] = sqe.user_data;
            }
            else if ( sqe.opcode == IORING_OP_RECVMSG )
            {
                receive_data = sqe.user_data;
                if ( fail_receives )
                {
                    complete( receive_data, -fail_receives, 0 );
                }
                else
                {
                    armed = true;
                }
            }
            else if ( sqe.opcode == IORING_OP_SENDMSG )
            {
                send( sqe );
            }
            else if ( sqe.opcode == IORING_OP_POLL_ADD )
            {
                polls++;
                polling = true;
                poll_data = sqe.user_data;
                make_room( room );
            }
            else if ( sqe.opcode == IORING_OP_ASYNC_CANCEL )
            {
                if ( polling )
                {
                    complete( poll_data, -ECANCELED, 0 );
                }
                polling = false;
                if ( armed )
                {
                    armed = false;
                    complete( receive_data, -ECANCELED, 0 );
                    log( "cancel" );
                }
                for ( uint64_t & data : more_armed )
                {
                    if ( data )
                    {
                        complete( data, -ECANCELED, 0 );
                    }
                    data = 0;
                }
                for ( uint64_t & data : game_armed )
                {
                    if ( data )
                    {
                        complete( data, -ECANCELED, 0 );
                    }
                    data = 0;
                }
                complete( sqe.user_data, 0, 0 );
            }
        }
        sq_head = sq_tail = sq->sqe_head;
    }

    static int enter( void * context, struct io_uring *, int64_t wait )
    {
        FakeKernel * self = (FakeKernel *) context;
        self->enters++;
        if ( self->enter_result )
        {
            return self->enter_result;
        }
        self->log( "enter" );
        self->submit();
        if ( self->deliver && wait != PACKET_IO_SUBMIT_ONLY )
        {
            self->receive_some( INT_MAX );
            self->receive_game();
        }
        return 0;
    }
};

#endif // ROCKETNET_GATEWAY_TEST_FAKE_KERNEL_H
