/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_GATEWAY_CORE_H
#define ROCKETNET_GATEWAY_CORE_GATEWAY_CORE_H

#include "admission.h"
#include "packet_io.h"
#include "quic.h"

#include <atomic>
#include <stdint.h>

/*
    One core of the gateway: its table of sessions, and the relay between players and the game server.

    A session is a connection from its first packet to its last, in a fixed slot:

        Free     nobody
        Hello    connected, not yet admitted. It has some seconds, and no part of what players have
        Playing  admitted: it has a seat, which is its share of the trains, and a socket to the game server

    A session's number carries the slot's generation, so a number from a session that ended is refused.
    A socket rests after its player leaves, for longer than the game server remembers a silent client.
    Then nothing sent to the last player reaches the next, and the server never takes the next one for the
    last. proofs/tla/GatewaySessions.tla is the model.

    The relay keeps nothing. A player's tick arrives as a run, or several if its packets differ in size, is
    written as QUIC packets into the player's own train and leaves in the same update: GROUP WHAT IS ALREADY THERE, NEVER WAIT TO FILL A TRAIN. So
    there is no queue of ours to grow old and none that players share. A datagram older than MaxAge is
    dropped, whether it waited in the socket or for the link. Every drop is counted by cause.

    IF IN DOUBT, LET THEM PLAY. After the game server restarts, everybody comes back in the same second, and
    perhaps again half a minute later. So there are sockets for three times the players, a grant is not spent
    on a gateway that has no place, and when it is full somebody gives way to one who is here: first who has had
    time to be taken by the game and was not, and then the player who has said nothing the longest, if that is three seconds. Whoever comes back before that waits a little, and is not refused. While a core is dropping what it has for players it begins fewer
    connections, and the others wait. Never none, or a core that always drops a little would lock everybody out.
*/

struct GatewayConfig
{
    int players = 1000;                     // that this core may hold: PacketIoConfig.players
    int sockets = 3000;                     // to the game server, three for each player, because they rest: PacketIoConfig.game_sockets
    uint32_t bundles = 0;                   // PacketIoConfig.server_bundle_port is set: this program's run, in every hello (server_bundle.h). Not 0
    int spread = 0;                         // the most datagrams a player is sent in a round, 0 for all at once: Spread
    int64_t round = 1000000;                // nanoseconds between two rounds
    int player_inputs = 16;                 // the most packets one update takes from a player
    int hellos = 256;                       // connections not yet admitted
    // From one IPv4 address, or one IPv6 /64, over all cores: a school may arrive at once. When half of the hellos are taken,
    // a quarter of it

    int hellos_per_address = 128;
    int players_per_address = 128;          // over all cores, heard or silent. Many may share an address: a school, a phone network

    // How long the game may take to let in who has a place: what a connect token may have left when he joins, and the server's
    // wait for the answer to its challenge. The token is older than the join, so after this nobody is still on his way in

    int64_t first_answer = 40000000000ll;
    // More than the longest silence the game server takes from a client, its connection timeout, and never under
    // GATEWAY_LEAST_REST

    int64_t socket_rest = 12000000000ll;
};

// The server refuses an address for up to ten seconds (ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS) after too many bad
// connect tokens from it, and the next player at the address did not send them
#define GATEWAY_LEAST_REST              12000000000ll

// What one player may send the game, as the door's upload: far more than any game's input. What is more is dropped, as a
// full link would, and nobody is thrown out for it
#define GATEWAY_UP_TURN                 1000000ll       // 1,000 packets a second
#define GATEWAY_UP_AT_ONCE              250000000ll     // that a link which stood still may deliver together

// Connection requests, packets of type 0, have a limit of their own. Each may cost the server the opening of a connect token,
// of which it does a few in an update for everybody who wants to join. A client asks ten times a second

#define GATEWAY_REQUEST_TURN            50000000ll
#define GATEWAY_REQUEST_AT_ONCE         500000000ll

// With so many from one address that have not joined, the next has to prove that it is his address: or whoever writes a
// player's address on packets of his own takes all that it may have

#define GATEWAY_UNPROVEN_HELLOS         8

