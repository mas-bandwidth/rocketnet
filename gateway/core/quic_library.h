/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_QUIC_LIBRARY_H
#define ROCKETNET_GATEWAY_CORE_QUIC_LIBRARY_H

#include "quic.h"
#include "quic_server.h"

#include <string>
#include <vector>

class GatewayCore;

/*
    QuicServer as the core's QUIC library: the names the two sides know a connection by, and the page's path.

    /game?group=<handle> spends the grant and joins at once. /game alone opens a session that is nobody yet, so
    that a page can try this way beside others and join on the one it likes best, without another handshake. It
    has GATEWAY_HELLO_TIME to join. Two words are the page's to the gateway, before and after, and never go to
    the game server, whose packets begin with no 'N':

        NP and up to 62 bytes       sent back as it is, to measure the way there and back
        NJ and the handle in hex    joins. The answer is NJ and a status in three digits. NJ200: play. Either may be
                                    lost, or there is no place yet: ask again, every 100 ms, until it comes. Packets
                                    for the game may follow at once

    What one who has not joined may cost: a session among GatewayConfig's hellos and hellos_per_address, which are
    no player's places, an answer no larger than its word and out of the spare trains, GATEWAY_WORDS answers, and
    GATEWAY_WORDS_HEARD datagrams of any kind. With one more its session ends.
*/

#define GATEWAY_WORD_BYTES      64
#define GATEWAY_WORDS           32          // answers in the life of a session
#define GATEWAY_WORDS_HEARD     128

class QuicLibrary final : public Quic
{
public:

    // origins are the pages that may play, separated by commas. Null with the reason in error (QUIC_ERROR_BYTES)

    static QuicLibrary * Create( const QuicConfig & config, const QuicCertificate * certificate, const char * origins, PacketIoCore * io, GatewayCore * core, char * error,
                                 void ( *log )( void *, const char * ) = nullptr );
    ~QuicLibrary() override;

    void Receive( const PacketIoDatagram * datagrams, int count, int64_t now ) override;
    int Seal( int connection, const PlayerDatagram * datagrams, int count, uint8_t * out, int capacity, QuicPackets * packets ) override;
    void Close( int connection, int code, const char * reason ) override;
    int64_t Update( int64_t now ) override;

    QuicServer * Server() { return m_server; }

private:

    QuicLibrary() {}
    bool OurOrigin( const char * origin, int bytes ) const;

    struct Names
    {
        QuicSession connection;
        uint64_t session;                   // the core's
        int words;                          // answered
        int heard;                          // datagrams before it joined
        int answer_bytes;                   // the last word's answer, for the next update: ngtcp2 is in the middle of the packet
        uint8_t answer[GATEWAY_WORD_BYTES];
    };
    bool Joined( int place ) const;
    bool Word( int place, const uint8_t * data, int bytes );

    QuicServer * m_server = nullptr;
    PacketIoCore * m_io = nullptr;
    GatewayCore * m_core = nullptr;
    std::vector<Names> m_names;             // by the connection's place
    std::vector<int> m_answers;             // places with an answer to send
    std::vector<std::string> m_origins;
    int64_t m_now = 0;
    int64_t m_arrived = 0;                  // of the datagram being received
};

#endif // ROCKETNET_GATEWAY_CORE_QUIC_LIBRARY_H
