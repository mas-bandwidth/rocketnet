/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The models of this: proofs/tla/PacketIoReceiveLayout.tla and proofs/tla/PacketIoSendLayout.tla

#include "packet_io.h"
#include "packet_io_core.h"
#include "packet_steering.h"

#include <errno.h>
#include <netinet/udp.h>
#include <new>
#include <poll.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif // #ifndef UDP_SEGMENT

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

static_assert( sizeof( struct io_uring_recvmsg_out ) + PACKET_IO_NAME_BYTES + PACKET_IO_CONTROL_BYTES == PACKET_IO_PAYLOAD_OFFSET );
static_assert( PACKET_IO_PAYLOAD_OFFSET + 65535 <= PACKET_IO_GAME_BUFFER_BYTES );
static_assert( PACKET_IO_PAYLOAD_OFFSET + PACKET_IO_MAX_DATAGRAM_BYTES == PACKET_IO_PUBLIC_BUFFER_BYTES );
static_assert( PACKET_IO_GAME_BUFFER_BYTES % 64 == 0 );
static_assert( sizeof( PacketIoAddress ) <= PACKET_IO_NAME_BYTES );
static_assert( 2 * CMSG_SPACE( sizeof( int ) ) + CMSG_SPACE( sizeof( struct timespec ) ) == PACKET_IO_CONTROL_BYTES );
static_assert( CMSG_SPACE( sizeof( uint16_t ) ) == PACKET_IO_SEND_CONTROL_BYTES );
static_assert( PacketIoChannelName_Count * ( PACKET_IO_SUBMISSION_TRAINS + PACKET_IO_SUBMISSION_ARMS + 2 ) + 2 <= PACKET_IO_SUBMISSION_ENTRIES );
static_assert( PACKET_IO_MAX_CORES * PACKET_IO_MAX_PUBLIC_SOCKETS <= 0x10000 );
static_assert( PACKET_IO_MAX_CORES <= PACKET_STEER_MAX_CORES );
static_assert( PACKET_IO_MAX_GAME_SOCKETS < 0xFF00 );    // so that no player has a bundle's address
static_assert( PACKET_IO_MAX_CORES <= 64 );             // 127.64.0.0 to 127.127.255.255 are the players' addresses

static void count( PacketIoChannel * channel, PacketIoCounter counter, uint64_t amount = 1 )
{
    std::atomic<uint64_t> & value = channel->counters[counter];
    value.store( value.load( std::memory_order_relaxed ) + amount, std::memory_order_relaxed );
}

static void trace( [[maybe_unused]] PacketIoCore * core, [[maybe_unused]] const char * what )
{
#if defined( PACKET_IO_TRACE )
    packet_io_trace( core, what );
#endif // #if defined( PACKET_IO_TRACE )
}

static void fail( char * error, const char * format, ... ) __attribute__( ( format( printf, 2, 3 ) ) );

static void fail( char * error, const char * format, ... )
{
    va_list arguments;
    va_start( arguments, format );
    vsnprintf( error, PACKET_IO_ERROR_BYTES, format, arguments );
    va_end( arguments );
}

static socklen_t address_bytes( const PacketIoAddress & address )
{
    return address.ipv4.sin_family == AF_INET ? sizeof( struct sockaddr_in ) : sizeof( struct sockaddr_in6 );
}

bool packet_io_same_address( const PacketIoAddress & a, const PacketIoAddress & b )
{
    if ( a.ipv4.sin_family != b.ipv4.sin_family )
    {
        return false;
    }
    if ( a.ipv4.sin_family == AF_INET )
    {
        return a.ipv4.sin_port == b.ipv4.sin_port && a.ipv4.sin_addr.s_addr == b.ipv4.sin_addr.s_addr;
    }
    return a.ipv6.sin6_port == b.ipv6.sin6_port && a.ipv6.sin6_scope_id == b.ipv6.sin6_scope_id &&
           memcmp( &a.ipv6.sin6_addr, &b.ipv6.sin6_addr, sizeof( struct in6_addr ) ) == 0;
}

// ------------------------------------------------------------------------------------------------
// memory

// what a channel is made of

struct ChannelSize
{
    size_t files, buffers, buffer_bytes, trains, train_bytes, owners, owner_share, spare_share;
};

int packet_io_player_trains( const PacketIoConfig & config )
{
    const int whole = ( config.player_tick_bytes + config.train_bytes - 1 ) / config.train_bytes;
    return config.player_ticks * ( whole > config.player_tick_trains ? whole : config.player_tick_trains );
}

// the sockets to the game server: the players', then those for bundles

static int game_files( const PacketIoConfig & config )
{
    return config.game_sockets > 0 ? config.game_sockets + ( config.server_bundle_port ? SERVER_BUNDLE_SOCKETS : 0 ) : 0;
}

static ChannelSize channel_size( const PacketIoConfig & config, int name )
{
    ChannelSize size = {};
    size.owners = (size_t) config.players;
    if ( name == PacketIoChannelName_Public )
    {
        size.files = (size_t) config.public_sockets;
        size.buffers = (size_t) config.receive_buffers;
        size.buffer_bytes = PACKET_IO_PUBLIC_BUFFER_BYTES;
        size.train_bytes = (size_t) config.train_bytes;
        size.owner_share = (size_t) packet_io_player_trains( config );
        size.spare_share = (size_t) config.spare_trains;
    }
    else if ( config.game_sockets > 0 )
    {
        size.files = (size_t) game_files( config );
        size.buffers = (size_t) config.game_receive_buffers;
        size.buffer_bytes = PACKET_IO_GAME_BUFFER_BYTES;
        size.train_bytes = config.server_bundle_port ? PACKET_IO_BUNDLE_TRAIN_BYTES : PACKET_IO_GAME_TRAIN_BYTES;
        size.owner_share = config.server_bundle_port ? 0 : (size_t) config.player_inputs;
        size.spare_share = config.server_bundle_port ? PACKET_IO_BUNDLE_TRAINS : 0;
    }
    size.trains = size.files ? size.owners * size.owner_share + size.spare_share : 0;
    return size;
}

struct ChannelLayout
{
    size_t buffer_ring, batch_buffers, sockets, to_arm, sends, free_slots, in_use, queue, buffers, train_memory;
};

struct PacketIoLayout
{
    ChannelLayout channel[PacketIoChannelName_Count];
    size_t datagrams, runs, waiting, ready, game_fds, bytes;
};

static size_t carve( size_t * bytes, size_t count, size_t size, size_t alignment )
{
    const size_t offset = ( *bytes + alignment - 1 ) / alignment * alignment;
    *bytes = offset + count * size;
    return offset;
}

// a run for every buffer, and a failure for every socket

static size_t max_waiting( const PacketIoConfig & config )
{
    return config.game_sockets ? (size_t) config.game_receive_buffers + (size_t) game_files( config ) : 0;
}

static PacketIoLayout packet_io_layout( const PacketIoConfig & config )
{
    PacketIoLayout layout = {};
    size_t bytes = 0;
    layout.datagrams = carve( &bytes, PACKET_IO_MAX_BATCH, sizeof( PacketIoDatagram ), 64 );
    layout.runs = carve( &bytes, PACKET_IO_MAX_RUNS, sizeof( PacketIoRun ), 64 );
    layout.waiting = carve( &bytes, max_waiting( config ), sizeof( PacketIoCore::Waiting ), 64 );
    layout.ready = carve( &bytes, (size_t) game_files( config ), sizeof( int ), 64 );
    layout.game_fds = carve( &bytes, (size_t) game_files( config ), sizeof( int ), 64 );
    for ( int i = 0; i < PacketIoChannelName_Count; i++ )
    {
        const ChannelSize size = channel_size( config, i );
        ChannelLayout * channel = &layout.channel[i];
        channel->buffer_ring = carve( &bytes, size.buffers, sizeof( struct io_uring_buf ), 4096 );
        channel->batch_buffers = carve( &bytes, size.buffers, sizeof( uint16_t ), 64 );
        channel->sockets = carve( &bytes, size.files, sizeof( PacketIoSocket ), 64 );
        channel->to_arm = carve( &bytes, size.files, sizeof( int ), 64 );
        channel->sends = carve( &bytes, size.trains, sizeof( PacketIoSend ), 64 );
        channel->free_slots = carve( &bytes, size.trains, sizeof( int ), 64 );
        channel->in_use = carve( &bytes, size.owners + 1, sizeof( int ), 64 );
        channel->queue = carve( &bytes, size.trains, sizeof( int ), 64 );
        channel->buffers = carve( &bytes, size.buffers, size.buffer_bytes, 4096 );
        channel->train_memory = carve( &bytes, size.trains, size.train_bytes, 4096 );
    }
    layout.bytes = ( bytes + 4095 ) / 4096 * 4096;
    return layout;
}