#define GATEWAY_MAX_DATAGRAM_BYTES      1452        // as the door's maxPacket
#define GATEWAY_MAX_AGE                 100000000ll     // 100 ms
#define GATEWAY_BUSY                    250000000ll     // how long after a player last lost something here
#define GATEWAY_BUSY_WELCOME            12              // percent. 60 connections a second
#define GATEWAY_QUIET                   1000000000ll    // the game server is told of a player who says nothing for this long, and stops sending to him
#define GATEWAY_GIVES_WAY               3000000000ll    // and when the gateway is full he gives way. Who has nothing to say in a slow game still says it once a second
#define GATEWAY_HELLO_TIME              15000000000ll   // to join. Safari may take five to make its client
#define GATEWAY_PLACE_TIME              4000000000ll    // of it, how long one may wait for a place
#define GATEWAY_FIRST_WORD              2000000000ll    // who just joined may be silent this much longer: the answer has to reach him first
#define GATEWAY_IDLE_TIME               15000000000ll   // since the player last sent anything
// Who has a place has it from the game: with nothing from it but what a stranger gets, the place is gone (first_answer until
// he is taken, GATEWAY_LAST_ANSWER after that)
// Whom the game has not taken by then gives way when the gateway is full. The page waits 8 s, and up to 13 on a phone that
// needs five to make its client, so on a full gateway such a one may have to join again. His silence before says nothing
#define GATEWAY_STRANGER_TIME           8000000000ll
#define GATEWAY_LAST_ANSWER             15000000000ll

// The first byte of a RocketNet packet is its type, in the clear (standard/TRANSPORT.md, t5). The server sends these to a
// player it has taken and to nobody else: a keep-alive, a payload, an ack. A stranger may have a denial, a challenge or a
// cookie repeated for as long as he likes, and none of them holds a place. Never by size: a quiet game's packets are small

inline bool gateway_for_player( const uint8_t * data, int bytes )
{
    return bytes > 0 && ( data[0] == 4 || data[0] == 5 || data[0] == 8 );
}

#define GATEWAY_LINE                    128             // datagrams, a power of two: two of the largest bursts
#define GATEWAY_SAY_GONE                300000000ll     // three sweeps
#define GATEWAY_SWEEP                   100000000ll

#define GATEWAY_COUNTERS( X )                                                                       \
    X( Hellos,              "hellos" )                                                              \
    X( HelloRefusedFull,    "hello_refused_full" )                                                  \
    X( HelloRefusedAddress, "hello_refused_address" )                                               \
    X( HelloRefusedDrain,   "hello_refused_drain" )                                                 \
    X( Joins,               "joins" )                                                               \
    X( JoinRefused,         "join_refused" ) /* 403: the grant */                    \
    X( JoinRefusedFull,     "join_refused_full" ) /* 503 */                               \
    X( JoinRefusedAddress,  "join_refused_address" ) /* 503: his address has all its places */ \
    X( JoinRefusedDrain,    "join_refused_drain" ) /* 503 */                               \
    X( EndedByPlayer,       "ended_by_player" )                                                     \
    X( EndedHelloTime,      "ended_hello_time" )                                                    \
    X( EndedIdle,           "ended_idle" )                                                          \
    X( EndedUnanswered,     "ended_unanswered" ) /* the game did not take him, or has let him go */ \
    X( EndedSize,           "ended_size" ) /* a datagram outside 1 to 1452 bytes */ \
    X( EndedGame,           "ended_game" ) /* the game server is not there */      \
    X( EndedQuiet,          "ended_quiet" ) /* gave way to another */               \
    X( EndedStranger,       "ended_stranger" ) /* so did he, and the game had not taken him */ \
    X( EndedDrain,          "ended_drain" )                                                         \
    X( UpDatagrams,         "up_datagrams" )                                                        \
    X( UpBytes,             "up_bytes" )                                                            \
    X( UpDropOld,           "up_drop_old" )                                                         \
    X( UpDropShare,         "up_drop_share" ) /* more than player_inputs in one update */ \
    X( UpDropRate,          "up_drop_rate" ) /* more than GATEWAY_UP_TURN allows */ \
    X( UpDropNotPlaying,    "up_drop_not_playing" )                                                 \
    X( UpGone,              "up_gone" ) /* records that say a player is gone */ \
    X( DownRuns,            "down_runs" )                                                           \
    X( DownDatagrams,       "down_datagrams" )                                                      \
    X( DownBytes,           "down_bytes" )                                                          \
    X( DownDropOld,         "down_drop_old" ) /* waited in the socket */              \
    X( DownDropShare,       "down_drop_share" ) /* the player's trains wait for the link */ \
    X( DownDropQuic,        "down_drop_quic" ) /* the connection could not take it */  \
    X( DownDropNotPlaying,  "down_drop_not_playing" ) /* the player has left */               \
    X( DownDropBundle,      "down_drop_bundle" ) /* bundles that made no sense */        \
    X( BundleHellos,        "bundle_hellos" ) /* the game server's */                 \
    X( BundleConfirmed,     "bundle_confirmed" ) /* it reads bundles, from now on */     \
    X( BundleLost,          "bundle_lost" ) /* and no longer: plain packets again */ \
    X( DownDropLine,        "down_drop_line" )              /* a player's line was full */            \
    X( DownTrains,          "down_trains" )                                                         \
    X( Hello,               "hello_now" )                                                           \
    X( Playing,             "playing_now" )

