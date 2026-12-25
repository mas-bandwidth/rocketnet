/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_TEST_PLAIN_QUIC_H
#define ROCKETNET_GATEWAY_TEST_PLAIN_QUIC_H

#include "../core/gateway_core.h"
#include "../core/packet_steering.h"

#include <string.h>
#include <vector>

/*
    A stand-in for the QUIC library, for tests and load runs: its shape and its sizes, and no secrets.

        client to gateway   C0 version(4) 8 id(8) query         a CONNECT, repeated until answered
                            40 id(8) datagram                   id is the gateway's from then on
                            40 id(8) and nothing                goodbye
        gateway to client   C0 version(4) 8 id(8) status(2)     the gateway's id for the connection
                            40 id(8) length(2) datagram .. tag(16)

    A datagram costs 27 bytes, about what QUIC and WebTransport add. The id is the slot of the connection
    behind the two bytes that steer it, and a check that it is still the same one.
*/

#define PLAIN_LONG_BYTES        14
#define PLAIN_SHORT_BYTES       9
#define PLAIN_TAG_BYTES         16
#define PLAIN_FRAME_BYTES       2

class PlainQuic : public Quic
{
public:

    PlainQuic( GatewayCore * core, PacketIoCore * io, int index, int cores, int connections ) : m_core( core ), m_io( io ), m_index( index ), m_cores( cores )
    {
        m_connections.resize( (size_t) connections );
        for ( int i = connections - 1; i >= 0; i-- )
        {
            m_free.push_back( i );
        }
    }

    int closes[2] = {};                     // by code

    void Receive( const PacketIoDatagram * datagrams, int count, int64_t ) override
    {
        for ( int i = 0; i < count; i++ )
        {
            const PacketIoDatagram & d = datagrams[i];
            if ( d.data[0] & 0x80 )
            {
                Connect( d );
            }
            else if ( d.bytes >= PLAIN_SHORT_BYTES )
            {
                const int c = Lookup( d.data + 1 );
                if ( c < 0 )
                {
                    continue;
                }
                m_connections[(size_t) c].from = *d.from;       // a client may change address
                if ( d.bytes == PLAIN_SHORT_BYTES )
                {
                    const uint64_t session = m_connections[(size_t) c].session;
                    Free( c );
                    m_core->Gone( session );
                }
                else
                {
                    m_core->FromPlayer( m_connections[(size_t) c].session, d.data + PLAIN_SHORT_BYTES, d.bytes - PLAIN_SHORT_BYTES, d.arrived );
                }
            }
        }
    }

    // A packet is frames of a length and that much data, zeros after the last. pad: what is this much shorter than
    // the train's first is filled up to it. share: small datagrams go into one packet together

    int pad = 64;
    bool share = false;

    int Seal( int connection, const PlayerDatagram * datagrams, int count, uint8_t * out, int capacity, QuicPackets * packets ) override
    {
        const Connection & c = m_connections[(size_t) connection];
        const int around = PLAIN_SHORT_BYTES + PLAIN_TAG_BYTES;
        const int stride = datagrams[0].bytes + PLAIN_FRAME_BYTES + around;
        int taken = 0;
        int written = 0;
        for ( int number = 0; taken < count && number < PACKET_IO_MAX_TRAIN_PACKETS && written + stride <= capacity; number++ )
        {
            if ( datagrams[taken].bytes + PLAIN_FRAME_BYTES + around > stride )
            {
                break;
            }
            uint8_t * packet = out + written;
            packet[0] = 0x40;
            memcpy( packet + 1, c.id, 8 );
            int at = PLAIN_SHORT_BYTES;
            do
            {
                const PlayerDatagram & d = datagrams[taken++];
                const uint16_t length = (uint16_t) d.bytes;
                memcpy( packet + at, &length, 2 );
                memcpy( packet + at + 2, d.data, (size_t) d.bytes );
                at += PLAIN_FRAME_BYTES + d.bytes;
            } while ( share && taken < count && at + datagrams[taken].bytes + PLAIN_FRAME_BYTES + PLAIN_TAG_BYTES <= stride );
            const int whole = stride - PLAIN_TAG_BYTES;
            const bool last = at < whole && ( whole - at > pad || taken == count );
            if ( !last )
            {
                memset( packet + at, 0, (size_t) ( whole - at ) );
                at = whole;
            }
            memset( packet + at, 0xAA, PLAIN_TAG_BYTES );
            written += at + PLAIN_TAG_BYTES;
            if ( last )
            {
                break;
            }
        }
        *packets = { c.from, written, stride };
        return taken;
    }

