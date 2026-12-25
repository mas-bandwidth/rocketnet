/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_PACKET_IO_H
#define ROCKETNET_GATEWAY_CORE_PACKET_IO_H

#include "server_bundle.h"

#include <stdint.h>
#include <netinet/in.h>

/*
    The gateway's packet I/O: UDP datagrams in and out of the kernel through io_uring. It knows nothing
    of QUIC but where a connection id starts (packet_steering.h).

    One thread and one ring per core, nothing shared between cores. A core has a few public sockets, because
    the system limits what one may hold and all clients may speak in the same millisecond. It also has
    sockets to the game server, one a player, connected, each from its own 127.x.y.z, so the server
    sees a client with an address and port as it always has. The layer above owns the threads. Each runs:

        packet_io_enter( core );
        while ( running )
        {
            packet_io_update( core, nanoseconds until my next timer, oldest, &batch );
            // batch.datagrams came from clients, batch.runs from the game server. Read them, and decrypt
            // in place. They stay valid until the next update.
            // for each packet or run of packets to send:
            //     packet_io_begin( core, channel, owner, &train );
            //     write whole packets back to back into train.data, all to one address, all of
            //     segment_bytes but the last, which may be shorter
            //     packet_io_commit( core, &train, address or socket, bytes, segment_bytes, time );
        }
        packet_io_stop( core );  then update until packet_io_stopped( core ) or your deadline
        packet_io_leave( core );

    - GROUP WHAT IS ALREADY THERE, NEVER WAIT TO FILL A TRAIN. A player's packets that one update brought
      leave as one train in that update. Nothing is held back for more to come.
    - An update makes one system call for all it receives and for each half a socket buffer it sends. The
      cost is the kernel's own work, once per train: about the same for 1 packet as for 8.
    - Trains are shares, not a common queue. Each player owns enough for player_ticks ticks of
      player_tick_bytes, and begin refuses a player only while its own are all in use. What belongs to no
      player (handshakes) has spare_trains of its own, so it cannot take a player's.
    - A train says when its data arrived. One still waiting for the link when that is before oldest is
      dropped, not sent late.
    - All memory is taken in packet_io_create. Nothing allocates, locks or blocks after it, except that
      update waits when there is nothing to do.
    - Every connection id you issue must start with packet_steer_connection_id's two bytes. Then a
      connection's packets reach the core that issued it, whatever address they come from. Its third byte
      must be spread evenly: it picks the socket.
    - What is dropped is dropped here and counted by name. Receiving: when you are slow the kernel's
      socket buffer fills and it drops the newest. Trains to one address are sent in commit order,
      unless the socket's buffer filled between them.
    - One drop is not counted here: a packet the network interface's own queue refuses. The kernel says it
      was sent and counts it for the whole machine: UdpSndbufErrors less every core's SendSocketFull.
      A small send_socket_bytes keeps it from happening.
    - Sending never fragments. A packet too big for the link is dropped and counted.
    - The public sockets of all cores open and close together: the kernel numbers them by it.
*/

#define PACKET_IO_MAX_CORES                 64
#define PACKET_IO_MIN_DATAGRAM_BYTES        8           // from a client. Less is not QUIC
#define PACKET_IO_MAX_DATAGRAM_BYTES        1920        // what a public receive buffer holds
#define PACKET_IO_MAX_PUBLIC_SOCKETS        16
#define PACKET_IO_MAX_TRAIN_PACKETS         64          // the kernel's limit on one segmented send
#define PACKET_IO_MAX_TRAIN_BYTES           65000
#define PACKET_IO_MAX_BATCH                 1024        // datagrams one update hands up
#define PACKET_IO_ENOUGH_RUNS               32          // runs one update hands up: few, so that players' inputs are looked at often
#define PACKET_IO_ENOUGH_RUN_BYTES          ( 256 * 1024 )          // or this much
#define PACKET_IO_MAX_RUNS                  96          // with the rest of what the last player has
#define PACKET_IO_MAX_GAME_SOCKETS          16384
#define PACKET_IO_ERROR_BYTES               256
#define PACKET_IO_NO_OWNER                  ( -1 )

struct PacketIo;
struct PacketIoCore;