size_t packet_io_core_bytes( const PacketIoConfig & config )
{
    return packet_io_layout( config ).bytes;
}

// The completion ring holds everything that can be in flight, so it never overflows: a run for every
// buffer, the end of every socket's receive, and one submission

unsigned packet_io_completion_entries( const PacketIoConfig & config )
{
    const unsigned most = (unsigned) config.receive_buffers + ( config.game_sockets ? (unsigned) config.game_receive_buffers : 0 ) + (unsigned) config.public_sockets + (unsigned) game_files( config ) +
                          PACKET_IO_SUBMISSION_ENTRIES;
    unsigned entries = 1;
    while ( entries < most )
    {
        entries *= 2;
    }
    return entries;
}

// gives a buffer back to the kernel's ring. The kernel sees it when the tail is published

static void add_buffer( PacketIoChannel * channel, int buffer )
{
    struct io_uring_buf * entry = &channel->buffer_ring->bufs[channel->buffer_tail & ( channel->num_buffers - 1 )];
    entry->addr = (uint64_t) (uintptr_t) ( channel->buffers + (size_t) buffer * (size_t) channel->buffer_bytes );
    entry->len = (uint32_t) channel->buffer_bytes;
    entry->bid = (uint16_t) buffer;
    channel->buffer_tail++;
}

static void publish_buffers( PacketIoChannel * channel )
{
    __atomic_store_n( &channel->buffer_ring->tail, channel->buffer_tail, __ATOMIC_RELEASE );
}

static void channel_init( PacketIoChannel * channel, uint8_t * memory, const PacketIoConfig & config, int name, int first_file, int submission_bytes )
{
    const PacketIoLayout whole = packet_io_layout( config );
    const ChannelLayout & layout = whole.channel[name];
    const ChannelSize size = channel_size( config, name );

    channel->name = name;
    channel->num_files = (int) size.files;
    channel->first_file = first_file;
    if ( channel->num_files == 0 )
    {
        return;
    }

    channel->buffer_ring = (struct io_uring_buf_ring *) (void *) ( memory + layout.buffer_ring );
    channel->buffers = memory + layout.buffers;
    channel->num_buffers = (int) size.buffers;
    channel->buffer_bytes = (int) size.buffer_bytes;
    channel->receive_message.msg_namelen = PACKET_IO_NAME_BYTES;
    channel->receive_message.msg_controllen = PACKET_IO_CONTROL_BYTES;
    channel->sockets = (PacketIoSocket *) (void *) ( memory + layout.sockets );
    channel->to_arm = (int *) (void *) ( memory + layout.to_arm );
    for ( int i = 0; i < channel->num_files; i++ )
    {
        channel->to_arm[channel->num_to_arm++] = i;
        channel->sockets[i].first_waiting = -1;
    }
    channel->batch_buffers = (uint16_t *) (void *) ( memory + layout.batch_buffers );

    // half the buffers at most are with the layer above, so the kernel has the other half to fill meanwhile

    channel->max_batch_buffers = channel->num_buffers > 1 ? channel->num_buffers / 2 : 1;

    for ( int i = 0; i < channel->num_buffers; i++ )
    {
        add_buffer( channel, i );
    }
    publish_buffers( channel );

    channel->sends = (PacketIoSend *) (void *) ( memory + layout.sends );
    channel->train_memory = memory + layout.train_memory;
    channel->trains = (int) size.trains;
    channel->train_bytes = (int) size.train_bytes;
    channel->submission_bytes = submission_bytes;
    channel->free_slots = (int *) (void *) ( memory + layout.free_slots );
    channel->in_use = (int *) (void *) ( memory + layout.in_use );
    channel->owners = (int) size.owners;
    channel->owner_share = (int) size.owner_share;
    channel->spare_share = (int) size.spare_share;
    channel->queue = (int *) (void *) ( memory + layout.queue );

    for ( int i = 0; i < channel->trains; i++ )
    {
        PacketIoSend * send = &channel->sends[i];
        send->bytes.iov_base = channel->train_memory + (size_t) i * size.train_bytes;
        send->message.msg_iov = &send->bytes;
        send->message.msg_iovlen = 1;
        if ( name == PacketIoChannelName_Public )
        {
            send->message.msg_name = &send->to;
        }

        struct cmsghdr header = {};
        header.cmsg_level = IPPROTO_UDP;
        header.cmsg_type = UDP_SEGMENT;
        header.cmsg_len = CMSG_LEN( sizeof( uint16_t ) );
        memcpy( send->control, &header, sizeof( header ) );

        channel->free_slots[i] = channel->trains - 1 - i;
    }
    channel->num_free = channel->trains;
}

void packet_io_core_init( PacketIoCore * core, uint8_t * memory, const PacketIoConfig & config, int index, int cores, int granted_send_buffer )
{
    const PacketIoLayout layout = packet_io_layout( config );

    core->index = index;
    core->cores = cores;
    core->cpu = config.cpus ? config.cpus[index] : -1;
    core->open_slot[PacketIoChannelName_Public] = core->open_slot[PacketIoChannelName_Game] = -1;
    core->datagrams = (PacketIoDatagram *) (void *) ( memory + layout.datagrams );
    core->runs = (PacketIoRun *) (void *) ( memory + layout.runs );
    core->waiting = (PacketIoCore::Waiting *) (void *) ( memory + layout.waiting );
    const int places = (int) max_waiting( config );
    for ( int i = 0; i < places; i++ )
    {
        core->waiting[i].next = i + 1 < places ? i + 1 : -1;
    }
    core->ready = (int *) (void *) ( memory + layout.ready );
    core->game_fds = (int *) (void *) ( memory + layout.game_fds );
    for ( int i = 0; i < game_files( config ); i++ )
    {
        core->game_fds[i] = -1;
    }

    // The kernel says a socket has room when half its buffer is free. Giving it that much at a time
    // means a full socket refuses few trains, however many are queued.

    channel_init( &core->channel[PacketIoChannelName_Public], memory, config, PacketIoChannelName_Public, 0, granted_send_buffer / 2 );
    channel_init( &core->channel[PacketIoChannelName_Game], memory, config, PacketIoChannelName_Game, config.public_sockets, granted_send_buffer / 2 );
}

// ------------------------------------------------------------------------------------------------
// requests

static struct io_uring_sqe * request( PacketIoCore * core, PacketIoTag tag, const PacketIoChannel * channel, int file, int index )
{
    // never null: every enter empties the ring, and it holds the most an update and a stop prepare

    struct io_uring_sqe * sqe = io_uring_get_sqe( &core->ring );
    if ( !sqe )
    {
        core->failure = ENOSPC;
        return nullptr;
    }
    memset( sqe, 0, sizeof( *sqe ) );
    sqe->user_data = ( (uint64_t) tag << 40 ) | ( (uint64_t) channel->name << 32 ) | (uint32_t) index;
    sqe->flags = IOSQE_FIXED_FILE;
    sqe->fd = channel->first_file + file;
    return sqe;
}

// one request for each socket that receives until the kernel ends it, a completion for each run of packets

static void arm_receives( PacketIoCore * core, PacketIoChannel * channel )
{
    // Not more than there are buffers. A receive that finds none ends at once, and a core that is behind
    // would spend its time starting them. What a socket holds waits there meanwhile

    const int buffers = channel->num_buffers - channel->num_batch_buffers - ( channel->name == PacketIoChannelName_Game ? core->num_waiting : 0 );
    const int most = buffers < PACKET_IO_SUBMISSION_ARMS ? buffers : PACKET_IO_SUBMISSION_ARMS;

    for ( int i = 0; i < most && channel->num_to_arm > 0; i++ )
    {
        const int file = channel->to_arm[channel->first_to_arm];
        struct io_uring_sqe * sqe = request( core, PacketIoTag_Receive, channel, file, file );
        if ( !sqe )
        {
            return;
        }
        channel->first_to_arm = ( channel->first_to_arm + 1 ) % channel->num_files;
        channel->num_to_arm--;
        sqe->opcode = IORING_OP_RECVMSG;
        sqe->ioprio = IORING_RECV_MULTISHOT;
        sqe->flags |= IOSQE_BUFFER_SELECT;
        sqe->addr = (uint64_t) (uintptr_t) &channel->receive_message;
        sqe->len = 1;
        sqe->buf_group = (uint16_t) channel->name;
        channel->sockets[file].armed = true;
        channel->num_armed++;
        count( channel, PacketIoCounter_ReceiveArms );
    }
}