enum class GatewayCounter
{
#define GATEWAY_COUNTER_ENUM( name, text ) name,
    GATEWAY_COUNTERS( GATEWAY_COUNTER_ENUM )
#undef GATEWAY_COUNTER_ENUM
        Count
};

const char * gateway_counter_name( GatewayCounter counter );

// steady is CLOCK_MONOTONIC, for everything that waits: setting the clock ends nobody's session. wall is
// CLOCK_REALTIME, for grants, and because the kernel dates packets with it. Nanoseconds

struct GatewayTime
{
    int64_t steady;
    int64_t wall;
};

enum class SessionState : uint8_t
{
    Free,
    Hello,
    Playing
};

#define GATEWAY_NO_SESSION      0ull

class GatewayCore
{
public:

    typedef GatewayTime Clock();

    GatewayCore( const GatewayConfig & config, PacketIoCore * io, Admission * admission, Clock * clock );
    ~GatewayCore();
    GatewayCore( const GatewayCore & ) = delete;
    GatewayCore & operator=( const GatewayCore & ) = delete;

    void SetQuic( Quic * quic ) { m_quic = quic; }

    // The core's thread calls it over and over. false: the kernel failed the core

    bool Update( int64_t max_wait );

    // No more joins. Players stay until they leave or the deadline, on the steady clock. Drained once nobody plays

    void Drain( int64_t deadline );
    bool Drained() const { return m_draining && m_playing == 0; }

    // For the QUIC library. Hello: a client's first packet, its address proven or not. Returns the session,
    // or GATEWAY_NO_SESSION for a client to turn away. Join: a WebTransport CONNECT, with the query of its
    // path, and whether its Origin is ours. Returns the HTTP status, or 0 for no place yet: ask again shortly.
    // FromPlayer: arrived as Receive was told. Gone: the connection is over

    uint64_t Hello( int connection, const PacketIoAddress & from );
    int Join( uint64_t session, const char * query, size_t length, bool origin_allowed );
    void FromPlayer( uint64_t session, const uint8_t * data, int bytes, int64_t arrived );
    void Gone( uint64_t session );

    int Seat( uint64_t session ) const;     // the owner of the player's trains, or PACKET_IO_NO_OWNER
    int Welcome() const;                                                // the percent of the usual rate at which to begin new connections. 0: no place, let them wait
    bool Crowded() const { return m_hellos * 2 > m_config.hellos; }
    bool AskProof( const PacketIoAddress & from ) const;                // a new client has to prove that this is his address

    // any thread

    uint64_t Counter( GatewayCounter counter ) const { return m_counters[(int) counter].load( std::memory_order_relaxed ); }

private:

    struct Session
    {
        SessionState state;
        uint32_t generation;
        int connection;
        int seat;
        int socket;
        uint64_t address;
        int64_t deadline;                   // of a hello to be admitted, of a player to say something
        int64_t kept;                       // of the game to send a player something
        bool taken;                         // it has: he is in the game
        uint32_t inputs_update;             // the update that last brought inputs, and how many
        int inputs;
        int64_t up_last, up_saved;          // what he may still send
        int64_t up_requests;                // and of connection requests
    };

    struct Resting
    {
        int socket;
        int64_t until;
    };

    friend struct GatewayCoreTest;

