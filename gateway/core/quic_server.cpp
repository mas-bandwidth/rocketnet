/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The model of this: proofs/tla/QuicConnections.tla

#include "quic_server.h"
#include "packet_steering.h"
#include "web_transport.h"

#include "tlsf.h"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <openssl/ec_key.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/nid.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <strings.h>
#include <sys/mman.h>

#define SECOND                      INT64_C( 1000000000 )
#define TIMER_PERIOD                ( SECOND / 250 )
#define RESET_BYTES                 41
#define RESETS_PER_TENTH            200                 // of a second: 2,000 a second at most
#define LAST_WORDS                  SECOND              // that a connection stays after its session was ended
#define ASK_AGAIN                   ( SECOND / 10 )
#define RETRY_SECONDS               10
#define MIN_PACKET_BYTES            1200
#define CONTROL_PACKETS             16                  // for one connection at a time: a handshake's flight is about four
#define IDS_PER_CONNECTION          16
#define MIN_CLIENT_ID_BYTES         8                   // RFC 9000 7.2
#define MIN_ROOM_BYTES              64                  // ngtcp2 writes nothing into much less
// An acknowledgement alone costs as much as a train. So it waits for what the player is sent next, some 20 times a second
#define ACKNOWLEDGE_PACKETS         10
#define ACKNOWLEDGE_DELAY           ( 55 * NGTCP2_MILLISECONDS )
#define SEAL_BYTES                  16                  // of every TLS 1.3 cipher
#define MAX_ASIDE                   256
#define NO_CONNECTION               ( -1 )
#define WAITING_UNPROVEN            ( QUIC_WAITING / 4 )    // while so many wait, whoever comes proves his address before he waits
#define TURNS_PER_UPDATE            32                  // of those who wait

// certificate

struct QuicCertificate
{
    EVP_PKEY * key = nullptr;
    X509 * x509 = nullptr;
    STACK_OF( X509 ) * chain = nullptr;     // of a named one: who signed it, and who signed them
    std::string name;
    uint8_t sha256[SHA256_DIGEST_LENGTH] = {};
};

void quic_certificate_destroy( QuicCertificate * certificate )
{
    if ( !certificate )
    {
        return;
    }
    EVP_PKEY_free( certificate->key );
    X509_free( certificate->x509 );
    sk_X509_pop_free( certificate->chain, X509_free );
    delete certificate;
}

static bool add_extension( X509 * x509, int nid, const char * value )
{
    X509V3_CTX context;
    X509V3_set_ctx_nodb( &context );
    X509V3_set_ctx( &context, x509, x509, nullptr, nullptr, 0 );
    X509_EXTENSION * extension = X509V3_EXT_nconf_nid( nullptr, &context, nid, value );
    const bool added = extension && X509_add_ext( x509, extension, -1 );
    X509_EXTENSION_free( extension );
    return added;
}

static bool fill_certificate( QuicCertificate * certificate, const PacketIoAddress & address, int64_t unix_seconds )
{
    char name[INET6_ADDRSTRLEN + 3] = "IP:";
    const bool ipv4 = address.ipv4.sin_family == AF_INET;
    if ( !inet_ntop( ipv4 ? AF_INET : AF_INET6, ipv4 ? (const void *) &address.ipv4.sin_addr : (const void *) &address.ipv6.sin6_addr, name + 3, sizeof( name ) - 3 ) )
    {
        return false;
    }

    EC_KEY * ec = EC_KEY_new_by_curve_name( NID_X9_62_prime256v1 );
    certificate->key = EVP_PKEY_new();
    if ( !ec || !certificate->key || !EC_KEY_generate_key( ec ) || !EVP_PKEY_assign_EC_KEY( certificate->key, ec ) )
    {
        EC_KEY_free( ec );
        return false;
    }

    uint8_t serial[16];
    RAND_bytes( serial, sizeof( serial ) );
    serial[0] = uint8_t( ( serial[0] & 0x7F ) | 1 );
    X509 * x509 = certificate->x509 = X509_new();
    BIGNUM * number = BN_bin2bn( serial, sizeof( serial ), nullptr );
    const bool numbered = x509 && number && BN_to_ASN1_INTEGER( number, X509_get_serialNumber( x509 ) );
    BN_free( number );
    if ( !numbered || !X509_set_version( x509, X509_VERSION_3 ) ||
         !ASN1_TIME_set( X509_getm_notBefore( x509 ), unix_seconds - 3600 ) ||
         !ASN1_TIME_set( X509_getm_notAfter( x509 ), unix_seconds + 13 * 24 * 3600 ) ||
         !X509_set_pubkey( x509, certificate->key ) ||
         !add_extension( x509, NID_key_usage, "critical,digitalSignature" ) ||
         !add_extension( x509, NID_ext_key_usage, "serverAuth" ) ||
         !add_extension( x509, NID_subject_alt_name, name ) ||
         !X509_sign( x509, certificate->key, EVP_sha256() ) )
    {
        return false;
    }

    uint8_t * der = nullptr;
    const int bytes = i2d_X509( x509, &der );
    if ( bytes <= 0 )
    {
        return false;
    }
    SHA256( der, size_t( bytes ), certificate->sha256 );
    OPENSSL_free( der );
    return true;
}

QuicCertificate * quic_certificate_create( const PacketIoAddress & address, int64_t unix_seconds, char * error )
{
    QuicCertificate * certificate = new QuicCertificate();
    if ( fill_certificate( certificate, address, unix_seconds ) )
    {
        return certificate;
    }
    snprintf( error, QUIC_ERROR_BYTES, "quic: the certificate could not be made" );
    quic_certificate_destroy( certificate );
    return nullptr;
}

QuicCertificate * quic_certificate_load( const char * name, const char * pem, int bytes, char * error )
{
    QuicCertificate * certificate = new QuicCertificate();
    certificate->name = name;
    certificate->chain = sk_X509_new_null();
    BIO * text = BIO_new_mem_buf( pem, bytes );
    while ( X509 * x509 = text ? PEM_read_bio_X509( text, nullptr, nullptr, nullptr ) : nullptr )
    {
        if ( !certificate->x509 )
        {
            certificate->x509 = x509;
        }
        else
        {
            sk_X509_push( certificate->chain, x509 );
        }
    }
    BIO_free( text );
    text = BIO_new_mem_buf( pem, bytes );
    certificate->key = text ? PEM_read_bio_PrivateKey( text, nullptr, nullptr, nullptr ) : nullptr;
    BIO_free( text );
    ERR_clear_error();

    const char * wrong = !certificate->x509 ? "there is no certificate" : !certificate->key                                                         ? "there is no key"
                                                                      : X509_check_private_key( certificate->x509, certificate->key ) != 1          ? "the key is another certificate's"
                                                                      : X509_check_host( certificate->x509, name, strlen( name ), 0, nullptr ) != 1 ? "the certificate is for another name"
                                                                                                                                                    : nullptr;
    ERR_clear_error();
    if ( !wrong )
    {
        return certificate;
    }
    snprintf( error, QUIC_ERROR_BYTES, "quic: %s", wrong );
    quic_certificate_destroy( certificate );
    return nullptr;
}

void quic_certificate_sha256( const QuicCertificate * certificate, uint8_t sha256[32] )
{
    memcpy( sha256, certificate->sha256, SHA256_DIGEST_LENGTH );
}

// connections

struct Connection
{
    QuicServer * quic;
    ngtcp2_conn * conn = nullptr;
    SSL * ssl = nullptr;
    ngtcp2_crypto_conn_ref ref;
    WebTransport session;
    tlsf_t heap;
    ngtcp2_mem memory;
    nghttp3_mem httpMemory;
    PacketIoAddress address;                // the last one it was heard from and validated at
    int64_t deadline;                       // to open a session
    int64_t begunAt = 0;
    int error = 0;                          // ngtcp2's or nghttp3's, that ended it
    int64_t now = 0;                        // of the call in progress
    uint64_t clientId = 0;                  // the id it made up
    int64_t unanswered = 0;
    int active = 0;                         // its place in the list of those in use
    int player = -1;
    int answer = NO_CONNECTION;             // its place in the list of those to answer
    int failed = 0;                         // an error to close with
    int64_t askAgain = 0;                   // when to, about a session that has to wait
    bool handshake = true, opened = false, full = false;
    bool named = false;                     // it asked for our name, and not for the bare address
    int64_t leaves = 0;                     // when a connection ends whose session we have ended
    uint32_t lastCode = 0;
    char lastWhy[WEB_TRANSPORT_MAX_WHY + 1] = {};
    bool begun = false, forgotten = false, counted = false;  // the layer above knows it, and no longer does
};

struct IdEntry
{
    uint64_t id;
    int connection;                         // NO_CONNECTION: free
};

struct Writer                               // the train being filled
{
    PacketIoTrain train;
    PacketIoAddress to;
    int player, bytes, segment;
    int64_t time;
    bool open;
};

struct Aside                                // a packet with nothing for a train of the player's
{
    PacketIoAddress to;
    int bytes;
    uint8_t packet[QUIC_MAX_DATAGRAM_BYTES];
};

// a first packet whose turn has not come

