/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_QUIC_SERVER_H
#define ROCKETNET_GATEWAY_CORE_QUIC_SERVER_H

#include "packet_io.h"

#include <stdint.h>

/*
    QUIC and WebTransport for one core: from encrypted packets to a player's datagrams and back. ngtcp2,
    nghttp3 and AWS-LC do the protocols. This owns the connections, their memory, and who may have one.

    It has no socket, no thread, no clock and no lock. The core's loop is:

        packet_io_update( ... );
        for each datagram of the batch:     quic_server_receive( quic, data, bytes, from, now );
        quic_server_answer( quic, now );           // what those packets call for: handshakes, acknowledgements
        for each player with something:      quic_server_send( quic, session, payloads, count, arrived, now );
        wait = quic_server_update( quic, now );    // timers. Nanoseconds until it wants to be called again

    - A connection carries one session: a WebTransport CONNECT, which the layer above admits by its path
      and origin. Anything else on the connection is refused.
    - quic_server_seal and quic_server_send send or drop, now. Nothing is queued here, and nothing is held back for congestion: the
      game decides what to send. A connection is refused more only when it has left QUIC_MAX_UNANSWERED
      packets unanswered, which at 10 Mbit/s is over a second of silence.
    - A PACKET CARRIES ONE DATAGRAM. The game repairs an update that has lost some pieces, and two pieces in one
      packet would be lost together. So any saving belongs in how the game packs its pieces, not here.
    - Payloads given together leave together. Those within QuicConfig::max_pad bytes of each other are padded to one
      size, because a train is made of equal packets.
    - Every connection id starts with the two bytes that name this core (packet_steering.h), and a client
      whose address changes keeps its connection: ngtcp2 validates the new path.
    - Each connection has a fixed piece of memory, taken in quic_server_create. TLS alone uses the heap, during
      the handshake, and is freed when it ends. Nothing allocates per datagram.
    - A flood of handshakes is bounded three ways: from retry_handshakes at once a client must first prove
      its address, which costs us no state; at most max_handshakes are in progress; and at most
      handshakes_per_second begin. A first packet that must wait for one of the last two waits here, in turn,
      for up to QUIC_WAIT_MS. Dropped, it would cost the client a whole second: that is when it asks again. Players already connected are served first by the loop's order and lose
      only that much CPU.
*/

#define QUIC_MAX_CORES              PACKET_IO_MAX_CORES
#define QUIC_CONNECTION_ID_BYTES    8
#define QUIC_MAX_DATAGRAM_BYTES     1500                // a payload is less: quic_server_payload_limit
#define QUIC_MAX_UNANSWERED         1024                // packets: 1.3 s of the most a player is sent
#define QUIC_ERROR_BYTES            256
#define QUIC_LOG_LINES              10
#define QUIC_WAITING                1024                // first packets
#define QUIC_WAIT_MS                900

struct QuicServer;

// Which connection of this core, from its first packet to its last. 0 is none. A closed one's is never given out again.

typedef uint64_t QuicSession;

// its place among max_connections, for the layer above's own arrays

inline int quic_session_index( QuicSession session )
{
    return int( uint32_t( session ) ) - 1;
}

// The certificate, for all cores: a P-256 key and a self signed certificate for one address, good for 13
// days, which browsers accept by its SHA-256 alone. Make a new one before the old ends and give it to each core
// (quic_server_set_certificate): connections there keep theirs.

struct QuicCertificate;

QuicCertificate * quic_certificate_create( const PacketIoAddress & address, int64_t unix_seconds, char * error );

// One that browsers trust by its name, as text (PEM): the certificate, those who signed it, in that order, and its
// key. A connection that asks for this name gets it, and any other the one above

QuicCertificate * quic_certificate_load( const char * name, const char * pem, int bytes, char * error );
void quic_certificate_destroy( QuicCertificate * certificate );
void quic_certificate_sha256( const QuicCertificate * certificate, uint8_t sha256[32] );

enum class QuicClose : uint8_t
{
    Client,                                 // it closed, or its session ended
    Idle,                                   // nothing heard for idle_seconds
    Error,                                  // it broke the protocol
    Memory,                                 // its share is used up
    Ours,                                   // quic_server_close
};

