/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_GATEWAY_TEST_FUZZ_SEAL_H
#define ROCKETNET_GATEWAY_TEST_FUZZ_SEAL_H

#include <ngtcp2/ngtcp2.h>

// What a hostile client needs of ngtcp2's insides: to seal any bytes at all as one of its packets.

#if defined( __cplusplus )
extern "C"
{
#endif // #if defined( __cplusplus )

enum
{
    FuzzLevel_Initial,
    FuzzLevel_Handshake,
    FuzzLevel_Game
};

// The packet's bytes, or 0: there are no keys of that level now, or no room. Each has the next number, and skip more

size_t fuzz_seal( ngtcp2_conn * conn, int level, uint64_t skip, int other_key, const uint8_t * token, size_t token_bytes,
                  const uint8_t * payload, size_t payload_bytes, uint8_t * out, size_t capacity );

// the next key, if it may have one now

void fuzz_new_key( ngtcp2_conn * conn, uint64_t now );

// what the client has already said on a stream

uint64_t fuzz_stream_sent( ngtcp2_conn * conn, int64_t stream );

// the client's TLS hello, once it has written its first packet. Returns its bytes, at most capacity

size_t fuzz_hello( ngtcp2_conn * conn, uint8_t * out, size_t capacity );

#if defined( __cplusplus )
}
#endif // #if defined( __cplusplus )

#endif // ROCKETNET_GATEWAY_TEST_FUZZ_SEAL_H
