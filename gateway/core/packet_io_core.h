/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_PACKET_IO_CORE_H
#define ROCKETNET_GATEWAY_CORE_PACKET_IO_CORE_H

#include "packet_io.h"

#include <atomic>
#include <liburing.h>
#include <stddef.h>
#include <sys/socket.h>
#include <sys/uio.h>

/*
    The inside of one core, for packet_io.cpp and its tests: one ring, and a channel for each kind of
    socket, the public one and those to the game server. A channel has its own receive buffers and its own
    trains, so neither can starve the other.

    Receive buffers. The kernel takes them in the order of a ring of entries and fills one per run of
    packets. An entry is at tail & ( buffers - 1 ), and tail is 16 bits and wraps. A buffer is always in
    one place: in the ring, in a completion the layer above has not been given, or in the batch it is
    reading. The batch goes back at the start of the next update. Completions are taken as soon as they are
    there. The game's then wait in the core (waiting), some for each update, so that a whole tick from the
    server never stands in front of what the players sent. All a socket has goes up together.
    proofs/tla/PacketIoReceiveLayout.tla is the model.

    Trains. A free stack, so the memory written next is what the cache holds, and one queue of committed
    slots with three positions that only grow, the slot at position p in queue[p % trains]:

        [sent, staged)      given to the kernel, completions to come
        [staged, tail)      waiting

    The kernel answers a send at once, so [sent, staged) is one submission. Trains the socket had no room
    for go back to the front in order when the submission is answered (packet_io_settle), and nothing more
    is sent until the kernel says there is room. There are trains for every owner's share, so an owner
    under its share always finds one. proofs/tla/PacketIoSendLayout.tla is the model.
*/

// the kernel, or a test's stand-in: submits what is prepared on the ring, and waits for a completion
// up to wait_nanoseconds. PACKET_IO_SUBMIT_ONLY does not even look for received packets. Returns 0 or a
// negative errno

#define PACKET_IO_SUBMIT_ONLY               ( -1 )

typedef int PacketIoKernelEnter( void * context, struct io_uring * ring, int64_t wait_nanoseconds );

#define PACKET_IO_SUBMISSION_TRAINS         256         // the most trains of a channel one submission gives the kernel
#define PACKET_IO_SUBMISSION_ARMS           256         // the most receives of a channel one update starts
#define PACKET_IO_SUBMISSION_ENTRIES        2048        // those, for both channels, twice a poll, and the cancel

#define PACKET_IO_NAME_BYTES                32          // a sockaddr_in6, padded so that the control area is aligned
#define PACKET_IO_CONTROL_BYTES             80          // control messages: the segment size, the drop count and the arrival time
#define PACKET_IO_PAYLOAD_OFFSET            128
#define PACKET_IO_GAME_BUFFER_BYTES         65664       // the header above and the largest run, 64 KB, in whole cache lines
#define PACKET_IO_PUBLIC_BUFFER_BYTES       2048        // and one packet from a client

#define PACKET_IO_SEND_CONTROL_BYTES        24          // CMSG_SPACE( sizeof( uint16_t ) )

#define PACKET_IO_MAX_RECEIVE_ERRORS        16          // in a row, on the public socket. more is a failure
#define PACKET_IO_GAME_TRAIN_BYTES          2048        // one packet from a player
#define PACKET_IO_BUNDLE_TRAIN_BYTES        32000       // or a bundle of many players'
#define PACKET_IO_BUNDLE_TRAINS             1088        // 64 of those, and one for each player while the server is not known to read them

enum PacketIoTag : uint32_t
{
    PacketIoTag_Receive,
    PacketIoTag_Send,
    PacketIoTag_Writable,
    PacketIoTag_Cancel,
};

enum PacketIoSendResult : uint8_t
{
    PacketIoSendResult_Waiting,
    PacketIoSendResult_Done,
    PacketIoSendResult_SocketFull,
};

// a train's send, written at create but for what a commit fills in

