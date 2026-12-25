/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_WEB_TRANSPORT_H
#define ROCKETNET_GATEWAY_CORE_WEB_TRANSPORT_H

#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <stdint.h>

/*
    One WebTransport session over one HTTP/3 connection: for Quic.cpp alone. nghttp3 does HTTP/3. This
    answers the one CONNECT, knows which datagrams are the session's, and when it ends.

    What browsers send is answered as webtransport-go answers it: draft 2 to the final
    names. Streams inside a session are not offered: the page uses datagrams only.
*/

#define WEB_TRANSPORT_MAX_PATH          512
#define WEB_TRANSPORT_MAX_ORIGIN        256
#define WEB_TRANSPORT_MAX_PREFIX        8
#define WEB_TRANSPORT_MAX_WHY           64          // letters of a page's reason that are kept

enum class WebTransportState : uint8_t
{
    None,                                   // before the handshake ends
    Waiting,                                // for the CONNECT
    Asked,                                  // it is there: answer it (web_transport_answer)
    Open,
    Refused,                                // the answer is on its way
    Ended,
};

// What the browser says on the CONNECT's stream once the session is open: capsules, each a type, a length and that
// many bytes. One of them is the page's farewell, a code and a reason

struct WebTransportFarewell
{
    uint8_t head[16];                       // the type and the length, as far as they have come
    int headBytes = 0;
    uint64_t left = 0, at = 0;              // of the capsule's bytes: to come, and here
    bool inside = false, farewell = false;  // a capsule, and it is that one
    bool said = false;
    uint32_t code = 0;
    int whyBytes = 0;
    char why[WEB_TRANSPORT_MAX_WHY + 1] = {};                       // only letters, digits and spaces
};

void web_transport_hear( WebTransportFarewell * farewell, const uint8_t * data, size_t bytes );

struct WebTransport
{
    nghttp3_conn * http = nullptr;
    int64_t stream = -1;                    // the CONNECT's
    WebTransportState state = WebTransportState::None;
    bool connect = false, protocol = false, scheme = false, tooLong = false;
    int status = 0;
    bool settled = false;                   // the browser's settings have come
    char asked[32] = {};                    // its :protocol, for the log
    int pathBytes = 0, originBytes = 0, prefixBytes = 0;
    uint8_t prefix[WEB_TRANSPORT_MAX_PREFIX];                       // begins each of its datagrams
    char path[WEB_TRANSPORT_MAX_PATH], origin[WEB_TRANSPORT_MAX_ORIGIN];
    char statusText[4];
    WebTransportFarewell farewell;
    uint8_t last[8 + 4 + WEB_TRANSPORT_MAX_WHY];                    // our own farewell, a capsule
    int lastBytes = 0;
};

// All return 0, or an ngtcp2 or nghttp3 error for which the connection closes. web_transport_error gives the code
// it closes with

int web_transport_start( WebTransport * session, ngtcp2_conn * connection, const nghttp3_mem * memory );
void web_transport_stop( WebTransport * session );

int web_transport_read( WebTransport * session, ngtcp2_conn * connection, int64_t stream, const uint8_t * data, size_t bytes, bool last, bool more, uint64_t now );      // more: he may send as much again
int web_transport_acknowledged( WebTransport * session, int64_t stream, uint64_t bytes );
int web_transport_stream_closed( WebTransport * session, int64_t stream, uint64_t error );
int web_transport_stream_stopped( WebTransport * session, int64_t stream );
int web_transport_unblock( WebTransport * session, int64_t stream );

int web_transport_answer( WebTransport * session, int status );

// Ends an open session as WebTransport has it: its code and reason, and the end of its stream. The connection must
// stay until the browser has read them. False: there is no open session, or it is ending already

bool web_transport_close( WebTransport * session, uint32_t code, const char * reason );

// ngtcp2_conn_writev_stream with whatever HTTP/3 has to say

ngtcp2_ssize web_transport_write( WebTransport * session, ngtcp2_conn * connection, ngtcp2_path * path, ngtcp2_pkt_info * info,
                                  uint8_t * packet, size_t capacity, uint64_t now );

// the bytes before the session's own data, or -1: not this session's

int web_transport_datagram_prefix( const WebTransport * session, const uint8_t * data, size_t bytes );

uint64_t web_transport_error( int error );

#endif // ROCKETNET_GATEWAY_CORE_WEB_TRANSPORT_H