static void poll_writable( PacketIoCore * core, PacketIoChannel * channel )
{
    struct io_uring_sqe * sqe = request( core, PacketIoTag_Writable, channel, channel->full_file, 0 );
    if ( !sqe )
    {
        return;
    }
    sqe->opcode = IORING_OP_POLL_ADD;
    sqe->poll32_events = POLLOUT;
    channel->polling = true;
}

static void cancel_all( PacketIoCore * core )
{
    struct io_uring_sqe * sqe = request( core, PacketIoTag_Cancel, &core->channel[0], 0, 0 );
    if ( !sqe )
    {
        return;
    }
    sqe->flags = 0;
    sqe->opcode = IORING_OP_ASYNC_CANCEL;
    sqe->fd = -1;
    sqe->cancel_flags = IORING_ASYNC_CANCEL_ALL | IORING_ASYNC_CANCEL_ANY;
}

// ------------------------------------------------------------------------------------------------
// send

static int owner_index( const PacketIoChannel * channel, int owner )
{
    return owner >= 0 && owner < channel->owners ? owner : channel->owners;
}

int packet_io_send_room( const PacketIoCore * core, PacketIoChannelName name, int owner )
{
    const PacketIoChannel * channel = &core->channel[name];
    if ( channel->num_files == 0 )
    {
        return 0;
    }
    const int index = owner_index( channel, owner );
    return ( index < channel->owners ? channel->owner_share : channel->spare_share ) - channel->in_use[index];
}

bool packet_io_begin( PacketIoCore * core, PacketIoChannelName name, int owner, PacketIoTrain * train )
{
    PacketIoChannel * channel = &core->channel[name];

    if ( core->open_slot[name] >= 0 || packet_io_send_room( core, name, owner ) <= 0 )
    {
        count( channel, PacketIoCounter_SendRefused );
        return false;
    }

    const int slot = channel->free_slots[--channel->num_free];
    const int index = owner_index( channel, owner );
    channel->in_use[index]++;
    channel->sends[slot].owner = index;
    core->open_slot[name] = slot;
    train->data = channel->train_memory + (size_t) slot * (size_t) channel->train_bytes;
    train->capacity = channel->train_bytes;
    train->channel = name;
    train->slot = slot;
    return true;
}

static void free_slot( PacketIoChannel * channel, int slot )
{
    channel->in_use[channel->sends[slot].owner]--;
    channel->free_slots[channel->num_free++] = slot;
}

static bool is_open( const PacketIoCore * core, const PacketIoTrain * train )
{
    return train->slot >= 0 && core->open_slot[train->channel] == train->slot;
}

void packet_io_abort( PacketIoCore * core, PacketIoTrain * train )
{
    if ( !is_open( core, train ) )
    {
        return;
    }
    core->open_slot[train->channel] = -1;
    free_slot( &core->channel[train->channel], train->slot );
    train->slot = -1;
}

static void count_queued( PacketIoChannel * channel )
{
    channel->counters[PacketIoCounter_SendQueued].store( channel->tail - channel->sent, std::memory_order_relaxed );
}

static PacketIoSend * commit( PacketIoCore * core, PacketIoTrain * train, int bytes, int segment_bytes, int64_t time )
{
    PacketIoChannel * channel = &core->channel[train->channel];
    const int most = channel->name == PacketIoChannelName_Public ? PACKET_IO_MAX_DATAGRAM_BYTES : channel->train_bytes;
    const int packets = segment_bytes > 0 ? ( bytes + segment_bytes - 1 ) / segment_bytes : 0;

    if ( bytes < 1 || bytes > channel->train_bytes || segment_bytes < 1 || segment_bytes > most || packets > PACKET_IO_MAX_TRAIN_PACKETS )
    {
        count( channel, PacketIoCounter_SendDropInvalid );
        packet_io_abort( core, train );
        return nullptr;
    }

    const int slot = train->slot;
    PacketIoSend * send = &channel->sends[slot];
    send->bytes.iov_len = (size_t) bytes;
    send->packets = packets;
    send->time = time;

    if ( packets > 1 )
    {
        const uint16_t segment = (uint16_t) segment_bytes;
        memcpy( send->control + CMSG_LEN( 0 ), &segment, sizeof( segment ) );
        send->message.msg_control = send->control;
        send->message.msg_controllen = PACKET_IO_SEND_CONTROL_BYTES;
    }
    else
    {
        send->message.msg_control = nullptr;
        send->message.msg_controllen = 0;
    }

    channel->queue[channel->tail % (uint64_t) channel->trains] = slot;
    channel->tail++;
    core->open_slot[train->channel] = -1;
    train->slot = -1;
    count_queued( channel );
    return send;
}

bool packet_io_commit( PacketIoCore * core, PacketIoTrain * train, const PacketIoAddress & to, int bytes, int segment_bytes, int64_t time )
{
    if ( !is_open( core, train ) || train->channel != PacketIoChannelName_Public )
    {
        return false;
    }
    PacketIoSend * send = commit( core, train, bytes, segment_bytes, time );
    if ( !send )
    {
        return false;
    }
    send->to = to;
    send->message.msg_namelen = address_bytes( to );
    send->file = 0;
    return true;
}

bool packet_io_commit_game( PacketIoCore * core, PacketIoTrain * train, int socket, int bytes, int segment_bytes, int64_t time )
{
    if ( !is_open( core, train ) || train->channel != PacketIoChannelName_Game )
    {
        return false;
    }
    if ( socket < 0 || socket >= core->channel[PacketIoChannelName_Game].num_files )
    {
        count( &core->channel[PacketIoChannelName_Game], PacketIoCounter_SendDropInvalid );
        packet_io_abort( core, train );
        return false;
    }
    PacketIoSend * send = commit( core, train, bytes, segment_bytes, time );
    if ( !send )
    {
        return false;
    }
    send->file = socket;
    return true;
}

// nothing of the channel is with the kernel: the trains at the front that waited too long go

static void drop_old( PacketIoCore * core, PacketIoChannel * channel, int64_t oldest )
{
    while ( channel->sent != channel->tail )
    {
        const int slot = channel->queue[channel->sent % (uint64_t) channel->trains];
        if ( channel->sends[slot].time >= oldest )
        {
            break;
        }
        count( channel, PacketIoCounter_SendDropOld, (uint64_t) channel->sends[slot].packets );
        free_slot( channel, slot );
        channel->sent++;
        channel->staged = channel->sent;
        trace( core, "old" );
    }
    count_queued( channel );
}

// gives the kernel the next trains of the queue, one submission at a time

static void stage_sends( PacketIoCore * core, PacketIoChannel * channel, int64_t oldest )
{
    if ( channel->unanswered > 0 )
    {
        return;
    }

    drop_old( core, channel, oldest );

    if ( channel->socket_full )
    {
        return;
    }

    int bytes = 0;
    int trains = 0;

    while ( channel->staged != channel->tail && trains < PACKET_IO_SUBMISSION_TRAINS )
    {
        const int slot = channel->queue[channel->staged % (uint64_t) channel->trains];
        PacketIoSend * send = &channel->sends[slot];
        const int train_bytes = (int) send->bytes.iov_len;

        // an old one behind a newer one is at the front of the next submission, and goes there

        if ( trains > 0 && ( bytes + train_bytes > channel->submission_bytes || send->time < oldest ) )
        {
            break;
        }

        struct io_uring_sqe * sqe = request( core, PacketIoTag_Send, channel, send->file, slot );
        if ( !sqe )
        {
            break;
        }
        sqe->opcode = IORING_OP_SENDMSG;
        sqe->addr = (uint64_t) (uintptr_t) &send->message;
        sqe->len = 1;
        sqe->msg_flags = MSG_DONTWAIT;

        send->result = PacketIoSendResult_Waiting;
        bytes += train_bytes;
        trains++;
        channel->staged++;
        channel->unanswered++;

#if defined( PACKET_IO_MUTATE_FREE_AT_STAGE )
        free_slot( channel, slot );         // wrong on purpose: only gateway/test/trace_packet_io.sh builds this
#endif // #if defined( PACKET_IO_MUTATE_FREE_AT_STAGE )
    }
}

// The whole submission is answered. The trains the socket had no room for go back to the front of the
// queue, in order: they move up to the end of [sent, staged), and sent passes the rest. Those are free
// only now. Any earlier, new trains could take their slots while [sent, staged) still counts them, and
// the queue would run over its own front.

