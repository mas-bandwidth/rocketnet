/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_QUIC_H
#define ROCKETNET_GATEWAY_CORE_QUIC_H

#include "packet_io.h"

/*
    Where the QUIC library goes: one of these per core, over a library that does no I/O and reads no clock.
    The core (gateway_core.h) calls these. What the library learns it says through GatewayCore's Hello,
    Join, FromPlayer and Gone, from inside Receive or Update.

    - connection is the library's own number for a connection. A session is the core's, from Hello.
    - Receive and Close write nothing. Seal writes what the game sent. Update writes everything else the library has
      to say: handshakes, acknowledgements, closes. It writes with packet_io_begin, for the player's seat
      if it has one (GatewayCore::Seat) and for PACKET_IO_NO_OWNER if not.
    - Nothing here slows down for loss, or holds a datagram back. The game decides what to send and when.
    - now is CLOCK_MONOTONIC in nanoseconds, and so is the time of a train. A datagram's arrived is the
      kernel's own: hand it to FromPlayer as it came.
*/

struct PlayerDatagram
{
    const uint8_t * data;
    int bytes;
};

struct QuicPackets
{
    PacketIoAddress to;
    int bytes;
    int segment_bytes;                      // all the packets but the last
};

class Quic
{
public:

    virtual ~Quic() {}

    // everything one update brought from clients, in order. Decrypt in place

    virtual void Receive( const PacketIoDatagram * datagrams, int count, int64_t now ) = 0;

    // Datagrams for a player that came together, in order. Writes them as packets, back to back, into out: a
    // datagram in one packet, as many from the first on as one train can hold. Returns how many it took,
    // and is called again for the rest. 0: the connection cannot take the first

    virtual int Seal( int connection, const PlayerDatagram * datagrams, int count, uint8_t * out, int capacity, QuicPackets * packets ) = 0;

    // The core is done with the connection and has forgotten it. May come from inside a call the library is
    // making for that connection. code and reason are the WebTransport session's

    virtual void Close( int connection, int code, const char * reason ) = 0;

    // timers, and what there is to send. Returns the nanoseconds until it wants to be called again

    virtual int64_t Update( int64_t now ) = 0;
};

#endif // ROCKETNET_GATEWAY_CORE_QUIC_H