// Of quic_server's functions, only quic_server_close may be called from these

struct QuicEvents
{
    void * context;

    // a client's first packet. False turns it away. crowded: ask new ones to prove their address, whatever
    // retry_handshakes says

    bool ( *begin )( void * context, QuicSession session, const PacketIoAddress & from );
    bool ( *crowded )( void * context, const PacketIoAddress & from );

    // the percent of handshakes_per_second to begin now. Fewer while players need the core, 0 while there is
    // no place for one. Who comes waits

    int ( *welcome )( void * context );

    // A CONNECT. path has its query. Not ended by a zero. Returns the HTTP status: 200 opens the session, anything
    // else is the answer and the connection closes, but 0: no answer yet, it is asked again shortly. player is the layer above's number for it: the owner of its
    // trains, at least 0

    int ( *open )( void * context, QuicSession session, const char * path, int path_bytes, const char * origin, int origin_bytes, int * player );

    // data is valid until this returns

    void ( *datagram )( void * context, QuicSession session, int player, const uint8_t * data, int bytes );

    // Once for each that began, opened or not, but those the layer above closed. The session is already gone

    void ( *close )( void * context, QuicSession session, QuicClose reason );

    // A connection ended and never had a session: how far it came, who ended it and why, and what the client is, in one
    // line of text without its address or its grant. At most QUIC_LOG_LINES a second. May be null

    void ( *log )( void * context, const char * line ) = nullptr;
};

// Where packets go. packet_io_begin, commit and abort, or a test's own. player is -1 for what belongs to none

struct QuicOutput
{
    void * context;
    bool ( *begin )( void * context, int player, PacketIoTrain * train );
    bool ( *commit )( void * context, PacketIoTrain * train, const PacketIoAddress & to, int bytes, int segment_bytes, int64_t time );
    void ( *abort )( void * context, PacketIoTrain * train );
};

struct QuicConfig
{
    int core = 0;
    int cores = 1;
    int max_connections = 1000;             // on this core
    int max_handshakes = 128;               // of them, not yet open
    int retry_handshakes = 32;
    int handshakes_per_second = 500;
    int connection_bytes = 512 * 1024;      // all taken at the start. A silent client's takes 400 KB, one that plays about 100
    int handshake_seconds = 10;             // to open a session, or be closed
    int idle_seconds = 15;
    int max_packet_bytes = 1452;            // the largest UDP payload to try. It starts at 1200
    int max_pad = 64;                       // on Graviton 1.48 cores for 1,000 players. 200 is 1.42 and 2% more bytes, 0 is 1.89
    uint8_t secret[32] = {};                // random, the same on every core. Signs address proofs
};

QuicServer * quic_server_create( const QuicConfig & config, const QuicCertificate * certificate, const QuicEvents & events, const QuicOutput & output, char * error );
void quic_server_destroy( QuicServer * quic );           // says goodbye to nobody: quic_server_drain first

bool quic_server_set_certificate( QuicServer * quic, const QuicCertificate * certificate, char * error );
bool quic_server_set_named_certificate( QuicServer * quic, const QuicCertificate * certificate, char * error );

// now is nanoseconds of a clock that never goes back. The packet is decrypted where it is

void quic_server_receive( QuicServer * quic, uint8_t * data, int bytes, const PacketIoAddress & from, int64_t now );
void quic_server_answer( QuicServer * quic, int64_t now );
int64_t quic_server_update( QuicServer * quic, int64_t now );

struct QuicPayload
{
    const uint8_t * data;
    int bytes;
};

// Returns how many were sent. time goes to the packet I/O: when the data arrived. A payload over
// quic_server_payload_limit is dropped and counted

// the player whose trains its packets use from now on, when a session that opened without one has joined
void quic_server_set_player( QuicServer * quic, QuicSession session, int player );

int quic_server_send( QuicServer * quic, QuicSession session, const QuicPayload * payloads, int count, int64_t time, int64_t now );

// The same for one train of the caller's: as many of the payloads as fit into out go there as packets back to back,
// all of segment_bytes but the last. Returns how many. 0: the first cannot be sent