struct PacketIoSend
{
    struct msghdr message;
    struct iovec bytes;
    PacketIoAddress to;
    alignas( 8 ) uint8_t control[PACKET_IO_SEND_CONTROL_BYTES];
    int64_t time;
    int packets;
    int owner;
    int file;
    PacketIoSendResult result;
};

struct PacketIoSocket
{
    uint32_t drops;                         // the kernel's count for the socket, as last seen
    int first_waiting;                      // its runs that wait in the core, a list. -1: none
    int last_waiting;
    bool armed;                             // the kernel holds the receive, or will at the next enter
};

struct PacketIoChannel
{
    int name;
    int num_files;                          // sockets
    int first_file;                         // their place among the ring's registered files

    // receive

    struct io_uring_buf_ring * buffer_ring;
    uint8_t * buffers;
    int num_buffers;
    int buffer_bytes;
    uint16_t buffer_tail;
    struct msghdr receive_message;
    PacketIoSocket * sockets;
    int num_armed;
    int * to_arm;                           // sockets whose receive has ended, a ring, the first to end first
    int first_to_arm;
    int num_to_arm;
    int receive_errors;                     // in a row

    uint16_t * batch_buffers;               // what the layer above is reading
    int num_batch_buffers;
    int max_batch_buffers;

    // send

    PacketIoSend * sends;
    uint8_t * train_memory;
    int trains;
    int train_bytes;
    int submission_bytes;                   // the most one submission gives the kernel
    int * free_slots;
    int num_free;
    int owners;
    int owner_share;
    int spare_share;
    int * in_use;                           // the trains each owner holds, then those of no owner
    int * queue;
    uint64_t sent;
    uint64_t staged;
    uint64_t tail;
    int unanswered;                         // sends of [sent, staged) with no completion yet
    int full_file;                          // the socket that was full
    bool socket_full;                       // until the poll answers
    bool polling;

    // one writer, the core's thread

    alignas( 64 ) std::atomic<uint64_t> counters[PacketIoCounter_Count];
};

struct alignas( 64 ) PacketIoCore
{
    struct io_uring ring;
    PacketIoKernelEnter * enter;
    void * enter_context;

    int index;
    int cores;
    int cpu;                                // -1: not pinned
    int public_fds[PACKET_IO_MAX_PUBLIC_SOCKETS];       // the first registered files. The first of them sends
    int * game_fds;
    bool registered;
    bool stopping;
    int failure;
    int open_slot[2];                       // of each channel's open train, -1: none

    PacketIoDatagram * datagrams;
    int num_datagrams;
    PacketIoRun * runs;
    int num_runs;

    // Runs from the game server that no update has handed up yet: a list for each socket, and the sockets
    // that have one in a ring, the first to have one first

    struct Waiting
    {
        PacketIoRun run;
        int buffer;                         // -1: none, the socket failed
        int next;                           // in its list, or in that of the free places
    };
    Waiting * waiting;
    int free_waiting;
    int num_waiting;
    int * ready;
    int first_ready;
    int num_ready;

    PacketIoChannel channel[PacketIoChannelName_Count];
};

// The bytes of memory a core needs, and the core made in it. The caller gives zeroed memory, aligned to a
// page, and sets up ring, fds and enter. The buffer rings must begin a page

size_t packet_io_core_bytes( const PacketIoConfig & config );
void packet_io_core_init( PacketIoCore * core, uint8_t * memory, const PacketIoConfig & config, int index, int cores, int granted_send_buffer );
unsigned packet_io_completion_entries( const PacketIoConfig & config );

#if defined( PACKET_IO_TRACE )

// gateway/test/trace_packet_io.sh: completions were taken, or a train that waited too long was dropped

void packet_io_trace( PacketIoCore * core, const char * what );

#endif // #if defined( PACKET_IO_TRACE )

#endif // ROCKETNET_GATEWAY_CORE_PACKET_IO_CORE_H
