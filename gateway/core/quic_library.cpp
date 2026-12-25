/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "quic_library.h"
#include "gateway_core.h"

#include <algorithm>
#include <string.h>

static const char Page[] = "/game";

bool QuicLibrary::OurOrigin( const char * origin, int bytes ) const
{
    for ( const std::string & ours : m_origins )
    {
        if ( ours.size() == size_t( bytes ) && memcmp( ours.data(), origin, ours.size() ) == 0 )
        {
            return true;
        }
    }
    return false;
}

bool QuicLibrary::Joined( int place ) const
{
    return m_core->Seat( m_names[size_t( place )].session ) != PACKET_IO_NO_OWNER;
}

// false: it is for the game

bool QuicLibrary::Word( int place, const uint8_t * data, int bytes )
{
    static const int JoinBytes = 2 + 32;
    if ( bytes < 2 || bytes > GATEWAY_WORD_BYTES || data[0] != 'N' || ( data[1] != 'P' && ( data[1] != 'J' || bytes != JoinBytes ) ) )
    {
        return false;
    }
    Names * n = &m_names[size_t( place )];
    if ( n->words == GATEWAY_WORDS )
    {
        return true;
    }
    const auto answer = [&]( const uint8_t * text, int length )
    {
        n->words++;
        if ( !n->answer_bytes )
        {
            m_answers.push_back( place );
        }
        memcpy( n->answer, text, size_t( length ) );
        n->answer_bytes = length;
    };
    if ( data[1] == 'P' )
    {
        answer( data, bytes );
        return true;
    }
    int status = 200;                       // asked again, by one who plays
    if ( !Joined( place ) )
    {
        char query[6 + 32] = { 'g', 'r', 'o', 'u', 'p', '=' };
        memcpy( query + 6, data + 2, 32 );
        status = m_core->Join( n->session, query, sizeof( query ), true );
        if ( status == 0 )
        {
            return true;                    // no place yet: the page asks until it is answered
        }
        if ( status == 200 )
        {
            quic_server_set_player( m_server, n->connection, m_core->Seat( n->session ) );
        }
    }
    const uint8_t text[] = { 'N', 'J', uint8_t( '0' + status / 100 ), uint8_t( '0' + status / 10 % 10 ), uint8_t( '0' + status % 10 ) };
    answer( text, int( sizeof( text ) ) );
    return true;
}