struct Waiting
{
    int64_t since;
    PacketIoAddress from;
    int bytes;
    uint8_t packet[QUIC_MAX_DATAGRAM_BYTES];
};

struct QuicServer
{
    QuicConfig config;
    QuicEvents events;
    QuicOutput output;
    SSL_CTX * tls = nullptr;
    SSL_CTX * namedTls = nullptr;           // for who asks for this name
    std::string name;
    PacketIoAddress local = {};
    uint8_t * memory = nullptr;             // connection_bytes for each
    Connection * connections = nullptr;
    uint32_t * generations = nullptr;
    int * freeList = nullptr;
    int * activeList = nullptr;
    int * answerList = nullptr;
    int numFree = 0, numActive = 0, numHandshakes = 0, numSessions = 0, numAnswer = 0, numClosing = 0, numUntold = 0;
    IdEntry * ids = nullptr;
    uint32_t idMask = 0;
    uint64_t idKey[2];
    int64_t nextTimers = 0;
    int64_t handshakeCredit = 0, handshakePrice = 0, handshakeTime = 0;     // may_begin
    int64_t logTime = 0;
    int logged = 0, unlogged = 0;
    int64_t resetTime = 0;
    int resets = 0;                         // in this tenth of a second
    Waiting * waiting = nullptr;            // a ring of QUIC_WAITING
    int firstWaiting = 0, numWaiting = 0;
    bool fromWaiting = false;               // the packet being received waited, and its turn has come
    bool draining = false;
    Writer writer = {};
    int numAside = 0;
    Aside aside[MAX_ASIDE];
    std::atomic<uint64_t> counters[QuicCounter_Count] = {};
};

static void count( QuicServer * quic, QuicCounter counter, uint64_t by = 1 )
{
    std::atomic<uint64_t> & value = quic->counters[counter];
    value.store( value.load( std::memory_order_relaxed ) + by, std::memory_order_relaxed );
}

uint64_t quic_server_counter( const QuicServer * quic, QuicCounter counter )
{
    return quic->counters[counter].load( std::memory_order_relaxed );
}

const char * quic_server_counter_name( QuicCounter counter )
{
    static const char * const names[] = {
#define QUIC_COUNTER_TEXT( name, text ) text,
        QUIC_COUNTERS( QUIC_COUNTER_TEXT )
#undef QUIC_COUNTER_TEXT
    };
    return counter < QuicCounter_Count ? names[counter] : "";
}

// Connection ids to connections: open addressing, at most half full. A client chooses its first id, so the
// place an id goes to depends on a key it does not know

static uint64_t id_of( const uint8_t * bytes )
{
    uint64_t id;
    memcpy( &id, bytes, sizeof( id ) );
    return id;
}

static uint32_t id_place( const QuicServer * quic, uint64_t id )
{
    uint64_t x = ( id ^ quic->idKey[0] ) * ( quic->idKey[1] | 1 );
    x = ( x ^ ( x >> 32 ) ) * ( quic->idKey[0] | 1 );
    return uint32_t( x >> 32 ) & quic->idMask;
}

static int id_find( const QuicServer * quic, uint64_t id )
{
    for ( uint32_t i = id_place( quic, id ); quic->ids[i].connection != NO_CONNECTION; i = ( i + 1 ) & quic->idMask )
    {
        if ( quic->ids[i].id == id )
        {
            return quic->ids[i].connection;
        }
    }
    return NO_CONNECTION;
}

static bool id_add( QuicServer * quic, uint64_t id, int connection )
{
    uint32_t i = id_place( quic, id );
    for ( ; quic->ids[i].connection != NO_CONNECTION; i = ( i + 1 ) & quic->idMask )
    {
        if ( quic->ids[i].id == id )
        {
            return false;
        }
    }
    quic->ids[i] = { id, connection };
    return true;
}

static void id_remove( QuicServer * quic, uint64_t id, int connection )
{
    uint32_t i = id_place( quic, id );
    while ( quic->ids[i].connection != NO_CONNECTION && quic->ids[i].id != id )
    {
        i = ( i + 1 ) & quic->idMask;
    }
    if ( quic->ids[i].connection != connection )
    {
        return;
    }
    // close the gap, so that a search never stops short
    for ( uint32_t j = ( i + 1 ) & quic->idMask; quic->ids[j].connection != NO_CONNECTION; j = ( j + 1 ) & quic->idMask )
    {
        const uint32_t home = id_place( quic, quic->ids[j].id );
        if ( ( ( j - home ) & quic->idMask ) >= ( ( j - i ) & quic->idMask ) )
        {
            quic->ids[i] = quic->ids[j];
            i = j;
        }
    }
    quic->ids[i].connection = NO_CONNECTION;
}

static void new_id( const QuicServer * quic, ngtcp2_cid * id )
{
    uint8_t random[2];
    RAND_bytes( random, sizeof( random ) );
    id->datalen = QUIC_CONNECTION_ID_BYTES;
    RAND_bytes( id->data, QUIC_CONNECTION_ID_BYTES );
    packet_steer_connection_id( id->data, quic->config.core, quic->config.cores, uint16_t( random[0] | random[1] << 8 ) );
}

// trains

static void writer_flush( QuicServer * quic )
{
    Writer & w = quic->writer;
    if ( !w.open )
    {
        return;
    }
    w.open = false;
    if ( !w.bytes )
    {
        quic->output.abort( quic->output.context, &w.train );
    }
    else if ( quic->output.commit( quic->output.context, &w.train, w.to, w.bytes, w.segment, w.time ) )
    {
        count( quic, QuicCounter_SentTrains );
    }
}

// Room for one packet of up to bytes. Null when the packet I/O has no train to give

static uint8_t * writer_room( QuicServer * quic, int player, int64_t time, int bytes )
{
    Writer & w = quic->writer;
    if ( w.open && ( w.player != player || w.time != time || w.bytes + bytes > w.train.capacity || w.bytes >= w.segment * PACKET_IO_MAX_TRAIN_PACKETS ) && w.bytes )
    {
        writer_flush( quic );
    }
    if ( w.open && w.player != player )
    {
        writer_flush( quic );
    }
    if ( !w.open )
    {
        if ( !quic->output.begin( quic->output.context, player, &w.train ) )
        {
            return nullptr;
        }
        w.open = true;
        w.bytes = w.segment = 0;
        w.player = player;
    }
    w.time = time;
    return w.train.data + w.bytes;
}

static PacketIoAddress address_from( const ngtcp2_addr & remote )
{
    PacketIoAddress to = {};
    memcpy( &to, remote.addr, remote.addrlen < sizeof( to ) ? remote.addrlen : sizeof( to ) );
    return to;
}

// What does not fit here is as good as lost on the way, which QUIC expects

static void keep_aside( QuicServer * quic, const Aside & extra )
{
    if ( quic->numAside == MAX_ASIDE )
    {
        count( quic, QuicCounter_SendDropTrain );
    }
    else
    {
        quic->aside[quic->numAside++] = extra;
    }
}

static bool writer_add( QuicServer * quic, int bytes, const ngtcp2_addr & remote )
{
    const PacketIoAddress to = address_from( remote );
    Writer & w = quic->writer;
    count( quic, QuicCounter_SentPackets );
    if ( w.bytes && ( bytes > w.segment || !packet_io_same_address( w.to, to ) ) )
    {
        // it cannot join these: they leave, and it begins the next
        uint8_t packet[QUIC_MAX_DATAGRAM_BYTES];
        memcpy( packet, w.train.data + w.bytes, size_t( bytes ) );
        const int player = w.player;
        const int64_t time = w.time;
        writer_flush( quic );
        uint8_t * room = writer_room( quic, player, time, bytes );
        if ( !room )
        {
            count( quic, QuicCounter_SendDropTrain );
            return false;
        }
        memcpy( room, packet, size_t( bytes ) );
    }
    if ( !w.bytes )
    {
        w.to = to;
        w.segment = bytes;
    }
    w.bytes += bytes;
    // One of more than 1200 is a probe of the path. It leaves alone: where our own link is the narrow one the kernel
    // refuses the whole train, and what stood behind the probe would be lost with it
    if ( bytes < w.segment || bytes > MIN_PACKET_BYTES )
    {
        writer_flush( quic );
    }
    return true;
}

// memory: a connection's own piece, and nobody else's

static void * heap_allocate( size_t bytes, void * user )
{
    Connection * c = static_cast<Connection *>( user );
    void * p = tlsf_malloc( c->heap, bytes );
    c->full |= !p;
    return p;
}

static void heap_free( void * p, void * user )
{
    if ( p )
    {
        tlsf_free( static_cast<Connection *>( user )->heap, p );
    }
}

static void * heap_zeroed( size_t number, size_t bytes, void * user )
{
    size_t total;
    if ( __builtin_mul_overflow( number, bytes, &total ) )
    {
        return nullptr;
    }
    void * p = heap_allocate( total, user );
    return p ? memset( p, 0, total ) : nullptr;
}

static void * heap_resize( void * p, size_t bytes, void * user )
{
    Connection * c = static_cast<Connection *>( user );
    void * q = tlsf_realloc( c->heap, p, bytes );
    c->full |= !q && bytes;
    return q;
}