struct QuicTrain
{
    PacketIoAddress to;
    int bytes;
    int segment_bytes;
};

int quic_server_seal( QuicServer * quic, QuicSession session, const QuicPayload * payloads, int count, uint8_t * out, int capacity, int64_t now, QuicTrain * train );

int quic_server_payload_limit( const QuicServer * quic, QuicSession session );      // 0: no such session. It grows as the path is measured

// Ends a session. Nothing more is sent on it. At the next update the browser is told so in WebTransport's own way, with
// the code and the reason (at most 64 bytes), and its connection ends when it lets go of it, or after a second. Safari's
// page crashes when a connection just ends while datagrams are on their way

void quic_server_close( QuicServer * quic, QuicSession session, uint32_t code = 0, const char * reason = "" );

// no new connections: they are told so. quic_server_close each session, or let them play on

void quic_server_drain( QuicServer * quic );
int quic_server_connections( const QuicServer * quic );
int quic_server_sessions( const QuicServer * quic );

// Counters: any thread, at any time. They only grow.

#define QUIC_COUNTERS( X )                                                                                  \
    X( ReceivedPackets,         "received_packets" )                                                        \
    X( ReceivedDatagrams,       "received_datagrams" )                                                      \
    X( Resets,                  "resets" ) /* told somebody that his connection has ended */ \
    X( ReceiveDropUnknown,      "receive_drop_unknown" ) /* no such connection */                \
    X( ReceiveDropInvalid,      "receive_drop_invalid" ) /* no start of a connection */          \
    X( ReceiveDropDatagram,     "receive_drop_datagram" ) /* before its session opened, or another's */ \
    X( Accepted,                "accepted" ) /* connections begun */                 \
    X( Retries,                 "retries" ) /* asked to prove an address */         \
    X( RefusedToken,            "refused_token" ) /* a proof that is late or false */     \
    X( RefusedFull,             "refused_full" ) /* every connection in use, or draining */ \
    X( Waited,                  "waited" ) /* first packets that had to wait their turn */ \
    X( RefusedRate,             "refused_rate" ) /* waited too long to begin, or no room to wait */ \
    X( RefusedAbove,            "refused_above" ) /* by the layer above */                \
    X( SessionsOpened,          "sessions_opened" )                                                         \
    X( SessionsNamed,           "sessions_named" ) /* of them, by the name and its certificate */ \
    X( SessionsRefused,         "sessions_refused" ) /* by the layer above */                \
    X( ClosedByClient,          "closed_by_client" )                                                        \
    X( ClosedIdle,              "closed_idle" )                                                             \
    X( ClosedError,             "closed_error" )                                                            \
    X( ClosedMemory,            "closed_memory" )                                                           \
    X( ClosedOurs,              "closed_ours" )                                                             \
    X( ClosedHandshake,         "closed_handshake" ) /* no session in handshake_seconds */   \
    X( SentPackets,             "sent_packets" )                                                            \
    X( SentTrains,              "sent_trains" )                                                             \
    X( SentDatagrams,           "sent_datagrams" )                                                          \
    X( SentPadding,             "sent_padding" ) /* bytes */                             \
    X( SendDropTooBig,          "send_drop_too_big" )                                                       \
    X( SendDropUnanswered,      "send_drop_unanswered" ) /* QUIC_MAX_UNANSWERED */               \
    X( SendDropTrain,           "send_drop_train" ) /* the packet I/O had none to give */   \
    X( LostDatagrams,           "lost_datagrams" ) /* on the way, as QUIC sees it */       \
    X( Migrations,              "migrations" )                      /* a client's address changed */

enum QuicCounter
{
#define QUIC_COUNTER_ENUM( name, text ) QuicCounter_##name,
    QUIC_COUNTERS( QUIC_COUNTER_ENUM )
#undef QUIC_COUNTER_ENUM
        QuicCounter_Count
};

uint64_t quic_server_counter( const QuicServer * quic, QuicCounter counter );
const char * quic_server_counter_name( QuicCounter counter );

#endif // ROCKETNET_GATEWAY_CORE_QUIC_SERVER_H