QuicLibrary * QuicLibrary::Create( const QuicConfig & config, const QuicCertificate * certificate, const char * origins, PacketIoCore * io, GatewayCore * core, char * error, void ( *log )( void *, const char * ) )
{
    QuicLibrary * library = new QuicLibrary();
    library->m_io = io;
    library->m_core = core;
    library->m_names.resize( size_t( config.max_connections ) );
    library->m_answers.reserve( size_t( config.max_connections ) );
    for ( const char * from = origins;; )
    {
        const char * comma = strchr( from, ',' );
        const std::string one = comma ? std::string( from, comma ) : std::string( from );
        if ( !one.empty() )
        {
            library->m_origins.push_back( one );
        }
        if ( !comma )
        {
            break;
        }
        from = comma + 1;
    }

    QuicEvents events;
    events.context = library;
    events.begin = []( void * context, QuicSession session, const PacketIoAddress & from )
    {
        QuicLibrary * l = static_cast<QuicLibrary *>( context );
        const int place = quic_session_index( session );
        const uint64_t name = l->m_core->Hello( place, from );
        l->m_names[size_t( place )] = { session, name, 0, 0, 0, {} };
        return name != GATEWAY_NO_SESSION;
    };
    events.crowded = []( void * context, const PacketIoAddress & from )
    {
        return static_cast<QuicLibrary *>( context )->m_core->AskProof( from );
    };
    events.welcome = []( void * context )
    {
        return static_cast<QuicLibrary *>( context )->m_core->Welcome();
    };
    events.open = []( void * context, QuicSession session, const char * path, int path_bytes, const char * origin, int origin_bytes, int * player )
    {
        QuicLibrary * l = static_cast<QuicLibrary *>( context );
        const int page = int( sizeof( Page ) ) - 1;
        if ( path_bytes < page || memcmp( path, Page, size_t( page ) ) != 0 || ( path_bytes > page && path[page] != '?' ) )
        {
            return 404;
        }
        const int query = std::min( page + 1, path_bytes );
        const uint64_t name = l->m_names[size_t( quic_session_index( session ) )].session;
        if ( path_bytes == page )
        {
            return l->OurOrigin( origin, origin_bytes ) ? 200 : 403;
        }
        const int status = l->m_core->Join( name, path + query, size_t( path_bytes - query ), l->OurOrigin( origin, origin_bytes ) );
        *player = l->m_core->Seat( name );
        return status;
    };
    events.datagram = []( void * context, QuicSession session, int, const uint8_t * data, int bytes )
    {
        QuicLibrary * l = static_cast<QuicLibrary *>( context );
        const int place = quic_session_index( session );
        Names * n = &l->m_names[size_t( place )];
        if ( !l->Joined( place ) && ++n->heard > GATEWAY_WORDS_HEARD )
        {
            l->m_core->Gone( n->session );
            quic_server_close( l->m_server, n->connection );
            return;
        }
        if ( !l->Word( place, data, bytes ) )
        {
            l->m_core->FromPlayer( n->session, data, bytes, l->m_arrived );
        }
    };
    events.close = []( void * context, QuicSession session, QuicClose )
    {
        QuicLibrary * l = static_cast<QuicLibrary *>( context );
        l->m_core->Gone( l->m_names[size_t( quic_session_index( session ) )].session );
    };

    events.log = log;

    QuicOutput output;
    output.context = io;
    output.begin = []( void * context, int player, PacketIoTrain * train )
    {
        return packet_io_begin( static_cast<PacketIoCore *>( context ), PacketIoChannelName_Public, player < 0 ? PACKET_IO_NO_OWNER : player, train );
    };
    output.commit = []( void * context, PacketIoTrain * train, const PacketIoAddress & to, int bytes, int segment_bytes, int64_t time )
    {
        return packet_io_commit( static_cast<PacketIoCore *>( context ), train, to, bytes, segment_bytes, time );
    };
    output.abort = []( void * context, PacketIoTrain * train )
    {
        packet_io_abort( static_cast<PacketIoCore *>( context ), train );
    };

    library->m_server = quic_server_create( config, certificate, events, output, error );
    if ( library->m_server )
    {
        return library;
    }
    delete library;
    return nullptr;
}

QuicLibrary::~QuicLibrary()
{
    quic_server_destroy( m_server );
}

void QuicLibrary::Receive( const PacketIoDatagram * datagrams, int count, int64_t now )
{
    m_now = now;
    for ( int i = 0; i < count; i++ )
    {
        m_arrived = datagrams[i].arrived;
        quic_server_receive( m_server, datagrams[i].data, datagrams[i].bytes, *datagrams[i].from, now );
    }
}

int QuicLibrary::Seal( int connection, const PlayerDatagram * datagrams, int count, uint8_t * out, int capacity, QuicPackets * packets )
{
    QuicPayload payloads[PACKET_IO_MAX_TRAIN_PACKETS];
    count = std::min( count, PACKET_IO_MAX_TRAIN_PACKETS );
    for ( int i = 0; i < count; i++ )
    {
        payloads[i] = { datagrams[i].data, datagrams[i].bytes };
    }
    QuicTrain train;
    const int sealed = quic_server_seal( m_server, m_names[size_t( connection )].connection, payloads, count, out, capacity, m_now, &train );
    *packets = { train.to, train.bytes, train.segment_bytes };
    return sealed;
}

// The code is not said: the page treats every end the same

void QuicLibrary::Close( int connection, int code, const char * reason )
{
    quic_server_close( m_server, m_names[size_t( connection )].connection, uint32_t( code ), reason );
}

int64_t QuicLibrary::Update( int64_t now )
{
    m_now = now;
    for ( const int place : m_answers )
    {
        Names * n = &m_names[size_t( place )];
        const QuicPayload one = { n->answer, n->answer_bytes };
        n->answer_bytes = 0;
        quic_server_send( m_server, n->connection, &one, 1, now, now );
    }
    m_answers.clear();
    quic_server_answer( m_server, now );
    return quic_server_update( m_server, now );
}