static void settle_sends( PacketIoChannel * channel )
{
    const uint64_t trains = (uint64_t) channel->trains;
    uint64_t keep = channel->staged;

    for ( uint64_t position = channel->staged; position != channel->sent; )
    {
        position--;
        const int slot = channel->queue[position % trains];
        if ( channel->sends[slot].result == PacketIoSendResult_SocketFull )
        {
            keep--;
            channel->queue[keep % trains] = slot;
        }
#if !defined( PACKET_IO_MUTATE_FREE_AT_STAGE )
        else
        {
            free_slot( channel, slot );
        }
#endif // #if !defined( PACKET_IO_MUTATE_FREE_AT_STAGE )
    }

    channel->sent = keep;
    channel->staged = keep;
    count_queued( channel );
}

static void complete_send( PacketIoChannel * channel, int slot, int result )
{
    PacketIoSend * send = &channel->sends[slot];

    if ( result == -EAGAIN )
    {
        count( channel, PacketIoCounter_SendSocketFull );
        send->result = PacketIoSendResult_SocketFull;
        channel->socket_full = true;
        channel->full_file = send->file;
    }
    else
    {
        const uint64_t packets = (uint64_t) send->packets;
        if ( result >= 0 )
        {
            count( channel, PacketIoCounter_SentTrains );
            count( channel, PacketIoCounter_SentDatagrams, packets );
            count( channel, PacketIoCounter_SentBytes, (uint64_t) result );
        }
        else
        {
            count( channel, result == -EMSGSIZE ? PacketIoCounter_SendDropTooBig : PacketIoCounter_SendDropError, packets );
        }
        send->result = PacketIoSendResult_Done;
    }

    if ( --channel->unanswered == 0 )
    {
        settle_sends( channel );
    }
}

// ------------------------------------------------------------------------------------------------
// receive

struct ReceiveControl
{
    int segment_bytes;                      // 0: the run is one packet
    uint32_t socket_drops;
    bool has_socket_drops;
    int64_t arrived;
};

static ReceiveControl read_control( const uint8_t * control, size_t bytes )
{
    ReceiveControl result = {};
    size_t offset = 0;

    while ( bytes - offset >= CMSG_LEN( sizeof( int ) ) )
    {
        struct cmsghdr header;
        memcpy( &header, control + offset, sizeof( header ) );
        if ( header.cmsg_len < CMSG_LEN( 0 ) || header.cmsg_len > bytes - offset )
        {
            break;
        }
        const uint8_t * data = control + offset + CMSG_LEN( 0 );
        if ( header.cmsg_len == CMSG_LEN( sizeof( int ) ) )
        {
            int value;
            memcpy( &value, data, sizeof( value ) );
            if ( header.cmsg_level == IPPROTO_UDP && header.cmsg_type == UDP_GRO )
            {
                result.segment_bytes = value;
            }
            if ( header.cmsg_level == SOL_SOCKET && header.cmsg_type == SO_RXQ_OVFL )
            {
                result.socket_drops = (uint32_t) value;
                result.has_socket_drops = true;
            }
        }
        else if ( header.cmsg_len == CMSG_LEN( sizeof( struct timespec ) ) && header.cmsg_level == SOL_SOCKET && header.cmsg_type == SCM_TIMESTAMPNS )
        {
            struct timespec time;
            memcpy( &time, data, sizeof( time ) );
            result.arrived = (int64_t) time.tv_sec * 1000000000 + time.tv_nsec;
        }
        const size_t step = CMSG_ALIGN( header.cmsg_len );
        if ( step > bytes - offset )
        {
            break;
        }
        offset += step;
    }

    return result;
}

// a packet from a client

static void receive_datagram( PacketIoCore * core, PacketIoChannel * channel, const PacketIoAddress * from, uint8_t * data, int bytes, int64_t arrived )
{
    const int owner = bytes < PACKET_IO_MIN_DATAGRAM_BYTES ? PACKET_STEER_NONE : packet_steer( data, bytes, core->cores );
    if ( owner != core->index )
    {
        count( channel, owner == PACKET_STEER_NONE ? PacketIoCounter_ReceiveDropShort : PacketIoCounter_ReceiveDropWrongCore );
        return;
    }
    core->datagrams[core->num_datagrams++] = { data, bytes, from, arrived };
    count( channel, PacketIoCounter_ReceivedDatagrams );
    count( channel, PacketIoCounter_ReceivedBytes, (uint64_t) bytes );
}

static void wait_in_core( PacketIoCore * core, const PacketIoRun & run, int buffer )
{
    PacketIoChannel * channel = &core->channel[PacketIoChannelName_Game];
    PacketIoSocket * socket = &channel->sockets[run.socket];
    const int place = core->free_waiting;
    core->free_waiting = core->waiting[place].next;
    core->waiting[place] = { run, buffer, -1 };
    if ( socket->first_waiting < 0 )
    {
        socket->first_waiting = place;
        core->ready[( core->first_ready + core->num_ready++ ) % channel->num_files] = run.socket;
    }
    else
    {
        core->waiting[socket->last_waiting].next = place;
    }
    socket->last_waiting = place;
    core->num_waiting++;
}

// The next runs from the game server, for this update: whole sockets, until there are enough

static void hand_up_runs( PacketIoCore * core )
{
    PacketIoChannel * channel = &core->channel[PacketIoChannelName_Game];
    int bytes = 0;
    while ( core->num_ready > 0 && core->num_runs < PACKET_IO_ENOUGH_RUNS && bytes < PACKET_IO_ENOUGH_RUN_BYTES )
    {
        PacketIoSocket * socket = &channel->sockets[core->ready[core->first_ready]];
        while ( socket->first_waiting >= 0 && core->num_runs < PACKET_IO_MAX_RUNS )
        {
            const int place = socket->first_waiting;
            PacketIoCore::Waiting * next = &core->waiting[place];
            core->runs[core->num_runs++] = next->run;
            bytes += next->run.bytes;
            if ( next->buffer >= 0 )
            {
                channel->batch_buffers[channel->num_batch_buffers++] = (uint16_t) next->buffer;
            }
            socket->first_waiting = next->next;
            next->next = core->free_waiting;
            core->free_waiting = place;
            core->num_waiting--;
        }
        if ( socket->first_waiting >= 0 )
        {
            break;                          // the rest of it comes first next time
        }
        core->first_ready = ( core->first_ready + 1 ) % channel->num_files;
        core->num_ready--;
    }
}

// false: the run made no sense, and its buffer is nobody's

static bool receive_run( PacketIoCore * core, PacketIoChannel * channel, int file, int buffer, int result )
{
    uint8_t * memory = channel->buffers + (size_t) buffer * (size_t) channel->buffer_bytes;

    struct io_uring_recvmsg_out header;
    memcpy( &header, memory, sizeof( header ) );

    if ( channel->name == PacketIoChannelName_Public && ( header.flags & MSG_TRUNC ) != 0 )
    {
        count( channel, PacketIoCounter_ReceiveDropOversized );
        return false;
    }
    if ( result < PACKET_IO_PAYLOAD_OFFSET || header.payloadlen > (uint32_t) ( result - PACKET_IO_PAYLOAD_OFFSET ) || header.namelen < sizeof( struct sockaddr_in ) ||
         header.namelen > sizeof( PacketIoAddress ) || header.controllen > PACKET_IO_CONTROL_BYTES || ( header.flags & ( MSG_TRUNC | MSG_CTRUNC ) ) != 0 )
    {
        count( channel, PacketIoCounter_ReceiveDropMalformed );
        return false;
    }

    const ReceiveControl control = read_control( memory + sizeof( header ) + PACKET_IO_NAME_BYTES, header.controllen );
    if ( control.has_socket_drops )
    {
        count( channel, PacketIoCounter_ReceiveDropSocket, control.socket_drops - channel->sockets[file].drops );
        channel->sockets[file].drops = control.socket_drops;
    }

    const PacketIoAddress * from = (const PacketIoAddress *) (void *) ( memory + sizeof( header ) );
    uint8_t * payload = memory + PACKET_IO_PAYLOAD_OFFSET;
    const int payload_bytes = (int) header.payloadlen;
    const int segment_bytes = control.segment_bytes > 0 ? control.segment_bytes : payload_bytes;

    if ( channel->name == PacketIoChannelName_Public )
    {
        receive_datagram( core, channel, from, payload, payload_bytes, control.arrived );
        return false;
    }

    wait_in_core( core, { payload, payload_bytes, segment_bytes, file, control.arrived }, buffer );
    count( channel, PacketIoCounter_ReceivedDatagrams, payload_bytes ? (uint64_t) ( ( payload_bytes + segment_bytes - 1 ) / segment_bytes ) : 1 );
    count( channel, PacketIoCounter_ReceivedBytes, (uint64_t) payload_bytes );
    return true;
}

