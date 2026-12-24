/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_AEAD_H
#define ROCKETNET_SDK_ROCKETNET_AEAD_H

// The packet AEAD: ChaCha20-Poly1305 as RFC 8439 has it, one call to seal and one to open.
//
// libsodium does the work, except in a build for arm64 that is given AWS-LC's source (ROCKETNET_AWS_LC_DIR in CMakeLists.txt,
// docs/BUILDING.md): the vendored libsodium has vector code for x86 only, and in portable C ChaCha20 is most of what a packet
// costs. The bytes are the same either way. The assembly does all of the arithmetic. What is here is what AWS-LC's own
// e_chacha20poly1305.c does around it: fill in the key and nonce, compare the tag in constant time.

#include <sodium.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef ROCKETNET_AWS_LC_AEAD
#define ROCKETNET_AWS_LC_AEAD 0
#endif // #ifndef ROCKETNET_AWS_LC_AEAD

#define ROCKETNET_AEAD_KEY_BYTES 32
#define ROCKETNET_AEAD_NONCE_BYTES 12
#define ROCKETNET_AEAD_TAG_BYTES 16

// out has room for bytes + ROCKETNET_AEAD_TAG_BYTES, and is data itself or does not overlap it

static inline void rocketnet_aead_seal_sodium( uint8_t * out, const uint8_t * data, size_t bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    crypto_aead_chacha20poly1305_ietf_encrypt( out, NULL, data, bytes, ad, ad_bytes, NULL, nonce, key );
}

// sealed_bytes counts the tag. out has room for the rest, and is sealed itself or does not overlap it.
// False, and nothing of the packet in out, unless the tag is right

static inline bool rocketnet_aead_open_sodium( uint8_t * out, const uint8_t * sealed, size_t sealed_bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    return crypto_aead_chacha20poly1305_ietf_decrypt( out, NULL, NULL, sealed, sealed_bytes, ad, ad_bytes, nonce, key ) == 0;
}

// Memory Sanitizer cannot see what assembly writes, so AWS-LC leaves its assembly out there (openssl/target.h)

#if defined( __has_feature )
#if __has_feature( memory_sanitizer )
#undef ROCKETNET_AWS_LC_AEAD
#define ROCKETNET_AWS_LC_AEAD 0
#endif // #if __has_feature( memory_sanitizer )
#endif // #if defined( __has_feature )

#if ROCKETNET_AWS_LC_AEAD && defined( __aarch64__ )

#define ROCKETNET_AEAD_NAME "AWS-LC arm64"

// crypto/cipher_extra/internal.h in AWS-LC

union rocketnet_aws_lc_open_data_t
{
    struct
    {
        alignas( 16 ) uint8_t key[ROCKETNET_AEAD_KEY_BYTES];
        uint32_t counter;
        uint8_t nonce[ROCKETNET_AEAD_NONCE_BYTES];
    } in;
    uint8_t tag[ROCKETNET_AEAD_TAG_BYTES];
};

union rocketnet_aws_lc_seal_data_t
{
    struct
    {
        alignas( 16 ) uint8_t key[ROCKETNET_AEAD_KEY_BYTES];
        uint32_t counter;
        uint8_t nonce[ROCKETNET_AEAD_NONCE_BYTES];
        const uint8_t * extra_ciphertext;
        size_t extra_ciphertext_bytes;
    } in;
    uint8_t tag[ROCKETNET_AEAD_TAG_BYTES];
};

static_assert( sizeof( rocketnet_aws_lc_open_data_t ) == 48, "the layout chacha20_poly1305_open reads" );
static_assert( sizeof( rocketnet_aws_lc_seal_data_t ) == 64, "the layout chacha20_poly1305_seal reads" );

extern "C" void chacha20_poly1305_seal( uint8_t * out, const uint8_t * data, size_t bytes, const uint8_t * ad, size_t ad_bytes, rocketnet_aws_lc_seal_data_t * seal );
extern "C" void chacha20_poly1305_open( uint8_t * out, const uint8_t * sealed, size_t bytes, const uint8_t * ad, size_t ad_bytes, rocketnet_aws_lc_open_data_t * open );

static inline void rocketnet_aead_seal( uint8_t * out, const uint8_t * data, size_t bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    rocketnet_aws_lc_seal_data_t seal;
    memcpy( seal.in.key, key, sizeof( seal.in.key ) );
    seal.in.counter = 0;
    memcpy( seal.in.nonce, nonce, sizeof( seal.in.nonce ) );
    seal.in.extra_ciphertext = NULL;
    seal.in.extra_ciphertext_bytes = 0;
    chacha20_poly1305_seal( out, data, bytes, ad, ad_bytes, &seal );
    memcpy( out + bytes, seal.tag, sizeof( seal.tag ) );
    sodium_memzero( &seal, sizeof( seal ) );
}

// The assembly decrypts while it authenticates. Up to two ChaCha20 blocks it does both in less time than libsodium takes to
// authenticate alone. Past that a forged packet would cost more to refuse than it does with libsodium, so libsodium opens those.
// What a server receives is nearly all below it

#define ROCKETNET_AWS_LC_OPEN_MAX_BYTES 128

static inline bool rocketnet_aead_open( uint8_t * out, const uint8_t * sealed, size_t sealed_bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    if ( sealed_bytes < ROCKETNET_AEAD_TAG_BYTES || sealed_bytes > ROCKETNET_AWS_LC_OPEN_MAX_BYTES + ROCKETNET_AEAD_TAG_BYTES )
    {
        return rocketnet_aead_open_sodium( out, sealed, sealed_bytes, ad, ad_bytes, nonce, key );
    }

    const size_t bytes = sealed_bytes - ROCKETNET_AEAD_TAG_BYTES;

    rocketnet_aws_lc_open_data_t open;
    memcpy( open.in.key, key, sizeof( open.in.key ) );
    open.in.counter = 0;
    memcpy( open.in.nonce, nonce, sizeof( open.in.nonce ) );
    chacha20_poly1305_open( out, sealed, bytes, ad, ad_bytes, &open );
    const bool authentic = crypto_verify_16( open.tag, sealed + bytes ) == 0;
    sodium_memzero( &open, sizeof( open ) );

    if ( !authentic && bytes > 0 )
    {
        memset( out, 0, bytes );
    }
    return authentic;
}

#else // #if ROCKETNET_AWS_LC_AEAD && defined( __aarch64__ )

#define ROCKETNET_AEAD_NAME "libsodium"

static inline void rocketnet_aead_seal( uint8_t * out, const uint8_t * data, size_t bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    rocketnet_aead_seal_sodium( out, data, bytes, ad, ad_bytes, nonce, key );
}

static inline bool rocketnet_aead_open( uint8_t * out, const uint8_t * sealed, size_t sealed_bytes, const uint8_t * ad, size_t ad_bytes, const uint8_t * nonce, const uint8_t * key )
{
    return rocketnet_aead_open_sodium( out, sealed, sealed_bytes, ad, ad_bytes, nonce, key );
}

#endif // #else // #if ROCKETNET_AWS_LC_AEAD && defined( __aarch64__ )

#endif // ROCKETNET_SDK_ROCKETNET_AEAD_H
