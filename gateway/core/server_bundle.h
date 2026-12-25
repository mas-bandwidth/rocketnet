/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_SERVER_BUNDLE_H
#define ROCKETNET_GATEWAY_CORE_SERVER_BUNDLE_H

#include <stdint.h>
#include <string.h>

/*
    What the game server and the gateway say to each other on one machine: packets for several players in
    one loopback datagram of up to 64 KB. The kernel's work is once for each datagram, so this is what
    makes a tick of forty packets for one player, each of its own size, cost one receive and not twenty five.

    It goes both ways. What the server sends the players of one bundle socket in a tick is a bundle or a few.
    What one update of the gateway brought from players is one bundle to the server's usual port, and the
    server knows it by where it comes from: 127.( 64 + core ).255.any is no player's address.

    Nothing else changes. The server knows a player by the address it hears from, 127.( 64 + core ).high.low,
    and the bundle port, whether its packets came alone or in a bundle, and that address says everything here: the core, the player's number ( high.low less 1 ), and
    the bundle socket to use, 127.( 64 + core ).255.( 1 + number % SERVER_BUNDLE_SOCKETS ) at the bundle port.
    A bundle is records, back to back:

        player's number     2 bytes, little endian
        packet's length     2 bytes
        the packet          as it would have gone to the player's own address

    A player's packets of one tick stand together, and in one bundle if they fit. A packet for any other
    address, and any packet at all if the server knows of no bundle port, goes on its own as before: the
    gateway takes both. The gateway takes bundles only from the server's own address and port.

    A record of no bytes from the gateway says that this player has left it, or has been silent for a second. The server then sends him nothing
    until it opens a packet that he sent after the record. The server never sends one. The gateway says it about
    three times in 0.3 s: one may be lost, or overtake his last inputs, which come through another bundle socket.

    There are many sockets because the system limits what one may hold, to a few bundles on many rented machines: 64
    hold two whole ticks of a thousand players at 10 Mbit/s.
*/

#define SERVER_BUNDLE_SOCKETS         64          // for each core of the gateway
#define SERVER_BUNDLE_MAX_BYTES       65000
#define SERVER_BUNDLE_RECORD_BYTES    4

// address and port as numbers. false: not a player of the gateway on this machine

inline bool server_bundle_player( uint32_t address, int * core, int * player )
{
    if ( ( address >> 22 ) != ( 0x7F400000u >> 22 ) || ( address & 0xFFFF ) == 0 || ( address & 0xFF00 ) == 0xFF00 )
    {
        return false;
    }
    *core = (int) ( address >> 16 & 0x3F );
    *player = (int) ( address & 0xFFFF ) - 1;
    return true;
}

// a bundle from the gateway comes from here

inline bool server_bundle_from_gateway( uint32_t address, int * core )
{
    if ( ( address >> 22 ) != ( 0x7F400000u >> 22 ) || ( address & 0xFF00 ) != 0xFF00 )
    {
        return false;
    }
    *core = (int) ( address >> 16 & 0x3F );
    return true;
}

inline uint32_t server_bundle_player_address( int core, int player )
{
    return 0x7F400000u | (uint32_t) core << 16 | (uint32_t) ( player + 1 );
}

inline uint32_t server_bundle_socket_address( int core, int socket )
{
    return 0x7F400000u | (uint32_t) core << 16 | 0xFF00u | (uint32_t) ( socket + 1 );
}

inline void server_bundle_write_record( uint8_t * out, int player, int bytes )
{
    const uint8_t header[SERVER_BUNDLE_RECORD_BYTES] = { (uint8_t) player, (uint8_t) ( player >> 8 ), (uint8_t) bytes, (uint8_t) ( bytes >> 8 ) };
    memcpy( out, header, sizeof( header ) );
}

// The next record at *at. false: the end, or a record that is cut short, which leaves *at before the end