static void complete_receive( PacketIoCore * core, PacketIoChannel * channel, int file, int result, uint32_t flags )
{
    if ( flags & IORING_CQE_F_BUFFER )
    {
        const int buffer = (int) ( flags >> IORING_CQE_BUFFER_SHIFT );
        if ( buffer >= channel->num_buffers || file >= channel->num_files )
        {
            core->failure = EIO;
            return;
        }
        bool waits = false;
        if ( result >= 0 )
        {
            count( channel, PacketIoCounter_ReceivedRuns );
            channel->receive_errors = 0;
            waits = receive_run( core, channel, file, buffer, result );
        }
        if ( !waits )
        {
            channel->batch_buffers[channel->num_batch_buffers++] = (uint16_t) buffer;
        }
    }

    if ( ( flags & IORING_CQE_F_MORE ) == 0 )
    {
        channel->sockets[file].armed = false;
        channel->num_armed--;
        channel->to_arm[( channel->first_to_arm + channel->num_to_arm++ ) % channel->num_files] = file;

        if ( result == -ENOBUFS )
        {
            count( channel, PacketIoCounter_ReceiveNoBuffers );
        }
        else if ( result < 0 && result != -ECANCELED )
        {
            count( channel, PacketIoCounter_ReceiveErrors );

            // ECONNREFUSED is the answer to one packet we sent, and the player's trouble, not the core's

            if ( channel->name == PacketIoChannelName_Game )
            {
                wait_in_core( core, { nullptr, result, 0, file, 0 }, -1 );
            }
            if ( result != -ECONNREFUSED && ++channel->receive_errors >= PACKET_IO_MAX_RECEIVE_ERRORS )
            {
                core->failure = -result;
            }
        }
    }
}

static void release_batch( PacketIoCore * core )
{
    for ( PacketIoChannel & channel : core->channel )
    {
        if ( channel.num_batch_buffers == 0 )
        {
            continue;
        }
        for ( int i = 0; i < channel.num_batch_buffers; i++ )
        {
            add_buffer( &channel, channel.batch_buffers[i] );
        }
        publish_buffers( &channel );
        channel.num_batch_buffers = 0;
    }
    core->num_datagrams = 0;
    core->num_runs = 0;
}

// a full batch from clients leaves the rest for the next update

static bool batch_full( const PacketIoCore * core, const PacketIoChannel * channel )
{
    return channel->name == PacketIoChannelName_Public && ( channel->num_batch_buffers == channel->max_batch_buffers || core->num_datagrams == PACKET_IO_MAX_BATCH );
}

// ------------------------------------------------------------------------------------------------
// update

static void take_completions( PacketIoCore * core )
{
    struct io_uring_cq * cq = &core->ring.cq;
    unsigned head = *cq->khead;
    const unsigned tail = __atomic_load_n( cq->ktail, __ATOMIC_ACQUIRE );

    while ( head != tail )
    {
        const struct io_uring_cqe * cqe = &cq->cqes[head & cq->ring_mask];
        const PacketIoTag tag = (PacketIoTag) ( cqe->user_data >> 40 );
        PacketIoChannel * channel = &core->channel[( cqe->user_data >> 32 ) & 1];
        const int index = (int) (uint32_t) cqe->user_data;

        if ( tag == PacketIoTag_Receive )
        {
            if ( batch_full( core, channel ) )
            {
                break;
            }
            complete_receive( core, channel, index, cqe->res, cqe->flags );
        }
        else if ( tag == PacketIoTag_Send )
        {
            complete_send( channel, index, cqe->res );
        }
        else if ( tag == PacketIoTag_Writable )
        {
            channel->polling = false;
            channel->socket_full = false;
        }

        head++;
    }

    __atomic_store_n( cq->khead, head, __ATOMIC_RELEASE );

    trace( core, "take" );
}

static bool enter_kernel( PacketIoCore * core, int64_t wait_nanoseconds )
{
    count( &core->channel[PacketIoChannelName_Public], PacketIoCounter_Updates );
    const int result = core->enter( core->enter_context, &core->ring, wait_nanoseconds );
    if ( result < 0 )
    {
        core->failure = -result;
    }
    return result >= 0;
}

static bool has_batch( const PacketIoCore * core )
{
    return core->num_waiting > 0 || core->channel[0].num_batch_buffers > 0 || core->channel[1].num_batch_buffers > 0;
}

bool packet_io_update( PacketIoCore * core, int64_t wait_nanoseconds, int64_t oldest, PacketIoBatch * batch )
{
    release_batch( core );
    *batch = {};

    if ( wait_nanoseconds < 0 )
    {
        wait_nanoseconds = 0;
    }

    if ( core->failure )
    {
        return false;
    }

    for ( PacketIoChannel & channel : core->channel )
    {
        if ( !core->stopping )
        {
            arm_receives( core, &channel );
        }
        if ( channel.num_to_arm > 0 && !core->stopping && channel.num_buffers > 0 )
        {
            wait_nanoseconds = 0;
        }
        stage_sends( core, &channel, oldest );
    }

    // A queue longer than one submission goes in several, until it is empty or the socket is full. The last
    // one waits

    while ( !core->failure )
    {
        bool more = false;
        for ( const PacketIoChannel & channel : core->channel )
        {
            more = more || ( channel.staged != channel.tail && !channel.socket_full );
        }
        if ( !more )
        {
            break;
        }
        if ( !enter_kernel( core, PACKET_IO_SUBMIT_ONLY ) )
        {
            return false;
        }
        take_completions( core );
        if ( core->channel[0].unanswered > 0 || core->channel[1].unanswered > 0 )
        {
            break;
        }
        for ( PacketIoChannel & channel : core->channel )
        {
            stage_sends( core, &channel, oldest );
        }
    }

    // never wait on a full socket without asking to be woken when it has room

    for ( PacketIoChannel & channel : core->channel )
    {
        if ( channel.socket_full && !channel.polling )
        {
            poll_writable( core, &channel );
        }
    }

    if ( core->failure || !enter_kernel( core, has_batch( core ) ? 0 : wait_nanoseconds ) )
    {
        return false;
    }

    take_completions( core );
    hand_up_runs( core );

    *batch = { core->datagrams, core->num_datagrams, core->runs, core->num_runs };

#if defined( PACKET_IO_MUTATE_EARLY_RELEASE )
    release_batch( core );                  // wrong on purpose: only gateway/test/trace_packet_io.sh builds this
#endif // #if defined( PACKET_IO_MUTATE_EARLY_RELEASE )

    return core->failure == 0;
}

int packet_io_failure( const PacketIoCore * core )
{
    return core->failure;
}

void packet_io_stop( PacketIoCore * core )
{
    if ( core->stopping )
    {
        return;
    }
    core->stopping = true;
    cancel_all( core );
}

bool packet_io_stopped( const PacketIoCore * core )
{
    for ( const PacketIoChannel & channel : core->channel )
    {
        if ( channel.num_armed > 0 || channel.sent != channel.tail )
        {
            return false;
        }
    }
    return core->stopping;
}

static void give_up_queue( PacketIoChannel * channel )
{
    while ( channel->sent != channel->tail )
    {
        const int slot = channel->queue[channel->sent % (uint64_t) channel->trains];
        if ( channel->sends[slot].result != PacketIoSendResult_Done || channel->sent >= channel->staged )
        {
            count( channel, PacketIoCounter_SendDropAbandoned, (uint64_t) channel->sends[slot].packets );
        }
        free_slot( channel, slot );
        channel->sent++;
    }
    channel->staged = channel->sent;
    channel->unanswered = 0;
    count_queued( channel );
}

void packet_io_leave( PacketIoCore * core )
{
    for ( PacketIoChannel & channel : core->channel )
    {
        int & open = core->open_slot[channel.name];
        if ( open >= 0 )
        {
            free_slot( &channel, open );
        }
        open = -1;
    }

    // Sends never stay in the kernel, so what it can still hold is the receives and the polls. Cancel
    // them until all have ended. A failed kernel gets no more requests: closing its ring ends them

    const auto held = []( const PacketIoChannel & channel )
    { return channel.num_armed > 0 || channel.polling || channel.unanswered > 0; };

    core->stopping = true;
    while ( !core->failure && ( held( core->channel[0] ) || held( core->channel[1] ) ) )
    {
        release_batch( core );
        cancel_all( core );
        if ( core->failure || !enter_kernel( core, 1000000 ) )
        {
            break;
        }
        take_completions( core );
        hand_up_runs( core );
    }
    do
    {
        release_batch( core );
        hand_up_runs( core );
    } while ( core->num_runs > 0 );
    release_batch( core );

    for ( PacketIoChannel & channel : core->channel )
    {
        give_up_queue( &channel );
    }

    // The kernel takes a closed ring apart later, and the sockets registered with it would hold their
    // ports until then. Only this thread may take them back

    if ( core->registered )
    {
        io_uring_unregister_files( &core->ring );
        core->registered = false;
    }
}