    Session * Find( uint64_t session );
    const Session * Find( uint64_t session ) const { return const_cast<GatewayCore *>( this )->Find( session ); }
    void End( int slot, GatewayCounter why );
    void Close( int slot, GatewayCounter why, int code );
    void FromGame( const PacketIoRun * runs, int count );
    void FromBundle( const PacketIoRun & run );
    bool Fresh( int64_t arrived, int datagrams );
    void SendDown( int slot, PlayerDatagram * datagrams, int count, int64_t arrived );
    void SendUp();
    void Down( int slot, PlayerDatagram * datagrams, int count, int64_t arrived );
    void Spread();
    void HeardHello( const ServerBundleHello & hello );
    void LoseServer();
    void SayHello();
    void SayGone();
    void SayGone( int socket );
    void Bundle( int slot, const uint8_t * data, int bytes, int64_t arrived );
    void Sweep();
    bool Room() const { return m_numFreeSeats > 0 && m_numResting > 0 && m_resting[m_firstResting].until <= m_now; }
    bool Quiet( const Session & s ) const { return s.deadline - GATEWAY_IDLE_TIME <= m_now - GATEWAY_QUIET; }      // a player's
    bool GivesWay( const Session & s ) const { return s.taken ? s.deadline - GATEWAY_IDLE_TIME <= m_now - GATEWAY_GIVES_WAY : m_now >= s.kept - m_config.first_answer + GATEWAY_STRANGER_TIME; }
    bool EndOne( bool strangers_first, const uint64_t * from = nullptr );
    AdmissionPlace TakePlace( uint64_t address );
    bool MaySend( Session * s, bool request );
    int64_t Arrived( int64_t wall ) const { return wall ? wall - m_wallAhead : m_now; }      // on the steady clock
    void Tell();
    void Suffered() { m_busyUntil = m_now + GATEWAY_BUSY; }
    void Count( GatewayCounter counter, uint64_t amount = 1 );

    GatewayConfig m_config;
    PacketIoCore * m_io;
    Admission * m_admission;
    Clock * m_clock;
    Quic * m_quic = nullptr;

    int m_numSlots;
    Session * m_sessions;
    int * m_freeSlots;                      // stacks
    int m_numFreeSlots;
    int * m_freeSeats;
    int m_numFreeSeats;
    int * m_socketSlot;                     // who has each socket, -1 for nobody
    Resting * m_resting;                    // a ring, the longest rested first
    int m_firstResting = 0;
    int m_numResting = 0;

    int m_hellos = 0;
    int m_playing = 0;
    int m_strangers = 0;                    // of those, who may give way: as told to all cores
    int64_t m_now = 0;                      // steady
    int64_t m_wallAhead = 0;                // wall less steady
    int64_t m_quicDue = 0;
    int64_t m_sweepDue = 0;
    int64_t m_busyUntil = 0;
    int64_t m_drainDeadline = 0;
    bool m_draining = false;
    uint64_t m_lost = 0;                    // what the sockets had dropped at the last sweep

    // the train being filled with one player's packets to the game server, or the bundle with everybody's

    PacketIoTrain m_up;
    int m_upSlot = -1;
    bool m_bundleOpen = false;
    int m_bundleSocket = 0;

    // What waits for its round. A tick that leaves in one burst does not fit the short queue of a home router
    // on a narrow line, so every player is sent a few datagrams in each round, whoever he is. The
    // first go when they come: a small answer that comes alone does not wait

    struct Line
    {
        int first = 0;
        int count = 0;
        bool listed = false;
    };
    struct InLine
    {
        int64_t arrived;
        int bytes;
        uint8_t data[GATEWAY_MAX_DATAGRAM_BYTES];
    };
    Line * m_lines = nullptr;               // by seat
    InLine * m_inLine = nullptr;            // GATEWAY_LINE for each
    int * m_seatSlot = nullptr;             // who has each seat
    int * m_listed = nullptr;               // seats with somebody in line
    int m_numListed = 0;
    int64_t m_spreadDue = INT64_MAX;

    // the hello. Inputs go in bundles only while the server is confirmed. What it sends is read either way

    bool m_confirmed = false;
    uint32_t m_serverRun = 0;               // the last it said, 0 for none
    int64_t m_serverHeard = 0;              // when it last confirmed us
    int64_t m_helloDue = 0;
    uint32_t m_updates = 0;
    int m_upBytes = 0;
    int m_upSegment = 0;
    int m_upPackets = 0;
    int64_t m_upArrived = 0;

    alignas( 64 ) std::atomic<uint64_t> m_counters[(int) GatewayCounter::Count] = {};
};

#endif // ROCKETNET_GATEWAY_CORE_GATEWAY_CORE_H
