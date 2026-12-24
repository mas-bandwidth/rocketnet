/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The packet cipher (sdk/rocketnet_aead.h) against libsodium, whichever of the
// two this build seals with: the same bytes for every size a packet can have, in
// place and not, and nothing that was changed opens or leaves plaintext behind.
// The packets are made by the library's own writers, so a build that links
// AWS-LC's assembly is tested through the calls that use it.

#include "test_unit_registry.h"

#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_constants.h"
#include "../sdk/rocketnet_internal.h"
#include "../sdk/rocketnet_protocol.h"
#include "../sdk/rocketnet_wire.h"

#include <sodium.h>

#include <stdint.h>
#include <string.h>

#define check rocketnet_unit_check

#if ROCKETNET_DEV // rocketnet_test_packet_aead is the development library's

// RFC 8439 section 2.8.2

static void test_packet_aead_rfc_8439_vector()
{
    uint8_t key[32];
    for ( int i = 0; i < 32; i++ )
    {
        key[i] = (uint8_t) ( 0x80 + i );
    }
    const uint8_t nonce[12] = { 0x07, 0, 0, 0, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47 };
    const uint8_t ad[12] = { 0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7 };
    const char * text = "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the future, sunscreen would be it.";
    const uint8_t first[16] = { 0xd3, 0x1a, 0x8d, 0x34, 0x64, 0x8e, 0x60, 0xdb, 0x7b, 0x86, 0xaf, 0xbc, 0x53, 0xef, 0x7e, 0xc2 };
    const uint8_t tag[16] = { 0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a, 0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91 };

    uint8_t sealed[256];
    const int bytes = (int) strlen( text );
    check( rocketnet_test_packet_aead( true, sealed, (const uint8_t *) text, bytes, ad, 12, nonce, key ) );
    check( memcmp( sealed, first, 16 ) == 0 );
    check( memcmp( sealed + bytes, tag, 16 ) == 0 );
    uint8_t opened[256];
    check( rocketnet_test_packet_aead( false, opened, sealed, bytes + 16, ad, 12, nonce, key ) );
    check( memcmp( opened, text, (size_t) bytes ) == 0 );
}

REGISTER_UNIT_TEST( test_packet_aead_rfc_8439_vector );

static void test_packet_aead_equals_libsodium()
{
    uint8_t key[32], nonce[12], ad[64], data[1500], ours[1516], theirs[1516], opened[1516];
    for ( int i = 0; i < 1500; i++ )
    {
        data[i] = (uint8_t) ( i * 7 + ( i >> 8 ) );
    }
    for ( int bytes = 0; bytes <= 1500; bytes++ )
    {
        for ( int i = 0; i < 64; i++ )
        {
            ad[i] = (uint8_t) ( bytes + i );
            key[i % 32] = (uint8_t) ( bytes * 3 + i );
            nonce[i % 12] = (uint8_t) ( bytes * 5 + i );
        }
        const int ad_bytes = bytes % 65;

        unsigned long long sealed_bytes = 0;
        check( crypto_aead_chacha20poly1305_ietf_encrypt( theirs, &sealed_bytes, data, (unsigned long long) bytes, ad, (unsigned long long) ad_bytes, NULL, nonce, key ) == 0 );
        check( sealed_bytes == (unsigned long long) bytes + 16 );
        check( rocketnet_test_packet_aead( true, ours, data, bytes, ad, ad_bytes, nonce, key ) );
        check( memcmp( ours, theirs, (size_t) bytes + 16 ) == 0 );

        // in place, both ways

        memcpy( opened, data, (size_t) bytes );
        check( rocketnet_test_packet_aead( true, opened, opened, bytes, ad, ad_bytes, nonce, key ) );
        check( memcmp( opened, theirs, (size_t) bytes + 16 ) == 0 );
        check( rocketnet_test_packet_aead( false, opened, opened, bytes + 16, ad, ad_bytes, nonce, key ) );
        check( memcmp( opened, data, (size_t) bytes ) == 0 );

        // one bit of the packet, the tag, the data beside it, the nonce or the key

        const int bit = ( bytes * 31 ) % ( ( bytes + 16 ) * 8 );
        ours[bit / 8] ^= (uint8_t) ( 1 << ( bit % 8 ) );
        memset( opened, 0xAA, sizeof( opened ) );
        check( !rocketnet_test_packet_aead( false, opened, ours, bytes + 16, ad, ad_bytes, nonce, key ) );
        for ( int i = 0; i < bytes; i++ )
        {
            check( opened[i] == 0 || opened[i] == 0xAA );       // wiped or never written
        }
        if ( ad_bytes > 0 )
        {
            ad[bytes % ad_bytes] ^= 1;
            check( !rocketnet_test_packet_aead( false, opened, theirs, bytes + 16, ad, ad_bytes, nonce, key ) );
            ad[bytes % ad_bytes] ^= 1;
        }
        nonce[bytes % 12] ^= 1;
        check( !rocketnet_test_packet_aead( false, opened, theirs, bytes + 16, ad, ad_bytes, nonce, key ) );
        nonce[bytes % 12] ^= 1;
        key[bytes % 32] ^= 1;
        check( !rocketnet_test_packet_aead( false, opened, theirs, bytes + 16, ad, ad_bytes, nonce, key ) );
    }

    // shorter than a tag

    for ( int bytes = 0; bytes < 16; bytes++ )
    {
        check( !rocketnet_test_packet_aead( false, opened, theirs, bytes, ad, 0, nonce, key ) );
    }
}

REGISTER_UNIT_TEST( test_packet_aead_equals_libsodium );

#endif // #if ROCKETNET_DEV