uint64_t packet_io_counter( const PacketIoCore * core, PacketIoChannelName channel, PacketIoCounter counter )
{
    return core->channel[channel].counters[counter].load( std::memory_order_relaxed );
}

const char * packet_io_counter_name( PacketIoCounter counter )
{
    static const char * const names[] = {
#define PACKET_IO_COUNTER_NAME( name, text ) text,
        PACKET_IO_COUNTERS( PACKET_IO_COUNTER_NAME )
#undef PACKET_IO_COUNTER_NAME
    };
    return names[counter];
}

// ------------------------------------------------------------------------------------------------
// the real kernel

static int kernel_enter( void *, struct io_uring * ring, int64_t wait_nanoseconds )
{
    int result;
    if ( wait_nanoseconds == PACKET_IO_SUBMIT_ONLY )
    {
        result = io_uring_submit( ring );
    }
    else if ( wait_nanoseconds > 0 )
    {
        struct __kernel_timespec timeout;
        timeout.tv_sec = wait_nanoseconds / 1000000000;
        timeout.tv_nsec = wait_nanoseconds % 1000000000;
        struct io_uring_cqe * cqe = nullptr;
        result = io_uring_submit_and_wait_timeout( ring, &cqe, 1, &timeout, nullptr );
    }
    else
    {
        result = io_uring_submit_and_get_events( ring );
    }

    // nothing came in time, or a signal did. What was not submitted goes with the next enter

    if ( result == -ETIME || result == -EINTR || result == -EAGAIN || result == -EBUSY )
    {
        return 0;
    }
    return result < 0 ? result : 0;
}

struct PacketIo
{
    int cores;
    int game_sockets;
    int port;
    int receive_buffer_bytes;
    int send_buffer_bytes;
    size_t core_memory_bytes;
    uint8_t * memory[PACKET_IO_MAX_CORES];
    bool has_ring[PACKET_IO_MAX_CORES];
    PacketIoCore core[PACKET_IO_MAX_CORES];
};

static bool set_option( int fd, int level, int name, int value )
{
    return setsockopt( fd, level, name, &value, sizeof( value ) ) == 0;
}

static int get_option( int fd, int level, int name )
{
    int value = 0;
    socklen_t bytes = sizeof( value );
    return getsockopt( fd, level, name, &value, &bytes ) == 0 ? value : 0;
}

static bool open_ring( struct io_uring * ring, const PacketIoConfig & config, unsigned extra_flags, char * error )
{
    struct io_uring_params params = {};
    params.flags = IORING_SETUP_CQSIZE | IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_SUBMIT_ALL | extra_flags;
    params.cq_entries = packet_io_completion_entries( config );

    const int result = io_uring_queue_init_params( PACKET_IO_SUBMISSION_ENTRIES, ring, &params );
    if ( result == 0 )
    {
        return true;
    }

    const char * why = "";
    if ( result == -EINVAL )
    {
        why = ": the kernel is older than Linux 6.1";
    }
    else if ( result == -EPERM || result == -EACCES )
    {
        why = ": this system forbids io_uring (kernel.io_uring_disabled, or the container's seccomp policy)";
    }
    else if ( result == -ENOSYS )
    {
        why = ": this kernel has no io_uring, or the container's seccomp policy hides it";
    }
    fail( error, "packet io: io_uring_setup: %s%s", strerror( -result ), why );
    return false;
}

static bool register_buffers( PacketIoCore * core, char * error )
{
    for ( const PacketIoChannel & channel : core->channel )
    {
        if ( channel.num_files == 0 )
        {
            continue;
        }
        struct io_uring_buf_reg registration = {};
        registration.ring_addr = (uint64_t) (uintptr_t) channel.buffer_ring;
        registration.ring_entries = (uint32_t) channel.num_buffers;
        registration.bgid = (uint16_t) channel.name;
        const int result = io_uring_register_buf_ring( &core->ring, &registration, 0 );
        if ( result < 0 )
        {
            fail( error, "packet io: registering the receive buffers: %s", strerror( -result ) );
            return false;
        }
    }
    return true;
}

static bool open_socket( int * result, const PacketIoConfig & config, char * error )
{
    const bool ipv6 = config.address.ipv4.sin_family == AF_INET6;
    const int fd = socket( ipv6 ? AF_INET6 : AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0 );
    *result = fd;
    if ( fd < 0 )
    {
        fail( error, "packet io: socket: %s", strerror( errno ) );
        return false;
    }

    const char * option = nullptr;
    if ( ipv6 && !set_option( fd, IPPROTO_IPV6, IPV6_V6ONLY, 0 ) )
    {
        option = "IPV6_V6ONLY off";
    }
    else if ( !set_option( fd, SOL_SOCKET, SO_RXQ_OVFL, 1 ) )
    {
        option = "SO_RXQ_OVFL";
    }
    else if ( !set_option( fd, SOL_SOCKET, SO_TIMESTAMPNS, 1 ) )
    {
        option = "SO_TIMESTAMPNS";
    }
    else if ( !set_option( fd, IPPROTO_IP, IP_MTU_DISCOVER, IP_PMTUDISC_PROBE ) )
    {
        option = "IP_MTU_DISCOVER";
    }
    else if ( ipv6 && !set_option( fd, IPPROTO_IPV6, IPV6_MTU_DISCOVER, IPV6_PMTUDISC_PROBE ) )
    {
        option = "IPV6_MTU_DISCOVER";
    }
    else if ( !set_option( fd, SOL_SOCKET, SO_RCVBUF, config.receive_socket_bytes ) )
    {
        option = "SO_RCVBUF";
    }
    else if ( !set_option( fd, SOL_SOCKET, SO_SNDBUF, config.send_socket_bytes ) )
    {
        option = "SO_SNDBUF";
    }
    if ( option )
    {
        fail( error, "packet io: this system refused the socket option %s: %s", option, strerror( errno ) );
    }
    return !option;
}

// Runs the whole path once, on the loopback: a train of two packets sent to its own socket and received
// as a run, as the game's sockets receive. A kernel that lacks or forbids any part of it is refused here, before anybody connects.

