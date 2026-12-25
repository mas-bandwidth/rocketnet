/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_CORE_PACKET_STEERING_H
#define ROCKETNET_GATEWAY_CORE_PACKET_STEERING_H

#include <stdint.h>

#if defined( __linux__ )
#include <linux/filter.h>
#endif // #if defined( __linux__ )

/*
    Which core owns a QUIC packet, and which of the core's sockets gets it: the first two bytes of its
    destination connection id, big endian, modulo the number of cores, and the third modulo the sockets
    of each. The client's address plays no part, so a client whose address changes stays on its core, and
    every packet costs the same.

    The kernel runs the rule on each arriving packet, as a classic BPF program on the socket group
    (SO_ATTACH_REUSEPORT_CBPF, which needs no privilege), and packet_steer is the core's part of it for our
    own code. It works because:

    - every connection id we issue comes from packet_steer_connection_id, whatever carries it (the
      handshake, a Retry, NEW_CONNECTION_ID), so it names the core that issued it. Its third byte must be
      spread evenly, random or counted. Which socket it names matters to nobody but the kernel's buffers;
    - the id a client makes up for its first packets is random and at least 8 bytes (RFC 9000 7.2),
      so new connections spread over the cores, and a repeated first packet, or 0-RTT, finds the
      same core.

    A packet too short to hold those three bytes is no QUIC packet. The kernel gives it to a socket by
    its address hash, and that core drops and counts it.
*/

#define PACKET_STEER_NONE               ( -1 )
#define PACKET_STEER_MAX_CORES          256

inline int packet_steer( const uint8_t * data, int bytes, int cores )
{
    if ( bytes < 4 )
    {
        return PACKET_STEER_NONE;
    }

    int offset = 1;

    if ( data[0] & 0x80 )
    {
        // a long header: flags, 4 bytes of version, the id's length, the id
        if ( bytes < 9 || data[5] < 3 )
        {
            return PACKET_STEER_NONE;
        }
        offset = 6;
    }

    return ( ( data[offset] << 8 ) | data[offset + 1] ) % cores;
}

// the first two bytes of a connection id that core issues. random picks among the values that name it

inline void packet_steer_connection_id( uint8_t * connection_id, int core, int cores, uint16_t random )
{
    const int choices = ( 65535 - core ) / cores + 1;
    const int value = core + cores * ( random % choices );
    connection_id[0] = (uint8_t) ( value >> 8 );
    connection_id[1] = (uint8_t) ( value & 0xFF );
}

#if defined( __linux__ )

// packet_steer as classic BPF. The data starts at the UDP payload. The answer is the socket's index in
// the group, which is the order the sockets were bound in; past the last one means the address hash.

#define PACKET_STEER_PROGRAM_LENGTH     21

inline void packet_steer_program( struct sock_filter * program, int cores, int sockets )
{
    const struct sock_filter code[PACKET_STEER_PROGRAM_LENGTH] = {
        /*  0 */ { BPF_LD | BPF_W | BPF_LEN, 0, 0, 0 },
        /*  1 */ { BPF_JMP | BPF_JGE | BPF_K, 0, 18, 4 },           // under 4 bytes: 20
        /*  2 */ { BPF_LD | BPF_B | BPF_ABS, 0, 0, 0 },
        /*  3 */ { BPF_JMP | BPF_JSET | BPF_K, 2, 0, 0x80 },        // a long header: 6
        /*  4 */ { BPF_LDX | BPF_W | BPF_IMM, 0, 0, 1 },            // where the id begins
        /*  5 */ { BPF_JMP | BPF_JA, 0, 0, 5 },                     // 11
        /*  6 */ { BPF_LD | BPF_W | BPF_LEN, 0, 0, 0 },
        /*  7 */ { BPF_JMP | BPF_JGE | BPF_K, 0, 12, 9 },           // under 9 bytes: 20
        /*  8 */ { BPF_LD | BPF_B | BPF_ABS, 0, 0, 5 },
        /*  9 */ { BPF_JMP | BPF_JGE | BPF_K, 0, 10, 3 },           // an id under 3 bytes: 20
        /* 10 */ { BPF_LDX | BPF_W | BPF_IMM, 0, 0, 6 },
        /* 11 */ { BPF_LD | BPF_H | BPF_IND, 0, 0, 0 },
        /* 12 */ { BPF_ALU | BPF_MOD | BPF_K, 0, 0, (uint32_t) cores },
        /* 13 */ { BPF_ALU | BPF_MUL | BPF_K, 0, 0, (uint32_t) sockets },
        /* 14 */ { BPF_ST, 0, 0, 0 },
        /* 15 */ { BPF_LD | BPF_B | BPF_IND, 0, 0, 2 },
        /* 16 */ { BPF_ALU | BPF_MOD | BPF_K, 0, 0, (uint32_t) sockets },
        /* 17 */ { BPF_LDX | BPF_W | BPF_MEM, 0, 0, 0 },
        /* 18 */ { BPF_ALU | BPF_ADD | BPF_X, 0, 0, 0 },
        /* 19 */ { BPF_RET | BPF_A, 0, 0, 0 },
        /* 20 */ { BPF_RET | BPF_K, 0, 0, 0xFFFFFFFFu },
    };

    for ( int i = 0; i < PACKET_STEER_PROGRAM_LENGTH; i++ )
    {
        program[i] = code[i];
    }
}

#endif // #if defined( __linux__ )

#endif // ROCKETNET_GATEWAY_CORE_PACKET_STEERING_H