enum PacketIoChannelName
{
    PacketIoChannelName_Public,
    PacketIoChannelName_Game,
    PacketIoChannelName_Count
};

// an address in the socket's own family: what a datagram came from, and what a train goes to. A socket
// bound to an IPv6 address takes IPv4 as ::ffff:a.b.c.d. Compare with packet_io_same_address

struct PacketIoAddress
{
    union
    {
        struct sockaddr_in ipv4;
        struct sockaddr_in6 ipv6;
    };
};

struct PacketIoDatagram
{
    uint8_t * data;
    int bytes;
    const PacketIoAddress * from;
    int64_t arrived;                        // when the kernel got it: nanoseconds of CLOCK_REALTIME
};

// Packets the game server sent one player together, back to back, all of segment_bytes but the last. All
// the runs an update hands up for one player stand next to each other, in the order they were sent

struct PacketIoRun
{
    uint8_t * data;
    int bytes;                              // 0 is one empty packet. A negative errno: the socket failed (the server is not there)
    int segment_bytes;
    int socket;                             // a player's, or from game_sockets on a bundle's: packets of several players (server_bundle.h)
    int64_t arrived;
};

struct PacketIoBatch
{
    const PacketIoDatagram * datagrams;
    int num_datagrams;
    const PacketIoRun * runs;
    int num_runs;
};

struct PacketIoTrain
{
    uint8_t * data;
    int capacity;                           // bytes
    int channel;
    int slot;
};

struct PacketIoConfig
{
    PacketIoAddress address = {};           // port 0 takes a free one. :: takes IPv4 too
    int cores = 1;
    const int * cpus = nullptr;             // the cpu each core's thread runs on. nullptr leaves it to the scheduler

    // Trains are sized from the players a core may hold. create refuses a config that cannot hold one tick
    // for all of them

    int players = 1000;                     // that one core may hold
    int player_tick_bytes = 21000;          // the most a player is sent in a tick: 10 Mbit/s at 60 Hz
    int player_ticks = 2;                   // of it that may wait for the link
    int player_tick_trains = 4;             // that a tick may take. A train is packets of one size, so a tick of mixed sizes takes several
    int spare_trains = 64;                  // for what belongs to no player
    int train_bytes = 24000;                // 16 packets of 1500

    int public_sockets = 4;                 // per core
    int receive_buffers = 2048;             // per core, for all of them, a power of two. 2 KB each: clients send single packets
    int receive_socket_bytes = 4 << 20;     // the kernel's own buffer for each socket, asked for. The system's limit may give less
    int send_socket_bytes = 212992;         // kept small: what waits there cannot be counted if the link's queue drops it
    int min_socket_bytes = 200000;          // create fails under this

    // the game server, over the loopback

    PacketIoAddress game = {};              // no family: no game sockets
    int game_sockets = 0;                   // per core
    int server_bundle_port = 0;               // 0: the server sends no bundles (server_bundle.h)
    int game_receive_buffers = 2048;        // a power of two: two ticks for every player, or sockets are started over and over
    int player_inputs = 16;                 // packets from one player to the server that one update may carry
};

int packet_io_player_trains( const PacketIoConfig & config );

// All of it or nothing: a missing kernel feature, a refused limit or a port in use returns nullptr
// with the reason in error (PACKET_IO_ERROR_BYTES). Needs Linux 6.1. Needs no root.

PacketIo * packet_io_create( const PacketIoConfig & config, char * error );

// every core has left

void packet_io_destroy( PacketIo * io );

PacketIoCore * packet_io_core( PacketIo * io, int index );

int packet_io_port( const PacketIo * io );

// what the kernel gave each public socket, as it counts them

void packet_io_socket_buffers( const PacketIo * io, int * receive_bytes, int * send_bytes );

// The rest, up to the counters, is for the core's own thread.

bool packet_io_enter( PacketIoCore * core, char * error );

// Takes back the last batch, sends what was committed and waits up to wait_nanoseconds (0 does not
// wait) for something to do. Trains whose time is before oldest are dropped. False when the kernel failed
// the core for good (packet_io_failure): it can only leave.

bool packet_io_update( PacketIoCore * core, int64_t wait_nanoseconds, int64_t oldest, PacketIoBatch * batch );