static bool probe_kernel( char * error )
{
    PacketIoConfig config;
    config.address.ipv4 = {};
    config.address.ipv4.sin_family = AF_INET;
    config.address.ipv4.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    config.public_sockets = 1;
    config.receive_buffers = 4;
    config.players = 1;
    config.player_tick_bytes = 200;
    config.player_ticks = 1;
    config.player_tick_trains = 1;
    config.spare_trains = 0;
    config.train_bytes = 256;

    PacketIo * io = new ( std::nothrow ) PacketIo();
    if ( !io )
    {
        fail( error, "packet io: out of memory" );
        return false;
    }

    PacketIoCore * core = &io->core[0];
    core->public_fds[0] = -1;
    const size_t bytes = packet_io_core_bytes( config );
    void * memory = mmap( nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    bool ok = memory != MAP_FAILED;
    if ( !ok )
    {
        fail( error, "packet io: out of memory" );
    }

    ok = ok && open_socket( &core->public_fds[0], config, error );
    if ( ok && !set_option( core->public_fds[0], IPPROTO_UDP, UDP_GRO, 1 ) )
    {
        fail( error, "packet io: this system refused the socket option UDP_GRO: %s", strerror( errno ) );
        ok = false;
    }
    PacketIoAddress self = config.address;
    socklen_t self_bytes = sizeof( self );
    if ( ok && ( bind( core->public_fds[0], (const struct sockaddr *) &config.address, address_bytes( config.address ) ) != 0 ||
                 getsockname( core->public_fds[0], (struct sockaddr *) &self, &self_bytes ) != 0 ) )
    {
        fail( error, "packet io: binding to the loopback: %s", strerror( errno ) );
        ok = false;
    }

    const bool ring = ok && open_ring( &core->ring, config, 0, error );
    ok = ring;

    if ( ok )
    {
        packet_io_core_init( core, (uint8_t *) memory, config, 0, 1, 65536 );
        core->enter = kernel_enter;
        ok = register_buffers( core, error );
    }
    if ( ok )
    {
        const int result = io_uring_register_files( &core->ring, &core->public_fds[0], 1 );
        if ( result < 0 )
        {
            fail( error, "packet io: registering the sockets: %s", strerror( -result ) );
        }
        core->registered = ok = result >= 0;
    }

    if ( ok )
    {
        const int segment_bytes = 100;
        PacketIoTrain train;
        packet_io_begin( core, PacketIoChannelName_Public, 0, &train );
        for ( int i = 0; i < 2 * segment_bytes; i++ )
        {
            train.data[i] = (uint8_t) ( i & 0x7F );
        }
        packet_io_commit( core, &train, self, 2 * segment_bytes, segment_bytes, 0 );

        int received = 0;
        bool dated = true;
        int runs = 0;
        for ( int i = 0; i < 100 && received < 2 * segment_bytes && !core->failure; i++ )
        {
            PacketIoBatch batch;
            packet_io_update( core, 10000000, 0, &batch );
            for ( int j = 0; j < batch.num_datagrams; j++ )
            {
                const PacketIoDatagram & datagram = batch.datagrams[j];
                if ( datagram.data[1] == ( ( received + 1 ) & 0x7F ) )
                {
                    received += datagram.bytes;
                }
                runs++;
                dated = dated && datagram.arrived > 0;
            }
        }

        if ( received != 2 * segment_bytes )
        {
            const uint64_t send_errors = packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_SendDropError ) + packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_SendDropTooBig );
            const uint64_t receive_errors = packet_io_counter( core, PacketIoChannelName_Public, PacketIoCounter_ReceiveErrors );
            fail( error, "packet io: this kernel does not pass the startup check: %s",
                  send_errors ? "it refused a segmented send (UDP_SEGMENT)" : receive_errors ? "it refused a multishot receive (Linux 6.0)"
                                                                                             : "a packet sent to the loopback did not arrive" );
            ok = false;
        }
        else if ( runs != 1 )
        {
            fail( error, "packet io: this kernel does not pass the startup check: it splits a run of packets (UDP_GRO)" );
            ok = false;
        }
        else if ( !dated )
        {
            fail( error, "packet io: this kernel does not pass the startup check: it does not say when a packet arrived (SO_TIMESTAMPNS)" );
            ok = false;
        }
    }

    if ( ring )
    {
        if ( core->channel[0].buffer_ring )
        {
            packet_io_leave( core );
        }
        io_uring_queue_exit( &core->ring );
    }
    if ( core->public_fds[0] >= 0 )
    {
        close( core->public_fds[0] );
    }
    if ( memory != MAP_FAILED )
    {
        munmap( memory, bytes );
    }
    delete io;
    return ok;
}

static bool power_of_two( int value, int least )
{
    return value >= least && value <= 32768 && ( value & ( value - 1 ) ) == 0;
}

static bool check_config( const PacketIoConfig & config, char * error )
{
    const char * wrong = nullptr;
    if ( config.address.ipv4.sin_family != AF_INET && config.address.ipv4.sin_family != AF_INET6 )
    {
        wrong = "address is neither IPv4 nor IPv6";
    }
    else if ( config.cores < 1 || config.cores > PACKET_IO_MAX_CORES )
    {
        wrong = "cores is outside 1 to 64";
    }
    else if ( config.public_sockets < 1 || config.public_sockets > PACKET_IO_MAX_PUBLIC_SOCKETS )
    {
        wrong = "public_sockets is outside 1 to 16";
    }
    else if ( !power_of_two( config.receive_buffers, 4 ) )
    {
        wrong = "receive_buffers is not a power of two from 4 to 32768";
    }
    else if ( config.train_bytes < 2048 || config.train_bytes > PACKET_IO_MAX_TRAIN_BYTES )
    {
        wrong = "train_bytes is outside 2048 to 65000";
    }
    else if ( config.players < 1 || config.players > 65536 )
    {
        wrong = "players is outside 1 to 65536";
    }
    else if ( config.player_tick_bytes < 1 || config.player_tick_bytes > 1 << 20 )
    {
        wrong = "player_tick_bytes is outside 1 to 1048576";
    }
    else if ( config.player_ticks < 1 || config.player_ticks > 64 )
    {
        wrong = "player_ticks is outside 1 to 64: a core must hold a whole tick for every player";
    }
    else if ( config.player_tick_trains < 1 || config.player_tick_trains > 64 )
    {
        wrong = "player_tick_trains is outside 1 to 64";
    }
    else if ( config.spare_trains < 1 || config.spare_trains > 65536 )
    {
        wrong = "spare_trains is outside 1 to 65536";
    }
    else if ( config.game.ipv4.sin_family != 0 || config.game_sockets != 0 )
    {
        if ( config.game.ipv4.sin_family != AF_INET || ( ntohl( config.game.ipv4.sin_addr.s_addr ) >> 24 ) != 127 || config.game.ipv4.sin_port == 0 )
        {
            wrong = "game is not an IPv4 loopback address and port";
        }
        else if ( config.game_sockets < 1 || config.game_sockets > PACKET_IO_MAX_GAME_SOCKETS )
        {
            wrong = "game_sockets is outside 1 to 16384";
        }
        else if ( config.server_bundle_port < 0 || config.server_bundle_port > 65535 )
        {
            wrong = "server_bundle_port is not a port";
        }
        else if ( !power_of_two( config.game_receive_buffers, 4 ) )
        {
            wrong = "game_receive_buffers is not a power of two from 4 to 32768";
        }
        else if ( config.player_inputs < 1 || (int64_t) config.players * config.player_inputs > 1 << 20 )
        {
            wrong = "player_inputs is under 1, or too many for this many players";
        }
    }
    if ( !wrong )
    {
        const int64_t trains = (int64_t) config.players * packet_io_player_trains( config ) + config.spare_trains;
        if ( trains > 1 << 18 )
        {
            fail( error, "packet io: config: %d ticks of %d bytes for %d players is %lld trains of %d bytes, over 262144", config.player_ticks, config.player_tick_bytes, config.players,
                  (long long) trains, config.train_bytes );
            return false;
        }
        return true;
    }
    fail( error, "packet io: config: %s", wrong );
    return false;
}

// every socket is a file. The soft limit is often 1024, and a process may raise it to the hard one

static bool allow_files( const PacketIoConfig & config, char * error )
{
    const rlim_t needed = (rlim_t) config.cores * (rlim_t) ( 1 + config.public_sockets + game_files( config ) ) + 256;
    struct rlimit limit;
    if ( getrlimit( RLIMIT_NOFILE, &limit ) != 0 )
    {
        return true;
    }
    if ( limit.rlim_cur >= needed )
    {
        return true;
    }
    limit.rlim_cur = needed;
    if ( needed <= limit.rlim_max && setrlimit( RLIMIT_NOFILE, &limit ) == 0 )
    {
        return true;
    }
    fail( error, "packet io: %d sockets to the game server need %llu open files, and this process may have %llu (RLIMIT_NOFILE)", config.cores * config.game_sockets, (unsigned long long) needed,
          (unsigned long long) limit.rlim_max );
    return false;
}

static bool open_sockets( PacketIo * io, const PacketIoConfig & config, char * error )
{
    PacketIoAddress address = config.address;

    // Another process of ours still on the port would be in our group, and take our packets. Without
    // SO_REUSEPORT a bind finds it.

    if ( address.ipv4.sin_port != 0 )
    {
        int fd = -1;
        bool ok = open_socket( &fd, config, error );
        if ( ok && bind( fd, (const struct sockaddr *) &address, address_bytes( address ) ) != 0 )
        {
            fail( error, "packet io: port %d: %s", ntohs( address.ipv4.sin_port ), strerror( errno ) );
            ok = false;
        }
        if ( fd >= 0 )
        {
            close( fd );
        }
        if ( !ok )
        {
            return false;
        }
    }

    // core by core, in the order the steering program numbers them

    for ( int i = 0; i < io->cores * config.public_sockets; i++ )
    {
        PacketIoCore * core = &io->core[i / config.public_sockets];
        int * fd = &core->public_fds[i % config.public_sockets];
        if ( !open_socket( fd, config, error ) )
        {
            return false;
        }

        if ( !set_option( *fd, SOL_SOCKET, SO_REUSEPORT, 1 ) )
        {
            fail( error, "packet io: this system refused the socket option SO_REUSEPORT: %s", strerror( errno ) );
            return false;
        }

        // on the first socket, before it is bound, so that no packet arrives without it

        if ( i == 0 )
        {
            struct sock_filter code[PACKET_STEER_PROGRAM_LENGTH];
            packet_steer_program( code, io->cores, config.public_sockets );
            struct sock_fprog program = {};
            program.len = PACKET_STEER_PROGRAM_LENGTH;
            program.filter = code;
            if ( setsockopt( *fd, SOL_SOCKET, SO_ATTACH_REUSEPORT_CBPF, &program, sizeof( program ) ) != 0 )
            {
                fail( error, "packet io: this system refused the program that sends each connection to its core (SO_ATTACH_REUSEPORT_CBPF): %s", strerror( errno ) );
                return false;
            }
        }

        socklen_t bytes = sizeof( address );
        if ( bind( *fd, (const struct sockaddr *) &address, address_bytes( address ) ) != 0 || getsockname( *fd, (struct sockaddr *) &address, &bytes ) != 0 )
        {
            fail( error, "packet io: port %d: %s", ntohs( address.ipv4.sin_port ), strerror( errno ) );
            return false;
        }
    }

    io->port = ntohs( address.ipv4.sin_port );
    io->receive_buffer_bytes = get_option( io->core[0].public_fds[0], SOL_SOCKET, SO_RCVBUF );
    io->send_buffer_bytes = get_option( io->core[0].public_fds[0], SOL_SOCKET, SO_SNDBUF );

    if ( io->receive_buffer_bytes < config.min_socket_bytes || io->send_buffer_bytes < config.min_socket_bytes )
    {
        fail( error, "packet io: the system gives a socket %d bytes to receive and %d to send, under the %d needed (net.core.rmem_max, wmem_max)", io->receive_buffer_bytes,
              io->send_buffer_bytes, config.min_socket_bytes );
        return false;
    }
    return true;
}