    void Close( int connection, int code, const char * ) override
    {
        closes[code != 0]++;
        Free( connection );
    }

    int64_t Update( int64_t now ) override
    {
        for ( const Answer & answer : m_answers )
        {
            PacketIoTrain train;
            if ( !packet_io_begin( m_io, PacketIoChannelName_Public, PACKET_IO_NO_OWNER, &train ) )
            {
                break;
            }
            uint8_t * out = train.data;
            const uint8_t header[6] = { 0xC0, 0, 0, 0, 1, 8 };
            memcpy( out, header, 6 );
            memcpy( out + 6, answer.id, 8 );
            memcpy( out + PLAIN_LONG_BYTES, &answer.status, 2 );
            packet_io_commit( m_io, &train, answer.to, PLAIN_LONG_BYTES + 2, PLAIN_LONG_BYTES + 2, now );
        }
        m_answers.clear();
        return 1000000000;
    }

private:

    struct Connection
    {
        bool used = false;
        uint8_t id[8] = {};
        PacketIoAddress from = {};
        uint64_t session = 0;
    };

    struct Answer
    {
        PacketIoAddress to;
        uint8_t id[8];
        uint16_t status;
    };

    int Lookup( const uint8_t * id ) const
    {
        const size_t c = (size_t) id[3] << 8 | id[2];
        return c < m_connections.size() && m_connections[c].used && memcmp( m_connections[c].id, id, 8 ) == 0 ? (int) c : -1;
    }

    void Free( int c )
    {
        m_connections[(size_t) c].used = false;
        m_free.push_back( c );
    }

    void Reply( const PacketIoAddress & to, const uint8_t * id, int status )
    {
        Answer answer;
        answer.to = to;
        memcpy( answer.id, id, 8 );
        answer.status = (uint16_t) status;
        m_answers.push_back( answer );
    }

    void Connect( const PacketIoDatagram & d )
    {
        if ( d.bytes < PLAIN_LONG_BYTES || d.data[5] != 8 )
        {
            return;
        }

        // the answer was lost, or is on its way

        for ( const Connection & c : m_connections )
        {
            if ( c.used && packet_io_same_address( c.from, *d.from ) )
            {
                Reply( *d.from, c.id, 200 );
                return;
            }
        }
        if ( m_free.empty() )
        {
            return;
        }
        const int c = m_free.back();
        m_free.pop_back();
        Connection * connection = &m_connections[(size_t) c];
        connection->used = true;
        connection->from = *d.from;
        m_serial++;
        packet_steer_connection_id( connection->id, m_index, m_cores, (uint16_t) m_serial );
        connection->id[2] = (uint8_t) c;              // counted, so it spreads over the sockets
        connection->id[3] = (uint8_t) ( c >> 8 );
        memcpy( connection->id + 4, &m_serial, 4 );
        connection->session = m_core->Hello( c, *d.from );
        const int status = connection->session == GATEWAY_NO_SESSION ? 0 : m_core->Join( connection->session, (const char *) d.data + PLAIN_LONG_BYTES, (size_t) ( d.bytes - PLAIN_LONG_BYTES ), true );
        Reply( *d.from, connection->id, status );
        if ( status != 200 )
        {
            if ( connection->session != GATEWAY_NO_SESSION )
            {
                m_core->Gone( connection->session );
            }
            Free( c );
        }
    }

    GatewayCore * m_core;
    PacketIoCore * m_io;
    int m_index;
    int m_cores;
    uint32_t m_serial = 0;
    std::vector<Connection> m_connections;
    std::vector<int> m_free;
    std::vector<Answer> m_answers;
};

#endif // ROCKETNET_GATEWAY_TEST_PLAIN_QUIC_H