int packet_io_failure( const PacketIoCore * core );        // an errno, 0 for none

// Each channel has one train open at a time. It is committed or aborted before that channel's next begin, and before the
// next update: a client is answered while the players' inputs are gathered for the game. begin returns
// false when the owner's are all in use. commit returns false, and drops the train, for sizes outside the
// limits. A train to the game server goes to a socket, not an address. With a bundle port it is a bundle
// (server_bundle.h), belongs to no owner, and goes to a bundle socket, from game_sockets on.

bool packet_io_begin( PacketIoCore * core, PacketIoChannelName channel, int owner, PacketIoTrain * train );
bool packet_io_commit( PacketIoCore * core, PacketIoTrain * train, const PacketIoAddress & to, int bytes, int segment_bytes, int64_t time );
bool packet_io_commit_game( PacketIoCore * core, PacketIoTrain * train, int socket, int bytes, int segment_bytes, int64_t time );
void packet_io_abort( PacketIoCore * core, PacketIoTrain * train );

int packet_io_send_room( const PacketIoCore * core, PacketIoChannelName channel, int owner );      // the trains begin can still give

// stop receives no more and sends what is queued. leave gives up what is still queued, counted, and
// returns once the kernel holds nothing of the core's.

void packet_io_stop( PacketIoCore * core );
bool packet_io_stopped( const PacketIoCore * core );
void packet_io_leave( PacketIoCore * core );

bool packet_io_same_address( const PacketIoAddress & a, const PacketIoAddress & b );

// Counters, for each channel: any thread, at any time. All but SendQueued only grow.

#define PACKET_IO_COUNTERS( X )                                                                             \
    X( Updates,                 "updates" ) /* system calls, all under Public */    \
    X( ReceivedDatagrams,       "received_datagrams" ) /* handed up */                         \
    X( ReceivedBytes,           "received_bytes" )                                                          \
    X( ReceivedRuns,            "received_runs" ) /* completions: packets, or the game's runs */ \
    X( ReceiveDropSocket,       "receive_drop_socket" ) /* by the kernel, buffer full. A run may count as one */ \
    X( ReceiveDropShort,        "receive_drop_short" ) /* empty, or no connection id */        \
    X( ReceiveDropOversized,    "receive_drop_oversized" )                                                  \
    X( ReceiveDropMalformed,    "receive_drop_malformed" ) /* completions that made no sense */    \
    X( ReceiveDropWrongCore,    "receive_drop_wrong_core" ) /* another core's connection */         \
    X( ReceiveNoBuffers,        "receive_no_buffers" ) /* times the kernel had none left */    \
    X( ReceiveArms,             "receive_arms" )                                                            \
    X( ReceiveErrors,           "receive_errors" )                                                          \
    X( SentDatagrams,           "sent_datagrams" )                                                          \
    X( SentBytes,               "sent_bytes" )                                                              \
    X( SentTrains,              "sent_trains" )                                                             \
    X( SendRefused,             "send_refused" ) /* begin with the owner's in use */     \
    X( SendSocketFull,          "send_socket_full" ) /* trains put back: buffer full */      \
    X( SendDropInvalid,         "send_drop_invalid" ) /* trains outside the limits */         \
    X( SendDropOld,             "send_drop_old" ) /* datagrams that waited too long */    \
    X( SendDropTooBig,          "send_drop_too_big" ) /* datagrams over the link's size */    \
    X( SendDropError,           "send_drop_error" ) /* datagrams the kernel refused */      \
    X( SendDropAbandoned,       "send_drop_abandoned" ) /* datagrams still queued at leave */   \
    X( SendQueued,              "send_queued" )                     /* trains queued now */

enum PacketIoCounter
{
#define PACKET_IO_COUNTER_ENUM( name, text ) PacketIoCounter_##name,
    PACKET_IO_COUNTERS( PACKET_IO_COUNTER_ENUM )
#undef PACKET_IO_COUNTER_ENUM
        PacketIoCounter_Count
};

uint64_t packet_io_counter( const PacketIoCore * core, PacketIoChannelName channel, PacketIoCounter counter );
const char * packet_io_counter_name( PacketIoCounter counter );

#endif // ROCKETNET_GATEWAY_CORE_PACKET_IO_H
