/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_TEST_QUIC_TEST_CLIENT_H
#define ROCKETNET_GATEWAY_TEST_QUIC_TEST_CLIENT_H

// A browser's half of the connection, for tests: ngtcp2 and nghttp3 as a client. It takes and gives packets.

#include "web_transport.h"

#include <arpa/inet.h>
#include <deque>
#include <functional>
#include <netinet/in.h>
#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_boringssl.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>

struct QuicTestClient
{
    ngtcp2_conn * conn = nullptr;
    nghttp3_conn * http = nullptr;
    bool settled = false;                   // the server's settings have come
    SSL_CTX * context = nullptr;
    SSL * ssl = nullptr;
    ngtcp2_crypto_conn_ref ref;
    sockaddr_in from = {}, to = {};          // from is what the server sees
    sockaddr_in local = {};
    int64_t now = 0, stream = -1;
    std::string path = "/game?group=0", origin = "https://play.test", method = "CONNECT", protocol = "webtransport";
    int status = 0, error = 0, retries = 0;
    bool asked = false, sessionEnded = false;
    WebTransportFarewell farewell;          // the server's
    uint64_t receivedAfter = 0;             // datagrams that came later than that
    uint8_t prefix = 0;
    uint8_t certificate[32] = {};
    std::function<void( const uint8_t *, size_t )> datagram = []( const uint8_t *, size_t ) {};
    uint64_t received = 0;
    std::string capsules;                   // said last
    int signers = 0;                        // sent with the certificate

    static QuicTestClient * of( void * user ) { return static_cast<QuicTestClient *>( user ); }

    QuicTestClient( uint32_t address, uint16_t port, int64_t time, size_t largest = 1452, const char * name = nullptr, size_t idBytes = 0 )
    {
        now = time;
        from.sin_family = to.sin_family = AF_INET;
        from.sin_addr.s_addr = htonl( address );
        from.sin_port = htons( port );
        to.sin_addr.s_addr = htonl( 0x0A000001 );
        to.sin_port = htons( 443 );
        local = from;

        context = SSL_CTX_new( TLS_client_method() );
        ngtcp2_crypto_boringssl_configure_client_context( context );
        SSL_CTX_set1_groups_list( context, "X25519MLKEM768:X25519" );
        SSL_CTX_set_verify( context, SSL_VERIFY_NONE, nullptr );

        ngtcp2_callbacks callbacks = {};
        callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
        callbacks.recv_retry = []( ngtcp2_conn * c, const ngtcp2_pkt_hd * header, void * user )
        { of( user )->retries++; return ngtcp2_crypto_recv_retry_cb( c, header, user ); };
        callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
        callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
        callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
        callbacks.update_key = ngtcp2_crypto_update_key_cb;
        callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        callbacks.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
        callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        callbacks.rand = []( uint8_t * bytes, size_t number, const ngtcp2_rand_ctx * )
        { RAND_bytes( bytes, number ); };
        callbacks.get_new_connection_id2 = []( ngtcp2_conn *, ngtcp2_cid * id, ngtcp2_stateless_reset_token * token, size_t bytes, void * )
        {
            RAND_bytes( id->data, bytes );
            id->datalen = bytes;
            RAND_bytes( token->data, sizeof( token->data ) );
            return 0;
        };
        callbacks.recv_stream_data = []( ngtcp2_conn * c, uint32_t flags, int64_t id, uint64_t, const uint8_t * data, size_t bytes, void * user, void * )
        {
            const nghttp3_ssize used = nghttp3_conn_read_stream2( of( user )->http, id, data, bytes, flags & NGTCP2_STREAM_DATA_FLAG_FIN, uint64_t( of( user )->now ) );
            if ( used < 0 )
            {
                return int( NGTCP2_ERR_CALLBACK_FAILURE );
            }
            ngtcp2_conn_extend_max_stream_offset( c, id, bytes );
            ngtcp2_conn_extend_max_offset( c, bytes );
            return 0;
        };
        callbacks.acked_stream_data_offset = []( ngtcp2_conn *, int64_t id, uint64_t, uint64_t bytes, void * user, void * )
        { nghttp3_conn_add_ack_offset( of( user )->http, id, bytes ); return 0; };
        callbacks.stream_close = []( ngtcp2_conn *, uint32_t, int64_t id, uint64_t code, void * user, void * )
        {
            of( user )->sessionEnded |= id == of( user )->stream;
            nghttp3_conn_close_stream( of( user )->http, id, code );
            return 0;
        };
        callbacks.recv_datagram = []( ngtcp2_conn *, uint32_t, const uint8_t * data, size_t bytes, void * user )
        {
            of( user )->received++;
            of( user )->receivedAfter += of( user )->farewell.said;
            if ( bytes && data[0] == of( user )->prefix )
            {
                of( user )->datagram( data + 1, bytes - 1 );
            }
            return 0;
        };

        ngtcp2_settings settings;
        ngtcp2_settings_default( &settings );
        settings.initial_ts = uint64_t( now );
        settings.max_tx_udp_payload_size = largest;
        ngtcp2_transport_params params;
        ngtcp2_transport_params_default( &params );
        params.initial_max_data = 1 << 20;
        params.initial_max_stream_data_bidi_local = params.initial_max_stream_data_uni = 1 << 16;
        params.initial_max_streams_uni = 10;
        params.max_datagram_frame_size = 65535;
        params.max_idle_timeout = 30 * NGTCP2_SECONDS;
        ngtcp2_cid destination, source;
        destination.datalen = 8;
        source.datalen = idBytes;                    // 0, as Chrome
        RAND_bytes( source.data, idBytes );
        RAND_bytes( destination.data, 8 );
        const ngtcp2_path p = route();
        ngtcp2_conn_client_new( &conn, &destination, &source, &p, NGTCP2_PROTO_VER_V1, &callbacks, &settings, &params, nullptr, this );
        ssl = SSL_new( context );
        ref = { []( ngtcp2_crypto_conn_ref * r )
                { return of( r->user_data )->conn; }, this };
        SSL_set_app_data( ssl, &ref );
        if ( name )
        {
            SSL_set_tlsext_host_name( ssl, name );
        }
        SSL_set_connect_state( ssl );
        SSL_set_alpn_protos( ssl, (const uint8_t *) "\2h3", 3 );
        ngtcp2_conn_set_tls_native_handle( conn, ssl );
        start_http();
    }