inline bool server_bundle_read( const uint8_t * data, int bytes, int * at, int * player, const uint8_t ** packet, int * packet_bytes )
{
    if ( bytes - *at < SERVER_BUNDLE_RECORD_BYTES )
    {
        return false;
    }
    const uint8_t * header = data + *at;
    const int length = header[2] | header[3] << 8;
    if ( length > bytes - *at - SERVER_BUNDLE_RECORD_BYTES )
    {
        return false;
    }
    *player = header[0] | header[1] << 8;
    *packet = header + SERVER_BUNDLE_RECORD_BYTES;
    *packet_bytes = length;
    *at += SERVER_BUNDLE_RECORD_BYTES + length;
    return true;
}

/*
    The hello. Neither side sends a bundle until the other has said it reads them. One setting, the bundle port,
    turns it on in both programs (--bundle-port, and the server's own setting). A program with the port set always reads bundles; it SENDS them
    only while the other end is confirmed, and plain packets otherwise, so either may start, stop or restart first,
    and a player gets in whatever the other side does.

    A hello is one record, alone in its datagram, for player number 0xFFFF, who cannot exist:

        "RNBH"                          4 bytes
        version of this format          2 bytes, little endian, SERVER_BUNDLE_VERSION
        zero                            2 bytes
        sender's run                    4 bytes, never 0: a new number each time the program starts
        the run it last heard           4 bytes, 0 for none

    The gateway speaks first, for each core: from the core's first bundle socket to the server's own address and port,
    four times a second until the server is confirmed and then once a second. The server answers each from its own
    address and port. The other end is confirmed when a hello of this version carries OUR run, and is lost when three
    seconds pass with none, or when one comes that carries another run than ours or says another version.
*/

#define SERVER_BUNDLE_VERSION         1
#define SERVER_BUNDLE_NOBODY          0xFFFF      // the player number of a hello
#define SERVER_BUNDLE_HELLO_BYTES     16
#define SERVER_BUNDLE_LOST_SECONDS    3

struct ServerBundleHello
{
    int version = SERVER_BUNDLE_VERSION;
    uint32_t run = 0;
    uint32_t heard = 0;
};

inline void server_bundle_put32( uint8_t * out, uint32_t value )
{
    for ( int i = 0; i < 4; ++i )
    {
        out[i] = (uint8_t) ( value >> ( 8 * i ) );
    }
}

inline uint32_t server_bundle_get32( const uint8_t * data )
{
    return (uint32_t) data[0] | (uint32_t) data[1] << 8 | (uint32_t) data[2] << 16 | (uint32_t) data[3] << 24;
}

// the whole datagram, SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES

inline int server_bundle_write_hello( uint8_t * out, const ServerBundleHello & hello )
{
    server_bundle_write_record( out, SERVER_BUNDLE_NOBODY, SERVER_BUNDLE_HELLO_BYTES );
    uint8_t * p = out + SERVER_BUNDLE_RECORD_BYTES;
    memcpy( p, "RNBH", 4 );
    server_bundle_put32( p + 4, (uint32_t) hello.version & 0xFFFF );
    server_bundle_put32( p + 8, hello.run );
    server_bundle_put32( p + 12, hello.heard );
    return SERVER_BUNDLE_RECORD_BYTES + SERVER_BUNDLE_HELLO_BYTES;
}

// false: this datagram is no hello

inline bool server_bundle_read_hello( const uint8_t * data, int bytes, ServerBundleHello * hello )
{
    int at = 0, player = 0, size = 0;
    const uint8_t * p = nullptr;
    if ( !server_bundle_read( data, bytes, &at, &player, &p, &size ) || player != SERVER_BUNDLE_NOBODY || at != bytes ||
         size != SERVER_BUNDLE_HELLO_BYTES || memcmp( p, "RNBH", 4 ) != 0 || !server_bundle_get32( p + 8 ) )
    {
        return false;
    }
    hello->version = p[4] | p[5] << 8;
    hello->run = server_bundle_get32( p + 8 );
    hello->heard = server_bundle_get32( p + 12 );
    return true;
}

// Is the sender of this hello confirmed, for a program whose run is `run`?

inline bool server_bundle_confirms( const ServerBundleHello & hello, uint32_t run )
{
    return hello.version == SERVER_BUNDLE_VERSION && hello.heard == run && run != 0;
}

#endif // ROCKETNET_GATEWAY_CORE_SERVER_BUNDLE_H