// what ngtcp2 calls

static Connection * connection_of( void * user )
{
    return static_cast<Connection *>( user );
}

static int index_of( const Connection * c )
{
    return int( c - c->quic->connections );
}

static ngtcp2_conn * conn_of( ngtcp2_crypto_conn_ref * ref )
{
    return connection_of( ref->user_data )->conn;
}

static int http_result( Connection * c, int error )
{
    if ( !error )
    {
        return 0;
    }
    ngtcp2_conn_set_tls_error( c->conn, error );
    return NGTCP2_ERR_CALLBACK_FAILURE;
}

static int on_crypto( ngtcp2_conn * conn, ngtcp2_encryption_level level, uint64_t offset, const uint8_t * data, size_t bytes, void * user )
{
    // The handshake is over and TLS is gone: a client has nothing more to say to it
    if ( !connection_of( user )->ssl )
    {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return ngtcp2_crypto_recv_crypto_data_cb( conn, level, offset, data, bytes, user );
}

// The first moment this side may send streams, a round trip before the handshake is over. A browser asks for its
// session only when it has read the settings that start here

static int on_send_key( ngtcp2_conn * conn, ngtcp2_encryption_level level, void * user )
{
    if ( level != NGTCP2_ENCRYPTION_LEVEL_1RTT )
    {
        return 0;
    }
    Connection * c = connection_of( user );
    return http_result( c, web_transport_start( &c->session, conn, &c->httpMemory ) );
}

static int on_new_id( ngtcp2_conn *, ngtcp2_cid * id, ngtcp2_stateless_reset_token * token, size_t, void * user )
{
    Connection * c = connection_of( user );
    do
    {
        new_id( c->quic, id );
    } while ( !id_add( c->quic, id_of( id->data ), index_of( c ) ) );
    return ngtcp2_crypto_generate_stateless_reset_token( token->data, c->quic->config.secret, sizeof( c->quic->config.secret ), id ) ? NGTCP2_ERR_CALLBACK_FAILURE : 0;
}

static int on_remove_id( ngtcp2_conn *, const ngtcp2_cid * id, void * user )
{
    Connection * c = connection_of( user );
    id_remove( c->quic, id_of( id->data ), index_of( c ) );
    return 0;
}

// Streams carry a page's request, some hundred bytes, and nothing of the game's. Until he plays, a client has what he was
// given at the start and no more: neither bytes nor streams

static int on_stream_data( ngtcp2_conn * conn, uint32_t flags, int64_t stream, uint64_t, const uint8_t * data, size_t bytes, void * user, void * )
{
    Connection * c = connection_of( user );
    return http_result( c, web_transport_read( &c->session, conn, stream, data, bytes, flags & NGTCP2_STREAM_DATA_FLAG_FIN, c->player >= 0, uint64_t( c->now ) ) );
}

static int on_stream_acknowledged( ngtcp2_conn *, int64_t stream, uint64_t, uint64_t bytes, void * user, void * )
{
    Connection * c = connection_of( user );
    return http_result( c, web_transport_acknowledged( &c->session, stream, bytes ) );
}

static int on_stream_closed( ngtcp2_conn * conn, uint32_t flags, int64_t stream, uint64_t error, void * user, void * )
{
    Connection * c = connection_of( user );
    if ( c->player >= 0 && !ngtcp2_conn_is_local_stream( conn, stream ) )
    {
        ngtcp2_is_bidi_stream( stream ) ? ngtcp2_conn_extend_max_streams_bidi( conn, 1 ) : ngtcp2_conn_extend_max_streams_uni( conn, 1 );
    }
    return http_result( c, web_transport_stream_closed( &c->session, stream, flags & NGTCP2_STREAM_CLOSE_FLAG_APP_ERROR_CODE_SET ? error : NGHTTP3_H3_NO_ERROR ) );
}

static int on_stream_reset( ngtcp2_conn *, int64_t stream, uint64_t, uint64_t, void * user, void * )
{
    Connection * c = connection_of( user );
    return http_result( c, web_transport_stream_stopped( &c->session, stream ) );
}

static int on_stream_stopped( ngtcp2_conn *, int64_t stream, uint64_t, void * user, void * )
{
    Connection * c = connection_of( user );
    return http_result( c, web_transport_stream_stopped( &c->session, stream ) );
}

static int on_stream_room( ngtcp2_conn *, int64_t stream, uint64_t, void * user, void * )
{
    Connection * c = connection_of( user );
    return http_result( c, web_transport_unblock( &c->session, stream ) );
}

static QuicSession session_handle( const QuicServer * quic, int index )
{
    return uint64_t( quic->generations[index] ) << 32 | uint32_t( index + 1 );
}

static int on_datagram( ngtcp2_conn *, uint32_t, const uint8_t * data, size_t bytes, void * user )
{
    Connection * c = connection_of( user );
    QuicServer * quic = c->quic;
    const int prefix = c->opened ? web_transport_datagram_prefix( &c->session, data, bytes ) : -1;
    if ( prefix < 0 )
    {
        count( quic, QuicCounter_ReceiveDropDatagram );
        return 0;
    }
    count( quic, QuicCounter_ReceivedDatagrams );
    quic->events.datagram( quic->events.context, session_handle( quic, index_of( c ) ), c->player, data + prefix, int( bytes ) - prefix );
    return 0;
}

static void answered( Connection * c )
{
    if ( c->unanswered > 0 )
    {
        c->unanswered--;
    }
}

static int on_datagram_acknowledged( ngtcp2_conn *, uint64_t, void * user )
{
    answered( connection_of( user ) );
    return 0;
}

static int on_datagram_lost( ngtcp2_conn *, uint64_t, void * user )
{
    Connection * c = connection_of( user );
    answered( c );
    count( c->quic, QuicCounter_LostDatagrams );
    return 0;
}

static int on_path( ngtcp2_conn *, uint32_t, const ngtcp2_path * path, const ngtcp2_path *, ngtcp2_path_validation_result result, void * user )
{
    Connection * c = connection_of( user );
    const PacketIoAddress to = address_from( path->remote );
    if ( result == NGTCP2_PATH_VALIDATION_RESULT_SUCCESS && !packet_io_same_address( to, c->address ) )
    {
        c->address = to;
        count( c->quic, QuicCounter_Migrations );
    }
    return 0;
}

static void on_random( uint8_t * bytes, size_t number, const ngtcp2_rand_ctx * )
{
    RAND_bytes( bytes, number );
}

// a connection's life

static ngtcp2_path path_of( const QuicServer * quic, const PacketIoAddress & remote )
{
    const ngtcp2_socklen bytes = remote.ipv4.sin_family == AF_INET ? sizeof( remote.ipv4 ) : sizeof( remote.ipv6 );
    return { { (ngtcp2_sockaddr *) &quic->local, bytes }, { (ngtcp2_sockaddr *) &remote, bytes }, nullptr };
}

static void free_connection( QuicServer * quic, Connection * c )
{
    const int index = index_of( c );
    if ( c->conn )
    {
        // ngtcp2 keeps eight, and those retired in the last round trips
        ngtcp2_cid issued[4 * IDS_PER_CONNECTION];
        const size_t number = ngtcp2_conn_get_scid2( c->conn, nullptr );
        if ( number > 4 * IDS_PER_CONNECTION )
        {
            abort();
        }
        ngtcp2_conn_get_scid2( c->conn, issued );
        for ( size_t i = 0; i < number; i++ )
        {
            id_remove( quic, id_of( issued[i].data ), index );
        }
    }
    id_remove( quic, c->clientId, index );
    web_transport_stop( &c->session );
    if ( c->conn )
    {
        ngtcp2_conn_del( c->conn );
    }
    if ( c->ssl )
    {
        SSL_free( c->ssl );
    }
    if ( c->handshake )
    {
        quic->numHandshakes--;
    }
    quic->numSessions -= c->counted;
    quic->numClosing -= c->forgotten;
    if ( c->answer != NO_CONNECTION )
    {
        const int moved = quic->answerList[--quic->numAnswer];
        quic->answerList[c->answer] = moved;
        quic->connections[moved].answer = c->answer;
        c->answer = NO_CONNECTION;
    }

    const int last = quic->activeList[--quic->numActive];
    quic->activeList[c->active] = last;
    quic->connections[last].active = c->active;
    quic->generations[index]++;
    quic->freeList[quic->numFree++] = index;
    c->conn = nullptr;
    c->ssl = nullptr;
    c->handshake = false;
}

static bool is_http_error( int error )
{
    const int hundred = -error / 100;
    return hundred != 2 && hundred != 5;
}

// Why somebody could not come in. A browser tells its page nothing, and there is no other trace of it

static bool may_log( QuicServer * quic, int64_t now )
{
    if ( now - quic->logTime >= SECOND )
    {
        quic->logTime = now;
        quic->logged = 0;
    }
    if ( quic->logged == QUIC_LOG_LINES )
    {
        quic->unlogged++;
        return false;
    }
    quic->logged++;
    return true;
}

static void log_farewell( QuicServer * quic, const Connection * c )
{
    const WebTransportFarewell & f = c->session.farewell;
    if ( !quic->events.log || !c->counted || !c->begun || !f.said || !may_log( quic, c->now ) )
    {
        return;
    }
    char line[160];
    snprintf( line, sizeof( line ), "the page left: after %lld ms, by the %s, code %u, \"%s\"", (long long) ( ( c->now - c->begunAt ) / 1000000 ), c->named ? "name" : "address", f.code, f.why );
    quic->events.log( quic->events.context, line );
}

static void log_failure( QuicServer * quic, const Connection * c, QuicClose reason )
{
    if ( !quic->events.log || c->counted || !c->begun || !c->conn || c->error == NGTCP2_ERR_RETRY || !may_log( quic, c->now ) )
    {
        return;
    }

    const WebTransport & s = c->session;
    const char * stage = !ngtcp2_conn_get_handshake_completed( c->conn ) ? "in the TLS handshake" : !s.settled ? "before the browser's HTTP/3 settings"
                                                                                                : s.stream < 0 ? "before its CONNECT"
                                                                                                : s.status     ? "after the answer to its CONNECT"
                                                                                                               : "at its CONNECT";
    static const char * const who[] = { "the client closed it", "it fell silent", "an error", "its memory was full", "we closed it" };
    char line[1024];
    int at = snprintf( line, sizeof( line ), "never opened: %s, after %lld ms, by the %s, %s", stage, (long long) ( ( c->now - c->begunAt ) / 1000000 ), c->named ? "name" : "address", who[int( reason )] );
    const auto add = [&]( const char * format, auto... values )
    {
        if ( at < int( sizeof( line ) ) )
        {
            at += snprintf( line + at, sizeof( line ) - size_t( at ), format, values... );
        }
    };
    if ( c->error )
    {
        add( " | error %d %s", c->error, is_http_error( c->error ) ? nghttp3_strerror( c->error ) : ngtcp2_strerror( c->error ) );
    }
    if ( const int http = ngtcp2_conn_get_tls_error( c->conn ) )
    {
        add( " | from HTTP/3 or TLS %d %s", http, nghttp3_strerror( http ) );
    }
    if ( const int alert = ngtcp2_conn_get_tls_alert2( c->conn ) )
    {
        add( " | our TLS alert %d", alert );
    }
    if ( c->ssl )
    {
        add( " | TLS at \"%s\"", SSL_state_string_long( c->ssl ) );
    }
    if ( const ngtcp2_ccerr * closed = ngtcp2_conn_get_ccerr2( c->conn ); closed && reason == QuicClose::Client )
    {
        char words[96];
        size_t count = 0;
        for ( ; count < closed->reasonlen && count + 1 < sizeof( words ); count++ )
        {
            words[count] = closed->reason[count] >= 32 && closed->reason[count] < 127 ? char( closed->reason[count] ) : '?';
        }
        words[count] = 0;
        add( " | it says %s 0x%llx in frame 0x%llx \"%s\"", closed->type == NGTCP2_CCERR_TYPE_APPLICATION ? "HTTP/3" : "QUIC", (unsigned long long) closed->error_code, (unsigned long long) closed->frame_type, words );
    }
    if ( s.stream >= 0 )
    {
        add( " | CONNECT %d protocol \"%s\" path %d bytes, origin \"%.*s\", answered %d", s.connect, s.asked, s.pathBytes, s.originBytes, s.origin, s.status );
    }
    if ( const ngtcp2_transport_params * p = ngtcp2_conn_get_remote_transport_params2( c->conn ) )
    {
        add( " | its QUIC: idle %llu ms, udp %llu, datagram %llu, ack delay %llu ms, ids %llu, data %llu, streams %llu %llu, own id %d bytes", (unsigned long long) ( p->max_idle_timeout / 1000000 ),
             (unsigned long long) p->max_udp_payload_size, (unsigned long long) p->max_datagram_frame_size, (unsigned long long) ( p->max_ack_delay / 1000000 ), (unsigned long long) p->active_connection_id_limit,
             (unsigned long long) p->initial_max_data, (unsigned long long) p->initial_max_streams_bidi, (unsigned long long) p->initial_max_streams_uni, int( ngtcp2_conn_get_dcid2( c->conn )->datalen ) );
    }
    if ( quic->unlogged )
    {
        add( " | and %d more before it", quic->unlogged );
    }
    quic->unlogged = 0;
    for ( char * p = line; *p; p++ )
    {
        if ( *p < 32 || *p > 126 )
        {
            *p = '?';
        }
    }
    quic->events.log( quic->events.context, line );
}

static void end( QuicServer * quic, Connection * c, QuicClose reason )
{
    log_failure( quic, c, reason );
    log_farewell( quic, c );
    static const QuicCounter counters[] = { QuicCounter_ClosedByClient, QuicCounter_ClosedIdle, QuicCounter_ClosedError, QuicCounter_ClosedMemory, QuicCounter_ClosedOurs };
    count( quic, counters[int( reason )] );
    const bool tell = c->begun && !c->forgotten;
    const QuicSession session = session_handle( quic, index_of( c ) );
    free_connection( quic, c );
    if ( tell )
    {
        quic->events.close( quic->events.context, session, reason );
    }
}

// tell the client, once, and forget the connection. What it still sends is dropped as unknown

static void say_goodbye( QuicServer * quic, Connection * c, const ngtcp2_ccerr & error, int64_t now )
{
    uint8_t * packet = writer_room( quic, c->player, now, MIN_PACKET_BYTES );
    if ( !packet )
    {
        return;
    }
    ngtcp2_path_storage path;
    ngtcp2_path_storage_zero( &path );
    ngtcp2_pkt_info info;
    const ngtcp2_ssize bytes = ngtcp2_conn_write_connection_close( c->conn, &path.path, &info, packet, MIN_PACKET_BYTES, &error, uint64_t( now ) );
    if ( bytes > 0 )
    {
        writer_add( quic, int( bytes ), path.path.remote );
    }
    writer_flush( quic );
}

// ngtcp2 numbers its errors from 200 and 500, nghttp3 its own from 100, 400, 600 and 900

static void fail( QuicServer * quic, Connection * c, int error, int64_t now )
{
    c->error = error;
    if ( c->full )
    {
        end( quic, c, QuicClose::Memory );
        return;
    }
    switch ( error )
    {
        case NGTCP2_ERR_DRAINING:   end( quic, c, QuicClose::Client ); return;
        case NGTCP2_ERR_IDLE_CLOSE: end( quic, c, QuicClose::Idle ); return;
        case NGTCP2_ERR_RETRY:
        case NGTCP2_ERR_DROP_CONN:  end( quic, c, QuicClose::Error ); return;
        default:                    break;
    }
    ngtcp2_ccerr reason;
    ngtcp2_ccerr_default( &reason );
    const int http = ngtcp2_conn_get_tls_error( c->conn );
    if ( error == NGTCP2_ERR_CRYPTO )
    {
        ngtcp2_ccerr_set_tls_alert( &reason, ngtcp2_conn_get_tls_alert( c->conn ), nullptr, 0 );
    }
    else if ( is_http_error( error ) )
    {
        ngtcp2_ccerr_set_application_error( &reason, web_transport_error( error ), nullptr, 0 );
    }
    else if ( error == NGTCP2_ERR_CALLBACK_FAILURE && http )
    {
        ngtcp2_ccerr_set_application_error( &reason, web_transport_error( http ), nullptr, 0 );
    }
    else
    {
        ngtcp2_ccerr_set_liberr( &reason, error, nullptr, 0 );
    }
    say_goodbye( quic, c, reason, now );
    end( quic, c, QuicClose::Error );
}

static void finish( QuicServer * quic, Connection * c, QuicClose reason, int64_t now )
{
    ngtcp2_ccerr error;
    ngtcp2_ccerr_set_application_error( &error, NGHTTP3_H3_NO_ERROR, nullptr, 0 );
    say_goodbye( quic, c, error, now );
    end( quic, c, reason );
}

// Everything a connection has to say but datagrams. False: it is gone

static bool write_control( QuicServer * quic, Connection * c, int64_t now )
{
    const int largest = quic->config.max_packet_bytes;
    for ( int i = 0; i < CONTROL_PACKETS; i++ )
    {
        uint8_t * packet = writer_room( quic, c->player, now, largest );
        if ( !packet )
        {
            count( quic, QuicCounter_SendDropTrain );
            break;
        }
        ngtcp2_path_storage path;
        ngtcp2_path_storage_zero( &path );
        ngtcp2_pkt_info info;
        const ngtcp2_ssize bytes = web_transport_write( &c->session, c->conn, &path.path, &info, packet, size_t( largest ), uint64_t( now ) );
        if ( bytes < 0 )
        {
            fail( quic, c, int( bytes ), now );
            return false;
        }
        if ( bytes == 0 )
        {
            break;
        }
        writer_add( quic, int( bytes ), path.path.remote );
    }
    writer_flush( quic );
    return true;
}

// the session's own steps, outside of any callback. False: the connection is gone

static bool advance( QuicServer * quic, Connection * c, int64_t now )
{
    if ( c->forgotten )
    {
        return false;
    }
    if ( c->handshake && ngtcp2_conn_get_handshake_completed( c->conn ) )
    {
        c->handshake = false;
        quic->numHandshakes--;
        SSL_free( c->ssl );
        c->ssl = nullptr;
        ngtcp2_conn_set_tls_native_handle( c->conn, nullptr );
    }
    WebTransport & s = c->session;
    if ( s.state == WebTransportState::Asked && now >= c->askAgain )
    {
        int status = 404;
        if ( c->forgotten )
        {
            status = 503;
        }
        else if ( s.tooLong )
        {
            status = 400;
        }
        else if ( s.connect && s.protocol && s.scheme )
        {
            status = quic->events.open( quic->events.context, session_handle( quic, index_of( c ) ), s.path, s.pathBytes, s.origin, s.originBytes, &c->player );
        }
        if ( status == 0 )
        {
            c->askAgain = now + ASK_AGAIN;
            return true;
        }
        if ( status == 200 )
        {
            // the layer above may have closed it in the same breath
            c->opened = !c->forgotten;
            c->counted = true;
            quic->numSessions++;
            count( quic, QuicCounter_SessionsOpened );
            if ( c->named )
            {
                count( quic, QuicCounter_SessionsNamed );
            }
        }
        else
        {
            c->player = -1;
            count( quic, QuicCounter_SessionsRefused );
        }
        if ( int error = web_transport_answer( &s, status ) )
        {
            fail( quic, c, error, now );
            return false;
        }
    }
    if ( s.state == WebTransportState::Ended )
    {
        finish( quic, c, QuicClose::Client, now );
        return false;
    }
    return true;
}

// packets for a client that has no connection. Nothing is kept of them

static void reply( QuicServer * quic, const PacketIoAddress & to, ngtcp2_ssize bytes )
{
    if ( bytes <= 0 )
    {
        writer_flush( quic );
        return;
    }
    writer_add( quic, int( bytes ), path_of( quic, to ).remote );
    writer_flush( quic );
}

static void refuse( QuicServer * quic, const ngtcp2_pkt_hd & header, const PacketIoAddress & from, int64_t now, uint64_t error )
{
    if ( uint8_t * packet = writer_room( quic, -1, now, MIN_PACKET_BYTES ) )
    {
        reply( quic, from, ngtcp2_crypto_write_connection_close( packet, MIN_PACKET_BYTES, header.version, &header.scid, &header.dcid, error, nullptr, 0 ) );
    }
}

// Somebody still talks to a connection that has ended: the one packet that told him was lost. Without another word he
// would believe in it for fifteen seconds. This proves, by a token that only we can make from his connection's id, that
// it is over. Smaller than what it answers, so that two who know nothing of each other cannot keep at it

static void reset( QuicServer * quic, const ngtcp2_version_cid & ids, int answers, const PacketIoAddress & from, int64_t now )
{
    if ( now - quic->resetTime >= SECOND / 10 )
    {
        quic->resetTime = now;
        quic->resets = 0;
    }
    const int size = std::min( answers - 1, RESET_BYTES );
    if ( ids.dcidlen > NGTCP2_MAX_CIDLEN )
    {
        return;                             // no id of ours, and ngtcp2_cid_init ends the program for it
    }
    if ( size < NGTCP2_MIN_STATELESS_RESET_RANDLEN + NGTCP2_STATELESS_RESET_TOKENLEN || quic->resets == RESETS_PER_TENTH )
    {
        return;
    }
    ngtcp2_cid id;
    ngtcp2_cid_init( &id, ids.dcid, ids.dcidlen );
    ngtcp2_stateless_reset_token token;
    uint8_t random[RESET_BYTES];
    RAND_bytes( random, sizeof( random ) );
    if ( ngtcp2_crypto_generate_stateless_reset_token( token.data, quic->config.secret, sizeof( quic->config.secret ), &id ) != 0 )
    {
        return;
    }
    uint8_t * packet = writer_room( quic, -1, now, size );
    if ( !packet )
    {
        return;
    }
    quic->resets++;
    count( quic, QuicCounter_Resets );
    reply( quic, from, ngtcp2_pkt_write_stateless_reset2( packet, size_t( size ), &token, random, size_t( size - NGTCP2_STATELESS_RESET_TOKENLEN ) ) );
}

static void send_retry( QuicServer * quic, const ngtcp2_pkt_hd & header, const PacketIoAddress & from, int64_t now )
{
    ngtcp2_cid id;
    new_id( quic, &id );
    uint8_t token[NGTCP2_CRYPTO_MAX_RETRY_TOKENLEN2];
    const ngtcp2_path path = path_of( quic, from );
    const ngtcp2_ssize bytes = ngtcp2_crypto_generate_retry_token2( token, quic->config.secret, sizeof( quic->config.secret ), header.version,
                                                                    path.remote.addr, path.remote.addrlen, &id, &header.dcid, uint64_t( now ) );
    uint8_t * packet = bytes > 0 ? writer_room( quic, -1, now, MIN_PACKET_BYTES ) : nullptr;
    if ( !packet )
    {
        return;
    }
    count( quic, QuicCounter_Retries );
    reply( quic, from, ngtcp2_crypto_write_retry( packet, MIN_PACKET_BYTES, header.version, &header.scid, &id, &header.dcid, token, size_t( bytes ) ) );
}

static int select_protocol( SSL *, const uint8_t ** out, uint8_t * outBytes, const uint8_t * in, unsigned bytes, void * )
{
    for ( unsigned i = 0; i < bytes; i += 1u + in[i] )
    {
        if ( in[i] == 2 && i + 2 < bytes && in[i + 1] == 'h' && in[i + 2] == '3' )
        {
            *out = in + i + 1;
            *outBytes = 2;
            return SSL_TLSEXT_ERR_OK;
        }
    }
    return SSL_TLSEXT_ERR_ALERT_FATAL;
}

// Whether one may begin now. A bucket a tenth of a second deep, in nanoseconds

static bool may_begin( QuicServer * quic, int64_t now )
{
    const int welcome = quic->events.welcome( quic->events.context );
    if ( welcome <= 0 || quic->numHandshakes >= quic->config.max_handshakes )
    {
        return false;
    }
    const int64_t price = quic->handshakePrice = SECOND * 100 / ( int64_t( quic->config.handshakes_per_second ) * welcome );
    const int64_t depth = SECOND / 10 > price ? SECOND / 10 : price;
    const int64_t credit = quic->handshakeCredit + ( now - quic->handshakeTime );
    quic->handshakeCredit = credit < depth ? credit : depth;
    quic->handshakeTime = now;
    return quic->handshakeCredit >= price;
}

static void wait_for_turn( QuicServer * quic, const uint8_t * data, int bytes, const PacketIoAddress & from, int64_t now )
{
    if ( quic->numWaiting == QUIC_WAITING || bytes > QUIC_MAX_DATAGRAM_BYTES )
    {
        count( quic, QuicCounter_RefusedRate );
        return;
    }
    Waiting & w = quic->waiting[( quic->firstWaiting + quic->numWaiting++ ) % QUIC_WAITING];
    w.since = now;
    w.from = from;
    w.bytes = bytes;
    memcpy( w.packet, data, size_t( bytes ) );
    count( quic, QuicCounter_Waited );
}

static Connection * accept_connection( QuicServer * quic, const uint8_t * data, int bytes, const PacketIoAddress & from, int64_t now )
{
    ngtcp2_pkt_hd header;
    if ( ngtcp2_accept( &header, data, size_t( bytes ) ) != 0 || header.dcid.datalen < MIN_CLIENT_ID_BYTES )
    {
        count( quic, QuicCounter_ReceiveDropInvalid );
        return nullptr;
    }
    if ( quic->draining || !quic->numFree )
    {
        count( quic, QuicCounter_RefusedFull );
        refuse( quic, header, from, now, NGTCP2_CONNECTION_REFUSED );
        return nullptr;
    }

    ngtcp2_path path = path_of( quic, from );
    ngtcp2_cid original = header.dcid;
    const bool proof = header.tokenlen > 0 && header.token[0] == NGTCP2_CRYPTO_TOKEN_MAGIC_RETRY2;
    if ( proof )
    {
        if ( ngtcp2_crypto_verify_retry_token2( &original, header.token, header.tokenlen, quic->config.secret, sizeof( quic->config.secret ), header.version,
                                                path.remote.addr, path.remote.addrlen, &header.dcid, RETRY_SECONDS * NGTCP2_SECONDS, uint64_t( now ) ) != 0 )
        {
            count( quic, QuicCounter_RefusedToken );
            refuse( quic, header, from, now, NGTCP2_INVALID_TOKEN );
            return nullptr;
        }
        // The first part of his hello, when it came after the later one, began a connection that he has left for this one
        const int left = id_find( quic, id_of( original.data ) );
        if ( Connection * c = left != NO_CONNECTION ? &quic->connections[left] : nullptr; c && c->handshake && c->clientId == id_of( original.data ) && packet_io_same_address( c->address, from ) )
        {
            c->now = now;
            c->error = NGTCP2_ERR_RETRY;
            end( quic, c, QuicClose::Ours );
        }
    }
    else if ( quic->numHandshakes >= quic->config.retry_handshakes || ( quic->numWaiting >= WAITING_UNPROVEN && !quic->fromWaiting ) || quic->events.crowded( quic->events.context, from ) )
    {
        send_retry( quic, header, from, now );
        return nullptr;
    }
    if ( !quic->fromWaiting && ( quic->numWaiting || !may_begin( quic, now ) ) )
    {
        wait_for_turn( quic, data, bytes, from, now );
        return nullptr;
    }
    quic->handshakeCredit -= quic->handshakePrice;

    const int index = quic->freeList[--quic->numFree];
    Connection * c = &quic->connections[index];
    *c = Connection();
    c->quic = quic;
    c->address = from;
    c->now = c->begunAt = now;
    c->deadline = now + quic->config.handshake_seconds * SECOND;
    c->active = quic->numActive;
    quic->activeList[quic->numActive++] = index;
    quic->numHandshakes++;
    c->heap = tlsf_create_with_pool( quic->memory + size_t( index ) * size_t( quic->config.connection_bytes ), size_t( quic->config.connection_bytes ) );
    c->memory = { c, heap_allocate, heap_free, heap_zeroed, heap_resize };
    c->httpMemory = { c, heap_allocate, heap_free, heap_zeroed, heap_resize };

    ngtcp2_callbacks callbacks = {};
    callbacks.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    callbacks.recv_crypto_data = on_crypto;
    callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
    callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
    callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
    callbacks.update_key = ngtcp2_crypto_update_key_cb;
    callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    callbacks.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    callbacks.rand = on_random;
    callbacks.recv_tx_key = on_send_key;
    callbacks.get_new_connection_id2 = on_new_id;
    callbacks.remove_connection_id = on_remove_id;
    callbacks.recv_stream_data = on_stream_data;
    callbacks.acked_stream_data_offset = on_stream_acknowledged;
    callbacks.stream_close = on_stream_closed;
    callbacks.stream_reset = on_stream_reset;
    callbacks.stream_stop_sending = on_stream_stopped;
    callbacks.extend_max_stream_data = on_stream_room;
    callbacks.recv_datagram = on_datagram;
    callbacks.ack_datagram = on_datagram_acknowledged;
    callbacks.lost_datagram = on_datagram_lost;
    callbacks.path_validation = on_path;

    ngtcp2_settings settings;
    ngtcp2_settings_default( &settings );
    settings.initial_ts = uint64_t( now );
    settings.cc_algo = NGTCP2_CC_ALGO_FIXED;
    settings.ack_thresh = ACKNOWLEDGE_PACKETS;
    settings.max_tx_udp_payload_size = size_t( quic->config.max_packet_bytes );
    settings.handshake_timeout = uint64_t( quic->config.handshake_seconds ) * NGTCP2_SECONDS;
    settings.token = proof ? header.token : nullptr;
    settings.tokenlen = proof ? header.tokenlen : 0;
    settings.token_type = proof ? NGTCP2_TOKEN_TYPE_RETRY : NGTCP2_TOKEN_TYPE_UNKNOWN;

    // Room for HTTP/3's own three streams, some of the browser's making, and one request
    ngtcp2_transport_params params;
    ngtcp2_transport_params_default( &params );
    params.initial_max_streams_bidi = 4;
    params.initial_max_streams_uni = 8;
    params.initial_max_data = 65536;
    params.initial_max_stream_data_bidi_remote = 16384;
    params.initial_max_stream_data_uni = 16384;
    params.max_idle_timeout = uint64_t( quic->config.idle_seconds ) * NGTCP2_SECONDS;
    params.max_datagram_frame_size = 65535;
    params.max_ack_delay = ACKNOWLEDGE_DELAY;
    params.active_connection_id_limit = 4;
    params.original_dcid = original;
    params.original_dcid_present = 1;
    if ( proof )
    {
        params.retry_scid = header.dcid;
        params.retry_scid_present = 1;
    }

    ngtcp2_cid id;
    do
    {
        new_id( quic, &id );
    } while ( !id_add( quic, id_of( id.data ), index ) );
    c->clientId = id_of( header.dcid.data );
    params.stateless_reset_token_present = ngtcp2_crypto_generate_stateless_reset_token( params.stateless_reset_token, quic->config.secret, sizeof( quic->config.secret ), &id ) == 0;

    const bool ours = !id_add( quic, c->clientId, index ) ||
                      ngtcp2_conn_server_new( &c->conn, &header.scid, &id, &path, header.version, &callbacks, &settings, &params, &c->memory, c ) != 0;
    c->ssl = ours ? nullptr : SSL_new( quic->tls );
    if ( !c->ssl )
    {
        id_remove( quic, id_of( id.data ), index );
        end( quic, c, QuicClose::Memory );
        return nullptr;
    }
    if ( !quic->events.begin( quic->events.context, session_handle( quic, index ), from ) )
    {
        count( quic, QuicCounter_RefusedAbove );
        refuse( quic, header, from, now, NGTCP2_CONNECTION_REFUSED );
        end( quic, c, QuicClose::Ours );
        return nullptr;
    }
    c->begun = true;
    c->ref = { conn_of, c };
    SSL_set_app_data( c->ssl, &c->ref );
    SSL_set_accept_state( c->ssl );
    ngtcp2_conn_set_tls_native_handle( c->conn, c->ssl );
    count( quic, QuicCounter_Accepted );
    return c;
}

static void receive( QuicServer * quic, uint8_t * data, int bytes, const PacketIoAddress & from, int64_t now )
{
    ngtcp2_version_cid ids;
    const int decoded = bytes > 0 ? ngtcp2_pkt_decode_version_cid( &ids, data, size_t( bytes ), QUIC_CONNECTION_ID_BYTES ) : NGTCP2_ERR_INVALID_ARGUMENT;
    if ( decoded == NGTCP2_ERR_VERSION_NEGOTIATION )
    {
        // only a packet as long as a first one must be: the answer is never the larger
        static const uint32_t versions[] = { NGTCP2_PROTO_VER_V1, NGTCP2_PROTO_VER_V2 };
        count( quic, QuicCounter_ReceiveDropInvalid );
        if ( bytes < MIN_PACKET_BYTES )
        {
            return;
        }
        uint8_t random;
        RAND_bytes( &random, 1 );
        if ( uint8_t * packet = writer_room( quic, -1, now, MIN_PACKET_BYTES ) )
        {
            reply( quic, from, ngtcp2_pkt_write_version_negotiation( packet, MIN_PACKET_BYTES, random, ids.scid, ids.scidlen, ids.dcid, ids.dcidlen, versions, 2 ) );
        }
        return;
    }
    // Without a version a long header is an offer of versions, which only a server makes. Its ids may be of any length
    const bool offer = decoded == 0 && !ids.version && ( data[0] & 0x80 );
    if ( decoded != 0 || offer || ids.dcidlen < QUIC_CONNECTION_ID_BYTES )
    {
        count( quic, QuicCounter_ReceiveDropInvalid );
        return;
    }

    const int index = id_find( quic, id_of( ids.dcid ) );
    const bool first = index == NO_CONNECTION;
    Connection * c;
    if ( index != NO_CONNECTION )
    {
        c = &quic->connections[index];
    }
    else if ( ids.version )
    {
        c = accept_connection( quic, data, bytes, from, now );
        if ( !c )
        {
            return;
        }
    }
    else
    {
        count( quic, QuicCounter_ReceiveDropUnknown );
        reset( quic, ids, bytes, from, now );
        return;
    }

    c->now = now;
    const ngtcp2_path path = path_of( quic, from );
    const ngtcp2_pkt_info info = {};
    if ( int error = ngtcp2_conn_read_pkt( c->conn, &path, &info, data, size_t( bytes ), uint64_t( now ) ) )
    {
        // Noise with the head of a first packet. TLS never saw it, so it does not take the turn of somebody who wants in
        if ( first && !ngtcp2_conn_get_tls_error( c->conn ) && error != NGTCP2_ERR_CRYPTO )
        {
            quic->handshakeCredit += quic->handshakePrice;
        }
        fail( quic, c, error, now );
        // The later part of a hello came first. Nothing is kept for an address that is not proven, so he is asked to prove
        // it and to say all of it again. Without a word his browser does so by itself, but late
        ngtcp2_pkt_hd header;
        if ( error == NGTCP2_ERR_RETRY && ngtcp2_accept( &header, data, size_t( bytes ) ) == 0 )
        {
            send_retry( quic, header, from, now );
        }
        return;
    }
    if ( !advance( quic, c, now ) || c->answer != NO_CONNECTION )
    {
        return;
    }
    c->answer = quic->numAnswer;
    quic->answerList[quic->numAnswer++] = index_of( c );
}

void quic_server_receive( QuicServer * quic, uint8_t * data, int bytes, const PacketIoAddress & from, int64_t now )
{
    count( quic, QuicCounter_ReceivedPackets );
    receive( quic, data, bytes, from, now );
}

void quic_server_answer( QuicServer * quic, int64_t now )
{
    while ( quic->numAnswer )
    {
        Connection * c = &quic->connections[quic->answerList[--quic->numAnswer]];
        c->answer = NO_CONNECTION;
        write_control( quic, c, now );
    }
}

static void send_aside( QuicServer * quic, int64_t now )
{
    for ( int i = 0; i < quic->numAside; i++ )
    {
        const Aside & a = quic->aside[i];
        uint8_t * room = writer_room( quic, -1, now, a.bytes );
        if ( !room )
        {
            count( quic, QuicCounter_SendDropTrain, uint64_t( quic->numAside - i ) );
            break;
        }
        memcpy( room, a.packet, size_t( a.bytes ) );
        writer_add( quic, a.bytes, path_of( quic, a.to ).remote );
    }
    writer_flush( quic );
    quic->numAside = 0;
}

// The layer above has ended this one. A browser with a session hears why, and the connection waits for it to go

static void leave( QuicServer * quic, Connection * c, int64_t now )
{
    c->now = now;
    c->leaves = now + LAST_WORDS;
    if ( c->failed || !web_transport_close( &c->session, c->lastCode, c->lastWhy ) )
    {
        finish( quic, c, QuicClose::Ours, now );
        return;
    }
    c->player = -1;                         // its trains are somebody else's now
    write_control( quic, c, now );
}

// Every connection is looked at every four milliseconds, whatever it is doing

int64_t quic_server_update( QuicServer * quic, int64_t now )
{
    // those whose turn has come. The second packet of a client's hello finds the connection the first one made

    for ( int turns = 0; quic->numWaiting && turns < TURNS_PER_UPDATE; turns++ )
    {
        Waiting & w = quic->waiting[quic->firstWaiting];
        const bool late = now - w.since > QUIC_WAIT_MS * SECOND / 1000;
        if ( !late && !may_begin( quic, now ) )
        {
            break;
        }
        quic->firstWaiting = ( quic->firstWaiting + 1 ) % QUIC_WAITING;
        quic->numWaiting--;
        if ( late )
        {
            count( quic, QuicCounter_RefusedRate );         // it has asked again by now
            continue;
        }
        quic->fromWaiting = true;
        receive( quic, w.packet, w.bytes, w.from, now );
        quic->fromWaiting = false;
    }
    quic_server_answer( quic, now );
    send_aside( quic, now );
    if ( quic->numUntold )
    {
        for ( int i = quic->numActive - 1; i >= 0; i-- )
        {
            if ( Connection * c = &quic->connections[quic->activeList[i]]; c->forgotten && !c->leaves )
            {
                leave( quic, c, now );
            }
        }
    }
    quic->numUntold = 0;
    if ( now < quic->nextTimers )
    {
        return quic->nextTimers - now;
    }
    quic->nextTimers = now + TIMER_PERIOD;
    for ( int i = quic->numActive - 1; i >= 0; i-- )
    {
        Connection * c = &quic->connections[quic->activeList[i]];
        c->now = now;
        if ( c->failed )
        {
            fail( quic, c, c->failed, now );
            continue;
        }
        if ( c->forgotten && now >= c->leaves )
        {
            finish( quic, c, QuicClose::Ours, now );
            continue;
        }
        if ( !c->opened && !c->forgotten && now >= c->deadline )
        {
            count( quic, QuicCounter_ClosedHandshake );
            finish( quic, c, QuicClose::Error, now );
            continue;
        }
        if ( c->askAgain && now >= c->askAgain && c->session.state == WebTransportState::Asked )
        {
            if ( advance( quic, c, now ) )
            {
                write_control( quic, c, now );
            }
            continue;
        }
        if ( ngtcp2_conn_get_expiry2( c->conn ) > uint64_t( now ) )
        {
            continue;
        }
        if ( int error = ngtcp2_conn_handle_expiry( c->conn, uint64_t( now ) ) )
        {
            fail( quic, c, error, now );
        }
        else
        {
            write_control( quic, c, now );
        }
    }
    return TIMER_PERIOD;
}

// sessions

static Connection * session_find( const QuicServer * quic, QuicSession session )
{
    const uint32_t index = uint32_t( session ) - 1;
    if ( index >= uint32_t( quic->config.max_connections ) || quic->generations[index] != uint32_t( session >> 32 ) || !quic->connections[index].opened )
    {
        return nullptr;
    }
    return &quic->connections[index];
}

// A packet's bytes around one payload, with the longest packet number: header, frame type and length, seal

static int packet_overhead( const Connection * c )
{
    return 1 + int( ngtcp2_conn_get_dcid2( c->conn )->datalen ) + 4 + 1 + 2 + SEAL_BYTES + c->session.prefixBytes;
}

static int payload_limit( const Connection * c )
{
    const int path = int( ngtcp2_conn_get_path_max_tx_udp_payload_size2( c->conn ) ) - packet_overhead( c );
    const uint64_t frame = ngtcp2_conn_get_remote_transport_params2( c->conn )->max_datagram_frame_size;
    const int client = int( frame < 65535 ? frame : 65535 ) - 3 - c->session.prefixBytes;
    return client < 0 ? 0 : path < client ? path
                                          : client;
}

int quic_server_payload_limit( const QuicServer * quic, QuicSession session )
{
    const Connection * c = session_find( quic, session );
    return c ? payload_limit( c ) : 0;
}

// One train: the payloads from the first that are nearly the same size. An acknowledgement may take a packet's
// place. It is short, so it goes last in the train, or with the next update

static int seal( QuicServer * quic, Connection * c, const QuicPayload * payloads, int number, uint8_t * out, int capacity, int64_t now, QuicTrain * train )
{
    *train = QuicTrain();
    const int limit = payload_limit( c ), overhead = packet_overhead( c );
    int least = payloads[0].bytes, most = least, last = 1;
    if ( least <= 0 || least > limit )
    {
        count( quic, QuicCounter_SendDropTooBig );
        return 0;
    }
    for ( ; last < number; last++ )
    {
        const int bytes = payloads[last].bytes;
        const int high = bytes > most ? bytes : most, low = bytes < least ? bytes : least;
        if ( bytes <= 0 || bytes > limit || high - low > quic->config.max_pad )
        {
            break;
        }
        most = high;
        least = low;
    }
    const int size = most + overhead > MIN_ROOM_BYTES ? most + overhead : MIN_ROOM_BYTES;
    if ( last > capacity / size )
    {
        last = capacity / size;
    }
    if ( last > PACKET_IO_MAX_TRAIN_PACKETS )
    {
        last = PACKET_IO_MAX_TRAIN_PACKETS;
    }

    c->now = now;
    Aside extra;
    extra.bytes = 0;
    int sealed = 0;
    while ( sealed < last )
    {
        if ( c->unanswered >= QUIC_MAX_UNANSWERED )
        {
            count( quic, QuicCounter_SendDropUnanswered );
            break;
        }
        uint8_t * packet = out + train->bytes;
        const QuicPayload & payload = payloads[sealed];
        const ngtcp2_vec parts[2] = { { c->session.prefix, size_t( c->session.prefixBytes ) }, { const_cast<uint8_t *>( payload.data ), size_t( payload.bytes ) } };
        ngtcp2_path_storage path;
        ngtcp2_path_storage_zero( &path );
        ngtcp2_pkt_info info;
        int accepted = 0;
        const ngtcp2_ssize bytes = ngtcp2_conn_writev_datagram( c->conn, &path.path, &info, packet, size_t( size ), &accepted,
                                                                last > 1 ? NGTCP2_WRITE_DATAGRAM_FLAG_PADDING : NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, parts, 2, uint64_t( now ) );
        if ( bytes < 0 )
        {
            c->failed = int( bytes );
            break;
        }
        if ( bytes == 0 )
        {
            // the fixed window, or an address not yet proven
            count( quic, QuicCounter_SendDropUnanswered );
            break;
        }
        if ( !accepted )
        {
            if ( extra.bytes )
            {
                keep_aside( quic, extra );
            }
            extra.to = address_from( path.path.remote );
            extra.bytes = int( bytes );
            memcpy( extra.packet, packet, size_t( bytes ) );
            continue;
        }
        count( quic, QuicCounter_SentPackets );
        c->unanswered++;
        if ( last > 1 )
        {
            count( quic, QuicCounter_SentPadding, uint64_t( most - payload.bytes ) );
        }
        if ( !sealed )
        {
            train->to = address_from( path.path.remote );
            train->segment_bytes = int( bytes );
        }
        train->bytes += int( bytes );
        sealed++;
        if ( bytes != train->segment_bytes )
        {
            break;
        }
    }
    if ( extra.bytes )
    {
        const bool fits = sealed && sealed < PACKET_IO_MAX_TRAIN_PACKETS && train->bytes == sealed * train->segment_bytes && extra.bytes <= train->segment_bytes &&
                          train->bytes + extra.bytes <= capacity && packet_io_same_address( extra.to, train->to );
        if ( fits )
        {
            memcpy( out + train->bytes, extra.packet, size_t( extra.bytes ) );
            train->bytes += extra.bytes;
            count( quic, QuicCounter_SentPackets );
        }
        else
        {
            keep_aside( quic, extra );
        }
    }
    if ( sealed )
    {
        count( quic, QuicCounter_SentTrains );
    }
    count( quic, QuicCounter_SentDatagrams, uint64_t( sealed ) );
    return sealed;
}

int quic_server_seal( QuicServer * quic, QuicSession session, const QuicPayload * payloads, int number, uint8_t * out, int capacity, int64_t now, QuicTrain * train )
{
    Connection * c = session_find( quic, session );
    return c && number > 0 && !c->failed ? seal( quic, c, payloads, number, out, capacity, now, train ) : 0;
}

int quic_server_send( QuicServer * quic, QuicSession session, const QuicPayload * payloads, int number, int64_t time, int64_t now )
{
    Connection * c = session_find( quic, session );
    int sent = 0;
    for ( int i = 0; c && !c->failed && i < number; )
    {
        PacketIoTrain room;
        if ( !quic->output.begin( quic->output.context, c->player, &room ) )
        {
            count( quic, QuicCounter_SendDropTrain, uint64_t( number - i ) );
            break;
        }
        QuicTrain train;
        const int sealed = seal( quic, c, payloads + i, number - i, room.data, room.capacity, now, &train );
        if ( sealed )
        {
            quic->output.commit( quic->output.context, &room, train.to, train.bytes, train.segment_bytes, time );
        }
        else
        {
            quic->output.abort( quic->output.context, &room );
        }
        sent += sealed;
        i += sealed ? sealed : 1;
    }
    return sent;
}

void quic_server_set_player( QuicServer * quic, QuicSession session, int player )
{
    if ( Connection * c = session_find( quic, session ) )
    {
        c->player = player;
    }
}

void quic_server_close( QuicServer * quic, QuicSession session, uint32_t code, const char * reason )
{
    const uint32_t index = uint32_t( session ) - 1;
    if ( index >= uint32_t( quic->config.max_connections ) || quic->generations[index] != uint32_t( session >> 32 ) )
    {
        return;
    }
    // ngtcp2 may be in the middle of it
    Connection * c = &quic->connections[index];
#if !defined( QUIC_MUTATE_CLOSE_AGAIN )             // gateway/test/trace_quic_connections.sh
    if ( c->forgotten )
    {
        return;
    }
#endif // #if !defined( QUIC_MUTATE_CLOSE_AGAIN )
    c->opened = false;
    c->forgotten = true;
    quic->numClosing++;
    quic->numUntold++;
    c->lastCode = code;
    snprintf( c->lastWhy, sizeof( c->lastWhy ), "%s", reason );
}

void quic_server_drain( QuicServer * quic )
{
    quic->draining = true;
}

int quic_server_connections( const QuicServer * quic )
{
    return quic->numActive;
}

int quic_server_sessions( const QuicServer * quic )
{
    return quic->numSessions;
}

// a core's

static SSL_CTX * create_tls( const QuicCertificate * certificate, char * error )
{
    SSL_CTX * tls = SSL_CTX_new( TLS_server_method() );
    // the hybrid with ML-KEM first: what is recorded today must stay unreadable
    if ( !tls || ngtcp2_crypto_boringssl_configure_server_context( tls ) != 0 ||
         !SSL_CTX_set1_groups_list( tls, "X25519MLKEM768:X25519:P-256" ) ||
         SSL_CTX_use_certificate( tls, certificate->x509 ) != 1 || SSL_CTX_use_PrivateKey( tls, certificate->key ) != 1 ||
         ( certificate->chain && SSL_CTX_set1_chain( tls, certificate->chain ) != 1 ) )
    {
        SSL_CTX_free( tls );
        snprintf( error, QUIC_ERROR_BYTES, "quic: TLS refused the certificate" );
        return nullptr;
    }
    SSL_CTX_set_options( tls, SSL_OP_NO_TICKET );
    SSL_CTX_set_session_cache_mode( tls, SSL_SESS_CACHE_OFF );
    SSL_CTX_set_alpn_select_cb( tls, select_protocol, nullptr );
    return tls;
}

static int choose_certificate( SSL * ssl, int *, void * context )
{
    const QuicServer * quic = static_cast<const QuicServer *>( context );
    const char * name = SSL_get_servername( ssl, TLSEXT_NAMETYPE_host_name );
    if ( name && quic->namedTls && strcasecmp( name, quic->name.c_str() ) == 0 )
    {
        SSL_set_SSL_CTX( ssl, quic->namedTls );
        static_cast<Connection *>( static_cast<ngtcp2_crypto_conn_ref *>( SSL_get_app_data( ssl ) )->user_data )->named = true;
    }
    return SSL_TLSEXT_ERR_OK;
}

bool quic_server_set_certificate( QuicServer * quic, const QuicCertificate * certificate, char * error )
{
    SSL_CTX * tls = create_tls( certificate, error );
    if ( !tls )
    {
        return false;
    }
    SSL_CTX_set_tlsext_servername_callback( tls, choose_certificate );
    SSL_CTX_set_tlsext_servername_arg( tls, quic );
    SSL_CTX_free( quic->tls );
    quic->tls = tls;
    return true;
}

bool quic_server_set_named_certificate( QuicServer * quic, const QuicCertificate * certificate, char * error )
{
    SSL_CTX * tls = create_tls( certificate, error );
    if ( !tls )
    {
        return false;
    }
    SSL_CTX_free( quic->namedTls );
    quic->namedTls = tls;
    quic->name = certificate->name;
    return true;
}

QuicServer * quic_server_create( const QuicConfig & config, const QuicCertificate * certificate, const QuicEvents & events, const QuicOutput & output, char * error )
{
    if ( config.cores < 1 || config.cores > QUIC_MAX_CORES || config.core < 0 || config.core >= config.cores || config.max_connections < 1 || config.max_connections > 65536 ||
         config.max_handshakes < 1 || config.retry_handshakes < 0 || config.handshakes_per_second < 1 || config.connection_bytes < 256 * 1024 || config.connection_bytes % 4096 ||
         config.handshake_seconds < 1 || config.max_pad < 0 || config.idle_seconds < 1 || config.max_packet_bytes < MIN_PACKET_BYTES || config.max_packet_bytes > QUIC_MAX_DATAGRAM_BYTES )
    {
        snprintf( error, QUIC_ERROR_BYTES, "quic: a number in the configuration is out of range" );
        return nullptr;
    }

    QuicServer * quic = new QuicServer();
    quic->config = config;
    quic->events = events;
    quic->output = output;
    quic->local.ipv4.sin_family = AF_INET;
    if ( !quic_server_set_certificate( quic, certificate, error ) )
    {
        quic_server_destroy( quic );
        return nullptr;
    }
    // All of it now, and none of it back before the end. A page taken when a player joins may have the kernel move
    // others out of its way first, for tens of milliseconds, while everybody on this core waits. Large pages, because
    // a packet touches a dozen places of it
    const size_t memory_bytes = size_t( config.max_connections ) * size_t( config.connection_bytes );
    void * memory = mmap( nullptr, memory_bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    if ( memory != MAP_FAILED )
    {
        madvise( memory, memory_bytes, MADV_HUGEPAGE );
        if ( madvise( memory, memory_bytes, MADV_POPULATE_WRITE ) != 0 )
        {
            munmap( memory, memory_bytes );
            memory = MAP_FAILED;
        }
    }
    if ( memory == MAP_FAILED )
    {
        snprintf( error, QUIC_ERROR_BYTES, "quic: no memory for %d connections of %d bytes", config.max_connections, config.connection_bytes );
        quic_server_destroy( quic );
        return nullptr;
    }
    quic->memory = static_cast<uint8_t *>( memory );
    quic->connections = new Connection[size_t( config.max_connections )]();
    quic->generations = new uint32_t[size_t( config.max_connections )]();
    quic->freeList = new int[size_t( config.max_connections )];
    quic->activeList = new int[size_t( config.max_connections )];
    quic->answerList = new int[size_t( config.max_connections )];
    for ( int i = config.max_connections - 1; i >= 0; i-- )
    {
        quic->freeList[quic->numFree++] = i;
    }

    uint32_t places = 64;
    while ( places < uint32_t( config.max_connections ) * IDS_PER_CONNECTION )
    {
        places *= 2;
    }
    quic->idMask = places - 1;
    quic->ids = new IdEntry[places];
    for ( uint32_t i = 0; i < places; i++ )
    {
        quic->ids[i] = { 0, NO_CONNECTION };
    }
    RAND_bytes( (uint8_t *) quic->idKey, sizeof( quic->idKey ) );
    quic->handshakeCredit = SECOND / 10;
    quic->waiting = new Waiting[QUIC_WAITING]();
    return quic;
}

void quic_server_destroy( QuicServer * quic )
{
    if ( !quic )
    {
        return;
    }
    while ( quic->numActive )
    {
        free_connection( quic, &quic->connections[quic->activeList[quic->numActive - 1]] );
    }
    SSL_CTX_free( quic->tls );
    SSL_CTX_free( quic->namedTls );
    if ( quic->memory )
    {
        munmap( quic->memory, size_t( quic->config.max_connections ) * size_t( quic->config.connection_bytes ) );
    }
    delete[] quic->connections;
    delete[] quic->generations;
    delete[] quic->freeList;
    delete[] quic->activeList;
    delete[] quic->answerList;
    delete[] quic->ids;
    delete[] quic->waiting;
    delete quic;
}