    ~QuicTestClient()
    {
        nghttp3_conn_del( http );
        ngtcp2_conn_del( conn );
        SSL_free( ssl );
        SSL_CTX_free( context );
    }

    QuicTestClient( const QuicTestClient & ) = delete;
    QuicTestClient & operator=( const QuicTestClient & ) = delete;

    ngtcp2_path route()
    {
        return { { (ngtcp2_sockaddr *) &local, sizeof( local ) }, { (ngtcp2_sockaddr *) &to, sizeof( to ) }, nullptr };
    }

    static nghttp3_nv field( const char * name, const std::string & value )
    {
        return { (const uint8_t *) name, (const uint8_t *) value.data(), strlen( name ), value.size(), NGHTTP3_NV_FLAG_NONE };
    }

    void start_http()
    {
        nghttp3_callbacks callbacks = {};
        callbacks.recv_header = []( nghttp3_conn *, int64_t, int32_t token, nghttp3_rcbuf *, nghttp3_rcbuf * value, uint8_t, void * user, void * )
        {
            if ( token == NGHTTP3_QPACK_TOKEN__STATUS )
            {
                of( user )->status = atoi( std::string( (const char *) nghttp3_rcbuf_get_buf( value ).base, 3 ).c_str() );
            }
            return 0;
        };
        callbacks.recv_settings2 = []( nghttp3_conn *, const nghttp3_proto_settings *, void * user )
        { of( user )->settled = true; return 0; };
        callbacks.recv_data = []( nghttp3_conn *, int64_t id, const uint8_t * data, size_t bytes, void * user, void * )
        {
            if ( id == of( user )->stream )
            {
                web_transport_hear( &of( user )->farewell, data, bytes );
            }
            return 0;
        };
        nghttp3_settings settings;
        nghttp3_settings_default( &settings );
        settings.h3_datagram = 1;
        nghttp3_conn_client_new( &http, &callbacks, &settings, nullptr, this );
    }

    void ask()
    {
        asked = true;
        int64_t control, encoder, decoder;
        ngtcp2_conn_open_uni_stream( conn, &control, nullptr );
        ngtcp2_conn_open_uni_stream( conn, &encoder, nullptr );
        ngtcp2_conn_open_uni_stream( conn, &decoder, nullptr );
        nghttp3_conn_bind_control_stream( http, control );
        nghttp3_conn_bind_qpack_streams( http, encoder, decoder );
        ngtcp2_conn_open_bidi_stream( conn, &stream, nullptr );
        prefix = uint8_t( stream / 4 );

        static const std::string scheme = "https", authority = "10.0.0.1:443", one = "1";
        std::vector<nghttp3_nv> fields = { field( ":method", method ), field( ":scheme", scheme ), field( ":authority", authority ), field( ":path", path ) };
        if ( !protocol.empty() )
        {
            fields.push_back( field( ":protocol", protocol ) );
        }
        if ( !origin.empty() )
        {
            fields.push_back( field( "origin", origin ) );
        }
        fields.push_back( field( "sec-webtransport-http3-draft02", one ) );
        const nghttp3_data_reader open = { []( nghttp3_conn *, int64_t, nghttp3_vec * v, size_t, uint32_t * flags, void * user, void * )
                                           {
                                               QuicTestClient * client = of( user );
                                               if ( client->capsules.empty() )
                                               {
                                                   return nghttp3_ssize( NGHTTP3_ERR_WOULDBLOCK );
                                               }
                                               v[0] = { (uint8_t *) client->capsules.data(), client->capsules.size() };
                                               *flags = NGHTTP3_DATA_FLAG_EOF;
                                               return nghttp3_ssize( 1 );
                                           } };
        nghttp3_conn_submit_request( http, stream, fields.data(), fields.size(), protocol.empty() ? nullptr : &open, nullptr );
    }

