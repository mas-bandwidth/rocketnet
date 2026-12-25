/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "web_transport.h"

#include <stdio.h>
#include <string.h>

#define MAX_FIELD_SECTION_BYTES     8192
#define CLOSE_SESSION_CAPSULE       0x2843

static WebTransport * session_of( void * user )
{
    return static_cast<WebTransport *>( user );
}

static bool is( nghttp3_vec value, const char * text )
{
    return value.len == strlen( text ) && memcmp( value.base, text, value.len ) == 0;
}

static int keep( nghttp3_vec value, char * into, int capacity, bool * tooLong )
{
    if ( value.len > size_t( capacity ) )
    {
        *tooLong = true;
        return 0;
    }
    memcpy( into, value.base, value.len );
    return int( value.len );
}

// a second request on the connection is not ours to answer

static int begin_headers( nghttp3_conn *, int64_t stream, void * user, void * )
{
    WebTransport * session = session_of( user );
    if ( session->stream >= 0 )
    {
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    session->stream = stream;
    return 0;
}

static int receive_header( nghttp3_conn *, int64_t, int32_t token, nghttp3_rcbuf *, nghttp3_rcbuf * value, uint8_t, void * user, void * )
{
    WebTransport * session = session_of( user );
    const nghttp3_vec v = nghttp3_rcbuf_get_buf( value );
    switch ( token )
    {
        case NGHTTP3_QPACK_TOKEN__METHOD: session->connect = is( v, "CONNECT" ); break;
        case NGHTTP3_QPACK_TOKEN__SCHEME: session->scheme = is( v, "https" ); break;
        case NGHTTP3_QPACK_TOKEN__PROTOCOL:
            for ( size_t i = 0; i < v.len && i + 1 < sizeof( session->asked ); i++ )
            {
                session->asked[i] = v.base[i] > 32 && v.base[i] < 127 && v.base[i] != '"' ? char( v.base[i] ) : '?';
            }
            session->protocol = is( v, "webtransport" ) || is( v, "webtransport-h3" );
            break;
        case NGHTTP3_QPACK_TOKEN__PATH: session->pathBytes = keep( v, session->path, WEB_TRANSPORT_MAX_PATH, &session->tooLong ); break;
        case NGHTTP3_QPACK_TOKEN_ORIGIN:
            // two origins are none
            if ( session->originBytes )
            {
                session->tooLong = true;
            }
            session->originBytes = keep( v, session->origin, WEB_TRANSPORT_MAX_ORIGIN, &session->tooLong );
            break;
        default: break;
    }
    return 0;
}

static int end_headers( nghttp3_conn *, int64_t, int last, void * user, void * )
{
    WebTransport * session = session_of( user );
    session->state = last ? WebTransportState::Ended : WebTransportState::Asked;
    return 0;
}

// QUIC's numbers: the first two bits are the length. 0: it is not all here

static int read_number( const uint8_t * data, int bytes, uint64_t * value )
{
    if ( bytes < 1 )
    {
        return 0;
    }
    const int length = 1 << ( data[0] >> 6 );
    if ( bytes < length )
    {
        return 0;
    }
    *value = data[0] & 63;
    for ( int i = 1; i < length; i++ )
    {
        *value = *value << 8 | data[i];
    }
    return length;
}

void web_transport_hear( WebTransportFarewell * f, const uint8_t * data, size_t bytes )
{
    for ( size_t i = 0; i < bytes && !f->said; i++ )
    {
        if ( !f->inside )
        {
            f->head[f->headBytes++] = data[i];
            uint64_t type = 0;
            const int first = read_number( f->head, f->headBytes, &type );
            if ( !first || !read_number( f->head + first, f->headBytes - first, &f->left ) )
            {
                continue;
            }
            f->headBytes = 0;
            f->at = 0;
            f->farewell = type == CLOSE_SESSION_CAPSULE && f->left >= 4;
            f->inside = f->left > 0;
            continue;
        }
        const uint8_t c = data[i];
        if ( f->farewell && f->at < 4 )
        {
            f->code = f->code << 8 | c;
        }
        else if ( f->farewell && f->whyBytes < WEB_TRANSPORT_MAX_WHY && ( c == ' ' || ( c >= '0' && c <= '9' ) || ( c >= 'A' && c <= 'Z' ) || ( c >= 'a' && c <= 'z' ) ) )
        {
            f->why[f->whyBytes++] = char( c );
        }
        f->at++;
        f->inside = --f->left > 0;
        f->said = f->farewell && !f->inside;
    }
}

static int receive_data( nghttp3_conn *, int64_t stream, const uint8_t * data, size_t bytes, void * user, void * )
{
    WebTransport * session = session_of( user );
    if ( stream == session->stream )
    {
        web_transport_hear( &session->farewell, data, bytes );
    }
    return 0;
}

// The browser's side of the CONNECT ends when its session does

static int end_stream( nghttp3_conn *, int64_t stream, void * user, void * )
{
    WebTransport * session = session_of( user );
    if ( stream == session->stream )
    {
        session->state = WebTransportState::Ended;
    }
    return 0;
}

int web_transport_start( WebTransport * session, ngtcp2_conn * connection, const nghttp3_mem * memory )
{
    nghttp3_callbacks callbacks = {};
    callbacks.begin_headers = begin_headers;
    callbacks.recv_header = receive_header;
    callbacks.end_headers = end_headers;
    callbacks.end_stream = end_stream;
    callbacks.recv_data = receive_data;
    callbacks.recv_settings2 = []( nghttp3_conn *, const nghttp3_proto_settings *, void * user )
    { session_of( user )->settled = true; return 0; };

    // no dynamic table: a browser's headers are then complete in themselves, and cost no memory here
    nghttp3_settings settings;
    nghttp3_settings_default( &settings );
    settings.max_field_section_size = MAX_FIELD_SECTION_BYTES;
    settings.enable_connect_protocol = 1;
    settings.h3_datagram = 1;

    if ( int error = nghttp3_conn_server_new( &session->http, &callbacks, &settings, memory, session ) )
    {
        return error;
    }
    session->state = WebTransportState::Waiting;

    int64_t streams[3];
    for ( int64_t & stream : streams )
    {
        if ( int error = ngtcp2_conn_open_uni_stream( connection, &stream, nullptr ) )
        {
            return error;
        }
    }
    if ( int error = nghttp3_conn_bind_control_stream( session->http, streams[0] ) )
    {
        return error;
    }
    return nghttp3_conn_bind_qpack_streams( session->http, streams[1], streams[2] );
}

void web_transport_stop( WebTransport * session )
{
    if ( session->http )
    {
        nghttp3_conn_del( session->http );
    }
    *session = WebTransport();
}

int web_transport_read( WebTransport * session, ngtcp2_conn * connection, int64_t stream, const uint8_t * data, size_t bytes, bool last, bool more, uint64_t now )
{
    if ( !session->http )
    {
        return NGTCP2_ERR_INTERNAL;
    }
    const nghttp3_ssize used = nghttp3_conn_read_stream2( session->http, stream, data, bytes, last, now );
    if ( used < 0 )
    {
        return int( used );
    }
    if ( !more )
    {
        return 0;
    }
    // What a session's stream carries is dropped, so all of it is used at once
    if ( int error = ngtcp2_conn_extend_max_stream_offset( connection, stream, bytes ) )
    {
        return error;
    }
    ngtcp2_conn_extend_max_offset( connection, bytes );
    return 0;
}

int web_transport_acknowledged( WebTransport * session, int64_t stream, uint64_t bytes )
{
    return session->http ? nghttp3_conn_add_ack_offset( session->http, stream, bytes ) : 0;
}

int web_transport_stream_closed( WebTransport * session, int64_t stream, uint64_t error )
{
    if ( stream == session->stream && session->state != WebTransportState::Refused )
    {
        session->state = WebTransportState::Ended;
    }
    if ( !session->http )
    {
        return 0;
    }
    const int result = nghttp3_conn_close_stream( session->http, stream, error );
    return result == NGHTTP3_ERR_STREAM_NOT_FOUND ? 0 : result;
}

int web_transport_stream_stopped( WebTransport * session, int64_t stream )
{
    if ( stream == session->stream )
    {
        session->state = WebTransportState::Ended;
    }
    return session->http ? nghttp3_conn_shutdown_stream_read( session->http, stream ) : 0;
}

int web_transport_unblock( WebTransport * session, int64_t stream )
{
    return session->http ? nghttp3_conn_unblock_stream( session->http, stream ) : 0;
}

// A session's stream stays open and says nothing more until our farewell, which ends it

static nghttp3_ssize last_words( nghttp3_conn *, int64_t, nghttp3_vec * parts, size_t, uint32_t * flags, void * user, void * )
{
    WebTransport * session = session_of( user );
    if ( !session->lastBytes )
    {
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    parts[0] = { session->last, size_t( session->lastBytes ) };
    *flags |= NGHTTP3_DATA_FLAG_EOF;
    return 1;
}

bool web_transport_close( WebTransport * session, uint32_t code, const char * reason )
{
    if ( !session->http || session->state != WebTransportState::Open || session->lastBytes )
    {
        return false;
    }
    size_t why = strlen( reason );
    why = why < WEB_TRANSPORT_MAX_WHY ? why : WEB_TRANSPORT_MAX_WHY;
    const size_t length = 4 + why;          // both in two bytes, as QUIC writes numbers under 16384
    const uint8_t head[8] = { 0x40 | CLOSE_SESSION_CAPSULE >> 8, CLOSE_SESSION_CAPSULE & 255, uint8_t( 0x40 | length >> 8 ), uint8_t( length ),
                              uint8_t( code >> 24 ), uint8_t( code >> 16 ), uint8_t( code >> 8 ), uint8_t( code ) };
    memcpy( session->last, head, sizeof( head ) );
    memcpy( session->last + sizeof( head ), reason, why );
    session->lastBytes = int( sizeof( head ) + why );
    return nghttp3_conn_resume_stream( session->http, session->stream ) == 0;
}

int web_transport_answer( WebTransport * session, int status )
{
    static const char name[] = ":status", draftName[] = "sec-webtransport-http3-draft", draft[] = "draft02";
    if ( status < 200 || status > 599 )
    {
        status = 500;
    }
    session->status = status;
    snprintf( session->statusText, sizeof( session->statusText ), "%d", status );
    const nghttp3_nv fields[] = {
        { (const uint8_t *) name, (const uint8_t *) session->statusText, sizeof( name ) - 1, 3, NGHTTP3_NV_FLAG_NONE },
        { (const uint8_t *) draftName, (const uint8_t *) draft, sizeof( draftName ) - 1, sizeof( draft ) - 1, NGHTTP3_NV_FLAG_NONE },
    };
    const nghttp3_data_reader open = { last_words };
    if ( status == 200 )
    {
        const uint64_t quarter = uint64_t( session->stream ) / 4;
        const int log = quarter < 64 ? 0 : quarter < 16384      ? 1
                                       : quarter < ( 1u << 30 ) ? 2
                                                                : 3;
        session->prefixBytes = 1 << log;
        for ( int i = 0; i < session->prefixBytes; i++ )
        {
            session->prefix[i] = uint8_t( quarter >> ( 8 * ( session->prefixBytes - 1 - i ) ) );
        }
        session->prefix[0] = uint8_t( session->prefix[0] | ( log << 6 ) );
        session->state = WebTransportState::Open;
        return nghttp3_conn_submit_response( session->http, session->stream, fields, 2, &open );
    }
    session->state = WebTransportState::Refused;
    return nghttp3_conn_submit_response( session->http, session->stream, fields, 1, nullptr );
}

ngtcp2_ssize web_transport_write( WebTransport * session, ngtcp2_conn * connection, ngtcp2_path * path, ngtcp2_pkt_info * info,
                                  uint8_t * packet, size_t capacity, uint64_t now )
{
    for ( ;; )
    {
        int64_t stream = -1;
        int last = 0;
        nghttp3_vec from[8];
        nghttp3_ssize count = 0;
        if ( session->http && ngtcp2_conn_get_max_data_left( connection ) )
        {
            count = nghttp3_conn_writev_stream( session->http, &stream, &last, from, 8 );
            if ( count < 0 )
            {
                return count;
            }
        }
        ngtcp2_vec vectors[8];
        for ( nghttp3_ssize i = 0; i < count; i++ )
        {
            vectors[i] = { from[i].base, from[i].len };
        }

        ngtcp2_ssize taken = -1;
        const uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE | ( last ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0u );
        const ngtcp2_ssize bytes = ngtcp2_conn_writev_stream( connection, path, info, packet, capacity, &taken, flags, stream, vectors, size_t( count ), now );
        if ( taken >= 0 )
        {
            if ( int error = nghttp3_conn_add_write_offset( session->http, stream, size_t( taken ) ) )
            {
                return error;
            }
        }
        switch ( bytes )
        {
            case NGTCP2_ERR_WRITE_MORE:
                continue;

            case NGTCP2_ERR_STREAM_DATA_BLOCKED:
                nghttp3_conn_block_stream( session->http, stream );
                continue;

            case NGTCP2_ERR_STREAM_SHUT_WR:
                nghttp3_conn_shutdown_stream_write( session->http, stream );
                continue;

            default:
                return bytes;
        }
    }
}

int web_transport_datagram_prefix( const WebTransport * session, const uint8_t * data, size_t bytes )
{
    if ( session->state != WebTransportState::Open || bytes < size_t( session->prefixBytes ) )
    {
        return -1;
    }
    // A longer spelling of the same number is legal, and nobody writes it
    return memcmp( data, session->prefix, size_t( session->prefixBytes ) ) == 0 ? session->prefixBytes : -1;
}

uint64_t web_transport_error( int error )
{
    return nghttp3_err_infer_quic_app_error_code( error );
}