// Each player's socket has a source address of its own, 127.( 64 + core ).high.low. The server counts what
// goes wrong by host, so one bad client is not counted against the rest

static bool open_game_sockets( PacketIoCore * core, const PacketIoConfig & config, char * error )
{
    for ( int i = 0; i < game_files( config ); i++ )
    {
        const bool bundle = i >= config.game_sockets;
        const int fd = socket( AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0 );
        core->game_fds[i] = fd;
        PacketIoAddress from = {};
        from.ipv4.sin_family = AF_INET;
        from.ipv4.sin_addr.s_addr = htonl( bundle ? server_bundle_socket_address( core->index, i - config.game_sockets ) : server_bundle_player_address( core->index, i ) );
        from.ipv4.sin_port = htons( (uint16_t) config.server_bundle_port );         // 0 is any

        // 100 ms of a player's ticks: older is dropped anyway. For bundles, all the system gives

        const int buffer = bundle ? 4 << 20 : config.player_tick_bytes * 6;
        if ( fd < 0 || !set_option( fd, IPPROTO_UDP, UDP_GRO, 1 ) || !set_option( fd, SOL_SOCKET, SO_RXQ_OVFL, 1 ) || !set_option( fd, SOL_SOCKET, SO_TIMESTAMPNS, 1 ) ||
             !set_option( fd, SOL_SOCKET, SO_RCVBUF, buffer ) || bind( fd, (const struct sockaddr *) &from, sizeof( from.ipv4 ) ) != 0 ||
             connect( fd, (const struct sockaddr *) &config.game, sizeof( config.game.ipv4 ) ) != 0 )
        {
            fail( error, "packet io: socket %d to the game server: %s", i, strerror( errno ) );
            return false;
        }
    }
    return true;
}

static bool register_sockets( PacketIoCore * core, const PacketIoConfig & config, char * error )
{
    int result = io_uring_register_files_sparse( &core->ring, (unsigned) ( config.public_sockets + game_files( config ) ) );
    if ( result >= 0 )
    {
        result = io_uring_register_files_update( &core->ring, 0, core->public_fds, (unsigned) config.public_sockets );
    }
    if ( result >= 0 && config.game_sockets > 0 )
    {
        result = io_uring_register_files_update( &core->ring, (unsigned) config.public_sockets, core->game_fds, (unsigned) game_files( config ) );
    }
    if ( result < 0 )
    {
        fail( error, "packet io: registering the sockets: %s", strerror( -result ) );
    }
    core->registered = result >= 0;
    return result >= 0;
}

static bool open_core( PacketIo * io, const PacketIoConfig & config, int index, char * error )
{
    PacketIoCore * core = &io->core[index];

    // populated here, so no packet waits for a page

    void * memory = mmap( nullptr, io->core_memory_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0 );
    if ( memory == MAP_FAILED )
    {
        fail( error, "packet io: %zu bytes for core %d: %s", io->core_memory_bytes, index, strerror( errno ) );
        return false;
    }
    io->memory[index] = (uint8_t *) memory;

    // the ring starts disabled: the thread that enables it in packet_io_enter becomes its only user

    if ( !open_ring( &core->ring, config, IORING_SETUP_R_DISABLED, error ) )
    {
        return false;
    }
    io->has_ring[index] = true;

    packet_io_core_init( core, io->memory[index], config, index, io->cores, io->send_buffer_bytes );
    core->enter = kernel_enter;

    if ( !register_buffers( core, error ) )
    {
        return false;
    }

    return open_game_sockets( core, config, error ) && register_sockets( core, config, error );
}

PacketIo * packet_io_create( const PacketIoConfig & config, char * error )
{
    error[0] = 0;

    if ( !check_config( config, error ) || !allow_files( config, error ) || !probe_kernel( error ) )
    {
        return nullptr;
    }

    PacketIo * io = new ( std::nothrow ) PacketIo();
    if ( !io )
    {
        fail( error, "packet io: out of memory" );
        return nullptr;
    }

    io->cores = config.cores;
    io->game_sockets = game_files( config );
    io->core_memory_bytes = packet_io_core_bytes( config );
    for ( int i = 0; i < io->cores; i++ )
    {
        for ( int & fd : io->core[i].public_fds )
        {
            fd = -1;
        }
    }

    // packets that arrive before the threads enter wait in the sockets' own buffers

    bool ok = open_sockets( io, config, error );
    for ( int i = 0; ok && i < io->cores; i++ )
    {
        ok = open_core( io, config, i, error );
    }

    if ( !ok )
    {
        packet_io_destroy( io );
        return nullptr;
    }
    return io;
}

void packet_io_destroy( PacketIo * io )
{
    if ( !io )
    {
        return;
    }
    for ( int i = 0; i < io->cores; i++ )
    {
        // a core that never entered still has its socket registered, and any thread may take it back

        if ( io->core[i].registered )
        {
            io_uring_unregister_files( &io->core[i].ring );
        }
        if ( io->has_ring[i] )
        {
            io_uring_queue_exit( &io->core[i].ring );
        }
    }
    for ( int i = 0; i < io->cores; i++ )
    {
        for ( const int fd : io->core[i].public_fds )
        {
            if ( fd >= 0 )
            {
                close( fd );
            }
        }
        for ( int j = 0; io->memory[i] && io->core[i].game_fds && j < io->game_sockets; j++ )
        {
            if ( io->core[i].game_fds[j] >= 0 )
            {
                close( io->core[i].game_fds[j] );
            }
        }
        if ( io->memory[i] )
        {
            munmap( io->memory[i], io->core_memory_bytes );
        }
    }
    delete io;
}

PacketIoCore * packet_io_core( PacketIo * io, int index )
{
    return index >= 0 && index < io->cores ? &io->core[index] : nullptr;
}

int packet_io_port( const PacketIo * io )
{
    return io->port;
}

void packet_io_socket_buffers( const PacketIo * io, int * receive_bytes, int * send_bytes )
{
    *receive_bytes = io->receive_buffer_bytes;
    *send_bytes = io->send_buffer_bytes;
}

bool packet_io_enter( PacketIoCore * core, char * error )
{
    error[0] = 0;

    if ( core->cpu >= 0 )
    {
        cpu_set_t cpus;
        CPU_ZERO( &cpus );
        if ( core->cpu < CPU_SETSIZE )
        {
            CPU_SET( (size_t) core->cpu, &cpus );
        }
        if ( sched_setaffinity( 0, sizeof( cpus ), &cpus ) != 0 )
        {
            fail( error, "packet io: core %d cannot run on cpu %d: %s", core->index, core->cpu, strerror( errno ) );
            return false;
        }
    }

    int result = io_uring_enable_rings( &core->ring );
    if ( result < 0 )
    {
        fail( error, "packet io: io_uring_enable_rings: %s", strerror( -result ) );
        return false;
    }

    result = io_uring_register_ring_fd( &core->ring );
    if ( result < 0 )
    {
        fail( error, "packet io: io_uring_register_ring_fd: %s", strerror( -result ) );
        return false;
    }
    return true;
}