    void leave( const std::string & last )      // as a page's close(), with these capsules
    {
        capsules = last;
        nghttp3_conn_resume_stream( http, stream );
    }

    void receive( const uint8_t * data, size_t bytes )
    {
        if ( error )
        {
            return;
        }
        const ngtcp2_path p = route();
        const ngtcp2_pkt_info info = {};
        std::vector<uint8_t> copy( data, data + bytes );
        error = ngtcp2_conn_read_pkt( conn, &p, &info, copy.data(), copy.size(), uint64_t( now ) );
        if ( !asked && settled && ngtcp2_conn_get_handshake_completed( conn ) )         // Chrome waits for the settings too
        {
            X509 * x509 = SSL_get_peer_certificate( ssl );
            uint8_t * der = nullptr;
            const int size = i2d_X509( x509, &der );
            SHA256( der, size_t( size ), certificate );
            signers = int( sk_X509_num( SSL_get_peer_full_cert_chain( ssl ) ) ) - 1;
            OPENSSL_free( der );
            X509_free( x509 );
            ask();
        }
    }

    // everything it has to send now, one datagram first if given

    void write( const std::function<void( const uint8_t *, size_t )> & out, const std::string * payload = nullptr )
    {
        uint8_t packet[1500];
        ngtcp2_path_storage p;
        ngtcp2_pkt_info info;
        if ( !error && ngtcp2_conn_get_expiry2( conn ) <= uint64_t( now ) )
        {
            error = ngtcp2_conn_handle_expiry( conn, uint64_t( now ) );
        }
        while ( payload && !error )
        {
            const std::string framed = std::string( 1, char( prefix ) ) + *payload;
            const ngtcp2_vec v = { (uint8_t *) framed.data(), framed.size() };
            int accepted = 0;
            ngtcp2_path_storage_zero( &p );
            const ngtcp2_ssize bytes = ngtcp2_conn_writev_datagram( conn, &p.path, &info, packet, sizeof( packet ), &accepted, 0, 0, &v, 1, uint64_t( now ) );
            if ( bytes > 0 )
            {
                out( packet, size_t( bytes ) );
            }
            if ( bytes <= 0 || accepted )
            {
                break;
            }
        }
        while ( !error )
        {
            int64_t id = -1;
            int last = 0;
            nghttp3_vec from_http[8];
            nghttp3_ssize number = http ? nghttp3_conn_writev_stream( http, &id, &last, from_http, 8 ) : 0;
            ngtcp2_vec v[8];
            for ( nghttp3_ssize i = 0; i < number; i++ )
            {
                v[i] = { from_http[i].base, from_http[i].len };
            }
            ngtcp2_ssize taken = -1;
            ngtcp2_path_storage_zero( &p );
            const ngtcp2_ssize bytes = ngtcp2_conn_writev_stream( conn, &p.path, &info, packet, sizeof( packet ), &taken,
                                                                  NGTCP2_WRITE_STREAM_FLAG_MORE | ( last ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0u ), id, v, size_t( number ), uint64_t( now ) );
            if ( taken >= 0 )
            {
                nghttp3_conn_add_write_offset( http, id, size_t( taken ) );
            }
            if ( bytes == NGTCP2_ERR_WRITE_MORE )
            {
                continue;
            }
            if ( bytes < 0 )
            {
                error = int( bytes );
            }
            if ( bytes <= 0 )
            {
                break;
            }
            out( packet, size_t( bytes ) );
        }
    }

    void moveTo( uint16_t port )                // as a home router does: the client does not know
    {
        from.sin_port = htons( port );
    }

    void close( const std::function<void( const uint8_t *, size_t )> & out )
    {
        uint8_t packet[1500];
        ngtcp2_ccerr reason;
        ngtcp2_ccerr_default( &reason );
        const ngtcp2_ssize bytes = ngtcp2_conn_write_connection_close( conn, nullptr, nullptr, packet, sizeof( packet ), &reason, uint64_t( now ) );
        if ( bytes > 0 )
        {
            out( packet, size_t( bytes ) );
        }
        error = NGTCP2_ERR_CLOSING;
    }
};

#endif // ROCKETNET_GATEWAY_TEST_QUIC_TEST_CLIENT_H
