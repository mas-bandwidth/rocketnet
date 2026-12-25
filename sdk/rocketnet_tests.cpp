/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.  
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "../tests/test_env_source.h"
#include "../tests/check_count.h"
#include "rocketnet_internal.h"
#include "rocketnet_constants.h"
#include "rocketnet_crypto_tally.h"
#include "rocketnet_ack.h"
#if ROCKETNET_FIXED_POINT
#include "rocketnet_window_ack.h"
#endif // #if ROCKETNET_FIXED_POINT

#include "rocketnet_platform.h"

// This file is compiled only with ROCKETNET_DEV=1: a ROCKETNET_DEV=OFF build
// links a generated stub in its place (CMakeLists.txt, rocketnet_test_support),
// and test_wide takes rocketnet_dev's definitions. The #if ROCKETNET_DEV
// guards below are therefore always true; they mark the DEV seams a case
// uses, and none of them has a production #else half.

#if !ROCKETNET_DEV
#error "sdk/rocketnet_tests.cpp is development-build only (ROCKETNET_DEV=1)"
#endif // #if !ROCKETNET_DEV

#include <limits.h>
#if !ROCKETNET_FIXED_POINT
#include <math.h>
#endif // #if !ROCKETNET_FIXED_POINT

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#include <netinet/in.h>
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#include "rocketnet_read_write.h"
#include "rocketnet_address.h"
#include "rocketnet_base64.h"
#include "rocketnet_hash.h"
#include "../tests/rocketnet_value_tracker.h"
#include "rocketnet_test_vectors.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_protocol.h"
#include "rocketnet_keys.h"

#include "rocketnet_counters.h"
#include "rocketnet_token_tables.h"
#include "rocketnet_encryption_map.h"
#include "rocketnet_server_protocol.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_network_simulator.h"
#include "rocketnet_replay.h"
#include "rocketnet_client_slots.h"
#include "rocketnet_config.h"
#include "rocketnet_allocator.h"
#include "rocketnet_memory.h"
#include "rocketnet_message_object.h"
#include "rocketnet_driver.h"
#include "rocketnet_client_io.h"

#if !ROCKETNET_FIXED_POINT
#if defined( __APPLE__ )
#include "rocketnet_msgx_socket_table.h"
#endif // #if defined( __APPLE__ )

#endif // #if !ROCKETNET_FIXED_POINT
// The interrupt matcher matches fixture lines. Transport creates live in tests/functional/.

#if ROCKETNET_XDP
#include "rocketnet_xdp_free_list.h"
#include "rocketnet_server_socket.h"
#include "rocketnet_xdp_compat.h"
#endif // #if ROCKETNET_XDP

#include <sodium.h>

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#include <windows.h>
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#include "../tests/suite_runner.h"
#include "../tests/loopback_hub.h"
#if ROCKETNET_FIXED_POINT

// a whole percentage as rocketnet_fixed_t (Q48.16), as the link simulator and the stats take it
#define RN_TEST_PERCENT( p ) ( (rocketnet_fixed_t) ( p ) * ROCKETNET_FIXED_ONE )
#endif // #if ROCKETNET_FIXED_POINT

// the request path's cookie mac generations, on this thread since it
// started: defined in rocketnet_server_protocol.cpp, read here as the
// gate-cost test's instrument.

extern uint64_t rocketnet_server_cookie_mac_count();

#if ROCKETNET_DEV
// visit counter for testing: defined in rocketnet_ack.cpp
extern unsigned long long rocketnet_ack_visit_count();
extern void rocketnet_ack_visit_count_reset();
#endif // #if ROCKETNET_DEV

// Sockets, select, and the raw chaff injector live in tests/functional/.

// THE SUITE RUNS SILENT. rocketnet_unit_prepare installs this sink, so every
// line the library would have printed lands in the ring below instead of
// on stdout, and the only thing a passing run prints is the test names --
// which arrive here at level NONE and pass straight through as the bare
// line the default log function writes.
//
// Nothing true is lost, which is the point: a failing check dumps the ring
// before the check line, so the cause of an unexpected refusal is printed
// exactly when it matters and never otherwise -- a create that returns
// NULL still explains itself, which is what the port-collision flake needed. RUN_TEST clears the ring, so a dump belongs to the failing
// test alone.
//
// ROCKETNET_TEST_VERBOSE leaves the log live instead: no sink is
// installed and the level test.cpp sets stands, so a developer watches the
// library log as it happens.

#define ROCKETNET_TEST_LOG_RING_LINES 32
#define ROCKETNET_TEST_LOG_RING_LINE_BYTES 1024
// a slot holds "<event>: <level>: " in front of a whole captured line: the
// level name is at most 7 bytes (sdk/rocketnet.cpp (rocketnet_log_level_name)), so 64 bytes hold
// the prefix for any uint64 event ordinal
#define ROCKETNET_TEST_LOG_RING_PREFIX_BYTES 64
#define ROCKETNET_TEST_LOG_RING_SLOT_BYTES ( ROCKETNET_TEST_LOG_RING_PREFIX_BYTES + ROCKETNET_TEST_LOG_RING_LINE_BYTES )

static char rocketnet_test_log_ring[ROCKETNET_TEST_LOG_RING_LINES][ROCKETNET_TEST_LOG_RING_SLOT_BYTES];

static int rocketnet_test_log_ring_lines;

// the capture stamps each entry with a monotonically increasing event ordinal,
// never a clock read: the unit suite reads no real time.
static uint64_t rocketnet_test_log_ring_stamp;

static void rocketnet_test_log_capture( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) length;

    char line[ROCKETNET_TEST_LOG_RING_LINE_BYTES];
    const int line_length = snprintf( line, sizeof( line ), "%s", message );
    if ( line_length < 0 || (size_t) line_length >= sizeof( line ) )
    {
        return;
    }

    if ( level == ROCKETNET_LOG_LEVEL_NONE )
    {
        printf( "%s\n", line );
        fflush( stdout );
        return;
    }

    char * slot = rocketnet_test_log_ring[rocketnet_test_log_ring_lines % ROCKETNET_TEST_LOG_RING_LINES];
    const int slot_length = snprintf( slot, ROCKETNET_TEST_LOG_RING_SLOT_BYTES, "%llu: %s: %s",
                                      (unsigned long long) rocketnet_test_log_ring_stamp, rocketnet_log_level_name( level ), line );
    if ( slot_length < 0 || (size_t) slot_length >= ROCKETNET_TEST_LOG_RING_SLOT_BYTES )
    {
        return;
    }

    rocketnet_test_log_ring_stamp++;
    rocketnet_test_log_ring_lines++;
}

// what the suite installed, so a test that swaps in its own capture puts
// the suite's sink back rather than the default printer. NULL is the
// ROCKETNET_TEST_VERBOSE state, and restores the default printer -- which
// is what verbose wants.

static rocketnet_log_function_t rocketnet_test_suite_log_function = NULL;

static void rocketnet_test_log_ring_clear()
{
    rocketnet_test_log_ring_lines = 0;
}

static void rocketnet_test_log_ring_dump()
{
    const int lines = rocketnet_test_log_ring_lines < ROCKETNET_TEST_LOG_RING_LINES ? rocketnet_test_log_ring_lines : ROCKETNET_TEST_LOG_RING_LINES;
    const int first = rocketnet_test_log_ring_lines - lines;

    for ( int i = 0; i < lines; i++ )
    {
        printf( "%s\n", rocketnet_test_log_ring[( first + i ) % ROCKETNET_TEST_LOG_RING_LINES] );
    }

    rocketnet_test_log_ring_lines = 0;
}

static void rocketnet_check_handler( const char * condition,
                                     const char * function,
                                     const char * file,
                                     int line )
{
    rocketnet_test_log_ring_dump();

    printf( "check failed: ( %s ), function %s, file %s, line %d\n", condition, function, file, line );
    fflush( stdout );

#ifndef NDEBUG
#if defined( __GNUC__ )
    __builtin_trap();
#elif defined( _MSC_VER )
    __debugbreak();
#endif // #if defined( __GNUC__ )
#endif // #ifndef NDEBUG

    exit( 1 );
}

#define rocketnet_check( condition )                                                                            \
do                                                                                                              \
{                                                                                                               \
    ROCKETNET_TEST_COUNT_CHECK();                                                                               \
    bool rocketnet_check_passed = !!(condition); /* not const: MSVC 14.29 and older flag a constant (C4127) */  \
    if ( !rocketnet_check_passed )                                                                              \
    {                                                                                                           \
        rocketnet_check_handler( #condition, (const char*) __FUNCTION__, (const char*) __FILE__, __LINE__ );    \
    }                                                                                                           \
} while(0)

// the exact-delta helper and the conservation assert, checked by this suite
#define ROCKETNET_COUNTERS_CHECK rocketnet_check
#include "../tests/counters_expect.h"

#if ROCKETNET_XDP
void rocketnet_test_xdp_free_list_refuses_overflow()
{
    static uint64_t send_frames[ROCKETNET_XDP_NUM_FRAMES / 2 + 1];
    int count = 0;
    const int capacity = ROCKETNET_XDP_NUM_FRAMES / 2;
    const uint64_t region_begin = 0;
    const uint64_t region_end = (uint64_t) ROCKETNET_XDP_NUM_FRAMES / 2 * ROCKETNET_XDP_FRAME_SIZE;

    for ( int i = 0; i < capacity; i++ )
    {
        rocketnet_check( rocketnet_xdp_free_list_push( send_frames, &count, capacity, (uint64_t) i * ROCKETNET_XDP_FRAME_SIZE, region_begin, region_end ) );
    }

    rocketnet_check( count == capacity );

    rocketnet_check( !rocketnet_xdp_free_list_push( send_frames, &count, capacity, 0, region_begin, region_end ) );
    rocketnet_check( count == capacity );

    count = 0;
    rocketnet_check( !rocketnet_xdp_free_list_push( send_frames, &count, capacity, ROCKETNET_XDP_FRAME_SIZE * 3 + 1, region_begin, region_end ) );
    rocketnet_check( count == 0 );

    rocketnet_check( !rocketnet_xdp_free_list_push( send_frames, &count, capacity, (uint64_t) ROCKETNET_XDP_NUM_FRAMES / 2 * ROCKETNET_XDP_FRAME_SIZE, region_begin, region_end ) );
    rocketnet_check( count == 0 );

    rocketnet_check( !rocketnet_xdp_free_list_push( send_frames, &count, capacity, UINT64_MAX, region_begin, region_end ) );
    rocketnet_check( count == 0 );
}
#endif // #if ROCKETNET_XDP

void rocketnet_test_endian()
{
    uint32_t value = 0x11223344;
    char bytes[4];
    memcpy( bytes, &value, 4 );

#if ROCKETNET_LITTLE_ENDIAN

    rocketnet_check( bytes[0] == 0x44 );
    rocketnet_check( bytes[1] == 0x33 );
    rocketnet_check( bytes[2] == 0x22 );
    rocketnet_check( bytes[3] == 0x11 );

#else // #if ROCKETNET_LITTLE_ENDIAN

    rocketnet_check( bytes[3] == 0x44 );
    rocketnet_check( bytes[2] == 0x33 );
    rocketnet_check( bytes[1] == 0x22 );
    rocketnet_check( bytes[0] == 0x11 );

#endif // #if ROCKETNET_LITTLE_ENDIAN

    // rocketnet_endian_fix, called for the first time by anything.
    // The header's public helper converts between host order and the
    // standard's little-endian wire order in place, and is a no-op on a
    // little-endian host. Nothing in the sdk called it and nothing in this
    // suite called it, so the uint64 overload's defect -- it byte-swapped
    // the POINTER and stored that as the value -- was invisible to every
    // machine the estate owns. The checks below are written against WIRE
    // BYTES rather than host values, so they hold on either endianness and
    // it is the big-endian leg that drives the swap.

    const uint8_t wire[8] = { 0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 };

    uint16_t v16 = 0;
    memcpy( &v16, wire, 2 );

    rocketnet_endian_fix( &v16 );

    rocketnet_check( v16 == 0x7788 );

    uint32_t v32 = 0;
    memcpy( &v32, wire, 4 );

    rocketnet_endian_fix( &v32 );

    rocketnet_check( v32 == 0x55667788 );

    uint64_t v64 = 0;
    memcpy( &v64, wire, 8 );

    rocketnet_endian_fix( &v64 );

    rocketnet_check( v64 == 0x1122334455667788ULL );

    // the fix is its own inverse: a host value pushed back through it lands
    // on the wire in the standard's order, whatever the host

    rocketnet_endian_fix( &v64 );

    uint8_t out[8];
    memcpy( out, &v64, 8 );

    rocketnet_check( memcmp( out, wire, 8 ) == 0 );

#if ROCKETNET_BIG_ENDIAN

    // on a big-endian host the helper must actually MOVE BYTES. The checks
    // above pass on a machine where every overload is a no-op -- that is
    // exactly the little-endian case -- so this is the assertion that makes
    // the big-endian leg a gate rather than a second little-endian run.

    uint16_t swap16 = 0x1122;

    rocketnet_endian_fix( &swap16 );

    rocketnet_check( swap16 == 0x2211 );

    uint32_t swap32 = 0x11223344;

    rocketnet_endian_fix( &swap32 );

    rocketnet_check( swap32 == 0x44332211 );

    uint64_t swap64 = 0x1122334455667788ULL;

    rocketnet_endian_fix( &swap64 );

    rocketnet_check( swap64 == 0x8877665544332211ULL );

#endif // #if ROCKETNET_BIG_ENDIAN
}

void rocketnet_test_read_write()
{
    // round trip every width through one buffer, pointers advancing

    uint8_t buffer[64];
    uint8_t * w = buffer;

    rocketnet_write_uint8( &w, 0xA5 );
    rocketnet_write_uint16( &w, 0xBEEF );
    rocketnet_write_uint32( &w, 0x12345678 );
    rocketnet_write_uint64( &w, 0x1122334455667788ULL );

    const uint8_t some_bytes[5] = { 1, 2, 3, 4, 5 };
    rocketnet_write_bytes( &w, some_bytes, 5 );
    rocketnet_write_zero_bytes( &w, 3 );

    rocketnet_check( w - buffer == 1 + 2 + 4 + 8 + 5 + 3 );

    const uint8_t * r = buffer;
    rocketnet_check( rocketnet_read_uint8( &r ) == 0xA5 );
    rocketnet_check( rocketnet_read_uint16( &r ) == 0xBEEF );
    rocketnet_check( rocketnet_read_uint32( &r ) == 0x12345678 );
    rocketnet_check( rocketnet_read_uint64( &r ) == 0x1122334455667788ULL );

    uint8_t bytes_out[5];
    rocketnet_read_bytes( &r, bytes_out, 5 );
    rocketnet_check( memcmp( bytes_out, some_bytes, 5 ) == 0 );

    for ( int i = 0; i < 3; i++ )
    {
        rocketnet_check( rocketnet_read_uint8( &r ) == 0 );
    }

    rocketnet_check( r - buffer == w - buffer );

    // exact bytes on the wire, anchored to standard/TRANSPORT.md ta: the
    // associated data vectors begin with the version then the protocol id,
    // little-endian. these must match the published hex exactly.

    uint8_t ad[12];
    uint8_t * a = ad;

    rocketnet_write_uint32( &a, 0x065014D9 );
    rocketnet_write_uint64( &a, 0x1122334455667788ULL );

    const uint8_t expected_ad[12] = { 0xd9, 0x14, 0x50, 0x06,
                                      0x88, 0x77, 0x66, 0x55, 0x44, 0x33, 0x22, 0x11 };

    rocketnet_check( memcmp( ad, expected_ad, 12 ) == 0 );

    // the byte construction is by shift and mask, so the same bytes come out
    // whatever the host endianness. sanity that a uint16 port writes as the
    // standard's little-endian: 56789 = 0xddd5 -> d5 dd.

    uint8_t port_bytes[2];
    uint8_t * pp = port_bytes;

    rocketnet_write_uint16( &pp, 56789 );

    rocketnet_check( port_bytes[0] == 0xd5 && port_bytes[1] == 0xdd );
}

void rocketnet_test_base64()
{
    const char * vectors[] = { "", "AA==", "AAE=", "AAEC", "AAECAw==", "AAECAwQ=", "AAECAwQF", "AAECAwQFBg==", "AAECAwQFBgc=" };
    uint8_t source[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };

    for ( int length = 0; length <= 8; ++length )
    {
        char text[14];
        memset( text, 0x5a, sizeof( text ) );

        const int chars = (int) strlen( vectors[length] );
        rocketnet_check( rocketnet_base64_encode_data( source, (size_t) length, text, (size_t) chars + 1 ) == chars );
        rocketnet_check( strcmp( text, vectors[length] ) == 0 && text[chars + 1] == 0x5a );

        if ( chars > 0 )
        {
            rocketnet_check( rocketnet_base64_encode_data( source, (size_t) length, text, (size_t) chars ) == -1 );
        }

        uint8_t output[9];
        memset( output, 0xa5, sizeof( output ) );

        rocketnet_check( rocketnet_base64_decode_data( vectors[length], output, (size_t) ( length ? length : 1 ) ) == length );
        rocketnet_check( memcmp( output, source, (size_t) length ) == 0 && output[length] == 0xa5 );

        if ( length > 1 )
        {
            memset( output, 0xa5, sizeof( output ) );

            rocketnet_check( rocketnet_base64_decode_data( vectors[length], output, (size_t) ( length - 1 ) ) == 0 );

            for ( int i = 0; i < 9; ++i )
            {
                rocketnet_check( output[i] == 0xa5 );
            }
        }
    }

    // the strict decoder (both readers independently): invalid
    // characters, high-bit bytes, misplaced or excessive padding, and
    // impossible lengths all refuse whole -- for the config system's key
    // fields a corrupted value must never silently become a wrong key, and
    // a byte past 0x7f must never index below the decode table

    uint8_t bytes[64];
    rocketnet_check( rocketnet_base64_decode_data( "####", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "AA A=", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "\xC3\xA9zz", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "zz=z", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "z===", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "=", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "zzzzz", bytes, sizeof( bytes ) ) == 0 );

    // a bare invalid character inside a well-formed length

    rocketnet_check( rocketnet_base64_decode_data( "AA!A", bytes, sizeof( bytes ) ) == 0 );

    // ONE SPELLING PER KEY, now a real property of the decoder: padding
    // is required (unpadded "AA" refuses beside "AA=="), the alphabet is
    // the standard one alone (the url-safe aliases refuse), and
    // non-canonical tails refuse ("AB==" against the canonical "AQ==") --
    // so every byte string has exactly one accepted encoding

    rocketnet_check( rocketnet_base64_decode_data( "AAECAw==", bytes, sizeof( bytes ) ) == 4 );
    rocketnet_check( bytes[0] == 0x00 && bytes[1] == 0x01 && bytes[2] == 0x02 && bytes[3] == 0x03 );

    rocketnet_check( rocketnet_base64_decode_data( "AA==", bytes, sizeof( bytes ) ) == 1 );
    rocketnet_check( bytes[0] == 0x00 );
    rocketnet_check( rocketnet_base64_decode_data( "AA", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "AB", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "AB==", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "AQ==", bytes, sizeof( bytes ) ) == 1 );
    rocketnet_check( bytes[0] == 0x01 );

    rocketnet_check( rocketnet_base64_decode_data( "+w==", bytes, sizeof( bytes ) ) == 1 );
    rocketnet_check( bytes[0] == 0xFB );
    rocketnet_check( rocketnet_base64_decode_data( "+w", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "-w==", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "-_==", bytes, sizeof( bytes ) ) == 0 );
    rocketnet_check( rocketnet_base64_decode_data( "A_==", bytes, sizeof( bytes ) ) == 0 );
}

void rocketnet_test_hash()
{
    uint64_t hash = rocketnet_hash_string( "local" );
    rocketnet_check( hash == 0x249f1fb6f3a680e8ULL );
}

uint64_t rocketnet_protocol_version_hash( int major, int minor );

void rocketnet_test_protocol_version_hash()
{
    rocketnet_check( rocketnet_protocol_version_hash( 1, 10 ) != rocketnet_protocol_version_hash( 11, 0 ) );
    rocketnet_check( rocketnet_protocol_version_hash( 1, 0 ) != rocketnet_protocol_version_hash( 10, 0 ) );
    rocketnet_check( rocketnet_protocol_version_hash( 1, 0 ) == rocketnet_hash_string( "1.0" ) );
}

void rocketnet_test_copy_string()
{
    // copy valid string
    {
        char buffer[256];
        size_t result = rocketnet_copy_string( buffer, "hello", sizeof( buffer ) );

        rocketnet_check( result == 5 );
        rocketnet_check( strncmp( buffer, "hello", sizeof( buffer ) ) == 0 );
    }

    // copy empty string
    {
        char buffer[256];
        size_t result = rocketnet_copy_string( buffer, "", sizeof( buffer ) );

        rocketnet_check( result == 0 );
        rocketnet_check( strncmp( buffer, "", sizeof( buffer ) ) == 0 );
    }

    // truncated string
    {
        char buffer[4];
        size_t result = rocketnet_copy_string( buffer, "hello my baby, hello my darling", sizeof( buffer ) );

        rocketnet_check( result == 3 );
        rocketnet_check( strncmp( buffer, "hel", sizeof( buffer ) ) == 0 );
    }
}

void rocketnet_test_copy_string_zero_size_writes_nothing()
{
    // test that dest_size 0 returns 0 and does not write

    char buffer[256];
    memset( buffer, 0xFF, sizeof( buffer ) );

    size_t result = rocketnet_copy_string( buffer, "hello", 0 );

    rocketnet_check( result == 0 );
    rocketnet_check( (unsigned char) buffer[0] == 0xFF );
    rocketnet_check( (unsigned char) buffer[255] == 0xFF );
}

void rocketnet_test_address()
{
    {
        const char * invalid[] = {
            "127.0.0.1:", "127.0.0.1:abc", "127.0.0.1:-1", "127.0.0.1:+80",
            "127.0.0.1: 80", "127.0.0.1:80x", "127.0.0.1:65536", "127.0.0.1:65537",
            "127.0.0.1:99999999999999999999", "[::1]:", "[::1]:abc", "[::1]:-1",
            "[::1]:+80", "[::1]: 80", "[::1]:80x", "[::1]:65536", "[::1]junk",
            "[::1:80", "[::1]::80", "[127.0.0.1]:80", "::1]", "[::1]:80:90"
        };

        for ( size_t i = 0; i < sizeof( invalid ) / sizeof( invalid[0] ); ++i )
        {
            rocketnet_address_t address;
            memset( &address, 0xFF, sizeof( address ) );

            rocketnet_check( !rocketnet_address_parse( &address, invalid[i] ) );
            rocketnet_check( address.type == ROCKETNET_ADDRESS_NONE );
            rocketnet_check( address.port == 0 );
        }

        const char * valid[] = { "127.0.0.1:0", "127.0.0.1:65535", "[::1]:0", "[::1]:65535", "[::1]", "::1" };
        const int ports[] = { 0, 65535, 0, 65535, 0, 0 };

        for ( size_t i = 0; i < sizeof( valid ) / sizeof( valid[0] ); ++i )
        {
            rocketnet_address_t address;
            rocketnet_check( rocketnet_address_parse( &address, valid[i] ) );
            rocketnet_check( address.port == ports[i] );
        }

        char oversized[ROCKETNET_MAX_ADDRESS_STRING_LENGTH + 16];
        memset( oversized, '0', sizeof( oversized ) );
        memcpy( oversized, "127.0.0.1:", 10 );
        oversized[sizeof( oversized ) - 1] = '\0';

        rocketnet_address_t address;
        rocketnet_check( !rocketnet_address_parse( &address, oversized ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( !rocketnet_address_parse( &address, "" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "[" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "[]" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "[]:" ) );
        rocketnet_check( !rocketnet_address_parse( &address, ":" ) );
#if !defined( WINVER ) || WINVER > 0x502 // windows xp sucks
        rocketnet_check( !rocketnet_address_parse( &address, "1" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "12" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "123" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "1234" ) );
#endif // #if !defined( WINVER ) || WINVER > 0x502
        rocketnet_check( !rocketnet_address_parse( &address, "1234.0.12313.0000" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "1234.0.12313.0000.0.0.0.0.0" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "1312313:123131:1312313:123131:1312313:123131:1312313:123131:1312313:123131:1312313:123131" ) );
        rocketnet_check( !rocketnet_address_parse( &address, "." ) );
        rocketnet_check( !rocketnet_address_parse( &address, ".." ) );
        rocketnet_check( !rocketnet_address_parse( &address, "..." ) );
        rocketnet_check( !rocketnet_address_parse( &address, "...." ) );
        rocketnet_check( !rocketnet_address_parse( &address, "....." ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "107.77.207.77" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV4 );
        rocketnet_check( address.port == 0 );
        rocketnet_check( address.data.ipv4[0] == 107 );
        rocketnet_check( address.data.ipv4[1] == 77 );
        rocketnet_check( address.data.ipv4[2] == 207 );
        rocketnet_check( address.data.ipv4[3] == 77 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV4 );
        rocketnet_check( address.port == 0 );
        rocketnet_check( address.data.ipv4[0] == 127 );
        rocketnet_check( address.data.ipv4[1] == 0 );
        rocketnet_check( address.data.ipv4[2] == 0 );
        rocketnet_check( address.data.ipv4[3] == 1 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "107.77.207.77:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV4 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv4[0] == 107 );
        rocketnet_check( address.data.ipv4[1] == 77 );
        rocketnet_check( address.data.ipv4[2] == 207 );
        rocketnet_check( address.data.ipv4[3] == 77 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV4 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv4[0] == 127 );
        rocketnet_check( address.data.ipv4[1] == 0 );
        rocketnet_check( address.data.ipv4[2] == 0 );
        rocketnet_check( address.data.ipv4[3] == 1 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "fe80::202:b3ff:fe1e:8329" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 0 );
        rocketnet_check( address.data.ipv6[0] == 0xfe80 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0202 );
        rocketnet_check( address.data.ipv6[5] == 0xb3ff );
        rocketnet_check( address.data.ipv6[6] == 0xfe1e );
        rocketnet_check( address.data.ipv6[7] == 0x8329 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "::" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 0 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0x0000 );
        rocketnet_check( address.data.ipv6[6] == 0x0000 );
        rocketnet_check( address.data.ipv6[7] == 0x0000 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "::1" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 0 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0x0000 );
        rocketnet_check( address.data.ipv6[6] == 0x0000 );
        rocketnet_check( address.data.ipv6[7] == 0x0001 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[fe80::202:b3ff:fe1e:8329]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0xfe80 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0202 );
        rocketnet_check( address.data.ipv6[5] == 0xb3ff );
        rocketnet_check( address.data.ipv6[6] == 0xfe1e );
        rocketnet_check( address.data.ipv6[7] == 0x8329 );
        rocketnet_check( !rocketnet_address_is_ipv4_in_ipv6( &address ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0x0000 );
        rocketnet_check( address.data.ipv6[6] == 0x0000 );
        rocketnet_check( address.data.ipv6[7] == 0x0000 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::1]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0x0000 );
        rocketnet_check( address.data.ipv6[6] == 0x0000 );
        rocketnet_check( address.data.ipv6[7] == 0x0001 );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::ffff:127.0.0.1]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0xFFFF );
        rocketnet_check( address.data.ipv6[6] == 0x7F00 );
        rocketnet_check( address.data.ipv6[7] == 0x0001 );
        rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( &address ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::ffff:0.0.0.0]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0xFFFF );
        rocketnet_check( address.data.ipv6[6] == 0x0000 );
        rocketnet_check( address.data.ipv6[7] == 0x0000 );
        rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( &address ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::ffff:1.2.3.4]:40000" ) );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0xFFFF );
        rocketnet_check( address.data.ipv6[6] == 0x0102 );
        rocketnet_check( address.data.ipv6[7] == 0x0304 );
        rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( &address ) );
    }

    {
        struct rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "[::ffff:1.2.3.4]:40000" ) );
        rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( &address ) );

        rocketnet_address_convert_ipv6_to_ipv4( &address );
        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV4 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv4[0] == 1 );
        rocketnet_check( address.data.ipv4[1] == 2 );
        rocketnet_check( address.data.ipv4[2] == 3 );
        rocketnet_check( address.data.ipv4[3] == 4 );

        rocketnet_address_convert_ipv4_to_ipv6( &address );

        rocketnet_check( address.type == ROCKETNET_ADDRESS_IPV6 );
        rocketnet_check( address.port == 40000 );
        rocketnet_check( address.data.ipv6[0] == 0x0000 );
        rocketnet_check( address.data.ipv6[1] == 0x0000 );
        rocketnet_check( address.data.ipv6[2] == 0x0000 );
        rocketnet_check( address.data.ipv6[3] == 0x0000 );
        rocketnet_check( address.data.ipv6[4] == 0x0000 );
        rocketnet_check( address.data.ipv6[5] == 0xFFFF );
        rocketnet_check( address.data.ipv6[6] == 0x0102 );
        rocketnet_check( address.data.ipv6[7] == 0x0304 );
        rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( &address ) );
    }
}

// A failed ipv4 parse leaves the caller's out value untouched. The helper
// zeroes its sockaddr and writes the out parameter only on success, so a
// malformed string never hands back uninitialised stack bytes.
static void rocketnet_test_platform_poison_stack()
{
    // spread a known pattern over a stack buffer just before each parse so the
    // bytes the old helper would have read back are not the poison value.

    volatile uint8_t poison[1024];
    for ( size_t i = 0; i < sizeof( poison ); ++i )
    {
        poison[i] = (uint8_t) ( ( 0xA5A5A5A5u >> ( ( i & 3 ) * 8 ) ) ^ (uint8_t) i );
    }

    volatile uint8_t sink = 0;
    for ( size_t i = 0; i < sizeof( poison ); ++i )
    {
        sink = (uint8_t) ( sink + poison[i] );
    }

    (void) sink;
}

void rocketnet_test_platform_inet_pton4_failure_writes_nothing()
{
    const char * invalid[] = { "999.1.1.1", "1.2.3", "" };

    for ( size_t i = 0; i < sizeof( invalid ) / sizeof( invalid[0] ); ++i )
    {
        uint32_t address_out = 0xA5A5A5A5;
        rocketnet_test_platform_poison_stack();

        bool success = rocketnet_platform_inet_pton4( invalid[i], &address_out );
        rocketnet_check( !success );
        rocketnet_check( address_out == 0xA5A5A5A5 );
    }

    uint32_t address_out = 0;
    rocketnet_check( rocketnet_platform_inet_pton4( "127.0.0.1", &address_out ) );

    uint8_t expected[4] = { 127, 0, 0, 1 };
    uint32_t expected_value;
    memcpy( &expected_value, expected, sizeof( expected_value ) );

    rocketnet_check( address_out == expected_value );
}

void rocketnet_test_address_equal_none_is_false()
{
    rocketnet_address_t a;
    rocketnet_address_t b;
    memset( &a, 0, sizeof( a ) );
    memset( &b, 0, sizeof( b ) );

    rocketnet_check( a.type == ROCKETNET_ADDRESS_NONE );
    rocketnet_check( b.type == ROCKETNET_ADDRESS_NONE );
    rocketnet_check( !rocketnet_address_equal( &a, &b ) );

    a.type = 3;
    b.type = 3;
    rocketnet_check( !rocketnet_address_equal( &a, &b ) );
}

// the receive edge's one rule for an ipv4-mapped source (rocketnet_address.h,
// rocketnet_address_accept_received_source): accepted and canonicalised on a
// dual stack socket, dropped wherever the real ipv6 header is seen (a raw or
// xdp ipv6 path, an ipv6-only socket), and every other source untouched.

static void rocketnet_test_mapped_source( struct rocketnet_address_t * address )
{
    memset( address, 0, sizeof( *address ) );

    rocketnet_check( rocketnet_address_parse( address, "[::ffff:1.2.3.4]:40000" ) );
    rocketnet_check( rocketnet_address_is_ipv4_in_ipv6( address ) );
}

void rocketnet_test_v4_mapped_source_canonicalised_on_dual_stack()
{
    // a dual stack socket delivers an ipv4 client as ::ffff:1.2.3.4: it is
    // accepted and becomes the same native ipv4 address an ipv4 socket sees,
    // so the client has one identity whichever socket family received it

    struct rocketnet_address_t from;
    rocketnet_test_mapped_source( &from );

    rocketnet_check( rocketnet_address_accept_received_source( &from, true ) );
    rocketnet_check( from.type == ROCKETNET_ADDRESS_IPV4 );

    struct rocketnet_address_t native;
    rocketnet_check( rocketnet_address_parse( &native, "1.2.3.4:40000" ) );
    rocketnet_check( rocketnet_address_equal( &from, &native ) );
}

void rocketnet_test_v4_mapped_source_dropped()
{
    // where the real ipv6 header is seen -- a raw or xdp ipv6 path, or an
    // ipv6-only socket -- a mapped source never occurs legitimately (RFC 4291
    // 2.5.5.2): it is dropped

    struct rocketnet_address_t from;
    rocketnet_test_mapped_source( &from );

    rocketnet_check( !rocketnet_address_accept_received_source( &from, false ) );
}

void rocketnet_test_received_native_sources_untouched()
{
    // native ipv6 and native ipv4 sources pass through unchanged on every path

    const char * sources[] = { "[2001:db8::1]:40000", "[::1]:40000", "1.2.3.4:40000" };

    for ( int i = 0; i < (int) ( sizeof( sources ) / sizeof( sources[0] ) ); i++ )
    {
        for ( int dual_stack = 0; dual_stack <= 1; dual_stack++ )
        {
            struct rocketnet_address_t from;
            struct rocketnet_address_t expected;
            rocketnet_check( rocketnet_address_parse( &from, sources[i] ) );

            expected = from;

            rocketnet_check( rocketnet_address_accept_received_source( &from, dual_stack != 0 ) );
            rocketnet_check( rocketnet_address_equal( &from, &expected ) );
        }
    }
}

void rocketnet_test_received_source_port_zero_dropped()
{
    // the receive rule refuses a source port of 0 in every family and socket
    // mode: legal UDP, but rocketnet's return-endpoint policy, since a reply
    // to it cannot be addressed (the kernel refuses a send to destination
    // port 0 with EINVAL, which a segmented send would read as the
    // destination refusing segmentation). Whether each transport's adapter
    // calls the rule is its own case's to show.

    const char * sources[] = { "1.2.3.4:0", "[2001:db8::1]:0", "[::ffff:1.2.3.4]:0" };

    for ( int i = 0; i < (int) ( sizeof( sources ) / sizeof( sources[0] ) ); i++ )
    {
        for ( int dual_stack = 0; dual_stack <= 1; dual_stack++ )
        {
            struct rocketnet_address_t from;
            memset( &from, 0, sizeof( from ) );
            rocketnet_check( rocketnet_address_parse( &from, sources[i] ) );
            rocketnet_check( from.port == 0 );
            rocketnet_check( !rocketnet_address_accept_received_source( &from, dual_stack != 0 ) );
        }
    }
}

void rocketnet_test_random_bytes()
{
    const int BufferSize = 999;
    uint8_t buffer[BufferSize];

    rocketnet_random_bytes( buffer, BufferSize );

    for ( int i = 0; i < 100; ++i )
    {
        uint8_t rocketnet_buffer[BufferSize];
        rocketnet_random_bytes( rocketnet_buffer, BufferSize );

        rocketnet_check( memcmp( buffer, rocketnet_buffer, BufferSize ) != 0 );

        memcpy( buffer, rocketnet_buffer, BufferSize );
    }
}

// Crypto expectations: call every libsodium primitive the standard uses and
// pin its behavior, before any protocol code exists to depend on it. The
// vector data mirrors standard/TRANSPORT.md ta byte for byte.

static void rocketnet_test_sodium_ready()
{
    rocketnet_check( sodium_init() >= 0 );
}

void rocketnet_test_crypto_sizes()
{
    rocketnet_test_sodium_ready();

    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_KEYBYTES == ROCKETNET_TOKEN_SERVER_KEY_BYTES );
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_NPUBBYTES == ROCKETNET_TOKEN_NONCE_BYTES );
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_ABYTES == ROCKETNET_TOKEN_TAG_BYTES );
    rocketnet_check( crypto_generichash_KEYBYTES == 32 );
    rocketnet_check( crypto_aead_chacha20poly1305_ietf_KEYBYTES == 32 );
    rocketnet_check( crypto_aead_chacha20poly1305_ietf_NPUBBYTES == 12 );
    rocketnet_check( crypto_aead_chacha20poly1305_ietf_ABYTES == 16 );
    rocketnet_check( crypto_scalarmult_BYTES == 32 );
    rocketnet_check( crypto_scalarmult_SCALARBYTES == 32 );
}

void rocketnet_test_crypto_test_keys()
{
    rocketnet_test_sodium_ready();

    // the library's embedded development server key is the published test
    // key, byte for byte -- two copies of the standard's value that must never
    // drift apart. Its key id is in every build.

#if ROCKETNET_DEV
    rocketnet_check( memcmp( rocketnet_dev_server_key, rocketnet_test_server_key, ROCKETNET_TOKEN_SERVER_KEY_BYTES ) == 0 );
#endif // #if ROCKETNET_DEV
    rocketnet_check( memcmp( rocketnet_dev_server_key_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    rocketnet_check( rocketnet_server_key_id_is_dev( rocketnet_test_server_key_id ) );

    // the published key id is the id of the published key, and another key
    // has another id

    uint8_t derived_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( derived_id, rocketnet_test_server_key );
    rocketnet_check( memcmp( derived_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );

    rocketnet_server_key_id( derived_id, rocketnet_test_other_server_key );
    rocketnet_check( memcmp( derived_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) != 0 );
    rocketnet_check( !rocketnet_server_key_id_is_dev( derived_id ) );

    // the published ephemeral test keypairs are self-consistent: the X25519
    // publics derive from the secrets

    uint8_t derived_public[32];
    crypto_scalarmult_base( derived_public, rocketnet_test_client_eph_secret );
    rocketnet_check( memcmp( derived_public, rocketnet_test_client_eph_public, 32 ) == 0 );

    crypto_scalarmult_base( derived_public, rocketnet_test_server_eph_secret );
    rocketnet_check( memcmp( derived_public, rocketnet_test_server_eph_public, 32 ) == 0 );
}

void rocketnet_test_crypto_token_seal()
{
    rocketnet_test_sodium_ready();

    // the token's seal primitive: XChaCha20-Poly1305 (IETF) under the server
    // key, with the 24-byte token nonce and bytes 0 to 71 of the connect data
    // as associated data (t6.3)

    uint8_t plaintext[ROCKETNET_PRIVATE_BLOCK_BYTES];
    for ( int i = 0; i < (int) sizeof( plaintext ); i++ )
    {
        plaintext[i] = (uint8_t) ( i * 7 );
    }

    uint8_t ad[ROCKETNET_TOKEN_AD_BYTES];
    for ( int i = 0; i < (int) sizeof( ad ); i++ )
    {
        ad[i] = (uint8_t) ( 0x40 + i );
    }

    uint8_t sealed[ROCKETNET_SEALED_BLOCK_BYTES];
    unsigned long long sealed_bytes = 0;
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_encrypt( sealed, &sealed_bytes, plaintext, sizeof( plaintext ), ad, sizeof( ad ), NULL, rocketnet_test_token_nonce, rocketnet_test_server_key ) == 0 );
    rocketnet_check( sealed_bytes == ROCKETNET_SEALED_BLOCK_BYTES );

    uint8_t opened[ROCKETNET_PRIVATE_BLOCK_BYTES];
    unsigned long long opened_bytes = 0;
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), rocketnet_test_token_nonce, rocketnet_test_server_key ) == 0 );
    rocketnet_check( opened_bytes == ROCKETNET_PRIVATE_BLOCK_BYTES );
    rocketnet_check( memcmp( opened, plaintext, sizeof( plaintext ) ) == 0 );

    // NEGATIVE: another server key cannot open it. The seal is symmetric, so
    // opening proves the sealer held this server's key.

    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), rocketnet_test_token_nonce, rocketnet_test_other_server_key ) != 0 );

    // NEGATIVE: a flipped byte of the sealed block fails the open

    sealed[100] ^= 1;
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), rocketnet_test_token_nonce, rocketnet_test_server_key ) != 0 );
    sealed[100] ^= 1;

    // NEGATIVE: a flipped bit of the associated data (a public field changed
    // after minting) fails the open

    ad[20] ^= 1;
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), rocketnet_test_token_nonce, rocketnet_test_server_key ) != 0 );
    ad[20] ^= 1;

    // NEGATIVE: a different nonce fails the open

    uint8_t other_nonce[ROCKETNET_TOKEN_NONCE_BYTES];
    memcpy( other_nonce, rocketnet_test_token_nonce, sizeof( other_nonce ) );
    other_nonce[23] ^= 1;
    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), other_nonce, rocketnet_test_server_key ) != 0 );

    // the unaltered seal still opens after the probes

    rocketnet_check( crypto_aead_xchacha20poly1305_ietf_decrypt( opened, &opened_bytes, NULL, sealed, sizeof( sealed ), ad, sizeof( ad ), rocketnet_test_token_nonce, rocketnet_test_server_key ) == 0 );
}

void rocketnet_test_crypto_aead()
{
    rocketnet_test_sodium_ready();

    const uint8_t key[32] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32 };

    uint8_t ad[21];
    for ( int i = 0; i < (int) sizeof( ad ); i++ )
    {
        ad[i] = (uint8_t) ( 0x40 + i );
    }

    // the nonce is 4 zero bytes then the 64-bit sequence little-endian

    uint8_t nonce[12];
    memset( nonce, 0, 4 );

    uint8_t * n = nonce + 4;
    rocketnet_write_uint64( &n, 1000 );

    uint8_t plaintext[100];
    for ( int i = 0; i < (int) sizeof( plaintext ); i++ )
    {
        plaintext[i] = (uint8_t) i;
    }

    uint8_t sealed[100 + 16];
    unsigned long long sealed_length = 0;
    rocketnet_check( crypto_aead_chacha20poly1305_ietf_encrypt( sealed, &sealed_length, plaintext, sizeof( plaintext ), ad, sizeof( ad ), NULL, nonce, key ) == 0 );
    rocketnet_check( sealed_length == sizeof( plaintext ) + 16 );

    uint8_t opened[100];
    unsigned long long opened_length = 0;
    rocketnet_check( crypto_aead_chacha20poly1305_ietf_decrypt( opened, &opened_length, NULL, sealed, sealed_length, ad, sizeof( ad ), nonce, key ) == 0 );
    rocketnet_check( opened_length == sizeof( plaintext ) );
    rocketnet_check( memcmp( opened, plaintext, sizeof( plaintext ) ) == 0 );

    // NEGATIVE: altering the associated data fails the tag

    ad[12] ^= 1;

    rocketnet_check( crypto_aead_chacha20poly1305_ietf_decrypt( opened, &opened_length, NULL, sealed, sealed_length, ad, sizeof( ad ), nonce, key ) != 0 );

    ad[12] ^= 1;

    // NEGATIVE: altering the nonce (the sequence) fails the tag

    nonce[4] ^= 1;

    rocketnet_check( crypto_aead_chacha20poly1305_ietf_decrypt( opened, &opened_length, NULL, sealed, sealed_length, ad, sizeof( ad ), nonce, key ) != 0 );

    nonce[4] ^= 1;

    // NEGATIVE: truncation fails the tag

    rocketnet_check( crypto_aead_chacha20poly1305_ietf_decrypt( opened, &opened_length, NULL, sealed, sealed_length - 1, ad, sizeof( ad ), nonce, key ) != 0 );

    // NEGATIVE: a flipped ciphertext byte fails the tag

    sealed[50] ^= 1;

    rocketnet_check( crypto_aead_chacha20poly1305_ietf_decrypt( opened, &opened_length, NULL, sealed, sealed_length, ad, sizeof( ad ), nonce, key ) != 0 );

    sealed[50] ^= 1;
}

void rocketnet_test_crypto_generichash()
{
    rocketnet_test_sodium_ready();

    const uint8_t input[64] = { 0 };

    // BLAKE2b binds its output length into the hash: a 16-byte invocation is
    // NOT a truncation of the 32-byte one. the standard's token identifier
    // depends on implementations getting this right.

    uint8_t hash16[16];
    uint8_t hash32[32];
    rocketnet_check( crypto_generichash( hash16, 16, input, sizeof( input ), NULL, 0 ) == 0 );
    rocketnet_check( crypto_generichash( hash32, 32, input, sizeof( input ), NULL, 0 ) == 0 );
    rocketnet_check( memcmp( hash16, hash32, 16 ) != 0 );

    // keyed and unkeyed differ over the same input

    const uint8_t key[32] = { 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9, 9 };
    uint8_t keyed[32];
    rocketnet_check( crypto_generichash( keyed, 32, input, sizeof( input ), key, 32 ) == 0 );
    rocketnet_check( memcmp( keyed, hash32, 32 ) != 0 );

    // deterministic: same inputs, same output

    uint8_t again[32];
    rocketnet_check( crypto_generichash( again, 32, input, sizeof( input ), key, 32 ) == 0 );
    rocketnet_check( memcmp( again, keyed, 32 ) == 0 );
}

void rocketnet_test_crypto_scalarmult()
{
    rocketnet_test_sodium_ready();

    // the shared secret agrees from both sides and matches the vector

    uint8_t shared_from_client[32];
    uint8_t shared_from_server[32];
    rocketnet_check( crypto_scalarmult( shared_from_client, rocketnet_test_client_eph_secret, rocketnet_test_server_eph_public ) == 0 );
    rocketnet_check( crypto_scalarmult( shared_from_server, rocketnet_test_server_eph_secret, rocketnet_test_client_eph_public ) == 0 );
    rocketnet_check( memcmp( shared_from_client, shared_from_server, 32 ) == 0 );
    rocketnet_check( memcmp( shared_from_client, rocketnet_test_shared_secret, 32 ) == 0 );

    // NEGATIVE: a small-order remote public key is refused. ignoring this
    // return is how implementations end up agreeing on an all-zero secret
    // with an attacker who chose the point. the standard makes checking it
    // a MUST on both sides.

    uint8_t shared[32];
    const uint8_t zero_point[32] = { 0 };
    rocketnet_check( crypto_scalarmult( shared, rocketnet_test_client_eph_secret, zero_point ) != 0 );

    const uint8_t small_order_point[32] = {
        0xe0, 0xeb, 0x7a, 0x7c, 0x3b, 0x41, 0xb8, 0xae, 0x16, 0x56, 0xe3, 0xfa, 0xf1, 0x9f, 0xc4, 0x6a,
        0xda, 0x09, 0x8d, 0xeb, 0x9c, 0x32, 0xb1, 0xfd, 0x86, 0x62, 0x05, 0x16, 0x5f, 0x49, 0xb8, 0x00
    };
    rocketnet_check( crypto_scalarmult( shared, rocketnet_test_client_eph_secret, small_order_point ) != 0 );
}

void rocketnet_test_crypto_key_derivation()
{
    rocketnet_test_sodium_ready();

    // reproduce the four per-connection keys exactly as Appendix A publishes
    // them, from the standard's formulas and the fixed inputs. this pins both
    // the primitive and this implementation's reading of the formulas.

    // handshake keys: generichash(32, salt || session nonce || context, key = token key)

    uint8_t input[8 + 8 + 8];
    memcpy( input, rocketnet_test_salt, 8 );
    memcpy( input + 8, rocketnet_test_session_nonce, 8 );

    uint8_t handshake_c2s[32];
    memcpy( input + 16, "RKTNHNDC", 8 );

    rocketnet_check( crypto_generichash( handshake_c2s, 32, input, sizeof( input ), rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( handshake_c2s, rocketnet_test_handshake_c2s_key, 32 ) == 0 );

    uint8_t handshake_s2c[32];
    memcpy( input + 16, "RKTNHNDS", 8 );

    rocketnet_check( crypto_generichash( handshake_s2c, 32, input, sizeof( input ), rocketnet_test_token_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( handshake_s2c, rocketnet_test_handshake_s2c_key, 32 ) == 0 );

    // session keys: generichash(32, shared || client eph pk || server eph pk ||
    // salt || session nonce || context, key = token key)

    uint8_t session_input[32 + 32 + 32 + 8 + 8 + 8];
    memcpy( session_input, rocketnet_test_shared_secret, 32 );
    memcpy( session_input + 32, rocketnet_test_client_eph_public, 32 );
    memcpy( session_input + 64, rocketnet_test_server_eph_public, 32 );
    memcpy( session_input + 96, rocketnet_test_salt, 8 );
    memcpy( session_input + 104, rocketnet_test_session_nonce, 8 );

    uint8_t session_c2s[32];
    memcpy( session_input + 112, "RKTNSESC", 8 );

    rocketnet_check( crypto_generichash( session_c2s, 32, session_input, sizeof( session_input ), rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( session_c2s, rocketnet_test_session_c2s_key, 32 ) == 0 );

    uint8_t session_s2c[32];
    memcpy( session_input + 112, "RKTNSESS", 8 );

    rocketnet_check( crypto_generichash( session_s2c, 32, session_input, sizeof( session_input ), rocketnet_test_token_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( session_s2c, rocketnet_test_session_s2c_key, 32 ) == 0 );

    // the cookie mac is the same primitive at 16 bytes, keyed with the cookie
    // key, over the exact published input encoding

    uint8_t cookie_mac[16];
    rocketnet_check( crypto_generichash( cookie_mac, 16, rocketnet_test_cookie_mac_input, sizeof( rocketnet_test_cookie_mac_input ), rocketnet_test_cookie_key, 32 ) == 0 );
    rocketnet_check( memcmp( cookie_mac, rocketnet_test_cookie_mac, 16 ) == 0 );

    // and the seven per-type sealed packet vectors reproduce exactly: right
    // key, right sequence-derived nonce, right associated data, right bytes
    // out. the session plaintexts open with the ack block per the standard.

    struct
    {
        const uint8_t * key;
        uint64_t sequence;
        const uint8_t * ad;
        int ad_bytes;
        const uint8_t * plaintext;
        int plaintext_bytes;
        const uint8_t * expected;
        int expected_bytes;
    } vectors[7];

    const uint8_t response_plaintext[24] = { 0 };

    vectors[0] = { rocketnet_test_handshake_s2c_key, 1, rocketnet_test_challenge_ad, 53, rocketnet_test_server_eph_public, 32, rocketnet_test_challenge_sealed, 48 };
    vectors[1] = { rocketnet_test_handshake_s2c_key, 2, rocketnet_test_denied_ad, 21, NULL, 0, rocketnet_test_denied_sealed, 16 };
    vectors[2] = { rocketnet_test_handshake_c2s_key, 1, rocketnet_test_response_ad, 53, response_plaintext, 24, rocketnet_test_response_sealed, 40 };
    vectors[3] = { rocketnet_test_session_s2c_key, 1, rocketnet_test_keepalive_ad, 21, rocketnet_test_keepalive_plaintext, 15, rocketnet_test_keepalive_sealed, 31 };
    vectors[4] = { rocketnet_test_session_c2s_key, 3, rocketnet_test_payload_ad, 21, rocketnet_test_payload_plaintext, 12, rocketnet_test_payload_sealed, 28 };
    vectors[5] = { rocketnet_test_session_c2s_key, 4, rocketnet_test_disconnect_ad, 21, rocketnet_test_disconnect_plaintext, 7, rocketnet_test_disconnect_sealed, 23 };
    vectors[6] = { rocketnet_test_session_c2s_key, 5, rocketnet_test_ack_ad, 21, rocketnet_test_ack_plaintext, 11, rocketnet_test_ack_sealed, 27 };

    for ( int i = 0; i < 7; i++ )
    {
        uint8_t nonce[12];
        memset( nonce, 0, 4 );

        uint8_t * n = nonce + 4;
        rocketnet_write_uint64( &n, vectors[i].sequence );

        uint8_t sealed[64];
        unsigned long long sealed_length = 0;
        rocketnet_check( crypto_aead_chacha20poly1305_ietf_encrypt( sealed, &sealed_length, vectors[i].plaintext, (unsigned long long) vectors[i].plaintext_bytes, vectors[i].ad, (unsigned long long) vectors[i].ad_bytes, NULL, nonce, vectors[i].key ) == 0 );
        rocketnet_check( (int) sealed_length == vectors[i].expected_bytes );
        rocketnet_check( memcmp( sealed, vectors[i].expected, sealed_length ) == 0 );
    }
}

static void rocketnet_test_fill_vector_fields( struct rocketnet_connect_data_t * token_fields,
                                               struct rocketnet_connect_token_private_t * private_fields )
{
    memset( token_fields, 0, sizeof( *token_fields ) );
    token_fields->version = ROCKETNET_WIRE_VERSION;
    token_fields->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    token_fields->create_timestamp = ROCKETNET_TEST_CREATE_TS;
    token_fields->expire_timestamp = ROCKETNET_TEST_EXPIRE_TS;
    token_fields->timeout_seconds = ROCKETNET_TEST_TIMEOUT;
    token_fields->address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;

    const uint8_t server_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };   // 203.0.113.10:40000
    memcpy( token_fields->ipv4_address, server_address, 6 );

    memset( private_fields, 0, sizeof( *private_fields ) );
    private_fields->client_id = ROCKETNET_TEST_CLIENT_ID;
    memcpy( private_fields->client_to_server_key, rocketnet_test_token_c2s_key, 32 );
    memcpy( private_fields->server_to_client_key, rocketnet_test_token_s2c_key, 32 );
}

void rocketnet_test_connect_token_private()
{
    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t input;
    rocketnet_test_fill_vector_fields( &token_fields, &input );

    for ( int i = 0; i < ROCKETNET_USER_DATA_BYTES; i++ )
    {
        input.user_data[i] = (uint8_t) ( 0x80 + i );
    }

    uint8_t buffer[ROCKETNET_PRIVATE_BLOCK_BYTES];
    rocketnet_write_connect_token_private( &input, buffer );

    // exact offsets (t6.3): client id at 0, keys at 8 and 40, user data at 72
    // to the end of the block, with no pad

    const uint8_t * p = buffer;
    rocketnet_check( rocketnet_read_uint64( &p ) == ROCKETNET_TEST_CLIENT_ID );
    rocketnet_check( memcmp( buffer + 8, rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( buffer + 40, rocketnet_test_token_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( buffer + 72, input.user_data, ROCKETNET_USER_DATA_BYTES ) == 0 );
    rocketnet_check( 72 + ROCKETNET_USER_DATA_BYTES == ROCKETNET_PRIVATE_BLOCK_BYTES );

    struct rocketnet_connect_token_private_t output;
    rocketnet_read_connect_token_private( &output, buffer );

    rocketnet_check( output.client_id == input.client_id );
    rocketnet_check( memcmp( output.client_to_server_key, input.client_to_server_key, 32 ) == 0 );
    rocketnet_check( memcmp( output.server_to_client_key, input.server_to_client_key, 32 ) == 0 );
    rocketnet_check( memcmp( output.user_data, input.user_data, ROCKETNET_USER_DATA_BYTES ) == 0 );
}

void rocketnet_test_connect_data()
{
    struct rocketnet_connect_data_t input;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &input, &private_fields );

    memcpy( input.server_key_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );
    memcpy( input.token_nonce, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES );
    for ( int i = 0; i < ROCKETNET_SEALED_BLOCK_BYTES; i++ )
    {
        input.sealed_private_block[i] = (uint8_t) ( 0x30 + i );
    }

    uint8_t buffer[ROCKETNET_CONNECT_DATA_BYTES];
    memset( buffer, 0xFF, sizeof( buffer ) );
    rocketnet_write_connect_data( &input, buffer );

    // the frozen token's public bytes, through the server key id and the
    // nonce, are exactly these fields at these offsets

    rocketnet_check( memcmp( buffer, rocketnet_test_frozen_token, ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK ) == 0 );

    // the fields sit at their offsets, and the pad is written zero

    rocketnet_check( buffer[ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] == ROCKETNET_ADDRESS_FLAG_IPV4 );
    rocketnet_check( memcmp( buffer + ROCKETNET_CONNECT_DATA_OFFSET_IPV4, input.ipv4_address, 6 ) == 0 );
    rocketnet_check( memcmp( buffer + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    rocketnet_check( memcmp( buffer + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) == 0 );
    rocketnet_check( memcmp( buffer + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK, input.sealed_private_block, ROCKETNET_SEALED_BLOCK_BYTES ) == 0 );

    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        rocketnet_check( buffer[ROCKETNET_CONNECT_DATA_OFFSET_PAD + i] == 0 );
    }
    rocketnet_check( rocketnet_connect_data_pad_is_zero( buffer ) );

    // NEGATIVE: any nonzero pad byte is seen

    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        buffer[ROCKETNET_CONNECT_DATA_OFFSET_PAD + i] = 1;
        rocketnet_check( !rocketnet_connect_data_pad_is_zero( buffer ) );
        buffer[ROCKETNET_CONNECT_DATA_OFFSET_PAD + i] = 0;
    }

    struct rocketnet_connect_data_t output;
    rocketnet_read_connect_data( &output, buffer );

    rocketnet_check( output.version == input.version );
    rocketnet_check( output.protocol_id == input.protocol_id );
    rocketnet_check( output.create_timestamp == input.create_timestamp );
    rocketnet_check( output.expire_timestamp == input.expire_timestamp );
    rocketnet_check( output.timeout_seconds == input.timeout_seconds );
    rocketnet_check( output.address_flags == input.address_flags );
    rocketnet_check( memcmp( output.ipv4_address, input.ipv4_address, 6 ) == 0 );
    rocketnet_check( memcmp( output.ipv6_address, input.ipv6_address, 18 ) == 0 );
    rocketnet_check( memcmp( output.server_key_id, input.server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    rocketnet_check( memcmp( output.token_nonce, input.token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) == 0 );
    rocketnet_check( memcmp( output.sealed_private_block, input.sealed_private_block, ROCKETNET_SEALED_BLOCK_BYTES ) == 0 );
}

void rocketnet_test_connect_token_frozen()
{
    // the frozen token from Appendix A is the interop oracle: a conforming
    // server-side implementation opens it under the published server key and
    // recovers exactly the published fields

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, rocketnet_test_frozen_token );

    struct rocketnet_connect_data_t fields;
    rocketnet_read_connect_data( &fields, token.connect_data );
    rocketnet_check( fields.version == ROCKETNET_WIRE_VERSION );
    rocketnet_check( fields.protocol_id == ROCKETNET_TEST_PROTOCOL_ID );
    rocketnet_check( fields.expire_timestamp == ROCKETNET_TEST_EXPIRE_TS );
    rocketnet_check( memcmp( fields.server_key_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    rocketnet_check( memcmp( fields.token_nonce, rocketnet_test_token_nonce, ROCKETNET_TOKEN_NONCE_BYTES ) == 0 );
    rocketnet_check( rocketnet_connect_data_pad_is_zero( token.connect_data ) );

    struct rocketnet_connect_token_private_t opened;
    rocketnet_check( rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_server_key ) );

    rocketnet_check( opened.client_id == ROCKETNET_TEST_CLIENT_ID );
    rocketnet_check( memcmp( opened.client_to_server_key, rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( opened.server_to_client_key, rocketnet_test_token_s2c_key, 32 ) == 0 );

    for ( int i = 0; i < ROCKETNET_USER_DATA_BYTES; i++ )
    {
        rocketnet_check( opened.user_data[i] == 0 );
    }

    // the clear token keys ride after the connect data

    rocketnet_check( memcmp( token.client_to_server_key, rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( token.server_to_client_key, rocketnet_test_token_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( rocketnet_test_frozen_token + ROCKETNET_CONNECT_DATA_BYTES, rocketnet_test_token_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( rocketnet_test_frozen_token + ROCKETNET_CONNECT_DATA_BYTES + ROCKETNET_KEY_BYTES, rocketnet_test_token_s2c_key, 32 ) == 0 );

#if ROCKETNET_DEV
    // the minting is deterministic given the nonce: the vector's fields,
    // sealed under the published key with the published nonce, are the frozen
    // token byte for byte

    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    uint8_t minted[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token_deterministic( &token_fields, &private_fields, rocketnet_test_server_key, rocketnet_test_token_nonce, minted ) );
    rocketnet_check( memcmp( minted, rocketnet_test_frozen_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == 0 );

    // NEGATIVE: no nonce, no token

    rocketnet_check( !rocketnet_write_connect_token_deterministic( &token_fields, &private_fields, rocketnet_test_server_key, NULL, minted ) );
#endif // #if ROCKETNET_DEV

    // the token identifier is content determined and matches the vector

    uint8_t identifier[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_connect_token_identifier( identifier, token.connect_data );

    rocketnet_check( memcmp( identifier, rocketnet_test_token_identifier, ROCKETNET_TOKEN_IDENTIFIER_BYTES ) == 0 );
}

void rocketnet_test_connect_token_mint()
{
    // a freshly minted token round trips: our own seal opens under the server
    // key, the key id is the key's, and the fields survive

    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    struct rocketnet_connect_data_t read_fields;
    rocketnet_read_connect_data( &read_fields, token.connect_data );
    rocketnet_check( memcmp( read_fields.server_key_id, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );
    rocketnet_check( rocketnet_connect_data_pad_is_zero( token.connect_data ) );

    struct rocketnet_connect_token_private_t opened;
    rocketnet_check( rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_server_key ) );
    rocketnet_check( opened.client_id == private_fields.client_id );
    rocketnet_check( memcmp( opened.client_to_server_key, token.client_to_server_key, 32 ) == 0 );
    rocketnet_check( memcmp( opened.server_to_client_key, token.server_to_client_key, 32 ) == 0 );

    // NEGATIVE: another server's key cannot open it

    rocketnet_check( !rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_other_server_key ) );

    // two mints of the same fields differ (fresh token nonce), so their token
    // identifiers differ: identifiers are per token, not per fields

    uint8_t token_data_2[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data_2 ) );
    rocketnet_check( memcmp( token_data + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, token_data_2 + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, ROCKETNET_TOKEN_NONCE_BYTES ) != 0 );
    uint8_t id_1[16], id_2[16];
    rocketnet_connect_token_identifier( id_1, token_data );
    rocketnet_connect_token_identifier( id_2, token_data_2 );

    rocketnet_check( memcmp( id_1, id_2, 16 ) != 0 );
}

void rocketnet_test_connect_token_refusals()
{
    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    struct rocketnet_connect_token_private_t opened;
    rocketnet_check( rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_server_key ) );

    // NEGATIVE: any flipped byte of the connect data fails the open: a public
    // field (bytes 0 to 71 are associated data), the nonce, or the sealed
    // block. This is what replaces the signature: nobody can change a public
    // field without the server key.

    const int tamper_offsets[] = { ROCKETNET_CONNECT_DATA_OFFSET_VERSION,
                                   ROCKETNET_CONNECT_DATA_OFFSET_PROTOCOL_ID,
                                   ROCKETNET_CONNECT_DATA_OFFSET_CREATE,
                                   ROCKETNET_CONNECT_DATA_OFFSET_EXPIRE,
                                   ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT,
                                   ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS,
                                   ROCKETNET_CONNECT_DATA_OFFSET_IPV4,
                                   ROCKETNET_CONNECT_DATA_OFFSET_IPV6,
                                   ROCKETNET_CONNECT_DATA_OFFSET_PAD,
                                   ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID,
                                   ROCKETNET_CONNECT_DATA_OFFSET_NONCE,
                                   ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK,
                                   ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + 100,
                                   ROCKETNET_CONNECT_DATA_BYTES - 1 };

    for ( int i = 0; i < (int) ( sizeof( tamper_offsets ) / sizeof( tamper_offsets[0] ) ); i++ )
    {
        token.connect_data[tamper_offsets[i]] ^= 1;

        rocketnet_check( !rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_server_key ) );

        token.connect_data[tamper_offsets[i]] ^= 1;
    }

    rocketnet_check( rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_server_key ) );

    // NEGATIVE: a different server key cannot open the sealed block

    rocketnet_check( !rocketnet_open_connect_token( &opened, token.connect_data, rocketnet_test_other_server_key ) );

    // NEGATIVE: a forgery. An attacker who knows every public constant but not
    // the server key seals under its own key and writes this server's key id
    // in place of its own: the key id check passes, and the open refuses it.

    struct rocketnet_connect_data_t attacker_fields;
    struct rocketnet_connect_token_private_t attacker_private;
    rocketnet_test_fill_vector_fields( &attacker_fields, &attacker_private );

    attacker_private.client_id = 0xEE11EE11EE11EE11ULL;

    uint8_t attacker_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &attacker_fields, &attacker_private, rocketnet_test_other_server_key, attacker_token ) );

    uint8_t other_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( other_key_id, rocketnet_test_other_server_key );
    rocketnet_check( memcmp( attacker_token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, other_key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 );

    memcpy( attacker_token + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );

    struct rocketnet_connect_token_t parsed;
    rocketnet_read_connect_token( &parsed, attacker_token );

    memset( &opened, 0x5A, sizeof( opened ) );
    rocketnet_check( !rocketnet_open_connect_token( &opened, parsed.connect_data, rocketnet_test_server_key ) );

    // a failed open writes nothing

    struct rocketnet_connect_token_private_t untouched;
    memset( &untouched, 0x5A, sizeof( untouched ) );
    rocketnet_check( memcmp( &opened, &untouched, sizeof( opened ) ) == 0 );

    // the token identifier changes when any byte of the connect data changes

    uint8_t id_before[16], id_after[16];
    rocketnet_connect_token_identifier( id_before, token.connect_data );

    token.connect_data[ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + 50] ^= 1;

    rocketnet_connect_token_identifier( id_after, token.connect_data );

    rocketnet_check( memcmp( id_before, id_after, 16 ) != 0 );
}

void rocketnet_test_prefilter()
{
    // the surface payload constants derive from the wire numbers and must
    // never drift: the send capacity is the largest multiple of eight
    // inside the budget less the fixed overhead and the minimum ack block,
    // and the receive capacity matches that same rounded sender bound

    rocketnet_check( ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ==
                     ( ( ROCKETNET_SEND_BUDGET - ROCKETNET_PACKET_OVERHEAD_BYTES - ROCKETNET_ACK_BLOCK_MIN_BYTES ) / 8 ) * 8 );
    rocketnet_check( ROCKETNET_RECEIVE_PAYLOAD_BYTES == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    // the embedded test filter value is the published one from the standard

    rocketnet_check( memcmp( tag, rocketnet_test_filter_value, ROCKETNET_FILTER_VALUE_BYTES ) == 0 );

    // writing the header produces exactly the assembled vectors' first bytes:
    // a request begins 00 00 b7 59 01 00, a challenge begins 02 00 b7 59 01 00

    uint8_t header[ROCKETNET_PREFILTER_BYTES];
    uint8_t * p = header;
    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_REQUEST_PACKET, tag );

    rocketnet_check( p - header == ROCKETNET_PREFILTER_BYTES );
    rocketnet_check( memcmp( header, rocketnet_test_assembled_request, ROCKETNET_PREFILTER_BYTES ) == 0 );

    p = header;

    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_CHALLENGE_PACKET, tag );

    rocketnet_check( memcmp( header, rocketnet_test_assembled_challenge, ROCKETNET_PREFILTER_BYTES ) == 0 );

    // the structural check accepts a well formed header and returns the type

    uint8_t packet[64] = { 0 };
    p = packet;

    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, tag );

    rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET );

    // 1.0 writes the unkeyed epoch, always, and the value follows it

    rocketnet_check( packet[1] == ROCKETNET_FILTER_EPOCH_UNKEYED );
    rocketnet_check( memcmp( packet + 2, tag, ROCKETNET_FILTER_VALUE_BYTES ) == 0 );

    // NEGATIVE: every nonzero epoch names a magic generation this build does
    // not hold, and is refused -- including on a packet whose filter value is
    // otherwise perfect. a keyed deployment refuses epoch 0 the same way, and
    // no default magic exists for either side to fall back to.

    for ( int epoch = 1; epoch < 256; epoch++ )
    {
        packet[1] = (uint8_t) epoch;
        rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == ROCKETNET_PREFILTER_WRONG_EPOCH );
    }

    packet[1] = ROCKETNET_FILTER_EPOCH_UNKEYED;

    rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET );

    // NEGATIVE: every single-byte corruption of the filter value is refused,
    // at every one of its four bytes and every value

    for ( int i = 0; i < ROCKETNET_FILTER_VALUE_BYTES; i++ )
    {
        const uint8_t original = packet[2 + i];

        for ( int v = 0; v < 256; v++ )
        {
            if ( (uint8_t) v == original )
            {
                continue;
            }

            packet[2 + i] = (uint8_t) v;

            rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == ROCKETNET_PREFILTER_WRONG_VALUE );
        }

        packet[2 + i] = original;
    }

    rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET );

    // the type byte carries the type and nothing else: any value comes back,
    // including reserved ones -- refusing those is a later reading order step

    packet[0] = 200;

    rocketnet_check( rocketnet_prefilter_check( packet, 64, tag ) == 200 );

    packet[0] = ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET;

    // NEGATIVE: shorter than the header is refused, at every length

    for ( int bytes = 0; bytes < ROCKETNET_PREFILTER_BYTES; bytes++ )
    {
        rocketnet_check( rocketnet_prefilter_check( packet, bytes, tag ) == ROCKETNET_PREFILTER_TOO_SHORT );
    }

    // NEGATIVE: larger than the receive ceiling is refused; the ceiling
    // itself is accepted

    rocketnet_check( rocketnet_prefilter_check( packet, ROCKETNET_RECEIVE_CEILING + 1, tag ) == ROCKETNET_PREFILTER_TOO_LARGE );
    rocketnet_check( rocketnet_prefilter_check( packet, ROCKETNET_RECEIVE_CEILING, tag ) == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET );

    // every refusal has its own counter and no two share one -- the standard
    // requires one counter per distinct reason, and a rollup cannot say which
    // branch a packet actually hit

    const int codes[4] = { ROCKETNET_PREFILTER_TOO_SHORT, ROCKETNET_PREFILTER_TOO_LARGE,
                           ROCKETNET_PREFILTER_WRONG_EPOCH, ROCKETNET_PREFILTER_WRONG_VALUE };

    for ( int i = 0; i < 4; i++ )
    {
        for ( int j = i + 1; j < 4; j++ )
        {
            rocketnet_check( rocketnet_prefilter_counter( codes[i] ) != rocketnet_prefilter_counter( codes[j] ) );
        }
    }
}

void rocketnet_test_packet_associated_data()
{
    // the builder reproduces every per-type AD vector from Appendix A exactly

    uint8_t ad[ROCKETNET_AD_WITH_EPHEMERAL_BYTES];

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_CHALLENGE_PACKET, rocketnet_test_salt, rocketnet_test_client_eph_public ) == ROCKETNET_AD_WITH_EPHEMERAL_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_challenge_ad, ROCKETNET_AD_WITH_EPHEMERAL_BYTES ) == 0 );

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_RESPONSE_PACKET, rocketnet_test_salt, rocketnet_test_client_eph_public ) == ROCKETNET_AD_WITH_EPHEMERAL_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_response_ad, ROCKETNET_AD_WITH_EPHEMERAL_BYTES ) == 0 );

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_DENIED_PACKET, rocketnet_test_salt, NULL ) == ROCKETNET_AD_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_denied_ad, ROCKETNET_AD_BYTES ) == 0 );

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, rocketnet_test_salt, NULL ) == ROCKETNET_AD_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_keepalive_ad, ROCKETNET_AD_BYTES ) == 0 );

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_PAYLOAD_PACKET, rocketnet_test_salt, NULL ) == ROCKETNET_AD_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_payload_ad, ROCKETNET_AD_BYTES ) == 0 );

    rocketnet_check( rocketnet_write_packet_associated_data( ad, ROCKETNET_TEST_PROTOCOL_ID, ROCKETNET_CONNECTION_DISCONNECT_PACKET, rocketnet_test_salt, NULL ) == ROCKETNET_AD_BYTES );
    rocketnet_check( memcmp( ad, rocketnet_test_disconnect_ad, ROCKETNET_AD_BYTES ) == 0 );
}

void rocketnet_test_sealed_packets()
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    // the challenge at sequence 1 reproduces the assembled vector completely:
    // prefilter, sequence, clear nonce, sealed server ephemeral

    int bytes = rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_CHALLENGE_PACKET, tag, 1,
                                               rocketnet_test_session_nonce,
                                               rocketnet_test_server_eph_public, 32,
                                               ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                               rocketnet_test_client_eph_public,
                                               rocketnet_test_handshake_s2c_key );

    rocketnet_check( bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    rocketnet_check( memcmp( packet, rocketnet_test_assembled_challenge, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES ) == 0 );

    // every type's sealed region reproduces its Appendix A vector, and every
    // wire size matches the table. the session types' data is the vector
    // plaintext -- the ack block, then the type data -- because the sealed
    // plaintext of every session type begins with the block.

    const uint8_t response_data[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };

    struct
    {
        uint8_t packet_type;
        uint64_t sequence;
        const uint8_t * session_nonce;
        const uint8_t * data;
        int data_bytes;
        const uint8_t * client_ephemeral;
        const uint8_t * key;
        const uint8_t * expected_sealed;
        int expected_wire_bytes;
    } cases[7] = {
        { ROCKETNET_CONNECTION_DENIED_PACKET, 2, rocketnet_test_session_nonce, NULL, 0, NULL, rocketnet_test_handshake_s2c_key, rocketnet_test_denied_sealed, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES },
        { ROCKETNET_CONNECTION_CHALLENGE_PACKET, 1, rocketnet_test_session_nonce, rocketnet_test_server_eph_public, 32, rocketnet_test_client_eph_public, rocketnet_test_handshake_s2c_key, rocketnet_test_challenge_sealed, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES },
        { ROCKETNET_CONNECTION_RESPONSE_PACKET, 1, NULL, response_data, ROCKETNET_RESPONSE_PADDING_BYTES, rocketnet_test_client_eph_public, rocketnet_test_handshake_c2s_key, rocketnet_test_response_sealed, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES },
        { ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1, NULL, rocketnet_test_keepalive_plaintext, 15, NULL, rocketnet_test_session_s2c_key, rocketnet_test_keepalive_sealed, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES },
        { ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, NULL, rocketnet_test_payload_plaintext, 12, NULL, rocketnet_test_session_c2s_key, rocketnet_test_payload_sealed, ROCKETNET_PACKET_OVERHEAD_BYTES + 12 },
        { ROCKETNET_CONNECTION_DISCONNECT_PACKET, 4, NULL, rocketnet_test_disconnect_plaintext, 7, NULL, rocketnet_test_session_c2s_key, rocketnet_test_disconnect_sealed, ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES },
        { ROCKETNET_CONNECTION_ACK_PACKET, 5, NULL, rocketnet_test_ack_plaintext, 11, NULL, rocketnet_test_session_c2s_key, rocketnet_test_ack_sealed, ROCKETNET_PACKET_OVERHEAD_BYTES + 11 },
    };

    for ( int i = 0; i < 7; i++ )
    {
        bytes = rocketnet_write_sealed_packet( packet, cases[i].packet_type, tag, cases[i].sequence,
                                               cases[i].session_nonce, cases[i].data, cases[i].data_bytes,
                                               ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                               cases[i].client_ephemeral, cases[i].key );

        rocketnet_check( bytes == cases[i].expected_wire_bytes );

        int sealed_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES + ( cases[i].session_nonce ? ROCKETNET_SESSION_NONCE_BYTES : 0 );
        rocketnet_check( memcmp( packet + sealed_offset, cases[i].expected_sealed, (size_t) ( cases[i].data_bytes + ROCKETNET_PACKET_TAG_BYTES ) ) == 0 );

        // and it opens: right data, right length, and the clear nonce comes
        // back on the types that carry one

        uint8_t opened[ROCKETNET_RECEIVE_CEILING];
        uint8_t session_nonce_out[ROCKETNET_SESSION_NONCE_BYTES];

        int opened_bytes = rocketnet_open_sealed_packet( opened, cases[i].session_nonce ? session_nonce_out : NULL, ROCKETNET_RECEIVE_CEILING,
                                                         packet, bytes, cases[i].packet_type, cases[i].sequence,
                                                         ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                         cases[i].client_ephemeral, cases[i].key );

        rocketnet_check( opened_bytes == cases[i].data_bytes );

        if ( cases[i].data_bytes > 0 )
        {
            rocketnet_check( memcmp( opened, cases[i].data, (size_t) cases[i].data_bytes ) == 0 );
        }
        if ( cases[i].session_nonce )
        {
            rocketnet_check( memcmp( session_nonce_out, rocketnet_test_session_nonce, ROCKETNET_SESSION_NONCE_BYTES ) == 0 );
        }
    }
}

void rocketnet_test_sealed_packet_refusals()
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t opened[ROCKETNET_RECEIVE_CEILING];

    const uint8_t payload_data[5] = { 0x68, 0x65, 0x6c, 0x6c, 0x6f };
    int bytes = rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag, 3,
                                               NULL, payload_data, 5,
                                               ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                               NULL, rocketnet_test_session_c2s_key );

    rocketnet_check( bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + 5 );

    // NEGATIVE: sequence zero is never built and never opens

    rocketnet_check( rocketnet_write_sealed_packet( packet + 100, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag, 0, NULL, payload_data, 5, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == 0 );
    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 0, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: the wrong key refuses

    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_s2c_key ) == -1 );

    // NEGATIVE: the wrong sequence refuses -- the nonce is the sequence

    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 4, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: the wrong protocol id refuses -- it lives in the AD

    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID + 1, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: the wrong salt refuses -- it lives in the AD

    const uint8_t wrong_salt[8] = { 0 };
    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, wrong_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: a different claimed type refuses -- the type lives in the AD,
    // so a challenge cannot be replayed as a denied

    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: truncation refuses, at every cut

    for ( int cut = 1; cut <= 16; cut++ )
    {
        rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes - cut, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );
    }

    // NEGATIVE: a flipped ciphertext byte refuses

    packet[ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES + 2] ^= 1;

    rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    packet[ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES + 2] ^= 1;

    // NEGATIVE: the nonce and ephemeral argument discipline is enforced both
    // ways -- a type that requires one refuses NULL, a type that forbids one
    // refuses its presence

    uint8_t session_nonce_out[ROCKETNET_SESSION_NONCE_BYTES];
    rocketnet_check( rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_CHALLENGE_PACKET, tag, 1, NULL, rocketnet_test_server_eph_public, 32, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, rocketnet_test_client_eph_public, rocketnet_test_handshake_s2c_key ) == 0 );
    rocketnet_check( rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag, 3, rocketnet_test_session_nonce, payload_data, 5, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == 0 );
    rocketnet_check( rocketnet_open_sealed_packet( opened, session_nonce_out, ROCKETNET_RECEIVE_CEILING, packet, bytes, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == -1 );

    // NEGATIVE: request and cookie are not sealed types

    rocketnet_check( rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_REQUEST_PACKET, tag, 1, NULL, payload_data, 5, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == 0 );
    rocketnet_check( rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_COOKIE_PACKET, tag, 1, NULL, payload_data, 5, ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, rocketnet_test_session_c2s_key ) == 0 );
}

void rocketnet_test_unsealed_packets()
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    // the request writer reproduces the assembled vector completely, from the
    // frozen token's parts, the vector salt and ephemeral, and a zero cookie

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, rocketnet_test_frozen_token );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_write_connection_request_packet( request, tag, NULL,
                                               rocketnet_test_salt,
                                               rocketnet_test_client_eph_public,
                                               token.connect_data );

    rocketnet_check( memcmp( request, rocketnet_test_assembled_request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES ) == 0 );

    // the cookie packet lays out exactly: prefilter, salt echoed clear,
    // expire, then the vector's mac

    uint8_t cookie[ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES];
    rocketnet_write_connection_cookie_packet( cookie, tag, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_mac );

    rocketnet_check( cookie[0] == ROCKETNET_CONNECTION_COOKIE_PACKET );
    rocketnet_check( cookie[1] == ROCKETNET_FILTER_EPOCH_UNKEYED );
    rocketnet_check( memcmp( cookie + 2, tag, ROCKETNET_FILTER_VALUE_BYTES ) == 0 );
    rocketnet_check( memcmp( cookie + ROCKETNET_PREFILTER_BYTES, rocketnet_test_salt, 8 ) == 0 );

    const uint8_t * p = cookie + ROCKETNET_PREFILTER_BYTES + 8;
    rocketnet_check( rocketnet_read_uint64( &p ) == ROCKETNET_TEST_CREATE_TS + 3 );
    rocketnet_check( memcmp( cookie + ROCKETNET_PREFILTER_BYTES + 16, rocketnet_test_cookie_mac, ROCKETNET_COOKIE_MAC_BYTES ) == 0 );
}

void rocketnet_test_open_sealed_respects_capacity()
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    // build a valid payload packet with 12 bytes of data

    const uint8_t payload[12] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };
    int packet_bytes = rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag, 3,
                                                      NULL, payload, 12,
                                                      ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                      NULL, rocketnet_test_session_c2s_key );

    rocketnet_check( packet_bytes > 0 );

    // a capacity one byte short of the 12-byte plaintext is refused before
    // any AEAD work: nothing is written past the caller's buffer

    uint8_t small_out[11];
    int opened = rocketnet_open_sealed_packet( small_out, NULL, (int) sizeof( small_out ), packet, packet_bytes,
                                               ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3,
                                               ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                               NULL, rocketnet_test_session_c2s_key );

    rocketnet_check( opened == -1 );

    // the negative control: a capacity exactly the plaintext's size opens it

    uint8_t exact_out[12];
    opened = rocketnet_open_sealed_packet( exact_out, NULL, (int) sizeof( exact_out ), packet, packet_bytes,
                                           ROCKETNET_CONNECTION_PAYLOAD_PACKET, 3,
                                           ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                           NULL, rocketnet_test_session_c2s_key );

    rocketnet_check( opened == 12 );
    rocketnet_check( memcmp( exact_out, payload, 12 ) == 0 );
}

void rocketnet_test_sequence_reconstruction()
{
    // the first packet of a phase: nothing opened, wire 1, reconstructs to 1

    rocketnet_check( rocketnet_reconstruct_sequence( 1, 0 ) == 1 );

    // ordinary progression inside the first epoch

    rocketnet_check( rocketnet_reconstruct_sequence( 1000, 999 ) == 1000 );
    rocketnet_check( rocketnet_reconstruct_sequence( 998, 999 ) == 998 );

    // a wire value of zero reconstructs to zero here, and the caller rejects
    // it: zero is never a real sequence

    rocketnet_check( rocketnet_reconstruct_sequence( 0, 0 ) == 0 );

    // crossing up into the next epoch

    rocketnet_check( rocketnet_reconstruct_sequence( 0, 0xFFFFFFFFULL ) == 0x100000000ULL );
    rocketnet_check( rocketnet_reconstruct_sequence( 5, 0xFFFFFFFFULL ) == 0x100000005ULL );

    // a late arrival from the epoch below

    rocketnet_check( rocketnet_reconstruct_sequence( 0xFFFFFFFF, 0x100000005ULL ) == 0xFFFFFFFFULL );

    // deep inside a high epoch, both directions

    rocketnet_check( rocketnet_reconstruct_sequence( 0x00000002, 0x500000001ULL ) == 0x500000002ULL );
    rocketnet_check( rocketnet_reconstruct_sequence( 0xFFFFFFF0, 0x500000001ULL ) == 0x4FFFFFFF0ULL );

    // the exact tie, 2^31 either way: the larger candidate wins

    rocketnet_check( rocketnet_reconstruct_sequence( 0, 0x17FFFFFFFULL ) == 0x200000000ULL );
}

void rocketnet_test_cookie()
{
    // the vector: client source 198.51.100.7:56789, the vector salt and
    // cookie key, expire = create + 3. the input encoding and the mac must
    // both reproduce Appendix A exactly. validation itself lives in the
    // request check sequence -- one implementation of the rule, tested where it runs.

    struct rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "198.51.100.7:56789" ) );

    uint8_t input[ROCKETNET_COOKIE_MAC_INPUT_IPV6_BYTES];
    int input_bytes = rocketnet_write_cookie_mac_input( input, &client_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3 );

    rocketnet_check( input_bytes == 23 );
    rocketnet_check( memcmp( input, rocketnet_test_cookie_mac_input, 23 ) == 0 );

    uint8_t mac[ROCKETNET_COOKIE_MAC_BYTES];
    rocketnet_check( rocketnet_generate_cookie_mac( mac, &client_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( mac, rocketnet_test_cookie_mac, ROCKETNET_COOKIE_MAC_BYTES ) == 0 );

    // the mac is a function of every input: address, port, salt, expire, key

    uint8_t other_mac[ROCKETNET_COOKIE_MAC_BYTES];
    struct rocketnet_address_t other_address;
    rocketnet_check( rocketnet_address_parse( &other_address, "198.51.100.8:56789" ) );

    rocketnet_check( rocketnet_generate_cookie_mac( other_mac, &other_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( other_mac, mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );

    rocketnet_check( rocketnet_address_parse( &other_address, "198.51.100.7:56790" ) );
    rocketnet_check( rocketnet_generate_cookie_mac( other_mac, &other_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( other_mac, mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );

    const uint8_t other_salt[ROCKETNET_CONNECTION_SALT_BYTES] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    rocketnet_check( rocketnet_generate_cookie_mac( other_mac, &client_address, other_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( other_mac, mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );

    rocketnet_check( rocketnet_generate_cookie_mac( other_mac, &client_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 4, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( other_mac, mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );

    // an ipv6 source encodes at the ipv6 length with family 2, group bytes
    // little-endian

    struct rocketnet_address_t ipv6_address;
    rocketnet_check( rocketnet_address_parse( &ipv6_address, "[2001:db8::7]:56789" ) );

    input_bytes = rocketnet_write_cookie_mac_input( input, &ipv6_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3 );

    rocketnet_check( input_bytes == ROCKETNET_COOKIE_MAC_INPUT_IPV6_BYTES );
    rocketnet_check( input[0] == 2 );
    rocketnet_check( input[1] == 0x01 && input[2] == 0x20 );   // group 2001 little-endian

    // the ipv6 mac is the keyed hash of that whole ipv6 input (there is no
    // published ipv6 vector, so the reference is the primitive itself over
    // the encoding checked above), differs from the ipv4 mac, and moves with
    // the last address group

    uint8_t ipv6_mac[ROCKETNET_COOKIE_MAC_BYTES];
    rocketnet_check( rocketnet_generate_cookie_mac( ipv6_mac, &ipv6_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );

    uint8_t reference_mac[ROCKETNET_COOKIE_MAC_BYTES];
    crypto_generichash( reference_mac, ROCKETNET_COOKIE_MAC_BYTES, input, (unsigned long long) input_bytes, rocketnet_test_cookie_key, ROCKETNET_COOKIE_KEY_BYTES );
    rocketnet_check( memcmp( ipv6_mac, reference_mac, ROCKETNET_COOKIE_MAC_BYTES ) == 0 );
    rocketnet_check( memcmp( ipv6_mac, mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );

    rocketnet_check( rocketnet_address_parse( &other_address, "[2001:db8::8]:56789" ) );
    rocketnet_check( rocketnet_generate_cookie_mac( other_mac, &other_address, rocketnet_test_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_check( memcmp( other_mac, ipv6_mac, ROCKETNET_COOKIE_MAC_BYTES ) != 0 );
}

void rocketnet_test_connection_keys()
{
    // both sides derive, from their own halves, exactly the four keys the
    // vectors publish -- and they agree with each other

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_check( rocketnet_derive_connection_keys( &client_keys,
                                                       rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                                       rocketnet_test_salt, rocketnet_test_session_nonce,
                                                       rocketnet_test_client_eph_secret, rocketnet_test_server_eph_public,
                                                       rocketnet_test_client_eph_public, rocketnet_test_server_eph_public ) );

    struct rocketnet_connection_keys_t server_keys;
    rocketnet_check( rocketnet_derive_connection_keys( &server_keys,
                                                       rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                                       rocketnet_test_salt, rocketnet_test_session_nonce,
                                                       rocketnet_test_server_eph_secret, rocketnet_test_client_eph_public,
                                                       rocketnet_test_client_eph_public, rocketnet_test_server_eph_public ) );

    rocketnet_check( memcmp( client_keys.handshake_client_to_server, rocketnet_test_handshake_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( client_keys.handshake_server_to_client, rocketnet_test_handshake_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( client_keys.session_client_to_server, rocketnet_test_session_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( client_keys.session_server_to_client, rocketnet_test_session_s2c_key, 32 ) == 0 );
    rocketnet_check( memcmp( &client_keys, &server_keys, sizeof( client_keys ) ) == 0 );

    // the handshake-only derivation matches the full one, so a client can
    // open a challenge before any ephemeral work

    struct rocketnet_connection_keys_t handshake_only;
    memset( &handshake_only, 0, sizeof( handshake_only ) );

    rocketnet_derive_handshake_keys( &handshake_only,
                                     rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                     rocketnet_test_salt, rocketnet_test_session_nonce );

    rocketnet_check( memcmp( handshake_only.handshake_client_to_server, rocketnet_test_handshake_c2s_key, 32 ) == 0 );
    rocketnet_check( memcmp( handshake_only.handshake_server_to_client, rocketnet_test_handshake_s2c_key, 32 ) == 0 );

    // a different salt or nonce changes every derived key: keys are per
    // connection by construction

    struct rocketnet_connection_keys_t other;
    const uint8_t other_salt[8] = { 9, 9, 9, 9, 9, 9, 9, 9 };
    rocketnet_derive_handshake_keys( &other, rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key, other_salt, rocketnet_test_session_nonce );
    rocketnet_check( memcmp( other.handshake_client_to_server, rocketnet_test_handshake_c2s_key, 32 ) != 0 );
    rocketnet_check( memcmp( other.handshake_server_to_client, rocketnet_test_handshake_s2c_key, 32 ) != 0 );

    const uint8_t other_nonce[8] = { 8, 8, 8, 8, 8, 8, 8, 8 };
    rocketnet_derive_handshake_keys( &other, rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key, rocketnet_test_salt, other_nonce );

    rocketnet_check( memcmp( other.handshake_client_to_server, rocketnet_test_handshake_c2s_key, 32 ) != 0 );

    // NEGATIVE: a small-order remote ephemeral refuses the whole derivation

    const uint8_t zero_point[32] = { 0 };
    rocketnet_check( !rocketnet_derive_connection_keys( &other,
                                                        rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                                        rocketnet_test_salt, rocketnet_test_session_nonce,
                                                        rocketnet_test_client_eph_secret, zero_point,
                                                        rocketnet_test_client_eph_public, rocketnet_test_server_eph_public ) );
}

void rocketnet_test_counters()
{
    // every counter has a name, values zero-initialize, and increments hold

    struct rocketnet_counters_t counters;
    memset( &counters, 0, sizeof( counters ) );

    for ( int i = 0; i < ROCKETNET_NUM_COUNTERS; i++ )
    {
        rocketnet_check( rocketnet_counter_name( i ) != NULL );
        rocketnet_check( strcmp( rocketnet_counter_name( i ), "???" ) != 0 );
        rocketnet_check( counters.values[i] == 0 );
    }

    counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED]++;
    counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED]++;

    rocketnet_check( counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED] == 2 );
    rocketnet_check( strcmp( rocketnet_counter_name( ROCKETNET_COUNTER_MAPPING_CREATED ), "MAPPING_CREATED" ) == 0 );
}

static void rocketnet_test_token_id( uint8_t * identifier, int seed )
{
    memset( identifier, 0, ROCKETNET_TOKEN_IDENTIFIER_BYTES );
    identifier[0] = (uint8_t) ( seed & 0xFF );
    identifier[1] = (uint8_t) ( ( seed >> 8 ) & 0xFF );
    identifier[15] = 0x5A;
}

void rocketnet_test_used_token_history()
{
    const uint64_t now = 1000;
    const uint64_t expire = now + 300;

    struct rocketnet_used_token_history_t * history = rocketnet_used_token_history_create( NULL, 8 );
    rocketnet_check( history );

    struct rocketnet_address_t address_a, address_b;
    rocketnet_check( rocketnet_address_parse( &address_a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "10.0.0.2:30000" ) );

    uint8_t id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_test_token_id( id, 1 );

    // unseen passes from anywhere; once recorded, bound to the first address

    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_a, now ) );
    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_b, now ) );

    rocketnet_used_token_history_record( history, id, &address_a, expire, now );

    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_a, now ) );
    rocketnet_check( !rocketnet_used_token_history_check( history, id, &address_b, now ) );

    // the same port on a different address, and the same address on a
    // different port, are different identities

    struct rocketnet_address_t address_a_other_port;
    rocketnet_check( rocketnet_address_parse( &address_a_other_port, "10.0.0.1:30001" ) );
    rocketnet_check( !rocketnet_used_token_history_check( history, id, &address_a_other_port, now ) );

    // recording again from the same address is harmless

    rocketnet_used_token_history_record( history, id, &address_a, expire, now );

    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_a, now ) );
    rocketnet_check( !rocketnet_used_token_history_check( history, id, &address_b, now ) );

    // entries expire with their tokens: past expiry the binding is gone,
    // which protects nothing the token expire check does not already refuse

    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_b, expire + 1 ) );

    // oldest-first eviction at capacity: fill the table, add one more, and
    // the oldest binding is flushed -- the documented attack shape the
    // standard sizes capacity against

    for ( int i = 2; i <= 9; i++ )
    {
        uint8_t fill_id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
        rocketnet_test_token_id( fill_id, i );

        rocketnet_used_token_history_record( history, fill_id, &address_a, expire, now );
    }

    uint8_t last_id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_test_token_id( last_id, 10 );

    rocketnet_used_token_history_record( history, last_id, &address_a, expire, now );

    // records ran 1 through 10 against capacity 8, so exact oldest-first
    // evicted ids 1 and 2; ids 3 through 10 stay bound

    rocketnet_check( rocketnet_used_token_history_check( history, id, &address_b, now ) );          // id 1 evicted

    uint8_t id_2[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_test_token_id( id_2, 2 );

    rocketnet_check( rocketnet_used_token_history_check( history, id_2, &address_b, now ) );        // id 2 evicted
    rocketnet_check( !rocketnet_used_token_history_check( history, last_id, &address_b, now ) );    // id 10 bound

    for ( int i = 3; i <= 9; i++ )
    {
        uint8_t bound_id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
        rocketnet_test_token_id( bound_id, i );
        rocketnet_check( !rocketnet_used_token_history_check( history, bound_id, &address_b, now ) );
    }

    rocketnet_used_token_history_destroy( history );
}

void rocketnet_test_used_token_claim_cannot_evict_binding()
{
    // claim pressure must not consume or evict binding-history capacity: the
    // response-binding table and the request-claim table are independent

    const uint64_t now = 1000;
    const uint64_t expire = now + 300;

    struct rocketnet_used_token_history_t * history = rocketnet_used_token_history_create( NULL, 4 );
    rocketnet_check( history );

    struct rocketnet_address_t address_a, address_b;
    rocketnet_check( rocketnet_address_parse( &address_a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "10.0.0.2:30000" ) );

    // a live response binding for token 1

    uint8_t id_a[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
    rocketnet_test_token_id( id_a, 1 );

    rocketnet_used_token_history_record( history, id_a, &address_a, expire, now );

    rocketnet_check( !rocketnet_used_token_history_check( history, id_a, &address_b, now ) );

    // fill the claim table with live claims for four distinct tokens

    for ( int i = 2; i <= 5; i++ )
    {
        uint8_t claim_id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
        rocketnet_test_token_id( claim_id, i );

        rocketnet_check( rocketnet_used_token_history_claim_record( history, claim_id, &address_b, ROCKETNET_TIME_SECONDS( 1005 ), ROCKETNET_TIME_SECONDS( 1000 ) ) == 1 );
    }

    // the claim table is full: a fifth fresh claim is refused, and the
    // refusal must not evict token 1's still-live binding
    {
        uint8_t claim_id[ROCKETNET_TOKEN_IDENTIFIER_BYTES];
        rocketnet_test_token_id( claim_id, 6 );

        rocketnet_check( rocketnet_used_token_history_claim_record( history, claim_id, &address_b, ROCKETNET_TIME_SECONDS( 1005 ), ROCKETNET_TIME_SECONDS( 1000 ) ) == 0 );
        rocketnet_check( !rocketnet_used_token_history_check( history, id_a, &address_b, now ) );
        rocketnet_check( rocketnet_used_token_history_check( history, id_a, &address_a, now ) );
    }

    rocketnet_used_token_history_destroy( history );
}

void rocketnet_test_encryption_map()
{
    struct rocketnet_encryption_map_t * map = rocketnet_encryption_map_create( NULL, 4 );
    rocketnet_check( map );
    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 0 );

    struct rocketnet_address_t address_a, address_b, address_c;
    rocketnet_check( rocketnet_address_parse( &address_a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "10.0.0.1:30001" ) );      // same ip, other port
    rocketnet_check( rocketnet_address_parse( &address_c, "[2001:db8::7]:30000" ) );

    // absent, then found once added; address and port together are identity

    rocketnet_check( rocketnet_encryption_map_find( map, &address_a ) == -1 );

    int index_a = rocketnet_encryption_map_add( map, &address_a, ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( index_a != -1 );

    rocketnet_check( rocketnet_encryption_map_find( map, &address_a ) == index_a );
    rocketnet_check( rocketnet_encryption_map_find( map, &address_b ) == -1 );

    // a fresh mapping: sequences start at one, no slot, not established

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( map, index_a );
    rocketnet_check( mapping->send_sequence_handshake == 1 );
    rocketnet_check( mapping->send_sequence_session == 1 );
    rocketnet_check( mapping->control->client_index == -1 );
    rocketnet_check( !mapping->control->established );
    rocketnet_check( mapping->control->handshake_deadline == ROCKETNET_TIME_SECONDS( 100 ) );

    // both families coexist

    int index_b = rocketnet_encryption_map_add( map, &address_b, ROCKETNET_TIME_SECONDS( 100 ) );
    int index_c = rocketnet_encryption_map_add( map, &address_c, ROCKETNET_TIME_SECONDS( 100 ) );

    rocketnet_check( index_b != -1 && index_c != -1 );
    rocketnet_check( rocketnet_encryption_map_find( map, &address_c ) == index_c );
    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 3 );

    // full refuses: mappings are never evicted

    struct rocketnet_address_t address_d, address_e;
    rocketnet_check( rocketnet_address_parse( &address_d, "10.0.0.4:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_e, "10.0.0.5:30000" ) );

    rocketnet_check( rocketnet_encryption_map_add( map, &address_d, ROCKETNET_TIME_SECONDS( 100 ) ) != -1 );
    rocketnet_check( rocketnet_encryption_map_add( map, &address_e, ROCKETNET_TIME_SECONDS( 100 ) ) == -1 );

    // remove zeroes the secrets (the session keys and nonce, and the connect
    // token's user data) and frees the slot for reuse; the rest of the entry
    // is unreachable until an add writes it whole

    memset( &mapping->keys, 0xAB, sizeof( mapping->keys ) );
    memset( mapping->session_nonce, 0xAB, sizeof( mapping->session_nonce ) );
    memset( mapping->user_data, 0xAB, sizeof( mapping->user_data ) );

    rocketnet_encryption_mapping_control_t * control = mapping->control;
    control->last_receive_time = ROCKETNET_TIME_SECONDS( 42 );

    rocketnet_encryption_map_remove_current( map, index_a );

    rocketnet_check( rocketnet_encryption_map_find( map, &address_a ) == -1 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 3 );

    const uint8_t * raw = (const uint8_t *) &mapping->keys;
    for ( int i = 0; i < (int) sizeof( mapping->keys ); i++ )
    {
        rocketnet_check( raw[i] == 0 );
    }

    for ( int i = 0; i < (int) sizeof( mapping->session_nonce ); i++ )
    {
        rocketnet_check( mapping->session_nonce[i] == 0 );
    }

    for ( int i = 0; i < (int) sizeof( mapping->user_data ); i++ )
    {
        rocketnet_check( mapping->user_data[i] == 0 );
    }

    const int index_reused = rocketnet_encryption_map_add( map, &address_e, ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( index_reused == index_a );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( control->last_receive_time == 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( control->last_receive_time == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_encryption_map_destroy( map );
}

// Two mappings at one address: find names the first until it leaves, then the second, and either may leave first

void rocketnet_test_encryption_map_beside()
{
    struct rocketnet_encryption_map_t * map = rocketnet_encryption_map_create( NULL, 3 );
    rocketnet_check( map );
    struct rocketnet_address_t a, b;
    rocketnet_check( rocketnet_address_parse( &a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &b, "10.0.0.2:30000" ) );
    const rocketnet_time_t deadline = ROCKETNET_TIME_SECONDS( 100 );

    const int first = rocketnet_encryption_map_add( map, &a, deadline );
    const int other = rocketnet_encryption_map_add( map, &b, deadline );
    rocketnet_check( rocketnet_encryption_map_beside( map, first ) == -1 );

    // the second leaves first

    int second = rocketnet_encryption_map_add_beside( map, first, deadline );
    rocketnet_check( second != -1 && second != first && second != other );
    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 3 );
    rocketnet_check( rocketnet_encryption_map_find( map, &a ) == first && rocketnet_encryption_map_beside( map, first ) == second );
    rocketnet_check( rocketnet_address_equal( rocketnet_encryption_map_address( map, second ), &a ) );
    rocketnet_check( rocketnet_encryption_map_add_beside( map, other, deadline ) == -1 );       // the table is full
    rocketnet_encryption_map_remove_current( map, second );
    rocketnet_check( rocketnet_encryption_map_find( map, &a ) == first && rocketnet_encryption_map_beside( map, first ) == -1 );

    // the first leaves first, and the second is then a mapping as any other

    second = rocketnet_encryption_map_add_beside( map, first, deadline );
    const uint64_t first_generation = rocketnet_encryption_map_owner_generation( map, first );
    rocketnet_encryption_map_remove_current( map, first );
    rocketnet_check( rocketnet_encryption_map_find( map, &a ) == second && rocketnet_encryption_map_beside( map, second ) == -1 );
    rocketnet_check( !rocketnet_encryption_map_remove_owned( map, first, first_generation ) );
    rocketnet_check( rocketnet_encryption_map_find( map, &b ) == other );
    const int third = rocketnet_encryption_map_add_beside( map, second, deadline );
    rocketnet_check( third == first && rocketnet_encryption_map_find( map, &a ) == second );
    rocketnet_encryption_map_remove_current( map, second );
    rocketnet_encryption_map_remove_current( map, third );
    rocketnet_check( rocketnet_encryption_map_find( map, &a ) == -1 && rocketnet_encryption_map_find( map, &b ) == other );
    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 1 );

    rocketnet_encryption_map_destroy( map );
}

void rocketnet_test_encryption_map_iterator()
{
    struct rocketnet_encryption_map_t * map = rocketnet_encryption_map_create( NULL, 8 );
    rocketnet_check( map );

    // empty iterates nothing

    int iterator = -1;
    rocketnet_check( !rocketnet_encryption_map_next( map, &iterator ) );

    struct rocketnet_address_t a, b, c;
    rocketnet_check( rocketnet_address_parse( &a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &b, "10.0.0.2:30000" ) );
    rocketnet_check( rocketnet_address_parse( &c, "10.0.0.3:30000" ) );

    int index_a = rocketnet_encryption_map_add( map, &a, ROCKETNET_TIME_SECONDS( 100 ) );
    int index_b = rocketnet_encryption_map_add( map, &b, ROCKETNET_TIME_SECONDS( 100 ) );
    int index_c = rocketnet_encryption_map_add( map, &c, ROCKETNET_TIME_SECONDS( 100 ) );

    // every live index yields exactly once

    int seen[8] = { 0 };
    iterator = -1;
    int count = 0;

    while ( rocketnet_encryption_map_next( map, &iterator ) )
    {
        seen[iterator]++;
        count++;
    }

    rocketnet_check( count == 3 );
    rocketnet_check( seen[index_a] == 1 && seen[index_b] == 1 && seen[index_c] == 1 );

    // removing the yielded index during iteration is safe -- the sweep's
    // whole pattern

    iterator = -1;

    while ( rocketnet_encryption_map_next( map, &iterator ) )
    {
        rocketnet_encryption_map_remove_current( map, iterator );
    }

    rocketnet_check( rocketnet_encryption_map_num_mappings( map ) == 0 );

    rocketnet_encryption_map_destroy( map );
}

// payloads generated with a pattern verifiable from the bytes alone: the
// start value derives from the length, so corruption anywhere and
// truncation to any other length both fail verification

static void rocketnet_test_generate_payload( uint8_t * payload_data, int payload_bytes )
{
    const int start = payload_bytes % 256;
    for ( int i = 0; i < payload_bytes; i++ )
    {
        payload_data[i] = (uint8_t) ( start + i );
    }
}

static int rocketnet_test_verify_payload( const uint8_t * payload_data, int payload_bytes )
{
    const int start = payload_bytes % 256;

    for ( int i = 0; i < payload_bytes; i++ )
    {
        if ( payload_data[i] != (uint8_t) ( start + i ) )
        {
            return 0;
        }
    }
    return 1;
}

// --- the request path check sequence ---

// one test server, built fresh per test: the vector keys, advertised at the
// vector address, empty tables, zeroed counters

struct rocketnet_test_server_t
{
    struct rocketnet_server_protocol_t server;
    struct rocketnet_counters_t counters;
    struct rocketnet_address_t client_address;
    uint64_t cookie_reply_sources[64];          // a harness-sized bitmap: 4096 bits
};

static void rocketnet_test_server_setup( struct rocketnet_test_server_t * test )
{
    memset( test, 0, sizeof( *test ) );

    struct rocketnet_server_protocol_t * server = &test->server;
    server->protocol_id = ROCKETNET_TEST_PROTOCOL_ID;

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( server->packet_filter, tag, ROCKETNET_FILTER_VALUE_BYTES );
    memcpy( server->server_key, rocketnet_test_server_key, 32 );
    memcpy( server->server_key_id, rocketnet_test_server_key_id, 8 );

    rocketnet_check( rocketnet_address_parse( &server->advertised_ipv4, "203.0.113.10:40000" ) );

    memcpy( server->cookie_key, rocketnet_test_cookie_key, 32 );
    server->cookie_lifetime_seconds = 3;
    server->handshakes_per_update = ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE;
    server->handshake_deadline_seconds = ROCKETNET_TIME_SECONDS( 5 );
    server->max_timeout_seconds = 0;
    server->encryption_map = rocketnet_encryption_map_create( NULL, 8 );
    server->used_token_history = rocketnet_used_token_history_create( NULL, 64 );
    server->client_slots = rocketnet_client_slots_create( NULL, 4 );
    server->acks = rocketnet_server_acks_create( NULL, 4 );
    server->counters = &test->counters;
    server->cookie_reply_sources = test->cookie_reply_sources;
    server->cookie_reply_source_words = 64;

    rocketnet_check( server->encryption_map && server->used_token_history && server->client_slots && server->acks );

    // reset the per-update handshake budget for this fresh server, exactly as
    // the transport does at the top of every update (the sweep over the empty
    // map is a no-op)

#if ROCKETNET_FIXED_POINT
    rocketnet_server_protocol_update( server, rocketnet_time_from_seconds( (int64_t) ROCKETNET_TEST_CREATE_TS ) );     // the token timestamp, in seconds, as the game time
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_server_protocol_update( server, ROCKETNET_TEST_CREATE_TS );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_check( rocketnet_address_parse( &test->client_address, "198.51.100.7:56789" ) );
}

static void rocketnet_test_server_teardown( struct rocketnet_test_server_t * test )
{
    // every test that owns a server ends with the server's counters balanced

    rocketnet_counters_assert_conserved( &test->counters );

    rocketnet_encryption_map_destroy( test->server.encryption_map );
    rocketnet_used_token_history_destroy( test->server.used_token_history );
    rocketnet_client_slots_destroy( test->server.client_slots );
    rocketnet_server_acks_destroy( test->server.acks );
}

// builds a valid request around a freshly minted token. the caller mutates
// the request or the server to construct each failing variant.

static void rocketnet_test_build_request( uint8_t * request, uint64_t client_id, const uint8_t * salt )
{
    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    private_fields.client_id = client_id;

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    rocketnet_write_connection_request_packet( request, tag, NULL, salt,
                                               rocketnet_test_client_eph_public,
                                               token.connect_data );
}

// runs a request and returns the result; before is the counters read before
// it, for asserting exactly which counters moved

static int rocketnet_test_process( struct rocketnet_test_server_t * test, const uint8_t * request, int request_bytes,
                                   uint8_t * response, int * response_bytes )
{
    return rocketnet_server_protocol_process_connection_request( &test->server, &test->client_address,
                                                                 request, request_bytes,
                                                                 ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ),
                                                                 response, response_bytes );
}

// the same, at an explicit timestamp: the decay sub-case advances the clock
// past the budget's window without re-minting a token, whose expiry is far out

static int rocketnet_test_process_at( struct rocketnet_test_server_t * test, const uint8_t * request, int request_bytes,
                                      uint64_t current_timestamp, uint8_t * response, int * response_bytes )
{
    return rocketnet_server_protocol_process_connection_request( &test->server, &test->client_address,
                                                                 request, request_bytes,
                                                                 current_timestamp, ROCKETNET_TIME_SECONDS( 100 ),
                                                                 response, response_bytes );
}

// the next server update, at the time the requests above are processed: it
// clears the per-update limits, so a cookie for a source that already had one
// is that update's first (standard/TRANSPORT.md t12 rule 7). A real client
// sends its requests at its send rate, one per update at most.

static void rocketnet_test_next_update( struct rocketnet_test_server_t * test )
{
    rocketnet_server_protocol_update( &test->server, ROCKETNET_TIME_SECONDS( 100 ) );
}

// a request that fails a check must count exactly: the arrival, and the one
// reason. everything else in the counter set stays untouched.

static void rocketnet_test_expect_reason( struct rocketnet_test_server_t * test,
                                          const struct rocketnet_counters_t * before,
                                          int reason )
{
    rocketnet_counters_expect( before, &test->counters, { { ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED, 1 }, { reason, 1 } } );
}

// the cookie exchange as a legitimate client performs it: first request gets
// a cookie, the cookie is copied into the request, and the request re-sent

static void rocketnet_test_pass_cookie_gate( struct rocketnet_test_server_t * test, uint8_t * request )
{
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    rocketnet_test_next_update( test );
    int result = rocketnet_test_process( test, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES );

    // the cookie packet echoes the salt in the clear; the client stores its
    // last 24 bytes and carries them in the return cookie field

    rocketnet_check( memcmp( response + ROCKETNET_PREFILTER_BYTES, request + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES, 8 ) == 0 );

    memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
}

void rocketnet_test_request_path_happy()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x1111222233334444ULL, rocketnet_test_salt );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    // first request: no cookie held, so the gate answers with a cookie and
    // allocates nothing

    rocketnet_test_pass_cookie_gate( &test, request );

    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_COOKIE] == 1 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );

    // second request carries the cookie: the full check sequence runs and a
    // challenge comes back

    int result = rocketnet_test_process( &test, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_MAPPING_CREATED] == 1 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );

    // the client completes its side from the wire bytes alone: reconstruct
    // the sequence, read the clear nonce, derive, open, recover the server
    // ephemeral -- the full loop the handshake depends on

    rocketnet_check( rocketnet_prefilter_check( response, response_bytes, test.server.packet_filter ) == ROCKETNET_CONNECTION_CHALLENGE_PACKET );

    const uint8_t * p = response + ROCKETNET_PREFILTER_BYTES;
    uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), 0 );
    rocketnet_check( sequence == 1 );

    uint8_t opened[ROCKETNET_RECEIVE_CEILING];
    uint8_t session_nonce[ROCKETNET_SESSION_NONCE_BYTES];

    // peek the nonce to derive, exactly as the reading order specifies

    memcpy( session_nonce, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, ROCKETNET_SESSION_NONCE_BYTES );

    struct rocketnet_connection_keys_t handshake_keys;
    rocketnet_derive_handshake_keys( &handshake_keys, rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                     rocketnet_test_salt, session_nonce );

    int opened_bytes = rocketnet_open_sealed_packet( opened, session_nonce, ROCKETNET_RECEIVE_CEILING, response, response_bytes,
                                                     ROCKETNET_CONNECTION_CHALLENGE_PACKET, sequence,
                                                     ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                     rocketnet_test_client_eph_public,
                                                     handshake_keys.handshake_server_to_client );

    rocketnet_check( opened_bytes == ROCKETNET_KEY_BYTES );

    // the recovered server ephemeral agrees with the mapping, and the
    // client's full derivation agrees with the server's stored keys

    int index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
    rocketnet_check( index != -1 );

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( test.server.encryption_map, index );
    rocketnet_check( memcmp( opened, mapping->server_ephemeral_public_key, ROCKETNET_KEY_BYTES ) == 0 );

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_check( rocketnet_derive_connection_keys( &client_keys,
                                                       rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                                       rocketnet_test_salt, session_nonce,
                                                       rocketnet_test_client_eph_secret, opened,
                                                       rocketnet_test_client_eph_public, opened ) );
    rocketnet_check( memcmp( &client_keys, &mapping->keys, sizeof( client_keys ) ) == 0 );

    // the mapping is filled exactly: identity, deadlines, sequences

    rocketnet_check( mapping->client_id == 0x1111222233334444ULL );
    rocketnet_check( mapping->control->timeout_seconds == ROCKETNET_TEST_TIMEOUT );
    rocketnet_check( !mapping->control->established );
    rocketnet_check( mapping->control->client_index == -1 );
    rocketnet_check( mapping->control->handshake_deadline == ROCKETNET_TIME_SECONDS( 105 ) );
    rocketnet_check( mapping->send_sequence_handshake == 2 );

    // a retransmitted request is answered byte-identical, and nothing new is
    // created: no second nonce, no second key set, ever

    uint8_t resent[ROCKETNET_RECEIVE_CEILING];
    int resent_bytes = 0;
    result = rocketnet_test_process( &test, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, resent, &resent_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( resent_bytes == response_bytes );
    rocketnet_check( memcmp( resent, response, (size_t) response_bytes ) == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_CHALLENGE_RESENT] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_MAPPING_CREATED] == 1 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );

    // received == sum of outcomes, by eye and by assertion

    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED] == 3 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_challenge_resend_checks_salt()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x1111222233334444ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    uint8_t stored[ROCKETNET_RECEIVE_CEILING];
    memcpy( stored, response, (size_t) response_bytes );
    const int stored_bytes = response_bytes;

    const uint8_t different_salt[ROCKETNET_CONNECTION_SALT_BYTES] = { 8, 7, 6, 5, 4, 3, 2, 1 };
    memcpy( request + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES, different_salt, sizeof( different_salt ) );

    response_bytes = 0;
    const struct rocketnet_counters_t before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == stored_bytes );
    rocketnet_check( memcmp( response, stored, (size_t) stored_bytes ) == 0 );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_CHALLENGE_RESENT );

    rocketnet_test_server_teardown( &test );
}

// The creation skew is inclusive. Keep the same valid request and advance
// only the injected server clock, from one second outside to the boundary.
void rocketnet_test_request_creation_skew()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, ROCKETNET_TEST_CLIENT_ID, rocketnet_test_salt );
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    const uint64_t boundary = ROCKETNET_TEST_CREATE_TS - 30;
    const struct rocketnet_counters_t before = test.counters;
    rocketnet_check( rocketnet_test_process_at( &test, request, sizeof( request ), boundary - 1,
                                                response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_CREATED_IN_FUTURE );

    rocketnet_check( rocketnet_test_process_at( &test, request, sizeof( request ), boundary,
                                                response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_refusals()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t good_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( good_request, 0x1111222233334444ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, good_request );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;

    int data_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES;

    // wrong size, one byte both ways

    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, good_request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES - 1, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SIZE );

    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, good_request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES + 1, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SIZE );

    // wrong version

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_VERSION] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );

    // a nonzero byte anywhere in the zero pad counts as a wrong version (t6.4)

    for ( int i = 0; i < ROCKETNET_CONNECT_DATA_PAD_BYTES; i++ )
    {
        memcpy( request, good_request, sizeof( request ) );
        request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_PAD + i] = 0x01;
        before = test.counters;

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );
    }

    // wrong protocol id

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_PROTOCOL_ID] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_PROTOCOL_ID );

    // expired token: the expire field is before create ts in the past. build
    // a request whose expire is in the past by minting with it -- the seal
    // must still open so the refusal is the expire check alone
    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        token_fields.expire_timestamp = ROCKETNET_TEST_CREATE_TS;      // <= now

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                                   rocketnet_test_client_eph_public,
                                                   token.connect_data );

        before = test.counters;

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_EXPIRED );
    }

    // a zero timeout and a negative one are both invalid

    memcpy( request, good_request, sizeof( request ) );
    memset( request + data_offset + ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT, 0, 4 );
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TIMEOUT_INVALID );

    memset( request + data_offset + ROCKETNET_CONNECT_DATA_OFFSET_TIMEOUT, 0xFF, 4 );   // -1
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TIMEOUT_INVALID );

    // bad address flags: none, and a reserved bit

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] = 0;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_BAD_ADDRESS_FLAGS );

    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_ADDRESS_FLAGS] = 0x05;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_BAD_ADDRESS_FLAGS );

    // not advertised here: the token names a different server address

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_IPV4] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_ADDRESS_NOT_ADVERTISED );

    // wrong server key: the token is sealed to a server this one is not

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_cookie_gate()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x2222333344445555ULL, rocketnet_test_salt );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;

    // a garbage cookie field: the mac cannot verify, a fresh cookie comes
    // back, and no asymmetric work was reached (nothing else counted)

    memset( request + ROCKETNET_PREFILTER_BYTES, 0xAB, ROCKETNET_COOKIE_FIELD_BYTES );

    // make the expire half plausible so the refusal is the mac, not expiry

    uint8_t * p = request + ROCKETNET_PREFILTER_BYTES;
    rocketnet_write_uint64( &p, ROCKETNET_TEST_CREATE_TS + 100 );

    before = test.counters;

    int result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY );

    // a genuinely expired cookie -- valid mac, past expiry -- gets a fresh
    // one, and counts as expired. only real clients with stale cookies land
    // here: the mac is checked first, so a forgery cannot hide under it.
    {
        uint64_t stale_expire = ROCKETNET_TEST_CREATE_TS;               // <= now

        uint8_t stale_mac[ROCKETNET_COOKIE_MAC_BYTES];
        rocketnet_check( rocketnet_generate_cookie_mac( stale_mac, &test.client_address, request + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES, stale_expire, rocketnet_test_cookie_key ) );

        p = request + ROCKETNET_PREFILTER_BYTES;
        rocketnet_write_uint64( &p, stale_expire );
        rocketnet_write_bytes( &p, stale_mac, ROCKETNET_COOKIE_MAC_BYTES );
    }
    rocketnet_test_next_update( &test );
    before = test.counters;

    result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COOKIE_EXPIRED );

    // and the forgery carrying a past expiry counts as a forgery

    memset( request + ROCKETNET_PREFILTER_BYTES, 0xAB, ROCKETNET_COOKIE_FIELD_BYTES );
    p = request + ROCKETNET_PREFILTER_BYTES;
    rocketnet_write_uint64( &p, ROCKETNET_TEST_CREATE_TS );             // <= now, forged mac

    rocketnet_test_next_update( &test );
    before = test.counters;

    result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY );

    // the cookie the server hands out is bound to the source address: the
    // same cookie presented from another address fails the mac

    memset( request + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );

    rocketnet_test_pass_cookie_gate( &test, request );

    struct rocketnet_address_t real_address = test.client_address;
    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.99:56789" ) );
    before = test.counters;

    result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY );

    test.client_address = real_address;

    // from the right address it proceeds all the way to a challenge

    before = test.counters;

    result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] == before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] + 1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_cookie_bounds_token_verifies()
{
    // one valid cookie proves a source can receive at its address, but must
    // not then buy unlimited token opens (the AEAD open under the server key)
    // from that address. the bound and window below match the server
    // protocol's own constants. A token whose seal does not open is a failed
    // verification against the source's budget.

    const int budget = ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET;
    const int window_seconds = ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS;

    const int sealed_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES +
                              ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES +
                              ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK;

    // one source, one cookie, a hundred mutated seals: at most the
    // budget's worth of opens run; the rest are refused before the open.
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( request, 0x5555666677778888ULL, rocketnet_test_salt );

        rocketnet_test_pass_cookie_gate( &test, request );

        struct rocketnet_counters_t before = test.counters;

        for ( int i = 0; i < 100; i++ )
        {
            uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
            memcpy( mutated, request, sizeof( mutated ) );
            mutated[sealed_offset] ^= 1;

            uint8_t response[ROCKETNET_RECEIVE_CEILING];
            int response_bytes = 0;
            rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
        }

        uint64_t failures = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK];
        uint64_t refused = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT];

        rocketnet_check( failures == (uint64_t) budget );
        rocketnet_check( refused == (uint64_t) ( 100 - budget ) );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY] == 0 );

        rocketnet_test_server_teardown( &test );
    }

    // one source's failures never refuse a valid request from
    // another source: an attacker exhausts its budget and a clean client
    // still connects.
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        uint8_t bad_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( bad_request, 0x1111222233334444ULL, rocketnet_test_salt );

        rocketnet_test_pass_cookie_gate( &test, bad_request );

        for ( int i = 0; i < budget; i++ )
        {
            uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
            memcpy( mutated, bad_request, sizeof( mutated ) );
            mutated[sealed_offset] ^= 1;

            uint8_t response[ROCKETNET_RECEIVE_CEILING];
            int response_bytes = 0;
            rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
        }

        // the attacker's own budget is spent: its next bad seal is
        // refused before the open.
        {
            uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
            memcpy( mutated, bad_request, sizeof( mutated ) );
            mutated[sealed_offset] ^= 1;

            uint8_t response[ROCKETNET_RECEIVE_CEILING];
            int response_bytes = 0;
            int result = rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );

            rocketnet_check( result == ROCKETNET_SERVER_PROCESS_IGNORED );
        }

        // a different, clean source still connects

        rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.99:56789" ) );

        uint8_t good_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( good_request, 0x2222333344445555ULL, rocketnet_test_salt );

        rocketnet_test_pass_cookie_gate( &test, good_request );

        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        int result = rocketnet_test_process( &test, good_request, sizeof( good_request ), response, &response_bytes );

        rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

        rocketnet_test_server_teardown( &test );
    }

    // nine cookie-valid sources taking turns cannot reset one another's
    // counts: the total verifies across all of them stays within the budget.
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        const int num_sources = 9;
        const int rounds = 50;
        uint8_t requests[num_sources][ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        struct rocketnet_address_t addresses[num_sources];

        for ( int i = 0; i < num_sources; i++ )
        {
            char address_string[64];
            snprintf( address_string, sizeof( address_string ), "198.51.100.%d:56789", 100 + i );

            rocketnet_check( rocketnet_address_parse( &test.client_address, address_string ) );
            addresses[i] = test.client_address;

            rocketnet_test_build_request( requests[i], UINT64_C( 0x5555666677778888 ) + (uint64_t) i, rocketnet_test_salt );

            rocketnet_test_pass_cookie_gate( &test, requests[i] );
        }

        struct rocketnet_counters_t before = test.counters;

        for ( int round = 0; round < rounds; round++ )
        {
            for ( int i = 0; i < num_sources; i++ )
            {
                uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
                memcpy( mutated, requests[i], sizeof( mutated ) );
                mutated[sealed_offset] ^= 1;

                uint8_t response[ROCKETNET_RECEIVE_CEILING];
                int response_bytes = 0;
                test.client_address = addresses[i];
                rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
            }
        }

        uint64_t failures = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK];
        uint64_t refused = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT];

        rocketnet_check( failures == (uint64_t) budget );
        rocketnet_check( refused == (uint64_t) ( num_sources * rounds - budget ) );

        rocketnet_test_server_teardown( &test );
    }

    // more distinct sources than the table holds: no source the table
    // remembers is displaced, so each of them stays refused for the rest of
    // the window. a source the full table cannot remember has no recorded
    // failure and is verified on each request, because refusing it would
    // refuse every honest first-time source (no global lockout,
    // proofs/tla/RNSecurityTables.tla HonestConnectsUnderFlood); those verifies are
    // bounded per update by the handshake work budget. one host reaches this
    // with source ports alone, since the address carries the port.
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        const int num_sources = ROCKETNET_TOKEN_VERIFY_TABLE_SLOTS + 32;
        const int rounds = 10;
        uint8_t requests[num_sources][ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        struct rocketnet_address_t addresses[num_sources];

        for ( int i = 0; i < num_sources; i++ )
        {
            char address_string[64];
            snprintf( address_string, sizeof( address_string ), "198.51.100.%d:56789", 100 + i );

            rocketnet_check( rocketnet_address_parse( &test.client_address, address_string ) );
            addresses[i] = test.client_address;

            rocketnet_test_build_request( requests[i], UINT64_C( 0x3333444455556666 ) + (uint64_t) i, rocketnet_test_salt );

            rocketnet_test_pass_cookie_gate( &test, requests[i] );
        }

        struct rocketnet_counters_t before = test.counters;

        for ( int round = 0; round < rounds; round++ )
        {
            for ( int i = 0; i < num_sources; i++ )
            {
                uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
                memcpy( mutated, requests[i], sizeof( mutated ) );
                mutated[sealed_offset] ^= 1;

                uint8_t response[ROCKETNET_RECEIVE_CEILING];
                int response_bytes = 0;
                test.client_address = addresses[i];
                rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
            }
        }

        uint64_t failures = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK];
        uint64_t refused = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] - before.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT];

        // round one: every source verifies once (the first 64 fill the table,
        // the rest go unrecorded). later rounds: the 64 remembered sources are
        // refused before the verify, the 32 unremembered ones verify again.

        const int slots = ROCKETNET_TOKEN_VERIFY_TABLE_SLOTS;
        rocketnet_check( failures == (uint64_t) ( num_sources + ( rounds - 1 ) * ( num_sources - slots ) ) );
        rocketnet_check( refused == (uint64_t) ( ( rounds - 1 ) * slots ) );
        rocketnet_check( test.server.counters->handshakes_processed_this_update <= (uint64_t) ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE );

        rocketnet_test_server_teardown( &test );
    }

    // the budget decays: past the window a source that exhausted it is
    // allowed again, so the refusal is not forever.
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( request, 0x777788889999AAAAULL, rocketnet_test_salt );

        rocketnet_test_pass_cookie_gate( &test, request );

        for ( int i = 0; i < budget; i++ )
        {
            uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
            memcpy( mutated, request, sizeof( mutated ) );
            mutated[sealed_offset] ^= 1;

            uint8_t response[ROCKETNET_RECEIVE_CEILING];
            int response_bytes = 0;
            rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
        }

        // still inside the window: one more is refused before the verify, and
        // the count of verifies actually run does not move.

        uint64_t failures = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK];

        {
            uint8_t mutated[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
            memcpy( mutated, request, sizeof( mutated ) );
            mutated[sealed_offset] ^= 1;

            uint8_t response[ROCKETNET_RECEIVE_CEILING];
            int response_bytes = 0;
            rocketnet_test_process( &test, mutated, sizeof( mutated ), response, &response_bytes );
        }

        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == failures );

        // past the window the verify runs again: a fresh cookie at a later
        // timestamp, then a mutated seal that is opened and fails again.

        uint64_t later = ROCKETNET_TEST_CREATE_TS + (uint64_t) window_seconds + 1;

        uint8_t request2[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( request2, 0x88889999AAAABBBBULL, rocketnet_test_salt );

        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        rocketnet_test_next_update( &test );
        int result = rocketnet_test_process_at( &test, request2, sizeof( request2 ), later, response, &response_bytes );

        rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );

        memcpy( request2 + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );

        failures = test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK];
        request2[sealed_offset] ^= 1;

        result = rocketnet_test_process_at( &test, request2, sizeof( request2 ), later, response, &response_bytes );

        rocketnet_check( result == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == failures + 1 );

        rocketnet_test_server_teardown( &test );
    }
}

// the gate's cost: the check sequence reads zero field, then mac, then expiry, so
// first contact -- a zero return cookie, the flood's shape -- is refused on
// the field alone and pays exactly one cookie mac, the fresh cookie the
// refusal sends, and none for a verification a zero field can never pass.

void rocketnet_test_cookie_zero_field_hashes_once()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // a rotation in flight: the previous cookie key is live, so a gate that
    // verifies before it reads the field pays both hashes -- the case the
    // audit counted as three

    test.server.cookie_rotation_seconds = 60;
    test.server.cookie_key_rotation_time = ROCKETNET_TIME_SECONDS( 100 );

    rocketnet_server_protocol_rotate_cookie_key_if_due( &test.server, ROCKETNET_TIME_SECONDS( 100 ) );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x6666777788889999ULL, rocketnet_test_salt );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    struct rocketnet_counters_t counters_before = test.counters;
    uint64_t hashes_before = rocketnet_server_cookie_mac_count();

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &counters_before, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_COOKIE );
    rocketnet_check( rocketnet_server_cookie_mac_count() - hashes_before == 1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_crypto_refusals()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t good_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( good_request, 0x3333444455556666ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, good_request );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;

    int data_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES;
    // a flipped byte of the sealed block: everything cheap passes, the open
    // under the server key is what refuses. A public field changed after
    // minting (the create timestamp, which no cheap rung refuses for a one
    // second change) refuses the same way through the same counter: the
    // public fields are the seal's associated data.

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK + 50] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );

    memcpy( request, good_request, sizeof( request ) );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_CREATE] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );

    // a forged token: right constants and this server's key id, sealed under
    // a key that is not this server's. The key id is not authorization; the
    // open is, exactly as the standard and the token tests pin.
    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_other_server_key, token_data ) );
        memcpy( token_data + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                                   rocketnet_test_client_eph_public,
                                                   token.connect_data );

        memcpy( request + ROCKETNET_PREFILTER_BYTES, good_request + ROCKETNET_PREFILTER_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
        before = test.counters;

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );
        rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    }

    // a small-order client ephemeral: every check passes until the
    // scalarmult refuses, and no mapping is created

    memcpy( request, good_request, sizeof( request ) );
    memset( request + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, 0, ROCKETNET_KEY_BYTES );
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_SMALL_ORDER_KEY );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );

    rocketnet_test_server_teardown( &test );
}

static void rocketnet_test_client_derive_from_challenge( const uint8_t * challenge, int challenge_bytes,
                                                         struct rocketnet_connection_keys_t * keys, const uint8_t * salt = rocketnet_test_salt );
static void rocketnet_test_client_build_response( uint8_t * response, const struct rocketnet_connection_keys_t * keys, const uint8_t * salt = rocketnet_test_salt );

void rocketnet_test_request_path_state_refusals()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x4444555566667777ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_counters_t before;

    // the first valid request claims the token for its address and is
    // answered with a challenge (standard/TRANSPORT.md t12; proofs/tla/ReceiveOrder.tla, Claim). the claim lives until the
    // handshake deadline, so the same token from another address is refused
    // before any token open or keypair work.

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    uint8_t challenge[ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES];
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    memcpy( challenge, response, sizeof( challenge ) );

    struct rocketnet_address_t real_address = test.client_address;
    struct rocketnet_address_t second_address;
    rocketnet_check( rocketnet_address_parse( &second_address, "198.51.100.50:56789" ) );
    struct rocketnet_address_t third_address;
    rocketnet_check( rocketnet_address_parse( &third_address, "198.51.100.51:56789" ) );

    // the replayed request needs a cookie for the new address first; even
    // with it, the claim refuses the token and spends no cryptography

    uint8_t replayed[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    memcpy( replayed, request, sizeof( replayed ) );
    memset( replayed + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
    test.client_address = second_address;

    rocketnet_test_pass_cookie_gate( &test, replayed );

    before = test.counters;
    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, replayed, sizeof( replayed ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED );

    rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );

    // a second client from another address with a fresh token for the same
    // client id gets its own challenge before the first connects -- the token
    // differs, so the claim does not refuse it

    uint8_t fresh[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( fresh, 0x4444555566667777ULL, rocketnet_test_salt );

    test.client_address = second_address;

    rocketnet_test_pass_cookie_gate( &test, fresh );

    rocketnet_check( rocketnet_test_process( &test, fresh, sizeof( fresh ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    uint8_t second_challenge[ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES];
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    memcpy( second_challenge, response, sizeof( second_challenge ) );

    // the real client opens its challenge and responds: the token is bound
    // to its address and admitted

    struct rocketnet_connection_keys_t keys;
    rocketnet_test_client_derive_from_challenge( challenge, sizeof( challenge ), &keys );

    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &keys );

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &real_address, client_response, sizeof( client_response ),
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );

    // bound now: the same request replayed from a third address is refused
    // after one hash

    memcpy( replayed, request, sizeof( replayed ) );
    memset( replayed + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
    test.client_address = third_address;

    rocketnet_test_pass_cookie_gate( &test, replayed );

    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, replayed, sizeof( replayed ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED );

    test.client_address = real_address;

    // the second token's response is refused while the first connection
    // lives: one token, one live connection, by the client id the token
    // carries

    rocketnet_test_client_derive_from_challenge( second_challenge, sizeof( second_challenge ), &keys );
    rocketnet_test_client_build_response( client_response, &keys );

    const uint64_t refused_before = test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED];

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &second_address, client_response, sizeof( client_response ),
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED] == refused_before + 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    // once the first connection has closed, its slot is free and the second
    // token may connect inside its expiry: the accepted residual risk
    // (docs/SESSION.md, Token reuse)

    uint8_t burst[ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;

    rocketnet_server_protocol_disconnect_client( &test.server, 0, burst, &burst_count, &burst_bytes );

    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &second_address, client_response, sizeof( client_response ),
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED] == refused_before + 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    rocketnet_test_server_teardown( &test );
}

// Takeover on a full server (proofs/tla/RNTakeover.tla): who lost his connection comes back into his own place, a
// stranger does not, nor does a second window while the first is heard, nor a token that has connected before.

static int rocketnet_test_process_from( struct rocketnet_test_server_t * test, const struct rocketnet_address_t * from,
                                        const uint8_t * request, int request_bytes, uint64_t current_timestamp, rocketnet_time_t current_time,
                                        uint8_t * response, int * response_bytes );

void rocketnet_test_takeover()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    const rocketnet_time_t second = ROCKETNET_TIME_SECONDS( 1 );
    test.server.takeover_silence = second / 2;

    const uint64_t Player = 0xAAAA0001, Stranger = 0xBBBB0002;
    struct rocketnet_address_t old_address, new_address, other_address;
    rocketnet_check( rocketnet_address_parse( &old_address, "198.51.100.60:1000" ) );
    rocketnet_check( rocketnet_address_parse( &new_address, "198.51.100.60:2000" ) );
    rocketnet_check( rocketnet_address_parse( &other_address, "198.51.100.61:3000" ) );

    uint8_t response[ROCKETNET_RECEIVE_CEILING], payload[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0, payload_bytes = 0, payload_client_index = -1;

    const auto ask = [&]( const struct rocketnet_address_t & from, uint8_t * request, rocketnet_time_t time )
    {
        rocketnet_server_protocol_update( &test.server, time );
        memset( request + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
        rocketnet_check( rocketnet_test_process_from( &test, &from, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, ROCKETNET_TEST_CREATE_TS, time,
                                                      response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
        memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
        return rocketnet_test_process_from( &test, &from, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes );
    };
    const auto answer = [&]( uint8_t * client_response )
    {
        struct rocketnet_connection_keys_t keys;
        rocketnet_test_client_derive_from_challenge( response, response_bytes, &keys );
        rocketnet_test_client_build_response( client_response, &keys );
    };
    const auto respond = [&]( const struct rocketnet_address_t & from, const uint8_t * client_response, rocketnet_time_t time )
    {
        return rocketnet_server_protocol_process_packet( &test.server, &from, client_response, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES, ROCKETNET_TEST_CREATE_TS, time,
                                                         response, &response_bytes, payload, &payload_bytes, &payload_client_index );
    };

    // the player, and three others in the other places

    const rocketnet_time_t start = ROCKETNET_TIME_SECONDS( 100 );
    uint8_t first_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES], first_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_build_request( first_request, Player, rocketnet_test_salt );
    rocketnet_check( ask( old_address, first_request, start ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    answer( first_response );
    rocketnet_check( respond( old_address, first_response, start ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    struct rocketnet_encryption_mapping_t * old = rocketnet_encryption_map_entry( test.server.encryption_map, rocketnet_encryption_map_find( test.server.encryption_map, &old_address ) );
    old->control->timeout_seconds = 10;
    uint8_t nothing[ROCKETNET_USER_DATA_BYTES] = {};
    for ( uint64_t i = 0; i < 3; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xD000 + i, -1, 0xD000 + i, nothing ) != -1 );
    }

    // a second window, with a fresh token, while the first is heard

    uint8_t again[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES], again_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_build_request( again, Player, rocketnet_test_salt );
    rocketnet_check( ask( new_address, again, start + second * 4 / 10 ) == ROCKETNET_SERVER_PROCESS_IGNORED );

    // silent for long enough: it is asked to prove itself, and the stranger is not let in

    const rocketnet_time_t back = start + second * 6 / 10;
    uint8_t stranger[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( stranger, Stranger, rocketnet_test_salt );
    rocketnet_check( ask( other_address, stranger, back ) == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_check( ask( new_address, again, back ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    answer( again_response );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 4 );         // a request alone moves nobody

    // the old connection is heard after all, before the answer comes: it stays

    old->control->last_receive_time = back;
    rocketnet_check( respond( new_address, again_response, back ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_server_protocol_update( &test.server, back );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 4 && test.server.num_kept_places == 0 );

    // silent again. The answer makes the old one time out, and the place is kept from the stranger

    const rocketnet_time_t later = back + second * 6 / 10;
    rocketnet_check( respond( new_address, again_response, later ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( respond( new_address, again_response, later ) == ROCKETNET_SERVER_PROCESS_IGNORED && test.server.num_kept_places == 1 );
    const uint64_t timed_out = test.counters.values[ROCKETNET_COUNTER_CLIENT_TIMED_OUT];
    rocketnet_check( ask( other_address, stranger, later ) == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 3 && test.counters.values[ROCKETNET_COUNTER_CLIENT_TIMED_OUT] == timed_out + 1 );
    rocketnet_check( respond( new_address, again_response, later ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 4 && test.server.num_kept_places == 0 );
    rocketnet_check( ask( other_address, stranger, later ) == ROCKETNET_SERVER_PROCESS_SEND_DENIED );

    // the token that connected first gets nowhere from another address, however silent the player is

    const rocketnet_time_t long_after = later + second * 2;
    rocketnet_check( ask( other_address, first_request, long_after ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( rocketnet_client_slots_find( test.server.client_slots, Player ) != -1 && rocketnet_client_slots_num_connected( test.server.client_slots ) == 4 );

    // nor from its own, the player's old network: its time is over

    rocketnet_check( ask( old_address, first_request, long_after ) == ROCKETNET_SERVER_PROCESS_IGNORED );

    // a place is not kept for ever

    uint8_t third[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES], third_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_encryption_map_entry( test.server.encryption_map, rocketnet_encryption_map_find( test.server.encryption_map, &new_address ) )->control->timeout_seconds = 10;
    rocketnet_test_build_request( third, Player, rocketnet_test_salt );
    rocketnet_check( ask( old_address, third, long_after ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    answer( third_response );
    rocketnet_check( respond( old_address, third_response, long_after ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( ask( other_address, stranger, long_after + second * 4 ) == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_check( ask( other_address, stranger, long_after + second * 6 ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    rocketnet_test_server_teardown( &test );
}

// Takeover from the old connection's own address and port. Whoever asks there, with whatever token, the connection
// stays as it is and its packets are taken, until its own client has proven a fresh token's keys

static int rocketnet_test_write_session_packet_salted( uint8_t * packet, uint8_t packet_type, uint64_t sequence, const uint8_t * type_data, int type_data_bytes,
                                                       const uint8_t * salt, const uint8_t * key );

void rocketnet_test_takeover_same_address()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    struct rocketnet_server_protocol_t * server = &test.server;
    const rocketnet_time_t second = ROCKETNET_TIME_SECONDS( 1 );
    server->takeover_silence = second / 2;

    const uint64_t Player = 0xAAAA0001, Stranger = 0xBBBB0002;
    struct rocketnet_address_t address;
    rocketnet_check( rocketnet_address_parse( &address, "198.51.100.60:1000" ) );

    struct Attempt
    {
        uint8_t salt[ROCKETNET_CONNECTION_SALT_BYTES];
        uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        uint8_t answer[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
        struct rocketnet_connection_keys_t keys;
        uint64_t sequence;
    };
    Attempt first = {}, stranger = {}, lost = {}, back = {};
    const auto begin = [&]( Attempt & a, uint64_t client_id )
    {
        randombytes_buf( a.salt, sizeof( a.salt ) );
        rocketnet_test_build_request( a.request, client_id, a.salt );
    };
    begin( first, Player );
    begin( stranger, Stranger );
    begin( lost, Player );
    begin( back, Player );

    uint8_t response[ROCKETNET_RECEIVE_CEILING], payload[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0, payload_bytes = 0, payload_client_index = -1;
    const auto process = [&]( const uint8_t * packet, int bytes, rocketnet_time_t time )
    {
        return rocketnet_server_protocol_process_packet( server, &address, packet, bytes, ROCKETNET_TEST_CREATE_TS, time,
                                                         response, &response_bytes, payload, &payload_bytes, &payload_client_index );
    };
    const auto ask = [&]( Attempt & a, rocketnet_time_t time )
    {
        rocketnet_server_protocol_update( server, time );       // an address has one cookie an update
        memset( a.request + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
        int result = process( a.request, sizeof( a.request ), time );
        if ( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE )
        {
            memcpy( a.request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
            result = process( a.request, sizeof( a.request ), time );
        }
        if ( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE )
        {
            rocketnet_test_client_derive_from_challenge( response, response_bytes, &a.keys, a.salt );
            rocketnet_test_client_build_response( a.answer, &a.keys, a.salt );
        }
        return result;
    };
    const auto heard = [&]( Attempt & a, rocketnet_time_t time )
    {
        uint8_t keep_alive[8], packet[ROCKETNET_RECEIVE_CEILING];
        uint8_t * w = keep_alive;
        rocketnet_write_uint32( &w, 0 );
        rocketnet_write_uint32( &w, 4 );
        const int bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ++a.sequence, keep_alive, sizeof( keep_alive ),
                                                                      a.salt, a.keys.session_client_to_server );
        return process( packet, bytes, time ) == ROCKETNET_SERVER_PROCESS_ACCEPTED;
    };
    const auto mappings = [&]()
    { return rocketnet_encryption_map_num_mappings( server->encryption_map ); };
    const auto counter = [&]( int index )
    { return test.counters.values[index]; };

    const rocketnet_time_t start = ROCKETNET_TIME_SECONDS( 100 );
    rocketnet_check( ask( first, start ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( process( first.answer, sizeof( first.answer ), start ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    const int old = rocketnet_encryption_map_find( server->encryption_map, &address );
    rocketnet_encryption_map_control( server->encryption_map, old )->timeout_seconds = 10;
    rocketnet_check( heard( first, start ) );

    // while the connection is heard, its address provokes nothing: not even a cookie

    rocketnet_check( ask( back, start + second * 4 / 10 ) == ROCKETNET_SERVER_PROCESS_IGNORED && response_bytes == 0 );
    rocketnet_check( counter( ROCKETNET_COUNTER_CONNECTION_REQUEST_ALREADY_CONNECTED ) == 1 && mappings() == 1 );

    // it falls silent. A stranger with a good token of his own gets nowhere at that address, and one open an update

    rocketnet_time_t now = start + second * 6 / 10;
    rocketnet_check( ask( stranger, now ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    for ( uint64_t i = 0; i < 3; i++ )
    {
        rocketnet_check( counter( ROCKETNET_COUNTER_CONNECTION_REQUEST_ALREADY_CONNECTED ) == 2 + i );
        rocketnet_check( test.counters.handshakes_processed_this_update == 1 && mappings() == 1 );
        rocketnet_check( process( stranger.request, sizeof( stranger.request ), now ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    }

    // nor does the token that made the connection, sent again: it is not even opened

    rocketnet_check( ask( first, now ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.handshakes_processed_this_update == 0 && mappings() == 1 );

    // a fresh token of the player's own is asked to prove itself. The connection beside it is untouched: a request
    // moves nobody, and what the connection sends is taken, so it is heard and keeps its place

    rocketnet_check( ask( lost, now ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE && mappings() == 2 );
    rocketnet_check( rocketnet_encryption_map_find( server->encryption_map, &address ) == old );
    rocketnet_check( rocketnet_client_slots_find( server->client_slots, Player ) != -1 );
    rocketnet_check( heard( first, now ) );
    rocketnet_check( process( lost.answer, sizeof( lost.answer ), now ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_server_protocol_update( server, now );
    rocketnet_check( server->num_kept_places == 0 && rocketnet_client_slots_num_connected( server->client_slots ) == 1 && heard( first, now ) );

    // silent again. Another fresh token takes the place of the handshake that waits, never the connection's, and the
    // answer to the handshake that is gone says nothing

    now += second * 6 / 10;
    rocketnet_check( ask( back, now ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE && mappings() == 2 );
    rocketnet_check( process( lost.answer, sizeof( lost.answer ), now ) == ROCKETNET_SERVER_PROCESS_IGNORED && server->num_kept_places == 0 );
    rocketnet_check( process( back.request, sizeof( back.request ), now ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE && mappings() == 2 );      // sent again

    // the answer proves the keys: the old connection times out in this update, and the client has its place at the next

    rocketnet_check( process( back.answer, sizeof( back.answer ), now ) == ROCKETNET_SERVER_PROCESS_IGNORED && server->num_kept_places == 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( server->client_slots ) == 1 && mappings() == 2 );
    rocketnet_server_protocol_update( server, now );
    rocketnet_check( counter( ROCKETNET_COUNTER_CLIENT_TIMED_OUT ) == 1 && rocketnet_client_slots_num_connected( server->client_slots ) == 0 && mappings() == 1 );
    rocketnet_check( process( back.answer, sizeof( back.answer ), now ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_slots_find( server->client_slots, Player ) != -1 && server->num_kept_places == 0 );
    rocketnet_check( !heard( first, now ) && heard( back, now ) );

    // a handshake nobody answers leaves the connection beside it alone when its time is over

    const int current = rocketnet_encryption_map_find( server->encryption_map, &address );
    rocketnet_encryption_map_control( server->encryption_map, current )->timeout_seconds = 60;
    begin( lost, Player );
    now += second;
    rocketnet_check( ask( lost, now ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE && mappings() == 2 );
    now += server->handshake_deadline_seconds;
    rocketnet_server_protocol_update( server, now );
    rocketnet_check( mappings() == 1 && rocketnet_encryption_map_find( server->encryption_map, &address ) == current && heard( back, now ) );

    // and without takeover the address stays closed, however long the silence

    server->takeover_silence = 0;
    rocketnet_check( ask( lost, now + second * 30 ) == ROCKETNET_SERVER_PROCESS_IGNORED && response_bytes == 0 && mappings() == 1 );

    rocketnet_test_server_teardown( &test );
}

// All of a full server's players come back at once, each with his answer in the same updates as the others'

void rocketnet_test_takeover_everybody()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    test.server.takeover_silence = ROCKETNET_TIME_SECONDS( 1 ) / 2;

    uint8_t response[ROCKETNET_RECEIVE_CEILING], payload[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0, payload_bytes = 0, payload_client_index = -1;
    struct rocketnet_address_t address[2][4];
    uint8_t answer[2][4][ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];

    const auto respond = [&]( int life, int i, rocketnet_time_t time )
    {
        return rocketnet_server_protocol_process_packet( &test.server, &address[life][i], answer[life][i], ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES, ROCKETNET_TEST_CREATE_TS, time,
                                                         response, &response_bytes, payload, &payload_bytes, &payload_client_index );
    };
    const auto ask = [&]( int life, int i, rocketnet_time_t time )
    {
        char text[64];
        (void) snprintf( text, sizeof( text ), "198.51.100.%d:%d", 60 + i, 1000 + life );
        rocketnet_check( rocketnet_address_parse( &address[life][i], text ) );
        uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        rocketnet_test_build_request( request, 0xAAAA0000 + (uint64_t) i, rocketnet_test_salt );
        rocketnet_server_protocol_update( &test.server, time );
        rocketnet_check( rocketnet_test_process_from( &test, &address[life][i], request, sizeof( request ), ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
        memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
        rocketnet_check( rocketnet_test_process_from( &test, &address[life][i], request, sizeof( request ), ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
        struct rocketnet_connection_keys_t keys;
        rocketnet_test_client_derive_from_challenge( response, response_bytes, &keys );
        rocketnet_test_client_build_response( answer[life][i], &keys );
    };

    const rocketnet_time_t start = ROCKETNET_TIME_SECONDS( 100 ), back = start + ROCKETNET_TIME_SECONDS( 1 );
    for ( int i = 0; i < 4; i++ )
    {
        ask( 0, i, start );
        rocketnet_check( respond( 0, i, start ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
        rocketnet_encryption_map_entry( test.server.encryption_map, rocketnet_encryption_map_find( test.server.encryption_map, &address[0][i] ) )->control->timeout_seconds = 10;
    }
    for ( int i = 0; i < 4; i++ )
    {
        ask( 1, i, back );
    }

    // one starts an update before the other: the first one's place is free while the second's is still held

    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_check( respond( 1, i, back ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        if ( i > 0 )
        {
            rocketnet_check( respond( 1, i - 1, back ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
        }
        rocketnet_server_protocol_update( &test.server, back );
    }
    rocketnet_check( respond( 1, 3, back ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 4 && test.server.num_kept_places == 0 );

    rocketnet_test_server_teardown( &test );
}

// Some hundred steps of three clients on a server for two, one second an update, with every token also tried from
// another address: never more connections than places, a stolen token never gets anywhere, and takeovers, refusals and
// denials all happen

void rocketnet_test_takeover_walk()
{
    struct Token
    {
        struct rocketnet_address_t address;
        uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        uint8_t answer[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
        struct rocketnet_connection_keys_t keys;
        uint64_t sequence;
        bool cookie, bound;
    };
    const int Clients = 3, Each = 14, Slots = 2, Timeout = 4;
    static Token tokens[Clients][Each];
    memset( tokens, 0, sizeof( tokens ) );

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    struct rocketnet_server_protocol_t * server = &test.server;
    server->takeover_silence = ROCKETNET_TIME_SECONDS( 1 );
    server->handshake_deadline_seconds = ROCKETNET_TIME_SECONDS( 2 );
    uint8_t nothing[ROCKETNET_USER_DATA_BYTES] = {};
    for ( uint64_t i = 0; i < 4 - (uint64_t) Slots; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( server->client_slots, 0xD000 + i, -1, 0xD000 + i, nothing ) != -1 );
    }

    const rocketnet_time_t start = ROCKETNET_TIME_SECONDS( 100 );
    int tick = 0;
    const auto now = [&]()
    { return start + ROCKETNET_TIME_SECONDS( 1 ) * tick; };
    const auto client_id = []( int c )
    { return 0xAAAA0000 + (uint64_t) c; };
    const auto mapping_of = [&]( const Token & t ) -> struct rocketnet_encryption_mapping_t *
    {
        const int index = rocketnet_encryption_map_find( server->encryption_map, &t.address );
        return index == -1 ? NULL : rocketnet_encryption_map_entry( server->encryption_map, index );
    };

    for ( int c = 0; c < Clients; c++ )
    {
        for ( int k = 0; k < Each; k++ )
        {
            char text[64];
            (void) snprintf( text, sizeof( text ), "198.51.100.%d:%d", 60 + c, 1000 + k );
            rocketnet_check( rocketnet_address_parse( &tokens[c][k].address, text ) );
            rocketnet_test_build_request( tokens[c][k].request, client_id( c ), rocketnet_test_salt );
        }
    }

    uint8_t response[ROCKETNET_RECEIVE_CEILING], payload[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0, payload_bytes = 0, payload_client_index = -1;
    const auto process = [&]( const struct rocketnet_address_t & from, const uint8_t * packet, int bytes )
    {
        return rocketnet_server_protocol_process_packet( server, &from, packet, bytes, ROCKETNET_TEST_CREATE_TS, now(), response, &response_bytes, payload, &payload_bytes, &payload_client_index );
    };

    int rows = 0;
    uint32_t random = 12345;
    const auto below = [&]( int n )
    {
        random = random * 1664525u + 1013904223u;
        return (int) ( ( random >> 8 ) % (uint32_t) n );
    };

    int took_over = 0, refused = 0, denied = 0;
    for ( int step = 0; step < 900; step++ )
    {
        const int c = below( Clients );
        // the clients' tokens come into use one after the other
        const int k = std::max( 0, std::min( Each - 1, step * Each / 900 - below( 3 ) ) );
        Token & t = tokens[c][k];
        struct rocketnet_encryption_mapping_t * mapping = mapping_of( t );
        const bool live = mapping && mapping->control->client_index != -1;

        switch ( below( 9 ) )
        {
            case 0:
            case 1:
            case 2:     // the token is presented
            {
                if ( mapping )
                {
                    break;
                }
                if ( !t.cookie )
                {
                    t.cookie = process( t.address, t.request, sizeof( t.request ) ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE;
                    if ( !t.cookie )
                    {
                        break;
                    }
                    memcpy( t.request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
                }
                const int result = process( t.address, t.request, sizeof( t.request ) );
                if ( result == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE )
                {
                    rocketnet_test_client_derive_from_challenge( response, response_bytes, &t.keys );
                    rocketnet_test_client_build_response( t.answer, &t.keys );
                    mapping_of( t )->control->timeout_seconds = Timeout;
                }
                denied += result == ROCKETNET_SERVER_PROCESS_SEND_DENIED;
                refused += result == ROCKETNET_SERVER_PROCESS_IGNORED;
                rows++;
                break;
            }
            case 3:
            case 4:
            case 5:     // its client answers the challenge, perhaps again
            {
                if ( !mapping || live )
                {
                    break;
                }
                const int kept = server->num_kept_places;
                (void) process( t.address, t.answer, sizeof( t.answer ) );
                t.bound = true;
                t.sequence = 0;
                took_over += server->num_kept_places > kept;
                rows++;
                break;
            }
            case 6:     // somebody else has the token. Until a response binds it, it is claimed only while its handshake lasts
            {
                if ( !t.cookie || ( !t.bound && ( !mapping || mapping->control->handshake_deadline <= now() ) ) )
                {
                    break;
                }
                struct rocketnet_address_t thief;
                rocketnet_check( rocketnet_address_parse( &thief, "198.51.100.99:9999" ) );
                uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
                memcpy( request, t.request, sizeof( request ) );
                memset( request + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
                if ( process( thief, request, sizeof( request ) ) != ROCKETNET_SERVER_PROCESS_SEND_COOKIE )
                {
                    break;      // one cookie an update for an address
                }
                memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
                const int result = process( thief, request, sizeof( request ) );
                rocketnet_check( result == ROCKETNET_SERVER_PROCESS_IGNORED );
                rows++;
                break;
            }
            case 7:     // a packet of a connection
            {
                if ( !live )
                {
                    break;
                }
                uint8_t keep_alive[8], packet[ROCKETNET_RECEIVE_CEILING];
                uint8_t * w = keep_alive;
                rocketnet_write_uint32( &w, 0 );
                rocketnet_write_uint32( &w, 4 );
                const int bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ++t.sequence, keep_alive, sizeof( keep_alive ),
                                                                              mapping->connection_salt, t.keys.session_client_to_server );
                const int result = process( t.address, packet, bytes );
                rocketnet_check( result == ROCKETNET_SERVER_PROCESS_ACCEPTED );
                rows++;
                break;
            }
            default:    // the update ends, and time goes on
                rocketnet_server_protocol_update( server, now() );
                tick++;
                rows++;
                break;
        }
        rocketnet_check( rocketnet_client_slots_num_connected( server->client_slots ) <= 4 );
    }
    rocketnet_check( rows > 300 && took_over > 5 && refused > 5 && denied > 5 );
    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_slots_and_denial()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // every slot taken: the check sequence runs all the way to the denied, sealed
    // under keys derived for this attempt, openable by the client from the
    // wire bytes alone

    uint8_t dummy_user_data[ROCKETNET_USER_DATA_BYTES];
    memset( dummy_user_data, 0, sizeof( dummy_user_data ) );

    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xD000 + (uint64_t) i, -1,
                                                        0xD000 + (uint64_t) i, dummy_user_data ) == i );
    }

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x5555666677778888ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before = test.counters;
    int result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_DENIED_WIRE_BYTES );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_SLOTS );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );

    // the client opens the denied from the wire: sequence 1, the clear
    // nonce, handshake keys derived from it

    rocketnet_check( rocketnet_prefilter_check( response, response_bytes, test.server.packet_filter ) == ROCKETNET_CONNECTION_DENIED_PACKET );

    const uint8_t * p = response + ROCKETNET_PREFILTER_BYTES;
    uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), 0 );
    rocketnet_check( sequence == 1 );

    uint8_t session_nonce[ROCKETNET_SESSION_NONCE_BYTES];
    memcpy( session_nonce, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, ROCKETNET_SESSION_NONCE_BYTES );

    struct rocketnet_connection_keys_t keys;
    rocketnet_derive_handshake_keys( &keys, rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                     rocketnet_test_salt, session_nonce );

    uint8_t opened[64];
    int opened_bytes = rocketnet_open_sealed_packet( opened, session_nonce, ROCKETNET_RECEIVE_CEILING, response, response_bytes,
                                                     ROCKETNET_CONNECTION_DENIED_PACKET, sequence,
                                                     ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                     NULL, keys.handshake_server_to_client );

    rocketnet_check( opened_bytes == 0 );

    // with slots free again, the same request now builds a mapping -- and
    // when the mapping table itself is full, the refusal is counted twice:
    // the request reason and the lifecycle rollup

    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_client_slots_release( test.server.client_slots, i );
    }

    for ( int i = 0; i < 8; i++ )
    {
        char address_string[64];
        snprintf( address_string, sizeof( address_string ), "198.51.100.%d:56789", 100 + i );

        rocketnet_check( rocketnet_address_parse( &test.client_address, address_string ) );

        uint8_t fill_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        uint8_t fill_salt[8];
        memcpy( fill_salt, rocketnet_test_salt, 8 );
        fill_salt[0] = (uint8_t) i;

        rocketnet_test_build_request( fill_request, UINT64_C( 0x6000000000000000 ) + (uint64_t) i, fill_salt );

        rocketnet_test_pass_cookie_gate( &test, fill_request );

        rocketnet_check( rocketnet_test_process( &test, fill_request, sizeof( fill_request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    }

    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 8 );

    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.200:56789" ) );

    uint8_t overflow_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( overflow_request, 0x7777888899990000ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, overflow_request );
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, overflow_request, sizeof( overflow_request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );

    for ( int i = 0; i < ROCKETNET_NUM_COUNTERS; i++ )
    {
        uint64_t expected = before.values[i];

        if ( i == ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED ||
             i == ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_ADD_MAPPING ||
             i == ROCKETNET_COUNTER_MAPPING_TABLE_FULL )
        {
            expected++;
        }

        rocketnet_check( test.counters.values[i] == expected );
    }

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_one_token_many_addresses_refused_cheaply()
{
    // one valid token from many source addresses: the first request claims
    // the token and buys one half-open mapping; every later address is
    // refused at the claim rung before any token open or keypair work.
    // a full map refuses at its own cheap rung, also before any crypto.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x9100000000000001ULL, rocketnet_test_salt );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;

    struct rocketnet_address_t first_address;
    rocketnet_check( rocketnet_address_parse( &first_address, "198.51.100.10:40000" ) );

    test.client_address = first_address;
    rocketnet_test_pass_cookie_gate( &test, request );

    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );
    rocketnet_check( rocketnet_crypto_tally_get().token_open == 1 );
    rocketnet_check( rocketnet_crypto_tally_get().keypair == 1 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult > 0 );

    // the same token from six other ports is refused with no crypto spent
    // and no second mapping. at BASE every one of these was answered with a
    // challenge and bought a mapping (test_one_token_many_addresses_refused_cheaply.BASE)

    for ( int i = 0; i < 6; i++ )
    {
        struct rocketnet_address_t other_address;
        char address_string[64];
        snprintf( address_string, sizeof( address_string ), "198.51.100.%d:40001", 20 + i );
        rocketnet_check( rocketnet_address_parse( &other_address, address_string ) );

        uint8_t replay[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        memcpy( replay, request, sizeof( replay ) );
        memset( replay + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );
        test.client_address = other_address;

        rocketnet_test_pass_cookie_gate( &test, replay );

        before = test.counters;
        rocketnet_crypto_tally_reset();

        rocketnet_check( rocketnet_test_process( &test, replay, sizeof( replay ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED );

        rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );
        rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
        rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
        rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );
    }

    // fill the map with seven further distinct tokens, one address each

    for ( int i = 0; i < 7; i++ )
    {
        struct rocketnet_address_t fill_address;
        char address_string[64];
        snprintf( address_string, sizeof( address_string ), "198.51.100.%d:40002", 40 + i );
        rocketnet_check( rocketnet_address_parse( &fill_address, address_string ) );

        test.client_address = fill_address;

        uint8_t fill_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
        uint8_t fill_salt[8];
        memcpy( fill_salt, rocketnet_test_salt, 8 );
        fill_salt[0] = (uint8_t) ( i + 1 );

        rocketnet_test_build_request( fill_request, UINT64_C( 0x9200000000000000 ) + (uint64_t) i, fill_salt );

        rocketnet_test_pass_cookie_gate( &test, fill_request );

        rocketnet_check( rocketnet_test_process( &test, fill_request, sizeof( fill_request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    }

    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 8 );

    // a fresh token at a fresh address now finds the map full: refused,
    // counted with the map's two counters, and no crypto spent

    struct rocketnet_address_t overflow_address;
    rocketnet_check( rocketnet_address_parse( &overflow_address, "198.51.100.200:40003" ) );

    test.client_address = overflow_address;

    uint8_t overflow_request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( overflow_request, 0x9300000000000000ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, overflow_request );

    before = test.counters;
    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, overflow_request, sizeof( overflow_request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );

    for ( int i = 0; i < ROCKETNET_NUM_COUNTERS; i++ )
    {
        uint64_t expected = before.values[i];

        if ( i == ROCKETNET_COUNTER_CONNECTION_REQUEST_RECEIVED ||
             i == ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_ADD_MAPPING ||
             i == ROCKETNET_COUNTER_MAPPING_TABLE_FULL )
        {
            expected++;
        }

        rocketnet_check( test.counters.values[i] == expected );
    }

    rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 8 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_full_server_refuses_before_keypair()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t dummy_user_data[ROCKETNET_USER_DATA_BYTES];
    memset( dummy_user_data, 0, sizeof( dummy_user_data ) );

    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xD000 + (uint64_t) i, -1,
                                                        0xD000 + (uint64_t) i, dummy_user_data ) == i );
    }

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, 0x5555666677778888ULL, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before = test.counters;
    rocketnet_crypto_tally_reset();

    int result = rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes );

    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_SLOTS );
    rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().aead_seal == 1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_cheap_refusals_spend_no_crypto()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    int data_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES;

    // wrong version: refused at the version rung, before any cryptography

    rocketnet_test_build_request( request, 0x0B0B, rocketnet_test_salt );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_VERSION] ^= 1;
    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );

    rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().aead_seal == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().aead_open == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );

    // no cookie: refused at the cookie gate, before any cryptography

    rocketnet_test_build_request( request, 0x0A0A, rocketnet_test_salt );
    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );

    rocketnet_check( rocketnet_crypto_tally_get().keypair == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().scalarmult == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().aead_seal == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().aead_open == 0 );
    rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_ordering()
{
    // multi-fault packets: the suite's single-fault tests pin WHICH check
    // refuses; these pin THAT the checks run in the standard's order, which
    // is the security argument itself. the cookie, version, already-connected
    // and resend packets each fail two rungs or more, and the earlier one must
    // win with the later one's counter untouched. the client-id packet carries
    // one fault: it pins that rung below the cookie gate and the seal (it is
    // reached only once both pass), not a race between two faults.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;
    int data_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES;
    int sealed_offset = data_offset + ROCKETNET_CONNECT_DATA_OFFSET_SEALED_BLOCK;

    // no cookie AND a broken seal: the cookie gate wins, and no token
    // cryptography runs -- COULD_NOT_OPEN_SEALED_BLOCK must not move. this
    // is the ordering the whole check sequence exists for.

    rocketnet_test_build_request( request, 0x0A0A, rocketnet_test_salt );
    request[sealed_offset] ^= 1;
    before = test.counters;
    rocketnet_crypto_tally_reset();

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_COOKIE );
    rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );

    // a wrong server key id AND no cookie: the key id rung sits above the
    // cookie gate, so the request is refused with nothing emitted

    rocketnet_test_build_request( request, 0x0A0B, rocketnet_test_salt );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );

    // a bad version AND no cookie: the version check wins and NOTHING is
    // emitted -- a garbage packet carrying the filter value must never turn the
    // server into a cookie reflector

    rocketnet_test_build_request( request, 0x0B0B, rocketnet_test_salt );
    request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_VERSION] ^= 1;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION );

    // the already-connected rung: a mapping holding a slot for this source
    // address. one lookup, no crypto, nothing emitted, and it beats
    // everything below it
    {
        int connected_mapping = rocketnet_encryption_map_add( test.server.encryption_map, &test.client_address, ROCKETNET_TIME_SECONDS( 1000 ) );
        rocketnet_check( connected_mapping != -1 );

        rocketnet_encryption_map_entry( test.server.encryption_map, connected_mapping )->control->client_index = 0;

        rocketnet_test_build_request( request, 0x0C0C, rocketnet_test_salt );
        before = test.counters;

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( response_bytes == 0 );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_ALREADY_CONNECTED );

        rocketnet_encryption_map_remove_current( test.server.encryption_map, connected_mapping );
    }

    // the client-id rung, hooked: reached only after the seal opens

    rocketnet_test_build_request( request, 0x0D0D, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t taken_user_data[ROCKETNET_USER_DATA_BYTES];
    memset( taken_user_data, 0, sizeof( taken_user_data ) );

    int taken_slot = rocketnet_client_slots_assign( test.server.client_slots, 0x0D0D, -1, 0x0D0D, taken_user_data );
    rocketnet_check( taken_slot != -1 );

    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED );

    rocketnet_client_slots_release( test.server.client_slots, taken_slot );

    // the same token again in this update is refused at the repeat rung,
    // before the verify, by the same reason (TRANSPORT.md t12 rule 9 item
    // 6); the next update verifies it again, and with the slot now free it
    // is challenged below

    before = test.counters;
    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED );
    rocketnet_server_protocol_update( &test.server, ROCKETNET_TIME_SECONDS( 100 ) );

    // the resend rung fires for a garbage body from a mapped address --
    // pinning its position above the version check: a mapping is answered
    // with its stored challenge no matter what the bytes claim

    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    uint8_t garbage[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    memset( garbage, 0xEE, sizeof( garbage ) );
    memcpy( garbage + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES,
            rocketnet_test_salt, ROCKETNET_CONNECTION_SALT_BYTES );

    uint8_t resent[ROCKETNET_RECEIVE_CEILING];
    int resent_bytes = 0;
    before = test.counters;

    rocketnet_check( rocketnet_test_process( &test, garbage, sizeof( garbage ), resent, &resent_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( resent_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );
    rocketnet_check( memcmp( resent, response, (size_t) resent_bytes ) == 0 );
    rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_CHALLENGE_RESENT );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_uncovered_rungs()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    struct rocketnet_counters_t before;
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    // WRONG_SERVER_KEY: a valid token sealed under another server's key, with
    // that key's id -- refused at the key id rung, before the cookie gate and
    // before any cryptography
    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_other_server_key, token_data ) );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt, rocketnet_test_client_eph_public, token.connect_data );

        before = test.counters;
        rocketnet_crypto_tally_reset();

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( response_bytes == 0 );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_SERVER_KEY );
        rocketnet_check( rocketnet_crypto_tally_get().token_open == 0 );
    }

    // COULD_NOT_OPEN_SEALED_BLOCK: a forgery. The block is sealed under
    // another key, and the forger writes this server's key id over its own:
    // every cheap rung passes and the open refuses it
    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_other_server_key, token_data ) );
        memcpy( token_data + ROCKETNET_CONNECT_DATA_OFFSET_SERVER_KEY_ID, rocketnet_test_server_key_id, ROCKETNET_SERVER_KEY_ID_BYTES );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt, rocketnet_test_client_eph_public, token.connect_data );

        uint8_t salt[8];
        memcpy( salt, rocketnet_test_salt, 8 );
        salt[7] ^= 1;
        memcpy( request + ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES, salt, 8 );

        rocketnet_test_pass_cookie_gate( &test, request );

        before = test.counters;
        rocketnet_crypto_tally_reset();

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );
        rocketnet_check( rocketnet_crypto_tally_get().token_open == 1 );
        rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    }

    // COULD_NOT_OPEN_SEALED_BLOCK: a genuine token with one public field
    // changed after minting (here the create timestamp, which no cheap rung
    // reads). The associated data no longer matches and the open refuses it
    {
        rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.70:56789" ) );

        rocketnet_test_build_request( request, 0x7070, rocketnet_test_salt );

        const int data_offset = ROCKETNET_PREFILTER_BYTES + ROCKETNET_COOKIE_FIELD_BYTES + ROCKETNET_CONNECTION_SALT_BYTES + ROCKETNET_KEY_BYTES;
        request[data_offset + ROCKETNET_CONNECT_DATA_OFFSET_CREATE] ^= 1;

        rocketnet_test_pass_cookie_gate( &test, request );

        before = test.counters;

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK );
    }

    // the retired counters never move in v3

    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY] == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SEALED_MISMATCH] == 0 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_request_path_config_branches()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    // the ipv6 advertised branch: a token naming a DIFFERENT server's ipv4
    // but THIS server's ipv6 is accepted when the request arrives over IPv6
    // -- the arrival family's token address is the one checked
    // (TokenAddressAdvertised), not only the first

    rocketnet_check( rocketnet_address_parse( &test.server.advertised_ipv6, "[2001:db8::1]:40000" ) );
    rocketnet_check( rocketnet_address_parse( &test.client_address, "[2001:db8::7]:56789" ) );

    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        token_fields.address_flags = ROCKETNET_ADDRESS_FLAG_IPV4 | ROCKETNET_ADDRESS_FLAG_IPV6;

        const uint8_t other_server[6] = { 198, 51, 100, 1, 0x40, 0x9c };
        memcpy( token_fields.ipv4_address, other_server, 6 );

        uint8_t * q = token_fields.ipv6_address;
        const uint16_t groups[8] = { 0x2001, 0x0db8, 0, 0, 0, 0, 0, 1 };
        for ( int i = 0; i < 8; i++ )
        {
            rocketnet_write_uint16( &q, groups[i] );
        }

        rocketnet_write_uint16( &q, 40000 );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt, rocketnet_test_client_eph_public, token.connect_data );

        rocketnet_test_pass_cookie_gate( &test, request );

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    }

    // the timeout clamp: a huge timeout lands in the mapping clamped

    test.server.max_timeout_seconds = 30;
    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.60:56789" ) );

    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        token_fields.timeout_seconds = 9999;

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt, rocketnet_test_client_eph_public, token.connect_data );

        rocketnet_test_pass_cookie_gate( &test, request );

        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

        int index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
        rocketnet_check( index != -1 );
        rocketnet_check( rocketnet_encryption_map_entry( test.server.encryption_map, index )->control->timeout_seconds == 30 );
    }

    // a negative timeout is refused: there is no switch that accepts it. unlike
    // the bit-flipped field of the request-check walk, this token is validly
    // sealed with -1; the timeout rung sits above the cookie gate, so the
    // refusal must be counted there and nowhere else

    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.61:56789" ) );

    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

        token_fields.timeout_seconds = -1;

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

        struct rocketnet_connect_token_t token;
        rocketnet_read_connect_token( &token, token_data );

        rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt, rocketnet_test_client_eph_public, token.connect_data );

        struct rocketnet_counters_t before = test.counters;
        rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_test_expect_reason( &test, &before, ROCKETNET_COUNTER_CONNECTION_REQUEST_TIMEOUT_INVALID );
        rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == -1 );
    }

    // the previous cookie key: a cookie minted under the old key is accepted
    // for one rotation period after the key changes

    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.62:56789" ) );
    rocketnet_test_build_request( request, 0x0F0F, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    test.server.cookie_rotation_seconds = 60;
    test.server.cookie_key_rotation_time = ROCKETNET_TIME_SECONDS( 100 );
    rocketnet_server_protocol_rotate_cookie_key_if_due( &test.server, ROCKETNET_TIME_SECONDS( 100 ) );

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    // nonce freshness across mapping lifetimes: the same request after the
    // first mapping dies yields a different nonce and different bytes --
    // no key or nonce ever recurs

    rocketnet_check( rocketnet_address_parse( &test.client_address, "198.51.100.63:56789" ) );
    rocketnet_test_build_request( request, 0x1F1F, rocketnet_test_salt );

    rocketnet_test_pass_cookie_gate( &test, request );

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    uint8_t first_challenge[ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES];
    memcpy( first_challenge, response, sizeof( first_challenge ) );

    {
        int index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
        rocketnet_check( index != -1 );

        rocketnet_encryption_map_remove_current( test.server.encryption_map, index );
    }

    rocketnet_check( rocketnet_test_process( &test, request, sizeof( request ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( memcmp( response + 8, first_challenge + 8, ROCKETNET_SESSION_NONCE_BYTES ) != 0 );
    rocketnet_check( memcmp( response, first_challenge, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES ) != 0 );

    rocketnet_test_server_teardown( &test );
}

// one cookie-valid connection request, minted with its own token (a unique
// create timestamp, so the token identifier is unique) and its own source
// address, so it reaches the cookie gate and then the handshake budget rather
// than an earlier "challenge resent" rung. out_address is the address the
// request was built for, and the caller passes it to the process call.

static void rocketnet_test_build_budget_request( uint8_t * request, int index,
                                                 const uint8_t * cookie_key,
                                                 struct rocketnet_address_t * out_address )
{
    char addr_str[64];
    snprintf( addr_str, sizeof( addr_str ), "10.1.%d.%d:56789", ( index / 255 ) + 1, ( index % 255 ) + 1 );
    rocketnet_check( rocketnet_address_parse( out_address, addr_str ) );

    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    token_fields.create_timestamp = ROCKETNET_TEST_CREATE_TS - 1 - (uint64_t) index;
    private_fields.client_id = (uint64_t) index;

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                               rocketnet_test_client_eph_public,
                                               token.connect_data );

    // a valid return cookie for this request's own address: expire first, then
    // the 16-byte mac, per the cookie field layout

    const uint64_t cookie_expire = ROCKETNET_TEST_CREATE_TS + 3;

    uint8_t cookie_mac[ROCKETNET_COOKIE_MAC_BYTES];
    rocketnet_check( rocketnet_generate_cookie_mac( cookie_mac, out_address, rocketnet_test_salt, cookie_expire, cookie_key ) );

    uint8_t * cookie = request + ROCKETNET_PREFILTER_BYTES;
    rocketnet_write_uint64( &cookie, cookie_expire );
    memcpy( cookie, cookie_mac, ROCKETNET_COOKIE_MAC_BYTES );
}

void rocketnet_test_handshake_work_budget_per_update()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // a second server, alive beside the first, so the per-server budget is
    // observable: after the first spends its whole budget, the second's first
    // request must still be processed.

    struct rocketnet_test_server_t other;
    rocketnet_test_server_setup( &other );

    const int num_requests = 16000;
    const int budget = ROCKETNET_SERVER_MAX_HANDSHAKES_PER_UPDATE;

    // room for a half-open mapping and a request claim per verified request:
    // a full table refuses before the verify, and only a request that
    // reaches the verify spends budget

    rocketnet_encryption_map_destroy( test.server.encryption_map );
    rocketnet_used_token_history_destroy( test.server.used_token_history );
    test.server.encryption_map = rocketnet_encryption_map_create( NULL, 2 * budget );
    test.server.used_token_history = rocketnet_used_token_history_create( NULL, 2 * budget );
    rocketnet_check( test.server.encryption_map && test.server.used_token_history );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    // 16000 cookie-valid requests in one update: the budget caps how many
    // reach the token open, and every request beyond it is dropped -- the
    // drop count is exact, not merely "at most", and it is counted, not just
    // returned as a code.

    int verified = 0;

    for ( int i = 0; i < num_requests; i++ )
    {
        struct rocketnet_address_t addr;
        rocketnet_test_build_budget_request( request, i, test.server.cookie_key, &addr );

        int result = rocketnet_server_protocol_process_connection_request( &test.server, &addr,
                                                                           request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                                                           ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes );
        if ( result != ROCKETNET_SERVER_PROCESS_BUDGET_EXCEEDED )
        {
            verified++;
        }
    }

    rocketnet_check( verified == budget );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED] == (uint64_t) ( num_requests - budget ) );

    // the budget is per server: the second server's first request is processed
    // even after the first spent its whole budget, and its own drop counter
    // stays untouched.
    {
        struct rocketnet_address_t addr;
        rocketnet_test_build_budget_request( request, 0, other.server.cookie_key, &addr );

        int result = rocketnet_server_protocol_process_connection_request( &other.server, &addr,
                                                                           request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                                                           ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes );

        rocketnet_check( result != ROCKETNET_SERVER_PROCESS_BUDGET_EXCEEDED );
        rocketnet_check( other.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED] == 0 );
    }

    rocketnet_test_server_teardown( &other );
    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_replay_protection()
{
    struct rocketnet_replay_protection_t replay;
    memset( &replay, 0, sizeof( replay ) );

    // a fresh window has received nothing

    rocketnet_check( !rocketnet_replay_already_received( &replay, 1 ) );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 1000 ) );

    // each sequence is accepted exactly once

    rocketnet_replay_advance( &replay, 1 );
    rocketnet_check( rocketnet_replay_already_received( &replay, 1 ) );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 2 ) );

    // out of order within the window is fine, and each still only once

    rocketnet_replay_advance( &replay, 5 );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 3 ) );
    rocketnet_replay_advance( &replay, 3 );
    rocketnet_check( rocketnet_replay_already_received( &replay, 3 ) );
    rocketnet_check( rocketnet_replay_already_received( &replay, 5 ) );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 2 ) );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 4 ) );

    // a partial skip clears exactly the entries it jumps past

    rocketnet_replay_advance( &replay, 10 );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 6 ) );
    rocketnet_check( !rocketnet_replay_already_received( &replay, 9 ) );
    rocketnet_check( rocketnet_replay_already_received( &replay, 10 ) );

    // below the window is refused as too old -- indistinguishable from
    // received, and refused either way

    struct rocketnet_replay_protection_t high;
    memset( &high, 0, sizeof( high ) );
    rocketnet_replay_advance( &high, ROCKETNET_REPLAY_WINDOW_BITS + 44 );
    rocketnet_check( rocketnet_replay_already_received( &high, 44 ) );      // exactly the discarded floor
    rocketnet_check( !rocketnet_replay_already_received( &high, 45 ) );

    // a far-ahead advance clears the whole window: a sequence one full lap
    // later shares a ring bit with an old one and must not inherit it

    struct rocketnet_replay_protection_t lap;
    memset( &lap, 0, sizeof( lap ) );
    rocketnet_replay_advance( &lap, 1 );
    rocketnet_replay_advance( &lap, ROCKETNET_REPLAY_WINDOW_BITS + 1 );                                  // same ring bit as 1
    rocketnet_check( rocketnet_replay_already_received( &lap, ROCKETNET_REPLAY_WINDOW_BITS + 1 ) );
    rocketnet_check( rocketnet_replay_already_received( &lap, 1 ) );        // too old now, refused
    rocketnet_check( !rocketnet_replay_already_received( &lap, 2 ) );       // inside the retained window and not received

    // the standard's phase separation: two independent windows never
    // interact -- handshake and session replay state are separate structs

    struct rocketnet_replay_protection_t a, b;
    memset( &a, 0, sizeof( a ) );
    memset( &b, 0, sizeof( b ) );
    rocketnet_replay_advance( &a, 7 );
    rocketnet_check( !rocketnet_replay_already_received( &b, 7 ) );
}

void rocketnet_test_replay_long_skip_clears_whole_window()
{
    struct rocketnet_replay_protection_t replay;
    memset( &replay, 0, sizeof( replay ) );

    const uint64_t window_bits = ROCKETNET_REPLAY_WINDOW_BITS;
    const int window_words = (int) ( ROCKETNET_REPLAY_WINDOW_BITS / 64 );
    for ( uint64_t sequence = 1; sequence <= window_bits; sequence++ )
    {
        rocketnet_replay_advance( &replay, sequence );
    }

    // every bit of the ring is set before the skip, so the clear below cannot
    // pass by the ring never having held anything

    for ( int w = 0; w < window_words; w++ )
    {
        rocketnet_check( replay.window[w] == ~(uint64_t) 0 );
    }

    rocketnet_replay_advance( &replay, 3 * window_bits );

    for ( uint64_t sequence = 2 * window_bits + 1; sequence < 3 * window_bits; sequence++ )
    {
        rocketnet_check( !rocketnet_replay_already_received( &replay, sequence ) );
    }

    // the full-window skip clears every word of the ring; the newest
    // sequence's own bit is the only survivor

    rocketnet_check( replay.window[0] == (uint64_t) 1 );

    for ( int w = 1; w < window_words; w++ )
    {
        rocketnet_check( replay.window[w] == 0 );
    }

    uint8_t encoded[ROCKETNET_ACK_BLOCK_MAX_BYTES];
    struct rocketnet_ack_block_t decoded;
    int bytes = rocketnet_ack_block_build( encoded, sizeof( encoded ), &replay );
    rocketnet_check( bytes == ROCKETNET_ACK_BLOCK_MIN_BYTES );
    rocketnet_check( rocketnet_ack_block_read( &decoded, encoded, bytes, 3 * window_bits ) == bytes );
    rocketnet_check( decoded.largest == 3 * window_bits );
    rocketnet_check( decoded.first_range_length == 1 );
    rocketnet_check( decoded.num_ranges == 0 );
}

void rocketnet_test_client_slots()
{
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, 4 );
    rocketnet_check( slots );
    rocketnet_check( rocketnet_client_slots_max_clients( slots ) == 4 );
    rocketnet_check( rocketnet_client_slots_num_connected( slots ) == 0 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 4 );
    rocketnet_check( rocketnet_client_slots_find( slots, 0x1111 ) == -1 );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0xCD, sizeof( user_data ) );

    // the lowest free slot is assigned, unconfirmed, with identity copied in

    int a = rocketnet_client_slots_assign( slots, 0x1111, 7, 0x1111, user_data );
    rocketnet_check( a == 0 );
    rocketnet_check( rocketnet_client_slots_find( slots, 0x1111 ) == 0 );
    rocketnet_check( rocketnet_client_slots_client_id( slots, 0 ) == 0x1111 );
    rocketnet_check( rocketnet_client_slots_mapping_index( slots, 0 ) == 7 );
    rocketnet_check( !rocketnet_client_slots_confirmed( slots, 0 ) );
    rocketnet_check( memcmp( rocketnet_client_slots_user_data( slots, 0 ), user_data, ROCKETNET_USER_DATA_BYTES ) == 0 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 3 );

    // confirmation is one way, per slot

    rocketnet_client_slots_confirm( slots, 0 );
    rocketnet_check( rocketnet_client_slots_confirmed( slots, 0 ) );

    int b = rocketnet_client_slots_assign( slots, 0x2222, 8, 0x2222, user_data );
    int c = rocketnet_client_slots_assign( slots, 0x3333, 9, 0x3333, user_data );
    rocketnet_check( b == 1 && c == 2 );

    // release frees the slot, clears identity, and once the update publishes
    // it the stack reuses it next

    rocketnet_client_slots_release( slots, 1 );
    rocketnet_check( rocketnet_client_slots_find( slots, 0x2222 ) == -1 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 2 );
    rocketnet_check( rocketnet_client_slots_num_held( slots ) == 1 );
    rocketnet_client_slots_publish( slots );
    rocketnet_check( rocketnet_client_slots_num_held( slots ) == 0 );
    int d = rocketnet_client_slots_assign( slots, 0x4444, 10, 0x4444, user_data );
    rocketnet_check( d == 1 );
    rocketnet_check( !rocketnet_client_slots_confirmed( slots, 1 ) );

    // full refuses

    rocketnet_check( rocketnet_client_slots_assign( slots, 0x5555, 11, 0x5555, user_data ) == 3 );
    rocketnet_check( rocketnet_client_slots_assign( slots, 0x6666, 12, 0x6666, user_data ) == -1 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 0 );

    rocketnet_client_slots_destroy( slots );

    // the chained map holds up at scale: every id findable, then every id
    // gone after release, across enough ids to force chain collisions

    slots = rocketnet_client_slots_create( NULL, 64 );
    rocketnet_check( slots );
    for ( int i = 0; i < 64; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( slots, UINT64_C( 0xABCD0000 ) + (uint64_t) i, i,
                                                        UINT64_C( 0xABCD0000 ) + (uint64_t) i, user_data ) == i );
    }

    for ( int i = 0; i < 64; i++ )
    {
        rocketnet_check( rocketnet_client_slots_find( slots, UINT64_C( 0xABCD0000 ) + (uint64_t) i ) == i );
    }

    for ( int i = 0; i < 64; i += 2 )
    {
        rocketnet_client_slots_release( slots, i );
    }

    for ( int i = 0; i < 64; i++ )
    {
        if ( i % 2 == 0 )
        {
            rocketnet_check( rocketnet_client_slots_find( slots, UINT64_C( 0xABCD0000 ) + (uint64_t) i ) == -1 );
        }
        else
        {
            rocketnet_check( rocketnet_client_slots_find( slots, UINT64_C( 0xABCD0000 ) + (uint64_t) i ) == i );
        }
    }

    rocketnet_check( rocketnet_client_slots_num_connected( slots ) == 32 );
    rocketnet_client_slots_destroy( slots );
}

void rocketnet_test_client_slots_free_list()
{
    // standard/RATIONALE.md's free-list rule: every lookup a server
    // performs per connection is constant time in the number of client
    // slots, and "a free slot is found from a free list, not a search --
    // a stack of unused indices, popped on connect and pushed on
    // disconnect." A fresh table hands its slots out in order, a release
    // pushes, and the next assign pops the most recently released index
    // back first -- never a scan for the lowest free slot.

    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, 8 );
    rocketnet_check( slots );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0xCD, sizeof( user_data ) );

    // a fresh table pops 0, 1, 2 and so on in order

    for ( int i = 0; i < 8; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( slots, UINT64_C( 0x9000000000000000 ) + (uint64_t) i, i,
                                                        UINT64_C( 0x9000000000000000 ) + (uint64_t) i, user_data ) == i );
    }

    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 0 );

    // a full table pops nothing and returns -1

    rocketnet_check( rocketnet_client_slots_assign( slots, 0x9000000000000008ULL, 8,
                                                    0x9000000000000008ULL, user_data ) == -1 );

    // release 2, then 5: the next assign pops 5 (the most recently
    // released) and the one after pops 2 -- a stack, not the lowest free

    rocketnet_client_slots_release( slots, 2 );
    rocketnet_client_slots_release( slots, 5 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 2 );
    rocketnet_check( rocketnet_client_slots_find( slots, 0x9000000000000002ULL ) == -1 );
    rocketnet_check( rocketnet_client_slots_find( slots, 0x9000000000000005ULL ) == -1 );

    // held until the update publishes them: nothing pops a slot freed in this update

    rocketnet_check( rocketnet_client_slots_assign( slots, 0x900000000000000AULL, 10,
                                                    0x900000000000000AULL, user_data ) == -1 );
    rocketnet_client_slots_publish( slots );
    rocketnet_check( rocketnet_client_slots_assign( slots, 0x900000000000000AULL, 10,
                                                    0x900000000000000AULL, user_data ) == 5 );
    rocketnet_check( rocketnet_client_slots_assign( slots, 0x900000000000000BULL, 11,
                                                    0x900000000000000BULL, user_data ) == 2 );

    // no index is handed out twice while held: 2 and 5 are held again,
    // every index is connected exactly once, and the refilled table is
    // full for the next arrival

    rocketnet_check( rocketnet_client_slots_num_connected( slots ) == 8 );
    rocketnet_check( rocketnet_client_slots_num_free( slots ) == 0 );
    rocketnet_check( rocketnet_client_slots_assign( slots, 0x900000000000000CULL, 12,
                                                    0x900000000000000CULL, user_data ) == -1 );

    for ( int i = 0; i < 8; i++ )
    {
        rocketnet_check( rocketnet_client_slots_connected( slots, i ) );
        if ( i == 2 )
        {
            rocketnet_check( rocketnet_client_slots_find( slots, 0x900000000000000BULL ) == 2 );
        }
        else if ( i == 5 )
        {
            rocketnet_check( rocketnet_client_slots_find( slots, 0x900000000000000AULL ) == 5 );
        }
        else
        {
            rocketnet_check( rocketnet_client_slots_find( slots, UINT64_C( 0x9000000000000000 ) + (uint64_t) i ) == i );
        }
    }

    rocketnet_client_slots_destroy( slots );
}

void rocketnet_test_table_creates_refuse_overflowing_capacity()
{
    // each create sizes a bucket array at twice its capacity in a signed int.
    // a capacity above INT_MAX / 2 wraps that arithmetic, so the bucket array
    // is sized from the wrapped value while the other arrays use the capacity.
    // the create refuses such a capacity before it allocates anything, and it
    // still accepts a small one.

    const int too_large = INT_MAX;
    const int just_over = INT_MAX / 2 + 1;

    rocketnet_check( rocketnet_encryption_map_create( NULL, too_large ) == NULL );
    rocketnet_check( rocketnet_encryption_map_create( NULL, just_over ) == NULL );
    struct rocketnet_encryption_map_t * map = rocketnet_encryption_map_create( NULL, 4 );
    rocketnet_check( map );
    rocketnet_encryption_map_destroy( map );

    rocketnet_check( rocketnet_used_token_history_create( NULL, too_large ) == NULL );
    rocketnet_check( rocketnet_used_token_history_create( NULL, just_over ) == NULL );
    struct rocketnet_used_token_history_t * history = rocketnet_used_token_history_create( NULL, 4 );
    rocketnet_check( history );
    rocketnet_used_token_history_destroy( history );

    rocketnet_check( rocketnet_client_slots_create( NULL, too_large ) == NULL );
    rocketnet_check( rocketnet_client_slots_create( NULL, just_over ) == NULL );
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, 4 );
    rocketnet_check( slots );
    rocketnet_client_slots_destroy( slots );
}

void rocketnet_test_client_id_out_of_range_returns_zero()
{
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, 4 );
    rocketnet_check( slots );

    // negative index returns 0

    rocketnet_check( rocketnet_client_slots_client_id( slots, -1 ) == 0 );

    // index >= max_clients returns 0

    rocketnet_check( rocketnet_client_slots_client_id( slots, 4 ) == 0 );
    rocketnet_check( rocketnet_client_slots_client_id( slots, 100 ) == 0 );

    // unconnected slot returns 0

    rocketnet_check( rocketnet_client_slots_client_id( slots, 0 ) == 0 );
    rocketnet_check( rocketnet_client_slots_client_id( slots, 3 ) == 0 );

    // now assign one, connected at index 1, and verify

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0xAB, sizeof( user_data ) );
    int idx = rocketnet_client_slots_assign( slots, 0x12345678ULL, 5, 0x12345678ULL, user_data );
    rocketnet_check( idx == 0 );
    rocketnet_check( rocketnet_client_slots_client_id( slots, 0 ) == 0x12345678ULL );

    rocketnet_client_slots_destroy( slots );
}

// --- the server receive path, end to end ---

// drives a request through the single receive entry
static int rocketnet_test_process_packet( struct rocketnet_test_server_t * test, const uint8_t * packet, int packet_bytes,
                                          uint8_t * response, int * response_bytes,
                                          uint8_t * out_payload, int * out_payload_bytes, int * out_payload_client_index )
{
    return rocketnet_server_protocol_process_packet( &test->server, &test->client_address, packet, packet_bytes,
                                                     ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ),
                                                     response, response_bytes,
                                                     out_payload, out_payload_bytes, out_payload_client_index );
}

// the client's half of the handshake, from wire bytes alone: opens the
// challenge, derives the four keys, returns them
static void rocketnet_test_client_derive_from_challenge( const uint8_t * challenge, int challenge_bytes,
                                                         struct rocketnet_connection_keys_t * keys, const uint8_t * salt )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    rocketnet_check( rocketnet_prefilter_check( challenge, challenge_bytes, tag ) == ROCKETNET_CONNECTION_CHALLENGE_PACKET );
    const uint8_t * p = challenge + ROCKETNET_PREFILTER_BYTES;
    uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), 0 );

    uint8_t session_nonce[ROCKETNET_SESSION_NONCE_BYTES];
    memcpy( session_nonce, challenge + ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES, ROCKETNET_SESSION_NONCE_BYTES );

    struct rocketnet_connection_keys_t handshake_keys;
    rocketnet_derive_handshake_keys( &handshake_keys, rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                     salt, session_nonce );

    uint8_t server_ephemeral[ROCKETNET_KEY_BYTES];
    rocketnet_check( rocketnet_open_sealed_packet( server_ephemeral, session_nonce, ROCKETNET_KEY_BYTES, challenge, challenge_bytes,
                                                   ROCKETNET_CONNECTION_CHALLENGE_PACKET, sequence,
                                                   ROCKETNET_TEST_PROTOCOL_ID, salt,
                                                   rocketnet_test_client_eph_public,
                                                   handshake_keys.handshake_server_to_client ) == ROCKETNET_KEY_BYTES );

    rocketnet_check( rocketnet_derive_connection_keys( keys,
                                                       rocketnet_test_token_c2s_key, rocketnet_test_token_s2c_key,
                                                       salt, session_nonce,
                                                       rocketnet_test_client_eph_secret, server_ephemeral,
                                                       rocketnet_test_client_eph_public, server_ephemeral ) );
}

static void rocketnet_test_client_build_response( uint8_t * response, const struct rocketnet_connection_keys_t * keys, const uint8_t * salt )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    const uint8_t padding[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };
    rocketnet_check( rocketnet_write_sealed_packet( response, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag, 1,
                                                    NULL, padding, ROCKETNET_RESPONSE_PADDING_BYTES,
                                                    ROCKETNET_TEST_PROTOCOL_ID, salt,
                                                    rocketnet_test_client_eph_public,
                                                    keys->handshake_client_to_server ) == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
}

// Builds a sealed session packet by hand: the fresh 7-byte ack block --
// largest zero, nothing received, valid on any connection -- then the type
// data, sealed under the given key. What an endpoint that has received nothing
// on the session sends.

static int rocketnet_test_write_session_packet_salted( uint8_t * packet, uint8_t packet_type, uint64_t sequence,
                                                       const uint8_t * type_data, int type_data_bytes,
                                                       const uint8_t * salt, const uint8_t * key )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t plaintext[ROCKETNET_ACK_BLOCK_MIN_BYTES + ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    memset( plaintext, 0, ROCKETNET_ACK_BLOCK_MIN_BYTES );
    if ( type_data_bytes > 0 )
    {
        memcpy( plaintext + ROCKETNET_ACK_BLOCK_MIN_BYTES, type_data, (size_t) type_data_bytes );
    }
    return rocketnet_write_sealed_packet( packet, packet_type, tag, sequence, NULL,
                                          plaintext, ROCKETNET_ACK_BLOCK_MIN_BYTES + type_data_bytes,
                                          ROCKETNET_TEST_PROTOCOL_ID, salt, NULL, key );
}

// the same, but carrying a real ack block: a single received run of
// run_length sequences ending at largest, inclusive. lets a test say
// exactly which of the server's packets the client claims to have received.

static int rocketnet_test_write_session_packet_acking( uint8_t * packet, uint8_t packet_type, uint64_t sequence,
                                                       const uint8_t * type_data, int type_data_bytes,
                                                       const uint8_t * key,
                                                       uint64_t largest, uint32_t run_length )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    struct rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = largest;
    block.first_range_length = run_length;
    block.num_ranges = 0;

    uint8_t plaintext[ROCKETNET_ACK_BLOCK_MAX_BYTES + ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    int block_bytes = rocketnet_ack_block_write( plaintext, &block );
    if ( type_data_bytes > 0 )
    {
        memcpy( plaintext + block_bytes, type_data, (size_t) type_data_bytes );
    }

    return rocketnet_write_sealed_packet( packet, packet_type, tag, sequence, NULL,
                                          plaintext, block_bytes + type_data_bytes,
                                          ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt, NULL, key );
}

static int rocketnet_test_write_session_packet( uint8_t * packet, uint8_t packet_type, uint64_t sequence,
                                                const uint8_t * type_data, int type_data_bytes,
                                                const uint8_t * key )
{
    return rocketnet_test_write_session_packet_salted( packet, packet_type, sequence, type_data, type_data_bytes,
                                                       rocketnet_test_salt, key );
}

// runs request -> cookie -> request -> challenge and hands back the client's
// derived keys, leaving the server one response away from a connection
static void rocketnet_test_handshake_to_challenge( struct rocketnet_test_server_t * test, uint64_t client_id,
                                                   struct rocketnet_connection_keys_t * client_keys )
{
    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_request( request, client_id, rocketnet_test_salt );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    rocketnet_check( rocketnet_test_process_packet( test, request, sizeof( request ), response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );

    rocketnet_check( rocketnet_test_process_packet( test, request, sizeof( request ), response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );

    rocketnet_test_client_derive_from_challenge( response, response_bytes, client_keys );
}

void rocketnet_test_slotless_session_packet_leaves_window()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // a request through to the challenge leaves a mapping with no slot: the
    // response that would assign one has not arrived

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0x51A17E55ULL, &client_keys );

    int mapping_index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
    rocketnet_check( mapping_index != -1 );
    struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( test.server.encryption_map, mapping_index );
    rocketnet_check( mapping->control->client_index == -1 );

    // a keep-alive at session sequence 1, sealed under the mapping's own
    // session key: it opens, then must be ignored for having no slot

    uint8_t keep_alive_data[8];
    uint8_t * ka = keep_alive_data;
    rocketnet_write_uint32( &ka, 0 );
    rocketnet_write_uint32( &ka, 4 );
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1,
                                                                   keep_alive_data, 8,
                                                                   mapping->connection_salt,
                                                                   mapping->keys.session_client_to_server );
    rocketnet_check( packet_bytes == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    // the session window before the packet: the slotless packet must leave it
    // byte-identical (NoAdvanceBeforeConnect)

    struct rocketnet_replay_protection_t replay_before = mapping->replay_session;

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
    int payload_out_bytes = 0;
    int payload_client_index = -1;

    uint64_t not_connected_before = test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_NOT_CONNECTED];

    rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_NOT_CONNECTED] == not_connected_before + 1 );
    rocketnet_check( memcmp( &mapping->replay_session, &replay_before, sizeof( replay_before ) ) == 0 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_server_full_connect()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
    int payload_out_bytes = 0;
    int payload_client_index = -1;

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0xC11E17ULL, &client_keys );

    // the response connects: a slot is assigned, the token is consumed, the
    // mapping is established, and the first keep-alive comes back carrying
    // the client index and the slot count under the session keys

    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );

    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CONNECTED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_CONNECTED] == 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_check( !rocketnet_client_slots_confirmed( test.server.client_slots, 0 ) );

    int mapping_index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
    rocketnet_check( mapping_index != -1 );
    struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( test.server.encryption_map, mapping_index );
    rocketnet_check( mapping->control->established );
    rocketnet_check( mapping->control->client_index == 0 );

    // the client opens the keep-alive -- the sealed plaintext begins with
    // the server's fresh ack block -- and learns its index behind it
    {
        const uint8_t * p = response + ROCKETNET_PREFILTER_BYTES;
        uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), 0 );
        uint8_t opened[ROCKETNET_RECEIVE_CEILING];
        rocketnet_check( rocketnet_open_sealed_packet( opened, NULL, ROCKETNET_RECEIVE_CEILING, response, response_bytes,
                                                       ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, sequence,
                                                       ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                       NULL, client_keys.session_server_to_client ) == ROCKETNET_ACK_BLOCK_MIN_BYTES + 8 );
        const uint8_t * q = opened;
        rocketnet_check( rocketnet_read_uint32( &q ) == 0 );        // ack block: largest received zero
        rocketnet_check( rocketnet_read_uint8( &q ) == 0 );         // no ranges
        rocketnet_check( rocketnet_read_uint16( &q ) == 0 );        // first range length zero
        rocketnet_check( rocketnet_read_uint32( &q ) == 0 );        // client index
        rocketnet_check( rocketnet_read_uint32( &q ) == 4 );        // slot count
    }

    // a duplicate response is ignored: the connection is already made, and
    // the periodic keep-alive is what repairs a lost first keep-alive

    struct rocketnet_counters_t before = test.counters;
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_ALREADY_CONNECTED] == before.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_ALREADY_CONNECTED] + 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    // the client's first keep-alive confirms it

    uint8_t keep_alive_data[8];
    uint8_t * ka = keep_alive_data;
    rocketnet_write_uint32( &ka, 0 );
    rocketnet_write_uint32( &ka, 4 );
    uint8_t client_packet[ROCKETNET_RECEIVE_CEILING];
    rocketnet_check( rocketnet_test_write_session_packet( client_packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1,
                                                          keep_alive_data, 8,
                                                          client_keys.session_client_to_server ) == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( rocketnet_client_slots_confirmed( test.server.client_slots, 0 ) );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_ACCEPTED] == 1 );

    // a payload delivers, with the client index attached

    const uint8_t game_bytes[11] = { 0x67, 0x61, 0x6d, 0x65, 0x20, 0x62, 0x79, 0x74, 0x65, 0x73, 0x21 };
    int packet_bytes = rocketnet_test_write_session_packet( client_packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 2,
                                                            game_bytes, sizeof( game_bytes ),
                                                            client_keys.session_client_to_server );
    rocketnet_check( packet_bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + (int) sizeof( game_bytes ) );
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( payload_out_bytes == (int) sizeof( game_bytes ) );
    rocketnet_check( memcmp( payload_out, game_bytes, sizeof( game_bytes ) ) == 0 );
    rocketnet_check( payload_client_index == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_DELIVERED] == 1 );

    // the same payload again is a replay, refused before the open

    before = test.counters;
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_ALREADY_RECEIVED] == before.values[ROCKETNET_COUNTER_PAYLOAD_ALREADY_RECEIVED] + 1 );
    rocketnet_check( payload_out_bytes == 0 );

    // the disconnect releases everything, never answered

    packet_bytes = rocketnet_test_write_session_packet( client_packet, ROCKETNET_CONNECTION_DISCONNECT_PACKET, 3,
                                                        NULL, 0,
                                                        client_keys.session_client_to_server );
    rocketnet_check( packet_bytes == ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES );
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == -1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_server_response_denials()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
    int payload_out_bytes = 0;
    int payload_client_index = -1;

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0xDEC1ULL, &client_keys );

    // every slot fills between the challenge and the response: the response
    // is denied under the handshake keys -- and the token is NOT consumed,
    // because a denied client never connected

    uint8_t dummy_user_data[ROCKETNET_USER_DATA_BYTES];
    memset( dummy_user_data, 0, sizeof( dummy_user_data ) );
    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xF000 + (uint64_t) i, -1,
                                                        0xF000 + (uint64_t) i, dummy_user_data ) == i );
    }

    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );

    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) != -1 );

    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_DENIED );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_DENIED_WIRE_BYTES );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS] == 1 );

    // the denied opens client-side under the handshake keys at sequence 2
    {
        const uint8_t * p = response + ROCKETNET_PREFILTER_BYTES;
        uint64_t sequence = rocketnet_reconstruct_sequence( rocketnet_read_uint32( &p ), 1 );
        rocketnet_check( sequence == 2 );
        uint8_t session_nonce[ROCKETNET_SESSION_NONCE_BYTES];
        uint8_t opened[64];
        rocketnet_check( rocketnet_open_sealed_packet( opened, session_nonce, ROCKETNET_RECEIVE_CEILING, response, response_bytes,
                                                       ROCKETNET_CONNECTION_DENIED_PACKET, sequence,
                                                       ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                       NULL, client_keys.handshake_server_to_client ) == 0 );
    }

    // a slot frees (the update's end publishes it), the client retransmits
    // the same response, and the connection completes: the denial consumed
    // nothing

    rocketnet_client_slots_release( test.server.client_slots, 0 );

    // until the update's end the freed slot is held: the response is ignored,
    // not denied (no packet goes back). It still takes one outcome of its
    // family (standard/TRANSPORT.md t18.1), CONNECTION_RESPONSE_NO_SLOTS, so
    // connections_denied_full counts it too (sdk/rocketnet.h says so)

    rocketnet_check( rocketnet_client_slots_num_held( test.server.client_slots ) == 1 );
    response_bytes = 0;
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS] == 2 );
    rocketnet_check( rocketnet_counters_conserved( &test.counters, NULL, 0 ) == 1 );

    rocketnet_client_slots_publish( test.server.client_slots );
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS] == 2 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CONNECTED] == 1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_server_receive_refusals()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
    int payload_out_bytes = 0;
    int payload_client_index = -1;

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    memset( packet, 0, sizeof( packet ) );

    // prefilter garbage: a wrong filter value never reaches a type counter,
    // and lands on its own reason rather than a rollup

    packet[0] = ROCKETNET_CONNECTION_PAYLOAD_PACKET;
    packet[2] = 0xFF;
    packet[3] = 0xFF;
    packet[4] = 0xFF;
    packet[5] = 0xFF;
    rocketnet_check( rocketnet_test_process_packet( &test, packet, 64, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PREFILTER_WRONG_VALUE] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PREFILTER_WRONG_EPOCH] == 0 );

    // and a wrong epoch is a different reason again, distinguishable in the
    // counters -- which is the whole point of splitting them

    packet[2] = tag[0];
    packet[3] = tag[1];
    packet[4] = tag[2];
    packet[5] = tag[3];
    packet[1] = 7;
    rocketnet_check( rocketnet_test_process_packet( &test, packet, 64, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PREFILTER_WRONG_EPOCH] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PREFILTER_WRONG_VALUE] == 1 );
    packet[1] = ROCKETNET_FILTER_EPOCH_UNKEYED;

    // a reserved type is ignored

    uint8_t * p = packet;
    rocketnet_write_prefilter_header( &p, 200, tag );
    rocketnet_check( rocketnet_test_process_packet( &test, packet, 64, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_RESERVED_TYPE] == 1 );

    // a wrong-direction type is ignored: a server never processes what only
    // a server sends

    p = packet;
    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_CHALLENGE_PACKET, tag );
    rocketnet_check( rocketnet_test_process_packet( &test, packet, 64, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_WRONG_DIRECTION] == 1 );

    // a sealed packet with no mapping is refused after one lookup

    p = packet;
    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag );
    rocketnet_check( rocketnet_test_process_packet( &test, packet, 64, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_NO_MAPPING] == 1 );

    // with a handshake in flight: session traffic before the response is
    // refused as not connected, and a zero sequence never opens

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0xE0E0ULL, &client_keys );

    const uint8_t some_bytes[4] = { 1, 2, 3, 4 };
    int packet_bytes = rocketnet_test_write_session_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 1,
                                                            some_bytes, 4,
                                                            client_keys.session_client_to_server );
    rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_NOT_CONNECTED] == 1 );

    memset( packet + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_SEQUENCE_BYTES );      // wire sequence zero
    rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_ZERO_SEQUENCE] == 1 );

    // a response sealed under the wrong keys does not open

    uint8_t bad_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    const uint8_t padding[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };
    uint8_t wrong_key[32];
    memset( wrong_key, 0x42, sizeof( wrong_key ) );
    rocketnet_check( rocketnet_write_sealed_packet( bad_response, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag, 1,
                                                    NULL, padding, ROCKETNET_RESPONSE_PADDING_BYTES,
                                                    ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                    rocketnet_test_client_eph_public,
                                                    wrong_key ) == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
    rocketnet_check( rocketnet_test_process_packet( &test, bad_response, sizeof( bad_response ), response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_DID_NOT_OPEN] == 1 );

    rocketnet_test_server_teardown( &test );
}

// --- client and server, pumped against each other in memory ---

static void rocketnet_test_mint_token( uint8_t * token_data, uint64_t client_id, uint64_t create, uint64_t expire, int32_t timeout )
{
    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );
    token_fields.create_timestamp = create;
    token_fields.expire_timestamp = expire;
    token_fields.timeout_seconds = timeout;
    private_fields.client_id = client_id;
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );
}

// One pump: client and server exchanging packets through a perfect wire,
// with at most one packet type dropped, once, in either direction -- the
// deterministic loss walk. The harness generates the server's periodic
// keep-alives for connected clients, standing in for the send pacing the
// server socket layer will own. Returns the client's state at exit.

static int rocketnet_test_pump( struct rocketnet_test_server_t * test,
                                struct rocketnet_client_protocol_t * client,
                                int drop_once_packet_type,
                                rocketnet_time_t max_seconds )
{
    int dropped = 0;
    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );
    rocketnet_time_t stop_time = time + max_seconds;
    rocketnet_time_t last_server_keep_alive_time = time;

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    while ( time < stop_time )
    {
        rocketnet_client_protocol_update( client, time, packet, &packet_bytes );

        if ( client->state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
        {
            return client->state;
        }

        if ( packet_bytes > 0 )
        {
            int type = packet[0];
            if ( type == drop_once_packet_type && !dropped )
            {
                dropped = 1;
            }
            else
            {
                rocketnet_server_protocol_process_packet( &test->server, &test->client_address, packet, packet_bytes,
                                                          ROCKETNET_TEST_CREATE_TS, time,
                                                          response, &response_bytes,
                                                          payload, &payload_bytes, &payload_client_index );

                if ( response_bytes > 0 )
                {
                    int response_type = response[0];
                    if ( response_type == drop_once_packet_type && !dropped )
                    {
                        dropped = 1;
                    }
                    else
                    {
                        rocketnet_client_protocol_process_packet( client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
                    }
                }
            }
        }

        // the server's periodic keep-alives, at the send rate per client

        if ( time - last_server_keep_alive_time >= ROCKETNET_TIME_MS( 100 ) )
        {
            last_server_keep_alive_time = time;

            for ( int i = 0; i < rocketnet_client_slots_max_clients( test->server.client_slots ); i++ )
            {
                if ( !rocketnet_client_slots_connected( test->server.client_slots, i ) )
                {
                    continue;
                }
                int bytes = rocketnet_server_write_keep_alive( &test->server, i, time, response );
                if ( bytes > 0 )
                {
                    if ( ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET == drop_once_packet_type && !dropped )
                    {
                        dropped = 1;
                    }
                    else
                    {
                        rocketnet_client_protocol_process_packet( client, response, bytes, time, payload, sizeof( payload ), &payload_bytes );
                    }
                }
            }
        }

        if ( client->state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            return client->state;
        }

        // each step is one server update: receives, then the update
        rocketnet_server_protocol_update( &test->server, time );

        time += ROCKETNET_TIME_MS( 50 );
    }

    return client->state;
}

void rocketnet_test_server_update_sweep()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // a stalled handshake: request through challenge, then nothing. it dies
    // at the handshake deadline no matter what keeps arriving -- the
    // deadline is never refreshed.

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0x51A11ULL, &client_keys );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );

    rocketnet_server_protocol_update( &test.server, ROCKETNET_TIME_MS( 104900 ) );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );
    rocketnet_server_protocol_update( &test.server, ROCKETNET_TIME_SECONDS( 105 ) );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == 1 );

    // a connected client that goes silent: the slot releases with the
    // mapping, together, at the idle timeout

    rocketnet_test_handshake_to_challenge( &test, 0x51A22ULL, &client_keys );
    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    rocketnet_server_protocol_update( &test.server, ROCKETNET_TIME_MS( 109900 ) );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_server_protocol_update( &test.server, ROCKETNET_TIME_MS( 110100 ) );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_MAPPING_IDLE_TIMEOUT] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_TIMED_OUT] == 1 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_server_keep_alive_pacing()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
#if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10;
#else // #if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10.0;
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0x9ACEULL, &client_keys );
    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );

    // the first keep-alive at the response stamped the keep-alive clock at
    // 100.0, so nothing is due until the interval elapses -- the rate is the
    // rate in either regime

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    rocketnet_check( !rocketnet_client_slots_confirmed( test.server.client_slots, 0 ) );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100050 ), packet ) == 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100110 ), packet ) == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    // UNACKNOWLEDGED: a payload send does NOT suppress the next keep-alive. The
    // client has not claimed to have received a keep-alive, and the
    // keep-alive is the only packet carrying its index, so generation runs
    // off elapsed time alone -- the payload at 100.15 changes nothing, and
    // the keep-alive is due one interval after the last one at 100.11.
    // (server session sequences so far: 1 ka, 2 ka, 3 payload, 4 ka)

    const uint8_t data[4] = { 1, 2, 3, 4 };
    rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, data, 4, ROCKETNET_TIME_MS( 100150 ), packet ) > 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100160 ), packet ) == 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100220 ), packet ) == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    // AN ACK THAT COVERS ONLY A PAYLOAD IS NOT THE CLAIM. The client
    // acknowledges sequence 3 -- the payload -- and nothing else. That
    // confirms the slot in the old sense and says nothing about whether the
    // client holds its index, so the regime MUST NOT flip: the payload at
    // 100.25 still fails to suppress the keep-alive due at 100.33.

    uint8_t client_packet[ROCKETNET_RECEIVE_CEILING];
    int client_bytes = rocketnet_test_write_session_packet_acking( client_packet, ROCKETNET_CONNECTION_ACK_PACKET, 1,
                                                                   NULL, 0, client_keys.session_client_to_server, 3, 1 );
    rocketnet_check( client_bytes > 0 );
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, client_bytes, response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( rocketnet_client_slots_confirmed( test.server.client_slots, 0 ) );        // confirmed, and still not the claim
    rocketnet_check( !test.server.acks->endpoints[0].keep_alive_acked );

    rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, data, 4, ROCKETNET_TIME_MS( 100250 ), packet ) > 0 );      // seq 5
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100330 ), packet ) == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );   // seq 6

    // AN ACK THAT COVERS A KEEP-ALIVE IS THE CLAIM THE RULE TURNS ON, and
    // only now does the regime flip. Sequence 6 is the keep-alive just written; acknowledging
    // it CLAIMS the client opened a keep-alive, which carries its index and
    // is its only transition to _connected_. The server cannot check the
    // claim; see the note below on what that costs and who it costs.

    client_bytes = rocketnet_test_write_session_packet_acking( client_packet, ROCKETNET_CONNECTION_ACK_PACKET, 2,
                                                               NULL, 0, client_keys.session_client_to_server, 6, 1 );
    rocketnet_check( client_bytes > 0 );
    rocketnet_check( rocketnet_test_process_packet( &test, client_packet, client_bytes, response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.server.acks->endpoints[0].keep_alive_acked );

    // Note what this block actually was: this synthetic client never opened
    // sequence 6 -- it never opened anything. It CLAIMED to, and the server
    // took the claim, because an ack block is the client's statement about its
    // own receive state and no receiver can check it. That is the
    // false-positive direction _Keep-alive generation_ documents, reproduced
    // here deliberately: an over-claiming block latches the pacing regime.
    //
    // And it reaches exactly one slot. The latch lives per client index, and
    // the block arrived inside a packet sealed under this connection's own
    // session keys, so no other client's pacing moved -- which is why an
    // over-claiming client strands only itself.

    for ( int i = 1; i < rocketnet_client_slots_max_clients( test.server.client_slots ); i++ )
    {
        rocketnet_check( !test.server.acks->endpoints[i].keep_alive_acked );
    }

    // ACKNOWLEDGED: ordinary traffic is the keep-alive again

    rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, data, 4, ROCKETNET_TIME_MS( 100360 ), packet ) > 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100440 ), packet ) == 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, ROCKETNET_TIME_MS( 100470 ), packet ) == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    // THE TRANSPORT'S OWN ORDERING, which the loops above do not exercise:
    // the sweep runs inside update and the application's sends land in the
    // fill phase afterwards, so the check sees the PREVIOUS send's stamp.
    // The standard's surviving guarantee is stated for that order too --
    // every gap strictly shorter than the interval means total suppression
    // -- so assert it here rather than only in payload-then-check order.
    {
        rocketnet_time_t base = ROCKETNET_TIME_SECONDS( 200 );
        rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, data, 4, base, packet ) > 0 );
        int swept = 0;
        for ( int i = 1; i <= 40; i++ )
        {
            rocketnet_time_t now = base + i * ROCKETNET_TIME_MS( 90 );                    // gaps of 0.09 < the 0.1 interval
            if ( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, now, packet ) > 0 )
            {
                swept++;                                     // check first, as update does
            }
            rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, data, 4, now, packet ) > 0 );
        }

        rocketnet_check( swept == 0 );
    }

    // a disconnected index degrades to zero, never an assert

    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 3, ROCKETNET_TIME_SECONDS( 200 ), packet ) == 0 );
    rocketnet_check( rocketnet_server_protocol_write_keep_alive_if_due( &test.server, -1, ROCKETNET_TIME_SECONDS( 200 ), packet ) == 0 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_client_payload_before_first_keep_alive()
{
    // a payload racing ahead of the first keep-alive is ignored
    // (TRANSPORT.md t11.3): delivered, it let the application reply on
    // a connection that could not yet send. The keep-alive still connects
    // the client, and the payloads after it are delivered

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xBEF0ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    // drive to sending connection response, complete the server side, but
    // swallow the first keep-alive: the client holds session keys and no
    // index

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 102 ) && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE; time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 102.0 && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        if ( packet_bytes == 0 )
        {
            continue;
        }
        rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );
        if ( response_bytes > 0 )
        {
            rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
        }
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    rocketnet_client_protocol_update( &client, ROCKETNET_TIME_MS( 102100 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 102100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );

    // the first keep-alive is dropped here, deliberately

    // the server sends a payload to the still-unconfirmed client: ignored,
    // counted wrong state

    const uint8_t early_data[5] = { 0xE, 0xA, 0x12, 0x1, 0x9 };
    int bytes = rocketnet_server_protocol_write_payload( &test.server, 0, early_data, sizeof( early_data ), ROCKETNET_TIME_MS( 102200 ), packet );
    rocketnet_check( bytes > 0 );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );
    payload_bytes = 0;
    rocketnet_check( !rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 102200 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( payload_bytes == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_STATE] == 1 );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    // and the periodic keep-alive still carries the index and connects it

    bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_MS( 102300 ), packet );
    rocketnet_check( bytes > 0 );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 102300 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.client_index == 0 );

    // connected, the next payload is delivered

    bytes = rocketnet_server_protocol_write_payload( &test.server, 0, early_data, sizeof( early_data ), ROCKETNET_TIME_MS( 102400 ), packet );
    rocketnet_check( bytes > 0 );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 102400 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( payload_bytes == (int) sizeof( early_data ) );
    rocketnet_check( memcmp( payload, early_data, sizeof( early_data ) ) == 0 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_client_keep_alive_suppression()
{
    // the client's ordinary traffic is its keep-alive, exactly as on the
    // server: a payload stamps the send, and the scheduled keep-alive stays
    // suppressed until the connection is otherwise idle

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x50FFAULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    rocketnet_time_t time = client.last_send_time;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;

    // a payload at time t suppresses the keep-alive until t + interval

    const uint8_t data[4] = { 1, 2, 3, 4 };
    rocketnet_check( rocketnet_client_protocol_write_payload( &client, data, 4, time + ROCKETNET_TIME_MS( 50 ), packet ) > 0 );
    rocketnet_client_protocol_update( &client, time + ROCKETNET_TIME_MS( 110 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes == 0 );
    rocketnet_client_protocol_update( &client, time + ROCKETNET_TIME_MS( 160 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_client_keep_alive_invalid_index_has_no_effect()
{
    // a keep-alive whose own type data the client refuses -- a zero slot
    // count, or a client index equal to the count -- must change nothing but
    // its replay-window mark, per the reading order: the index and the count
    // are checked before the timeout refresh, the tracker feed and the ack
    // debt. A client in sending connection response therefore still times out
    // on its original schedule although such keep-alives keep arriving.

    for ( int variant = 0; variant < 2; variant++ )
    {
        const int client_index = variant == 0 ? 0 : 4;
        const int max_clients = variant == 0 ? 0 : 4;   // case 0: zero count; case 1: index at the count

        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        struct rocketnet_client_protocol_t client;
        rocketnet_client_protocol_init( &client, &client_counters );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_test_mint_token( token_data, UINT64_C( 0x4A9E00 ) + (uint64_t) variant,
                                   ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

        // drive to sending connection response through a real handshake: the
        // client holds the session keys, and the first keep-alive (the one
        // that would carry its index) has not arrived

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes = 0;
        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        uint8_t payload[ROCKETNET_RECEIVE_CEILING];
        int payload_bytes = 0;
        int payload_client_index = -1;

#if ROCKETNET_FIXED_POINT
        for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 102 ) && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE; time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
        for ( double time = 100.0; time < 102.0 && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
        {
            rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
            if ( packet_bytes == 0 )
            {
                continue;
            }
            rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

        // seal a keep-alive to the client under the session server-to-client
        // key it holds, at its next session sequence, with the refusing
        // index/count pair in the eight type bytes

        uint8_t keep_alive_data[8];
        uint8_t * kp = keep_alive_data;
        rocketnet_write_uint32( &kp, (uint32_t) client_index );
        rocketnet_write_uint32( &kp, (uint32_t) max_clients );
        int keep_alive_bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1,
                                                                           keep_alive_data, 8, client.connection_salt,
                                                                           client.keys.session_server_to_client );
        rocketnet_check( keep_alive_bytes == ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

        const rocketnet_time_t before_receive = client.last_receive_time;
        const uint64_t before_sequence = client.received_session_sequence;
        const uint64_t before_debt = client.ack.ack_debt;

        const rocketnet_time_t rejected_time = before_receive + ROCKETNET_TIME_SECONDS( 1 );
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, packet, keep_alive_bytes, rejected_time, payload, sizeof( payload ), &payload_bytes ) );

        // the refused keep-alive keeps only its replay-window mark

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );
        rocketnet_check( client.last_receive_time == before_receive );
        rocketnet_check( client.received_session_sequence == before_sequence );
        rocketnet_check( client.ack.ack_debt == before_debt );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE] == 1 );

        // and the idle deadline did not move: the client still times out on
        // its own schedule, one timeout after the challenge

#if ROCKETNET_FIXED_POINT
        rocketnet_client_protocol_update( &client, before_receive + rocketnet_time_from_seconds( client.timeout_seconds ) + ROCKETNET_TIME_MS( 50 ), packet, &packet_bytes );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_client_protocol_update( &client, before_receive + (double) client.timeout_seconds + 0.05, packet, &packet_bytes );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT );

        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }
}

void rocketnet_test_keep_alive_unestablished_under_payload_traffic()
{
    // The stranding case, driven end to end on a punched wire: the
    // establishment keep-alive -- the only packet that carries the client
    // index, and the only one that moves the client out of _sending
    // connection response_ -- is lost, while the server application sends
    // payloads continuously from the moment the slot exists.
    //
    // No keep-alive is ever acknowledged here, because none is ever
    // received. Nor does this client's own traffic carry any acknowledgment
    // at all: the only packet it sends is the retransmitted connection
    // response, a handshake type, and handshake packets carry no ack block.
    // Nothing it can send re-provokes a keep-alive either. Its connection
    // response is ignored as already connected, and no session type elicits
    // one. So the repair has to come from the server's own pacing.
    //
    // What must hold: the keep-alive generated at the send rate reaches the
    // client despite the payload stream, and the connection establishes.
    // The loss walkthrough's invariant is that another keep-alive keeps
    // coming and no traffic pattern can stop it; this test is that sentence,
    // with a payload on every tick trying to make it false. It asserts
    // recurrence within a bound, not a bound of exactly one send interval --
    // the standard deliberately makes no such claim.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
#if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10;
#else // #if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10.0;
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x90570ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    const rocketnet_time_t tick = ROCKETNET_TIME_MS( 10 );                   // ten ticks to a send interval
    rocketnet_time_t establishment_time = -ROCKETNET_TIME_SECONDS( 1 );           // when the lost keep-alive was written
    rocketnet_time_t connected_time = -ROCKETNET_TIME_SECONDS( 1 );
    int payloads_sent_while_unestablished = 0;
    int payloads_received_while_unestablished = 0;
    int state_after_the_loss = -1;

#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 110 ) && connected_time < 0; time += tick )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 110.0 && connected_time < 0.0; time += tick )
#endif // #if ROCKETNET_FIXED_POINT
    {
        // the client's own scheduled send: requests, then the response,
        // retransmitted at the send rate for as long as it waits

        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );

        if ( packet_bytes > 0 )
        {
            int result = rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index );

            if ( result == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE )
            {
                // the punched loss: exactly one packet, the establishment
                // keep-alive, never reaches the wire. everything else the
                // server sends is delivered.

#if ROCKETNET_FIXED_POINT
                rocketnet_check( establishment_time < 0 );
#else // #if ROCKETNET_FIXED_POINT
                rocketnet_check( establishment_time < 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
                establishment_time = time;
                state_after_the_loss = client.state;
                response_bytes = 0;
            }

            if ( response_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        rocketnet_server_protocol_update( &test.server, time );

        if ( rocketnet_client_slots_connected( test.server.client_slots, 0 ) )
        {
            // continuous payload traffic: a payload on every tick, ten to
            // every send interval. this is the suppression pressure.

            const uint8_t stream_byte[1] = { 0x90 };
            int stream_bytes = rocketnet_server_protocol_write_payload( &test.server, 0, stream_byte, 1, time, response );
            rocketnet_check( stream_bytes > 0 );
            if ( !rocketnet_client_slots_confirmed( test.server.client_slots, 0 ) )
            {
                payloads_sent_while_unestablished++;
            }
            int connected_before = ( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

            // before connected the client ignores the payload
            // (TRANSPORT.md t11.3), counted wrong state

            const int delivered = rocketnet_client_protocol_process_packet( &client, response, stream_bytes, time, payload, sizeof( payload ), &payload_bytes );
            if ( !connected_before )
            {
                rocketnet_check( !delivered );
                payloads_received_while_unestablished++;
            }

            int keep_alive_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, time, response );
            if ( keep_alive_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &client, response, keep_alive_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        if ( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            connected_time = time;
        }
    }

    // the loss landed, and it landed on a client that was still waiting for
    // its index -- without this the rest of the test proves nothing

#if ROCKETNET_FIXED_POINT
    rocketnet_check( establishment_time > 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( establishment_time > 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( state_after_the_loss == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    // the client connected, and it did so promptly: the assertion below is
    // two send intervals, which is the loose bound this test actually
    // checks. The point is not the exact spacing -- the standard makes no
    // one-interval claim, and the discrete check makes none available -- but
    // that the repair arrived on the keep-alive's own clock rather than
    // waiting for the payload stream to pause, which it never does here.

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.client_index == 0 );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( connected_time > 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( connected_time > 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( connected_time - establishment_time <= ROCKETNET_TIME_SECONDS( 2 ) / test.server.send_rate );

    // and the pressure was real for the whole of that window: the payload
    // stream never left a send-interval-sized hole for a suppressed
    // keep-alive to slip through, so a pass here cannot be an artifact of
    // the traffic stopping

    rocketnet_check( payloads_sent_while_unestablished >= 5 );
    rocketnet_check( payloads_received_while_unestablished >= 5 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_STATE] == (uint64_t) payloads_received_while_unestablished );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( payloads_sent_while_unestablished * tick >= connected_time - establishment_time - 2 * tick );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( (double) payloads_sent_while_unestablished * tick >= connected_time - establishment_time - 2.0 * tick );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_keep_alive_pacing_survives_early_ack()
{
    // The second half of the stranding case, found by a cold reader refuting the first fix.
    //
    // That fix flipped the suppression regime on the confirmed flag, and
    // justified it with "a client sends nothing sealed before _connected_".
    // The standard's own _Acks_ tells a client otherwise: a standalone ack
    // SHOULD go out when the ack debt reaches its threshold, with no state
    // qualifier, and a client in _sending connection response_ is already
    // being delivered payloads and accruing debt. A client that obeys that
    // SHOULD seals a type 8 from state 3, confirms its own slot, and the
    // server switches to traffic-suppressed pacing before the client has
    // ever learned its index -- the stranding case again, with no packet loss needed after
    // the establishment keep-alive.
    //
    // This test builds that type 8 exactly as a conformant client would --
    // the client's own session key, its own replay state, its own sequence
    // -- rather than reaching into a private gate, because the point is
    // that the packet is LEGAL, not that it is forced.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
#if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10;
#else // #if ROCKETNET_FIXED_POINT
    test.server.send_rate = 10.0;
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x90ACEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    const rocketnet_time_t tick = ROCKETNET_TIME_MS( 10 );
    rocketnet_time_t establishment_time = -ROCKETNET_TIME_SECONDS( 1 );
    rocketnet_time_t connected_time = -ROCKETNET_TIME_SECONDS( 1 );
    int early_ack_sent = 0;
    int payloads_sent_while_unestablished = 0;      // counted while the CLIENT is not yet connected

#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 110 ) && connected_time < 0; time += tick )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 110.0 && connected_time < 0.0; time += tick )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );

        if ( packet_bytes > 0 )
        {
            int result = rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index );

            if ( result == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE )
            {
                // the same punched loss as the first reproduction: the
                // establishment keep-alive never reaches the wire

#if ROCKETNET_FIXED_POINT
                rocketnet_check( establishment_time < 0 );
#else // #if ROCKETNET_FIXED_POINT
                rocketnet_check( establishment_time < 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
                establishment_time = time;
                response_bytes = 0;
            }

            if ( response_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        rocketnet_server_protocol_update( &test.server, time );

        if ( rocketnet_client_slots_connected( test.server.client_slots, 0 ) )
        {
            const uint8_t stream_byte[1] = { 0x5A };
            int stream_bytes = rocketnet_server_protocol_write_payload( &test.server, 0, stream_byte, 1, time, response );
            rocketnet_check( stream_bytes > 0 );
            if ( client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
            {
                payloads_sent_while_unestablished++;
            }
            rocketnet_client_protocol_process_packet( &client, response, stream_bytes, time, payload, sizeof( payload ), &payload_bytes );

            // the standalone ack, sealed from _sending connection response_
            // and sent once. The client now ignores payloads there
            // (TRANSPORT.md t11.3), so it accrues no debt to send it for,
            // but the packet stays legal, and the server's pacing must
            // survive it all the same.

            if ( !early_ack_sent && client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
            {
                uint8_t block[ROCKETNET_ACK_BLOCK_MAX_BYTES];
                int block_bytes = rocketnet_ack_block_build( block, ROCKETNET_ACK_BLOCK_MAX_BYTES, &client.replay_session );
                uint8_t early_ack[ROCKETNET_RECEIVE_CEILING];
                int early_ack_bytes = rocketnet_write_sealed_packet( early_ack, ROCKETNET_CONNECTION_ACK_PACKET,
                                                                     client.packet_filter, client.send_sequence_session,
                                                                     NULL, block, block_bytes,
                                                                     client.token_fields.protocol_id, client.connection_salt,
                                                                     NULL, client.keys.session_client_to_server );
                rocketnet_check( early_ack_bytes > 0 );
                client.send_sequence_session++;
                rocketnet_server_protocol_process_packet( &test.server, &test.client_address, early_ack, early_ack_bytes,
                                                          ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                          payload, &payload_bytes, &payload_client_index );
                early_ack_sent = 1;
            }

            int keep_alive_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, time, response );
            if ( keep_alive_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &client, response, keep_alive_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        if ( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            connected_time = time;
        }
    }

    // the setup actually happened: the loss landed, and the legal early ack
    // went out and was accepted -- without both, nothing below is meaningful

#if ROCKETNET_FIXED_POINT
    rocketnet_check( establishment_time > 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( establishment_time > 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( early_ack_sent == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_ACCEPTED] >= 1 );
    rocketnet_check( payloads_sent_while_unestablished >= 5 );

    // and the client still connects: an ack from a client that does not yet
    // hold its index MUST NOT flip the regime as though it did

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.client_index == 0 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_client_connect_validations()
{
    struct rocketnet_counters_t counters;
    memset( &counters, 0, sizeof( counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];

    // a good token enters requesting cookie

    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE );
    rocketnet_check( client.server_address.type == ROCKETNET_ADDRESS_IPV4 );
    rocketnet_check( client.server_address.port == 40000 );

    // create after expire is an invalid token

    rocketnet_client_protocol_init( &client, &counters );
    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_EXPIRE_TS, ROCKETNET_TEST_CREATE_TS, 10 );
    rocketnet_check( !rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN );

    // bad address flags are an invalid token
    {
        struct rocketnet_connect_data_t token_fields;
        struct rocketnet_connect_token_private_t private_fields;
        rocketnet_test_fill_vector_fields( &token_fields, &private_fields );
        token_fields.address_flags = 0x05;
        rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );
        rocketnet_client_protocol_init( &client, &counters );
        rocketnet_check( !rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN );
    }

    // an expired token dies before anything is sent

    rocketnet_client_protocol_init( &client, &counters );
    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_CREATE_TS + 10, 10 );
    rocketnet_check( !rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS + 10 ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED );
    rocketnet_counters_assert_conserved( &counters );
}

void rocketnet_test_client_server_connect()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xC0FFEEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    // the whole handshake completes through a perfect wire

    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.client_index == 0 );
    rocketnet_check( client.max_clients == 4 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_check( rocketnet_client_slots_client_id( test.server.client_slots, 0 ) == 0xC0FFEEULL );

    // payloads flow both ways

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    const uint8_t to_server[7] = { 1, 2, 3, 4, 5, 6, 7 };
    int bytes = rocketnet_client_protocol_write_payload( &client, to_server, sizeof( to_server ), ROCKETNET_TIME_SECONDS( 200 ), packet );
    rocketnet_check( bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + (int) sizeof( to_server ) );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 200 ),
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( payload_bytes == (int) sizeof( to_server ) );
    rocketnet_check( memcmp( payload, to_server, sizeof( to_server ) ) == 0 );
    rocketnet_check( payload_client_index == 0 );

    const uint8_t to_client[3] = { 9, 8, 7 };
    bytes = rocketnet_server_protocol_write_payload( &test.server, 0, to_client, sizeof( to_client ), ROCKETNET_TIME_SECONDS( 200 ), packet );
    rocketnet_check( bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + (int) sizeof( to_client ) );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_SECONDS( 200 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( payload_bytes == (int) sizeof( to_client ) );
    rocketnet_check( memcmp( payload, to_client, sizeof( to_client ) ) == 0 );

    // the deliberate disconnect: the redundant burst, the first copy lands,
    // the rest find nothing, and both sides are clean

    uint8_t burst[ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;
    rocketnet_client_protocol_disconnect( &client, burst, &burst_count, &burst_bytes );
    rocketnet_check( burst_count == ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS );
    rocketnet_check( burst_bytes >= ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    for ( int i = 0; i < burst_count; i++ )
    {
        rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                  burst + i * ROCKETNET_SEND_BUDGET,
                                                  burst_bytes,
                                                  ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 200 ),
                                                  response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );
    }

    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == -1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_DISCONNECT_NO_MAPPING] == (uint64_t) ( burst_count - 1 ) );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

static int rocketnet_test_token_keys_are_zero( const struct rocketnet_connect_token_t * token )
{
    for ( size_t i = 0; i < ROCKETNET_KEY_BYTES; i++ )
    {
        if ( token->client_to_server_key[i] != 0 || token->server_to_client_key[i] != 0 )
        {
            return 0;
        }
    }

    return 1;
}

void rocketnet_test_client_token_keys_wiped_on_disconnect()
{
    // the parsed token carries the two per-session keys, and the client has no
    // use for them once the attempt is over: the deliberate disconnect wipes
    // the token with the session keys and the ephemeral secret

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xC0DEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    // while the attempt lives the token still holds its keys

    rocketnet_check( !rocketnet_test_token_keys_are_zero( &client.token ) );

    uint8_t burst[ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;
    rocketnet_client_protocol_disconnect( &client, burst, &burst_count, &burst_bytes );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    // the token keys are gone with the session keys

    rocketnet_check( rocketnet_test_token_keys_are_zero( &client.token ) );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_client_server_loss_walk()
{
    // every handshake packet lost once, and the connection still completes:
    // no single loss can strand either side. dropping a request covers both
    // request sends; the keep-alive drop loses the first one and the
    // periodic keep-alives repair it.

    const int drop_types[5] = {
        ROCKETNET_CONNECTION_REQUEST_PACKET,
        ROCKETNET_CONNECTION_COOKIE_PACKET,
        ROCKETNET_CONNECTION_CHALLENGE_PACKET,
        ROCKETNET_CONNECTION_RESPONSE_PACKET,
        ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET,
    };

    for ( int i = 0; i < 5; i++ )
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        struct rocketnet_client_protocol_t client;
        rocketnet_client_protocol_init( &client, &client_counters );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_test_mint_token( token_data, UINT64_C( 0xA0000 ) + (uint64_t) i, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

        rocketnet_check( rocketnet_test_pump( &test, &client, drop_types[i], ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }
}

void rocketnet_test_client_denied_when_server_full()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t dummy_user_data[ROCKETNET_USER_DATA_BYTES];
    memset( dummy_user_data, 0, sizeof( dummy_user_data ) );
    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xF100 + (uint64_t) i, -1,
                                                        0xF100 + (uint64_t) i, dummy_user_data ) == i );
    }

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xDEDEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_ACCEPTED] == 1 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

static int rocketnet_test_bytes_are_zero( const uint8_t * p, size_t n )
{
    for ( size_t i = 0; i < n; i++ )
    {
        if ( p[i] != 0 )
        {
            return 0;
        }
    }

    return 1;
}

void rocketnet_test_client_terminal_states_wipe_secrets()
{
    // Every automatic terminal transition -- connect token expired, a timed
    // out waiting state, connection denied, and the server's disconnect --
    // must release the attempt's secrets: the derived session keys, the
    // token's keys and the ephemeral secret. standard/TRANSPORT.md t2.2 requires both sides
    // to zero their own ephemeral secret once it is no longer needed for a
    // handshake in progress (1095-1098) and, on a denied, to "release all
    // connection state" (2425-2426); proofs/tla/ClientConnection.tla holds the
    // states and their terminal transitions, whose invariant
    // KeysErasedWhenDown pins cKeys = NoKeys at state <= 0. The fifth, a
    // small-order challenge ending the attempt in protocol violation (-10),
    // is held to the same erasure by
    // test_client_small_order_challenge_is_a_protocol_violation.

    for ( int scenario = 0; scenario < 4; scenario++ )
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        struct rocketnet_client_protocol_t client;
        rocketnet_client_protocol_init( &client, &client_counters );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes = 0;
        int expected_state = 0;

        switch ( scenario )
        {
            case 0:
                // (a) the total connect deadline passes mid-handshake; the
                // timeout is valid and longer than the token's lifetime

                rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_CREATE_TS + 5, 60 );
                rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

#if ROCKETNET_FIXED_POINT
                for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 107 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
                for ( double time = 100.0; time < 107.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
                {
                    rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
                }

                expected_state = ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED;
                break;

            case 1:
                // (b) a waiting state times out: requesting cookie -> cookie request timed out

                rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
                rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

#if ROCKETNET_FIXED_POINT
                for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 112 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
                for ( double time = 100.0; time < 112.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
                {
                    rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
                }

                expected_state = ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT;
                break;

            case 2:
                // (c) the server is full and denies
                {
                    uint8_t dummy_user_data[ROCKETNET_USER_DATA_BYTES];
                    memset( dummy_user_data, 0, sizeof( dummy_user_data ) );
                    for ( int i = 0; i < 4; i++ )
                    {
                        rocketnet_check( rocketnet_client_slots_assign( test.server.client_slots, 0xF100 + (uint64_t) i, -1,
                                                                        0xF100 + (uint64_t) i, dummy_user_data ) == i );
                    }

                    rocketnet_test_mint_token( token_data, 0xDEDEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
                    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
                    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED );
                    expected_state = ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED;
                }

                break;

            case 3:
                // (d) the connected client receives the server's disconnect

                rocketnet_test_mint_token( token_data, 0xD15C0ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
                rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
                rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

                {
                    uint8_t burst[ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
                    int burst_count = 0;
                    int burst_bytes = 0;
                    rocketnet_server_protocol_disconnect_client( &test.server, 0, burst, &burst_count, &burst_bytes );
                    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
                    int payload_bytes = 0;
                    rocketnet_check( rocketnet_client_protocol_process_packet( &client, burst, burst_bytes, ROCKETNET_TIME_SECONDS( 200 ), payload, sizeof( payload ), &payload_bytes ) );
                    expected_state = ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED;
                }

                break;
        }

        rocketnet_check( client.state == expected_state );
        rocketnet_check( rocketnet_test_token_keys_are_zero( &client.token ) );
        rocketnet_check( rocketnet_test_bytes_are_zero( (const uint8_t *) &client.token, sizeof( client.token ) ) );
        rocketnet_check( rocketnet_test_bytes_are_zero( (const uint8_t *) &client.keys, sizeof( client.keys ) ) );
        rocketnet_check( rocketnet_test_bytes_are_zero( client.client_ephemeral_secret_key, sizeof( client.client_ephemeral_secret_key ) ) );

        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }
}

// One client update that watches for the named terminal state. When this
// update is the one that enters it, the timer that fired is checked at both
// ends: the elapsed time it reads (the same subtraction the client makes)
// reached its bound, so it did not fire early, and at the previous update's
// time it had not, so it did not fire late. The token-lifetime deadline
// (CONNECT_TOKEN_EXPIRED) reads attempt_start_time; every other timed-out
// state reads last_receive_time. The bound the client holds must be the one
// the token set (expected_bound), so a timer read from the wrong field fails.

static void rocketnet_test_client_update_watching( struct rocketnet_client_protocol_t * client, rocketnet_time_t previous_time, rocketnet_time_t time,
                                                   int terminal_state, rocketnet_time_t expected_bound, uint8_t * packet, int * packet_bytes, int * fired )
{
    const int state_before = client->state;
    const bool deadline = terminal_state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED;
    const rocketnet_time_t reference = deadline ? client->attempt_start_time : client->last_receive_time;
#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t bound = deadline ? rocketnet_time_from_seconds( (int64_t) client->total_deadline_seconds ) : rocketnet_time_from_seconds( client->timeout_seconds );
#else // #if ROCKETNET_FIXED_POINT
    const double bound = deadline ? (double) client->total_deadline_seconds : (double) client->timeout_seconds;
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_client_protocol_update( client, time, packet, packet_bytes );

    if ( client->state == terminal_state && state_before != terminal_state )
    {
        rocketnet_check( bound == expected_bound );
        rocketnet_check( time - reference >= bound );
        rocketnet_check( previous_time - reference < bound );
        ( *fired )++;
    }
}

void rocketnet_test_client_timeout_paths()
{
    // Each timeout below is pinned at both ends by
    // rocketnet_test_client_update_watching: the state is reached, in the
    // update where its timer's bound is first met, not before and not after.

    struct rocketnet_counters_t counters;
    memset( &counters, 0, sizeof( counters ) );
    struct rocketnet_client_protocol_t client;
    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;

    // no server at all: requesting cookie times out to cookie request timed
    // out, the -(N+1) pairing at state 1

    rocketnet_client_protocol_init( &client, &counters );
    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    int fired = 0;
    rocketnet_time_t previous_time = ROCKETNET_TIME_SECONDS( 100 );
#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 112 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 112.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_test_client_update_watching( &client, previous_time, time, ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT, ROCKETNET_TIME_SECONDS( 10 ), packet, &packet_bytes, &fired );
        previous_time = time;
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT );
    rocketnet_check( fired == 1 );

    // a server that answers only cookies: sending connection request times
    // out to connection request timed out, the pairing at state 2
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );
        rocketnet_client_protocol_init( &client, &counters );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        uint8_t payload[ROCKETNET_RECEIVE_CEILING];
        int payload_bytes = 0;
        int payload_client_index = -1;

        fired = 0;
        previous_time = ROCKETNET_TIME_SECONDS( 100 );
#if ROCKETNET_FIXED_POINT
        for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 115 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
        for ( double time = 100.0; time < 115.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
        {
            rocketnet_test_client_update_watching( &client, previous_time, time, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_REQUEST_TIMED_OUT, ROCKETNET_TIME_SECONDS( 10 ), packet, &packet_bytes, &fired );
            previous_time = time;
            if ( client.state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
            {
                break;
            }

            if ( packet_bytes > 0 )
            {
                rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                          ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                          payload, &payload_bytes, &payload_client_index );

                // deliver cookies; swallow challenges

                if ( response_bytes > 0 && response[0] == ROCKETNET_CONNECTION_COOKIE_PACKET )
                {
                    rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
                }
            }
        }

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_REQUEST_TIMED_OUT );
        rocketnet_check( fired == 1 );
        rocketnet_test_server_teardown( &test );
    }

    // a server that goes silent after the challenge: sending connection
    // response times out to connection response timed out, the pairing at 3
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );
        rocketnet_client_protocol_init( &client, &counters );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        uint8_t payload[ROCKETNET_RECEIVE_CEILING];
        int payload_bytes = 0;
        int payload_client_index = -1;

        fired = 0;
        previous_time = ROCKETNET_TIME_SECONDS( 100 );
#if ROCKETNET_FIXED_POINT
        for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 115 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
        for ( double time = 100.0; time < 115.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
        {
            rocketnet_test_client_update_watching( &client, previous_time, time, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT, ROCKETNET_TIME_SECONDS( 10 ), packet, &packet_bytes, &fired );
            previous_time = time;
            if ( client.state <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
            {
                break;
            }

            if ( packet_bytes > 0 && client.state < ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
            {
                rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                          ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                          payload, &payload_bytes, &payload_client_index );
                if ( response_bytes > 0 )
                {
                    rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
                }
            }
        }

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT );
        rocketnet_check( fired == 1 );
        rocketnet_test_server_teardown( &test );
    }

    // connected, then silence: the pairing at 4, connection timed out
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );
        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        rocketnet_client_protocol_init( &client, &client_counters );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
        rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

        rocketnet_time_t connected_time = client.last_receive_time;
        fired = 0;
        previous_time = connected_time;
#if ROCKETNET_FIXED_POINT
        for ( rocketnet_time_t time = connected_time; time < connected_time + ROCKETNET_TIME_SECONDS( 12 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
        for ( double time = connected_time; time < connected_time + 12.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
        {
            rocketnet_test_client_update_watching( &client, previous_time, time, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT, ROCKETNET_TIME_SECONDS( 10 ), packet, &packet_bytes, &fired );
            previous_time = time;
        }

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT );
        rocketnet_check( fired == 1 );
        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }

    // the total connect deadline: a per-state timeout longer than the
    // token's lifetime, and the whole handshake still dies once the lifetime
    // elapses -- connect or be discarded, and no amount of nothing extends it

    rocketnet_client_protocol_init( &client, &counters );
    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_CREATE_TS + 5, 60 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    fired = 0;
    previous_time = ROCKETNET_TIME_SECONDS( 100 );
#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 107 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 107.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_test_client_update_watching( &client, previous_time, time, ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED, ROCKETNET_TIME_SECONDS( 5 ), packet, &packet_bytes, &fired );
        previous_time = time;
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED );
    rocketnet_check( fired == 1 );
    rocketnet_counters_assert_conserved( &counters );
}

void rocketnet_test_client_cookie_injection()
{
    struct rocketnet_counters_t counters;
    memset( &counters, 0, sizeof( counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 1, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    // an off-path injection: right shape, wrong salt. refused, nothing
    // stored, and the state does not move -- the attacker must guess eight
    // random bytes it has never seen.

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t wrong_salt[ROCKETNET_CONNECTION_SALT_BYTES];
    memcpy( wrong_salt, client.connection_salt, sizeof( wrong_salt ) );
    wrong_salt[0] ^= 1;
    uint8_t mac[ROCKETNET_COOKIE_MAC_BYTES];
    memset( mac, 0xAA, sizeof( mac ) );
    uint8_t cookie[ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES];
    rocketnet_write_connection_cookie_packet( cookie, tag, wrong_salt, ROCKETNET_TEST_CREATE_TS + 3, mac );

    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    rocketnet_check( !rocketnet_client_protocol_process_packet( &client, cookie, sizeof( cookie ), ROCKETNET_TIME_SECONDS( 100 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( counters.values[ROCKETNET_COUNTER_CLIENT_COOKIE_SALT_MISMATCH] == 1 );
    rocketnet_check( !client.has_cookie );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE );

    // a wrong-size cookie packet: too short or too long. refused, nothing stored,
    // and increments CLIENT_COOKIE_WRONG_SIZE, distinct from CLIENT_COOKIE_SALT_MISMATCH.

    uint8_t oversized_cookie[ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES + 1];
    memcpy( oversized_cookie, cookie, sizeof( cookie ) );
    oversized_cookie[sizeof( cookie )] = 0;

    rocketnet_check( !rocketnet_client_protocol_process_packet( &client, cookie, sizeof( cookie ) - 1, ROCKETNET_TIME_SECONDS( 100 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( !rocketnet_client_protocol_process_packet( &client, oversized_cookie, sizeof( oversized_cookie ), ROCKETNET_TIME_SECONDS( 100 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( counters.values[ROCKETNET_COUNTER_CLIENT_COOKIE_WRONG_SIZE] == 2 );
    rocketnet_check( counters.values[ROCKETNET_COUNTER_CLIENT_COOKIE_SALT_MISMATCH] == 1 );
    rocketnet_check( !client.has_cookie );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE );

    // the genuine cookie stores and advances

    uint8_t real_cookie[ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES];
    uint8_t real_mac[ROCKETNET_COOKIE_MAC_BYTES];
    struct rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "198.51.100.7:56789" ) );
    rocketnet_check( rocketnet_generate_cookie_mac( real_mac, &client_address, client.connection_salt, ROCKETNET_TEST_CREATE_TS + 3, rocketnet_test_cookie_key ) );
    rocketnet_write_connection_cookie_packet( real_cookie, tag, client.connection_salt, ROCKETNET_TEST_CREATE_TS + 3, real_mac );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, real_cookie, sizeof( real_cookie ), ROCKETNET_TIME_SECONDS( 100 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.has_cookie );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST );
    rocketnet_counters_assert_conserved( &counters );
}

// the AEAD integrity limit, per the standard's _Replay Protection_: each end
// counts the sealed packets that fail to open on a connection, across all of
// that connection's keys, and disconnects it on reaching 2^36. the literal is
// untestable, so the accumulator is seeded to limit-2 and two forgeries are
// delivered: the first is the negative control at limit-1, the second tears
// the connection down and emits INTEGRITY_LIMIT_REACHED exactly once.

static int rocketnet_test_keys_are_zero( const struct rocketnet_connection_keys_t * keys )
{
    const uint8_t * bytes = (const uint8_t *) keys;
    for ( size_t i = 0; i < sizeof( *keys ); i++ )
    {
        if ( bytes[i] != 0 )
        {
            return 0;
        }
    }

    return 1;
}

void rocketnet_test_integrity_limit()
{
    rocketnet_check( ROCKETNET_INTEGRITY_LIMIT == ( 1ULL << 36 ) );

    uint8_t wrong_key[32];
    memset( wrong_key, 0x42, sizeof( wrong_key ) );

    const uint8_t some_bytes[4] = { 1, 2, 3, 4 };
    const uint8_t keep_alive_bytes[8] = { 0 };          // a keep-alive carries 8 bytes; below its floor is WRONG_SIZE, never an open

    // --- the server: the mapping accumulates across the handshake and session keys ---
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
        int payload_out_bytes = 0;
        int payload_client_index = -1;

        // the transport's per-slot end reasons, which the bare protocol leaves unset
        int end_reasons[64] = {};
        rocketnet_check( rocketnet_client_slots_max_clients( test.server.client_slots ) <= 64 );
        test.server.end_reasons = end_reasons;

        struct rocketnet_connection_keys_t client_keys;
        rocketnet_test_handshake_to_challenge( &test, 0x1A7E57ULL, &client_keys );

        int mapping_index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
        rocketnet_check( mapping_index != -1 );
        struct rocketnet_encryption_mapping_t * mapping = rocketnet_encryption_map_entry( test.server.encryption_map, mapping_index );
        rocketnet_check( mapping->integrity_failures == 0 );

        // a response under the wrong handshake key is one failure on the
        // handshake key; a connection then follows under the real keys

        uint8_t bad_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
        const uint8_t padding[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };
        const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
        rocketnet_check( rocketnet_write_sealed_packet( bad_response, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag, 1,
                                                        NULL, padding, ROCKETNET_RESPONSE_PADDING_BYTES,
                                                        ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                        rocketnet_test_client_eph_public,
                                                        wrong_key ) == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
        rocketnet_check( rocketnet_test_process_packet( &test, bad_response, sizeof( bad_response ), response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_DID_NOT_OPEN] == 1 );
        rocketnet_check( mapping->integrity_failures == 1 );

        // a response of any size but the wire size is WRONG_SIZE before the
        // mapping lookup, so it never reaches the open and never counts
        // against the mapping's integrity (standard/TRANSPORT.md t8: a connection response
        // is 50 bytes, and "a packet below its type's floor is WRONG_SIZE,
        // never a later refusal": an exact-size check runs before the
        // lookup). two such: one too short to carry a tag, one that would
        // open to the wrong size. the response that opens to non-zero
        // padding is filed as PADDING_NOT_ZERO, and it is not a forgery.

        uint8_t short_response[ROCKETNET_PREFILTER_BYTES + ROCKETNET_SEQUENCE_BYTES + ROCKETNET_PACKET_TAG_BYTES - 1];
        memset( short_response, 0x5A, sizeof( short_response ) );
        uint8_t * sp = short_response;
        rocketnet_write_prefilter_header( &sp, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag );
        rocketnet_check( rocketnet_test_process_packet( &test, short_response, sizeof( short_response ), response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_WRONG_SIZE] == 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_DID_NOT_OPEN] == 1 );
        rocketnet_check( mapping->integrity_failures == 1 );

        uint8_t odd_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
        int odd_bytes = rocketnet_write_sealed_packet( odd_response, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag, 2,
                                                       NULL, padding, ROCKETNET_RESPONSE_PADDING_BYTES - 1,
                                                       ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                       rocketnet_test_client_eph_public,
                                                       client_keys.handshake_client_to_server );
        rocketnet_check( odd_bytes == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES - 1 );
        rocketnet_check( rocketnet_test_process_packet( &test, odd_response, odd_bytes, response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_WRONG_SIZE] == 2 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_DID_NOT_OPEN] == 1 );
        rocketnet_check( mapping->integrity_failures == 1 );

        uint8_t dirty_padding[ROCKETNET_RESPONSE_PADDING_BYTES] = { 0 };
        dirty_padding[ROCKETNET_RESPONSE_PADDING_BYTES - 1] = 1;
        rocketnet_check( rocketnet_write_sealed_packet( bad_response, ROCKETNET_CONNECTION_RESPONSE_PACKET, tag, 3,
                                                        NULL, dirty_padding, ROCKETNET_RESPONSE_PADDING_BYTES,
                                                        ROCKETNET_TEST_PROTOCOL_ID, rocketnet_test_salt,
                                                        rocketnet_test_client_eph_public,
                                                        client_keys.handshake_client_to_server ) == ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
        rocketnet_check( rocketnet_test_process_packet( &test, bad_response, sizeof( bad_response ), response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_DID_NOT_OPEN] == 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_PADDING_NOT_ZERO] == 1 );
        rocketnet_check( mapping->integrity_failures == 1 );
        rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );

        uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
        rocketnet_test_client_build_response( client_response, &client_keys );
        rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_CONNECTED] == 1 );
        rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
        rocketnet_check( mapping->integrity_failures == 1 );                    // a packet that opens does not count

        // seed to two below the limit. the sequences are fresh so the replay
        // window never refuses first: the open is what fails.

        mapping->integrity_failures = ROCKETNET_INTEGRITY_LIMIT - 2;

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes = rocketnet_test_write_session_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 1000,
                                                                some_bytes, 4, wrong_key );

        // limit-1: the negative control. counted, refused, and nothing else.

        rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_DID_NOT_OPEN] == 1 );
        rocketnet_check( mapping->integrity_failures == ROCKETNET_INTEGRITY_LIMIT - 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 0 );
        rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == mapping_index );
        rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
        const int slot = mapping->control->client_index;
        rocketnet_check( slot != -1 );
        rocketnet_check( rocketnet_server_protocol_end_reason( &test.server, slot ) == ROCKETNET_DISCONNECT_REASON_NONE );

        // the limit: the mapping is torn down with its slot, the counter
        // emits once, and the slot's end reads PROTOCOL_VIOLATION

        packet_bytes = rocketnet_test_write_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1001,
                                                            keep_alive_bytes, 8, wrong_key );
        rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_DID_NOT_OPEN] == 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == 1 );
        rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == -1 );
        rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 0 );
        rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
        rocketnet_check( rocketnet_server_protocol_end_reason( &test.server, slot ) == ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION );

        // after: no mapping, so the next forgery is NO_MAPPING and the
        // lifecycle counter does not move again

        packet_bytes = rocketnet_test_write_session_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 1002,
                                                            some_bytes, 4, wrong_key );
        rocketnet_check( rocketnet_test_process_packet( &test, packet, packet_bytes, response, &response_bytes,
                                                        payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_NO_MAPPING] == 1 );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 1 );

        test.server.end_reasons = NULL;
        rocketnet_test_server_teardown( &test );
    }

    // --- the client's handshake keys: challenge and denied, in both states that open them ---
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        struct rocketnet_client_protocol_t client;
        rocketnet_client_protocol_init( &client, &client_counters );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_test_mint_token( token_data, 0x1A7E59ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

        // one exchange by hand: the client's next send through the server,
        // the server's answer back. cookie request -> cookie first.

        rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );
        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes = 0;
        uint8_t response[ROCKETNET_RECEIVE_CEILING];
        int response_bytes = 0;
        uint8_t payload[ROCKETNET_RECEIVE_CEILING];
        int payload_bytes = 0;
        int payload_client_index = -1;
        for ( int exchange = 0; exchange < 2; exchange++ )
        {
            packet_bytes = 0;
#if ROCKETNET_FIXED_POINT
            for ( int step = 0; step < 20 && packet_bytes == 0; step++, time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
            for ( int step = 0; step < 20 && packet_bytes == 0; step++, time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
            {
                rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
            }

            rocketnet_check( packet_bytes > 0 );
            rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time,
                                                      response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            rocketnet_check( response_bytes > 0 );
            rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes ) );

            if ( exchange == 0 )
            {
                rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST );

                // sending connection request: a challenge of the wrong size, a
                // challenge that does not open under the temporaries derived
                // from its carried nonce, and the same two shapes of denied

                const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
                uint8_t junk[ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES];
                memset( junk, 0x5A, sizeof( junk ) );                             // a non-zero sequence, garbage past it
                uint8_t * jp = junk;
                rocketnet_write_prefilter_header( &jp, ROCKETNET_CONNECTION_CHALLENGE_PACKET, tag );
                rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES - 1, time, payload, sizeof( payload ), &payload_bytes ) );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_CHALLENGE_WRONG_SIZE] == 1 );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_CHALLENGE_DID_NOT_OPEN] == 0 );
                rocketnet_check( client.integrity_failures == 0 );
                rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES, time, payload, sizeof( payload ), &payload_bytes ) );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_CHALLENGE_DID_NOT_OPEN] == 1 );
                rocketnet_check( client.integrity_failures == 1 );

                jp = junk;
                rocketnet_write_prefilter_header( &jp, ROCKETNET_CONNECTION_DENIED_PACKET, tag );
                rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES - 1, time, payload, sizeof( payload ), &payload_bytes ) );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_WRONG_SIZE] == 1 );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_DID_NOT_OPEN] == 0 );
                rocketnet_check( client.integrity_failures == 1 );
                rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES, time, payload, sizeof( payload ), &payload_bytes ) );
                rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_DID_NOT_OPEN] == 1 );
                rocketnet_check( client.integrity_failures == 2 );
                rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST );
            }
        }

        // the genuine challenge opened and counted nothing; the client now
        // holds committed handshake keys, and a denied opens under them

        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );
        rocketnet_check( client.integrity_failures == 2 );
        rocketnet_check( !rocketnet_test_keys_are_zero( &client.keys ) );

        const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
        uint8_t junk[ROCKETNET_CONNECTION_DENIED_WIRE_BYTES];
        memset( junk, 0x5A, sizeof( junk ) );
        uint8_t * jp = junk;
        rocketnet_write_prefilter_header( &jp, ROCKETNET_CONNECTION_DENIED_PACKET, tag );
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, sizeof( junk ), time, payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_DID_NOT_OPEN] == 2 );
        rocketnet_check( client.integrity_failures == 3 );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

        // the limit reached during the handshake: the attempt ends the same way

        client.integrity_failures = ROCKETNET_INTEGRITY_LIMIT - 1;
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, junk, sizeof( junk ), time, payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_DENIED_DID_NOT_OPEN] == 3 );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 1 );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
        rocketnet_check( rocketnet_test_keys_are_zero( &client.keys ) );

        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }

    // --- the client: the attempt accumulates, and the limit disconnects with the keys zeroed ---
    {
        struct rocketnet_test_server_t test;
        rocketnet_test_server_setup( &test );

        struct rocketnet_counters_t client_counters;
        memset( &client_counters, 0, sizeof( client_counters ) );
        struct rocketnet_client_protocol_t client;
        rocketnet_client_protocol_init( &client, &client_counters );

        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_test_mint_token( token_data, 0x1A7E58ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
        rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
        rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
        rocketnet_check( client.integrity_failures == 0 );                      // a clean handshake counts nothing

        rocketnet_time_t time = client.last_receive_time + ROCKETNET_TIME_MS( 10 );
        uint8_t payload[ROCKETNET_RECEIVE_CEILING];
        int payload_bytes = 0;

        client.integrity_failures = ROCKETNET_INTEGRITY_LIMIT - 2;

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, 1000,
                                                                       keep_alive_bytes, 8, client.connection_salt, wrong_key );

        // limit-1: counted, refused, still connected

        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, packet, packet_bytes, time, payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_DID_NOT_OPEN] == 1 );
        rocketnet_check( client.integrity_failures == ROCKETNET_INTEGRITY_LIMIT - 1 );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 0 );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
        rocketnet_check( !rocketnet_test_keys_are_zero( &client.keys ) );

        // the limit: disconnected, the counter emits once, the keys are gone

        packet_bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 1001,
                                                                   some_bytes, 4, client.connection_salt, wrong_key );
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, packet, packet_bytes, time, payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_DID_NOT_OPEN] == 1 );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 1 );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
        rocketnet_check( rocketnet_test_keys_are_zero( &client.keys ) );

        // after: disconnected is terminal, session traffic is WRONG_STATE, and
        // the lifecycle counter does not move again

        packet_bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, 1002,
                                                                   some_bytes, 4, client.connection_salt, wrong_key );
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, packet, packet_bytes, time, payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_STATE] == 1 );
        rocketnet_check( client_counters.values[ROCKETNET_COUNTER_INTEGRITY_LIMIT_REACHED] == 1 );

        rocketnet_test_server_teardown( &test );
        rocketnet_counters_assert_conserved( &client_counters );
    }
}

void rocketnet_test_network_simulator()
{
    struct rocketnet_address_t address_a, address_b;
    rocketnet_check( rocketnet_address_parse( &address_a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "10.0.0.2:30000" ) );

    const uint8_t packet[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    uint8_t received[ROCKETNET_RECEIVE_CEILING];
    struct rocketnet_address_t from;

    // a perfect wire delivers immediately, to the right address only

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 64, 12345 );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_a, ROCKETNET_TIME_SECONDS( 100 ), &from, received ) == 0 );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 100 ), &from, received ) == (int) sizeof( packet ) );
    rocketnet_check( memcmp( received, packet, sizeof( packet ) ) == 0 );
    rocketnet_check( rocketnet_address_equal( &from, &address_a ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 100 ), &from, received ) == 0 );

    // latency holds a packet until its time

#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 50 ), 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.05, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_MS( 100040 ), &from, received ) == 0 );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_MS( 100050 ), &from, received ) == (int) sizeof( packet ) );

    // loss loses about its share, and the same seed loses exactly the same
    // packets: a failing run replays

    int delivered_first = 0;
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 25 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 25.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    for ( int i = 0; i < 200; i++ )
    {
        rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 200 ) );
        if ( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 200 ), &from, received ) > 0 )
        {
            delivered_first++;
        }
    }

    rocketnet_check( delivered_first > 100 && delivered_first < 190 );
    rocketnet_network_simulator_destroy( simulator );

    simulator = rocketnet_network_simulator_create( NULL, 64, 12345 );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 100 ), &from, received ) == (int) sizeof( packet ) );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 50 ), 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.05, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_MS( 100050 ), &from, received ) == (int) sizeof( packet ) );
    int delivered_second = 0;
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 25 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 25.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    for ( int i = 0; i < 200; i++ )
    {
        rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 200 ) );
        if ( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 200 ), &from, received ) > 0 )
        {
            delivered_second++;
        }
    }

    rocketnet_check( delivered_second == delivered_first );

    // duplicates arrive as extra copies

#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 100 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 0.0f, 100.0f );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 300 ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 300 ), &from, received ) == (int) sizeof( packet ) );
    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 300 ), &from, received ) == (int) sizeof( packet ) );

    rocketnet_network_simulator_destroy( simulator );
}

void rocketnet_test_network_simulator_counts_store_refusals()
{
    // a packet the slot store cannot hold is counted, apart from simulated
    // loss: four slots held by latency, a fifth send refused and counted, and
    // a slot freed by delivery takes the next send again. Mutation that must
    // bite: drop the count in the store-full path; the first check of 1 fails.

    struct rocketnet_address_t address_a, address_b;
    rocketnet_check( rocketnet_address_parse( &address_a, "10.0.0.1:30000" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "10.0.0.2:30000" ) );

    const uint8_t packet[16] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 };
    uint8_t received[ROCKETNET_RECEIVE_CEILING];
    struct rocketnet_address_t from;

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 4, 12345 );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 1000 ), 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 1.0, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_network_simulator_store_refused( simulator ) == 0 );

    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    }
    rocketnet_check( rocketnet_network_simulator_store_refused( simulator ) == 0 );

    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 100 ) );
    rocketnet_check( rocketnet_network_simulator_store_refused( simulator ) == 1 );

    const uint8_t * batch[2] = { packet, packet };
    const int bytes[2] = { (int) sizeof( packet ), (int) sizeof( packet ) };
    rocketnet_check( rocketnet_network_simulator_deliver_packets( simulator, &address_a, &address_b, batch, bytes, 2, ROCKETNET_TIME_SECONDS( 101 ) ) == 0 );
    rocketnet_check( rocketnet_network_simulator_store_refused( simulator ) == 3 );

    rocketnet_check( rocketnet_network_simulator_receive( simulator, &address_b, ROCKETNET_TIME_SECONDS( 101 ), &from, received ) == (int) sizeof( packet ) );
    rocketnet_network_simulator_send( simulator, &address_a, &address_b, packet, sizeof( packet ), ROCKETNET_TIME_SECONDS( 101 ) );
    rocketnet_check( rocketnet_network_simulator_store_refused( simulator ) == 3 );

    rocketnet_network_simulator_destroy( simulator );
}



void rocketnet_test_client_server_harsh_wire()
{
    // the harsh version, bounded and seeded: heavy loss, latency, jitter and
    // duplication, but tuned so a client still completes well inside its
    // timeouts -- proven by the connect landing every run at this seed. the
    // soak runs light loss, where any failure is a finding; this test keeps
    // the brutal path exercised on every test run.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 1024, 0x5EED5EED5EED5EEDULL );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 200 ), ROCKETNET_TIME_MS( 100 ), RN_TEST_PERCENT( 25 ), RN_TEST_PERCENT( 25 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.2, 0.1, 25.0f, 25.0f );
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "203.0.113.10:40000" ) );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x4A125ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_address_t from;

#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 110 ) && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED; time += ROCKETNET_TIME_MS( 10 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 110.0 && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED; time += 0.01 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        if ( packet_bytes > 0 )
        {
            rocketnet_network_simulator_send( simulator, &test.client_address, &server_address, packet, packet_bytes, time );
        }

        int bytes;
        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &from, response, response_bytes, time );
            }
        }

        rocketnet_server_protocol_update( &test.server, time );

        for ( int i = 0; i < 4; i++ )
        {
            int keep_alive_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, i, time, response );
            if ( keep_alive_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, response, keep_alive_bytes, time );
            }
        }

        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &test.client_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes );
        }
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    rocketnet_network_simulator_destroy( simulator );
    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_client_server_lossy_wire()
{
    // the stochastic proof beside the deterministic loss walk: a wire with
    // real latency, jitter, loss and duplicates, at a fixed seed, and the
    // connection still completes and carries traffic. duplicates double as
    // the replay-protection soak: every duplicated session packet must be
    // refused exactly once and change nothing.
    //
    // The client keeps a ledger of every datagram it is handed (a 64-bit
    // FNV-1a hash and the length): a datagram whose bytes it already opened
    // is a wire duplicate. Each such copy must be refused, deliver nothing,
    // leave the acked batch alone, and move exactly one ALREADY_RECEIVED
    // counter by exactly one, with every other client counter unchanged but
    // the arrival counts (PACKETS_RECEIVED and that type's _RECEIVED). Each
    // server payload carries its own 8-byte id, so a payload delivered twice
    // or a payload the server never wrote is caught by id.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 256, 0xBADC0FFEE0DDF00DULL );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 30 ), ROCKETNET_TIME_MS( 20 ), RN_TEST_PERCENT( 5 ), RN_TEST_PERCENT( 5 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.03, 0.02, 5.0f, 5.0f );
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "203.0.113.10:40000" ) );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x105511ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_address_t from;

    int client_received_payloads = 0;

    enum
    {
        LOSSY_MAX_PAYLOADS = 20,
        LOSSY_LEDGER = 8192
    };

    uint64_t next_payload_id = 1;
    int payload_delivered[LOSSY_MAX_PAYLOADS + 1] = {};

    static uint64_t ledger_hash[LOSSY_LEDGER];
    static int ledger_bytes[LOSSY_LEDGER];
    static bool ledger_opened[LOSSY_LEDGER];
    int ledger_count = 0;
    int duplicates_refused = 0;

    static uint64_t counters_before[ROCKETNET_NUM_COUNTERS];

#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 ); time < ROCKETNET_TIME_SECONDS( 115 ); time += ROCKETNET_TIME_MS( 10 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double time = 100.0; time < 115.0; time += 0.01 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        if ( packet_bytes > 0 )
        {
            rocketnet_network_simulator_send( simulator, &test.client_address, &server_address, packet, packet_bytes, time );
        }

        // everything due at the server this tick

        int bytes;
        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time,
                                                      response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &from, response, response_bytes, time );
            }
        }

        // the server's pacing: sweep, keep-alives when idle, and once
        // connected a payload stream toward the client

        rocketnet_server_protocol_update( &test.server, time );

        for ( int i = 0; i < 4; i++ )
        {
            int keep_alive_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, i, time, response );
            if ( keep_alive_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, response, keep_alive_bytes, time );
            }
        }

        if ( rocketnet_client_slots_connected( test.server.client_slots, 0 ) && client_received_payloads < LOSSY_MAX_PAYLOADS &&
             next_payload_id <= LOSSY_MAX_PAYLOADS )
        {
            uint8_t stream_id[8];
            uint8_t * w = stream_id;
            rocketnet_write_uint64( &w, next_payload_id );
            int stream_bytes = rocketnet_server_protocol_write_payload( &test.server, 0, stream_id, 8, time, response );
            if ( stream_bytes > 0 )
            {
                next_payload_id++;
                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, response, stream_bytes, time );
            }
        }

        // everything due at the client this tick

        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &test.client_address, time, &from, packet ) ) > 0 )
        {
            uint64_t hash = 0xCBF29CE484222325ULL;
            for ( int i = 0; i < bytes; i++ )
            {
                hash ^= packet[i];
                hash *= 0x100000001B3ULL;
            }

            int seen = -1;
            for ( int i = 0; i < ledger_count; i++ )
            {
                if ( ledger_hash[i] == hash && ledger_bytes[i] == bytes )
                {
                    seen = i;
                    break;
                }
            }

            memcpy( counters_before, client_counters.values, sizeof( counters_before ) );
            const int acked_before = client.num_acked;

            payload_bytes = 0;
            const bool accepted = rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) != 0;

            if ( seen >= 0 && ledger_opened[seen] )
            {
                // a wire duplicate of a datagram the client already opened

                rocketnet_check( !accepted );
                rocketnet_check( client.num_acked == acked_before );

                // the arrival is counted (PACKETS_RECEIVED and the type's own
                // _RECEIVED, the conservation law's left sides) and refused
                // once as that type's ALREADY_RECEIVED; nothing else moves

                static const int session_types[4][2] = {
                    { ROCKETNET_COUNTER_CLIENT_PAYLOAD_RECEIVED, ROCKETNET_COUNTER_CLIENT_PAYLOAD_ALREADY_RECEIVED },
                    { ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_RECEIVED, ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_ALREADY_RECEIVED },
                    { ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED, ROCKETNET_COUNTER_CLIENT_ACK_ALREADY_RECEIVED },
                    { ROCKETNET_COUNTER_CLIENT_DISCONNECT_RECEIVED, ROCKETNET_COUNTER_CLIENT_DISCONNECT_ALREADY_RECEIVED },
                };

                int type = -1;
                for ( int t = 0; t < 4; t++ )
                {
                    if ( client_counters.values[session_types[t][1]] != counters_before[session_types[t][1]] )
                    {
                        rocketnet_check( type < 0 );
                        type = t;
                    }
                }
                rocketnet_check( type >= 0 );

                for ( int c = 0; c < ROCKETNET_NUM_COUNTERS; c++ )
                {
                    const uint64_t delta = client_counters.values[c] - counters_before[c];
                    const bool expected = c == ROCKETNET_COUNTER_PACKETS_RECEIVED || ( type >= 0 && ( c == session_types[type][0] || c == session_types[type][1] ) );
                    rocketnet_check( delta == ( expected ? 1u : 0u ) );
                }
                duplicates_refused++;
                continue;
            }

            if ( seen < 0 )
            {
                rocketnet_check( ledger_count < LOSSY_LEDGER );
                ledger_hash[ledger_count] = hash;
                ledger_bytes[ledger_count] = bytes;
                ledger_opened[ledger_count] = false;
                seen = ledger_count++;
            }

            if ( accepted && client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
            {
                ledger_opened[seen] = true;
            }

            if ( accepted && payload_bytes > 0 )
            {
                rocketnet_check( payload_bytes == 8 );
                const uint8_t * q = payload;
                const uint64_t id = rocketnet_read_uint64( &q );
                rocketnet_check( id >= 1 && id < next_payload_id );
                rocketnet_check( payload_delivered[id] == 0 );
                payload_delivered[id]++;
                client_received_payloads++;
            }
        }
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client_received_payloads >= 10 );

    // the wire did duplicate session packets at this seed, and every one the
    // ledger saw was refused under the rules above; the replay counters hold
    // at least those refusals (a duplicate of a handshake packet, or of a
    // packet whose first copy was refused, is not in the ledger's count)

    rocketnet_check( duplicates_refused > 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_PAYLOAD_ALREADY_RECEIVED] +
                         client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_ALREADY_RECEIVED] +
                         client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ALREADY_RECEIVED] +
                         client_counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECT_ALREADY_RECEIVED] >=
                     (uint64_t) duplicates_refused );

    rocketnet_network_simulator_destroy( simulator );
    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// test_swarm's server: the regular build limit, the transport's map
// ratios (ROCKETNET_ENCRYPTION_MAP_RATIO 2, ROCKETNET_USED_TOKEN_HISTORY_RATIO
// 8). The case and its bound read these, so they cannot drift apart.

enum
{
    ROCKETNET_SWARM_CLIENTS = ROCKETNET_REGULAR_BUILD_MAX_CLIENTS,
    ROCKETNET_SWARM_ENCRYPTION_MAP = ROCKETNET_SWARM_CLIENTS * 2,
    ROCKETNET_SWARM_TOKEN_HISTORY = ROCKETNET_SWARM_CLIENTS * 8,
    ROCKETNET_SWARM_RSS_MARGIN_MB = 32
};

// test_swarm's peak resident bound. The swarm is a full-capacity server: its
// ACK history is allocated for every client up front, by
// design, and the Windows Debug CRT fills every block it returns, so the
// whole allocation is resident there. The bound is the sum of the server
// memory plan's own per-component accounting for the components the swarm
// creates (the functions rocketnet_server_transport_memory_plan adds up,
// each with rocketnet_allocation_overhead per block), plus its client
// protocols and addresses, plus a stated 32 MiB margin for the process
// itself. The swarm creates no transport, so that plan term is left out. A regression above the plan fails the case.

static long rocketnet_test_swarm_rss_bound_mb()
{
    const int n = ROCKETNET_SWARM_CLIENTS;
    const uint64_t parts[] = {
        rocketnet_encryption_map_allocation_bytes( ROCKETNET_SWARM_ENCRYPTION_MAP ),
        rocketnet_token_table_allocation_bytes( ROCKETNET_SWARM_TOKEN_HISTORY ),
        rocketnet_client_slots_allocation_bytes( n ),
        rocketnet_server_acks_allocation_bytes( n ),
        rocketnet_memory_allocations( { (uint64_t) n * sizeof( struct rocketnet_client_protocol_t ),
                                        (uint64_t) n * sizeof( struct rocketnet_address_t ) } ),
    };
    uint64_t planned = 0;
    for ( uint64_t bytes : parts )
    {
        if ( !bytes || !rocketnet_memory_add( planned, 1, bytes ) )
        {
            return 0;
        }
    }

    return suite_rss_bound_mb( planned, ROCKETNET_SWARM_RSS_MARGIN_MB );
}

SUITE_CASE_RSS_BOUND( test_swarm, rocketnet_test_swarm_rss_bound_mb );

void rocketnet_test_swarm()
{
    // ALWAYS BE LOADED: a thousand real clients against one server, in
    // memory on a direct wire, with churn -- most connect and stay, some
    // connect and leave, some abandon mid-handshake so the deadline reclaim
    // runs under load, and a garbage generator keeps the reject paths hot
    // the whole time. The counters must account for every packet exactly,
    // and the reasons that must never fire must be exactly zero at the end.

    const int num_clients = ROCKETNET_SWARM_CLIENTS;
    const int num_garbage_senders = 50;

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    rocketnet_client_slots_destroy( test.server.client_slots );
    rocketnet_encryption_map_destroy( test.server.encryption_map );
    rocketnet_used_token_history_destroy( test.server.used_token_history );
    rocketnet_server_acks_destroy( test.server.acks );
    test.server.client_slots = rocketnet_client_slots_create( NULL, num_clients );
    test.server.encryption_map = rocketnet_encryption_map_create( NULL, ROCKETNET_SWARM_ENCRYPTION_MAP );
    test.server.used_token_history = rocketnet_used_token_history_create( NULL, ROCKETNET_SWARM_TOKEN_HISTORY );
    test.server.acks = rocketnet_server_acks_create( NULL, num_clients );
    rocketnet_check( test.server.client_slots && test.server.encryption_map && test.server.used_token_history && test.server.acks );

    struct rocketnet_client_protocol_t * clients = (struct rocketnet_client_protocol_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_client_protocol_t ) * (size_t) num_clients );
    struct rocketnet_address_t * addresses = (struct rocketnet_address_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_address_t ) * (size_t) num_clients );
    rocketnet_check( clients && addresses );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );

    // roles by index: 8 of every 10 stay, the 9th connects then leaves, the
    // 10th abandons the handshake once it holds a challenge
#define ROCKETNET_SWARM_STAYS( i )      ( ( (i) % 10 ) < 8 )
#define ROCKETNET_SWARM_LEAVES( i )     ( ( (i) % 10 ) == 8 )
#define ROCKETNET_SWARM_ABANDONS( i )   ( ( (i) % 10 ) == 9 )

    // the role counts at this build's regular limit (800, 100 and 100
    // at the default 1000)

    int num_stays = 0, num_leaves = 0, num_abandons = 0;
    for ( int i = 0; i < num_clients; i++ )
    {
        num_stays += ROCKETNET_SWARM_STAYS( i ) ? 1 : 0;
        num_leaves += ROCKETNET_SWARM_LEAVES( i ) ? 1 : 0;
        num_abandons += ROCKETNET_SWARM_ABANDONS( i ) ? 1 : 0;
    }

    for ( int i = 0; i < num_clients; i++ )
    {
        char address_string[64];
        snprintf( address_string, sizeof( address_string ), "10.1.%d.%d:56789", i / 250, 1 + ( i % 250 ) );
        rocketnet_check( rocketnet_address_parse( &addresses[i], address_string ) );
        rocketnet_client_protocol_init( &clients[i], &client_counters );
        uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_test_mint_token( token_data, UINT64_C( 0x50000000 ) + (uint64_t) i, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
        rocketnet_check( rocketnet_client_protocol_connect( &clients[i], token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    }

    struct rocketnet_address_t garbage_addresses[num_garbage_senders];
    for ( int i = 0; i < num_garbage_senders; i++ )
    {
        char address_string[64];
        snprintf( address_string, sizeof( address_string ), "10.9.9.%d:1000", 1 + i );
        rocketnet_check( rocketnet_address_parse( &garbage_addresses[i], address_string ) );
    }

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;

    uint64_t garbage_rng = 0x6A6B6A6BULL;
#define ROCKETNET_SWARM_RANDOM() ( garbage_rng ^= garbage_rng << 13, garbage_rng ^= garbage_rng >> 7, garbage_rng ^= garbage_rng << 17, garbage_rng )

    // --- the connect phase, with garbage interleaved ---

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );
#if ROCKETNET_FIXED_POINT
    for ( int tick = 0; tick < 120; tick++, time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( int tick = 0; tick < 120; tick++, time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        for ( int i = 0; i < num_clients; i++ )
        {
            if ( ROCKETNET_SWARM_ABANDONS( i ) && clients[i].state >= ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
            {
                continue;                                   // walked away mid-handshake
            }
            if ( clients[i].state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
            {
                continue;
            }
            rocketnet_client_protocol_update( &clients[i], time, packet, &packet_bytes );
            if ( packet_bytes == 0 )
            {
                continue;
            }
            rocketnet_server_protocol_process_packet( &test.server, &addresses[i], packet, packet_bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_client_protocol_process_packet( &clients[i], response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
            }
        }

        // the garbage generator: junk shapes at the reject rungs, constantly

        for ( int g = 0; g < num_garbage_senders; g++ )
        {
            if ( ( ROCKETNET_SWARM_RANDOM() & 3 ) != 0 )
            {
                continue;
            }
            int variant = (int) ( ROCKETNET_SWARM_RANDOM() % 4 );
            int garbage_bytes = 0;
            if ( variant == 0 )
            {
                for ( int b = 0; b < 64; b++ )
                {
                    packet[b] = (uint8_t) ROCKETNET_SWARM_RANDOM();
                }

                garbage_bytes = 64;                          // random tag: prefilter kills it
            }
            else if ( variant == 1 )
            {
                uint8_t * p = packet;
                rocketnet_write_prefilter_header( &p, (uint8_t) ( ROCKETNET_FIRST_RESERVED_PACKET_TYPE + ( ROCKETNET_SWARM_RANDOM() % ( 256 - ROCKETNET_FIRST_RESERVED_PACKET_TYPE ) ) ), tag );
                garbage_bytes = 32;                          // reserved type (9 through 255; 8 is ACK)
            }
            else if ( variant == 2 )
            {
                uint8_t * p = packet;
                rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_PAYLOAD_PACKET, tag );

                for ( int b = ROCKETNET_PREFILTER_BYTES; b < 64; b++ )
                {
                    packet[b] = (uint8_t) ROCKETNET_SWARM_RANDOM();
                }

                garbage_bytes = 64;                          // sealed junk, no mapping
            }
            else
            {
                uint8_t * p = packet;
                rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_REQUEST_PACKET, tag );

                for ( int b = ROCKETNET_PREFILTER_BYTES; b < ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES; b++ )
                {
                    packet[b] = (uint8_t) ROCKETNET_SWARM_RANDOM();
                }

                garbage_bytes = ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES;    // junk request: dies at the version
            }

            rocketnet_server_protocol_process_packet( &test.server, &garbage_addresses[g], packet, garbage_bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
        }

        rocketnet_server_protocol_update( &test.server, time );
    }

    int expected_connected = 0;
    for ( int i = 0; i < num_clients; i++ )
    {
        if ( !ROCKETNET_SWARM_ABANDONS( i ) )
        {
            rocketnet_check( clients[i].state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
            expected_connected++;
        }
    }

    rocketnet_check( expected_connected == num_stays + num_leaves );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == num_stays + num_leaves );

    // --- the payload burst: the stay clients each send three ---

    for ( int round = 0; round < 3; round++ )
    {
        time += ROCKETNET_TIME_MS( 50 );

        for ( int i = 0; i < num_clients; i++ )
        {
            if ( !ROCKETNET_SWARM_STAYS( i ) )
            {
                continue;
            }
            uint8_t game_data[32];
            memset( game_data, (uint8_t) i, sizeof( game_data ) );
            int bytes = rocketnet_client_protocol_write_payload( &clients[i], game_data, sizeof( game_data ), time, packet );
            rocketnet_check( bytes > 0 );
            int result = rocketnet_server_protocol_process_packet( &test.server, &addresses[i], packet, bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index );
            rocketnet_check( result == ROCKETNET_SERVER_PROCESS_ACCEPTED );
            rocketnet_check( payload_bytes == 32 );
        }
    }

    // --- the leavers disconnect; the abandoners' mappings die at the deadline ---

    for ( int i = 0; i < num_clients; i++ )
    {
        if ( !ROCKETNET_SWARM_LEAVES( i ) )
        {
            continue;
        }
        uint8_t burst[ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
        int burst_count = 0;
        int burst_bytes = 0;
        rocketnet_client_protocol_disconnect( &clients[i], burst, &burst_count, &burst_bytes );
        rocketnet_check( burst_count == ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS );
        rocketnet_server_protocol_process_packet( &test.server, &addresses[i], burst, burst_bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );
    }

#if ROCKETNET_FIXED_POINT
    for ( ; time < ROCKETNET_TIME_SECONDS( 112 ); time += ROCKETNET_TIME_MS( 50 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( ; time < 112.0; time += 0.05 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_server_protocol_update( &test.server, time );
    }

    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == num_stays );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == num_stays );

    const uint64_t * counters = test.counters.values;

    rocketnet_check( counters[ROCKETNET_COUNTER_CLIENT_CONNECTED] == (uint64_t) ( num_stays + num_leaves ) );
    rocketnet_check( counters[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == (uint64_t) num_leaves );
    rocketnet_check( counters[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == (uint64_t) num_abandons );

    // received == sum of outcomes, for every packet family the server saw --
    // the accounting invariant from the standard, asserted over the whole
    // storm by the library's own call (teardown asserts it again), so no
    // packet was ever half-counted or silently dropped

    rocketnet_counters_assert_conserved( &test.counters );

    // the storm did its work: every garbage shape landed where it should

    rocketnet_check( counters[ROCKETNET_COUNTER_PREFILTER_WRONG_VALUE] +
                         counters[ROCKETNET_COUNTER_PREFILTER_WRONG_EPOCH] +
                         counters[ROCKETNET_COUNTER_PREFILTER_TOO_SHORT] +
                         counters[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE] >
                     0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RESERVED_TYPE] > 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_PAYLOAD_NO_MAPPING] > 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_WRONG_VERSION] > 0 );

    // and the reasons that must never fire, did not, once, in the whole storm

    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_SEALED_MISMATCH] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_SMALL_ORDER_KEY] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_INTERNAL_ERROR] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_RESPONSE_INTERNAL_ERROR] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_ADD_MAPPING] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_MAPPING_TABLE_FULL] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS] == 0 );

#undef ROCKETNET_SWARM_STAYS
#undef ROCKETNET_SWARM_LEAVES
#undef ROCKETNET_SWARM_ABANDONS
#undef ROCKETNET_SWARM_RANDOM

    rocketnet_free( NULL, clients );
    rocketnet_free( NULL, addresses );
    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_server_disconnect_client()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xD15C0ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_client_slots_connected( test.server.client_slots, 0 ) );

    // the server evicts the client: the redundant burst comes back sealed,
    // and the slot and mapping are gone before any packet is even sent

    uint8_t burst[ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;
    rocketnet_server_protocol_disconnect_client( &test.server, 0, burst, &burst_count, &burst_bytes );
    rocketnet_check( burst_count == ROCKETNET_SERVER_NUM_DISCONNECT_PACKETS );
    rocketnet_check( burst_bytes >= ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES );
    rocketnet_check( !rocketnet_client_slots_connected( test.server.client_slots, 0 ) );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) == -1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_SERVER_DISCONNECTED_CLIENT] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == 1 );

    // the first copy lands and the client dies to disconnected; the rest of
    // the burst (each copy at its ROCKETNET_SEND_BUDGET stride) reaches a
    // client that is already down, and every one is refused: nothing opens,
    // nothing is delivered, the state stays disconnected

    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, burst, burst_bytes, ROCKETNET_TIME_SECONDS( 200 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    for ( int i = 1; i < burst_count; i++ )
    {
        // refused at the state gate, before any key is used: exactly the
        // arrival, the disconnect type's arrival and its wrong-state refusal

        const struct rocketnet_counters_t copy_before = client_counters;
        payload_bytes = 0;
        rocketnet_check( !rocketnet_client_protocol_process_packet( &client, burst + (size_t) i * (size_t) ROCKETNET_SEND_BUDGET, burst_bytes, ROCKETNET_TIME_SECONDS( 200 ), payload, sizeof( payload ), &payload_bytes ) );
        rocketnet_check( payload_bytes == 0 );
        rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
        rocketnet_check( rocketnet_counters_expect_core( &copy_before, &client_counters,
                                                         { { ROCKETNET_COUNTER_PACKETS_RECEIVED, 1 },
                                                           { ROCKETNET_COUNTER_CLIENT_DISCONNECT_RECEIVED, 1 },
                                                           { ROCKETNET_COUNTER_CLIENT_DISCONNECT_WRONG_STATE, 1 } },
                                                         NULL, 0 ) );
    }

    // a second disconnect of the same index does nothing, loudly countable

    burst_count = 12345;
    rocketnet_server_protocol_disconnect_client( &test.server, 0, burst, &burst_count, &burst_bytes );
    rocketnet_check( burst_count == 0 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_SERVER_DISCONNECTED_CLIENT] == 1 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_server_keyless_config_has_no_keys()
{
    // The create that refuses a keyless config is functional: it starts a
    // transport. The gate reads this config. A default server config carries
    // no keys. The dev config does.

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config( &config );
    uint8_t zero[32];
    memset( zero, 0, sizeof( zero ) );
    rocketnet_check( memcmp( config.server_key, zero, ROCKETNET_SERVER_KEY_BYTES ) == 0 );
    rocketnet_server_transport_dev_config( &config );
    rocketnet_check( memcmp( config.server_key, zero, ROCKETNET_SERVER_KEY_BYTES ) != 0 );
    rocketnet_check( memcmp( config.server_key, rocketnet_dev_server_key, ROCKETNET_SERVER_KEY_BYTES ) == 0 );
}

// The capacity invariant that was violated, stated where it is checked. The
// XDP receive path drains up to RECEIVE_PACKETS_PER_CLIENT * MAX_CLIENTS
// packets in one update and processes every one of them -- opening the AEAD
// and CONSUMING the sequence. If the payload arrays were smaller than that,
// the excess decrypted payloads were written to a scratch buffer and
// discarded, with their sequences already spent, so a retransmit would be
// refused as a replay. Silent, uncounted, unrecoverable, and only on the
// production transport. One per-update receive bound sizes the process batch
// and the payload batch: a created server is checked at runtime by
// test_server_payload_batch_holds_the_receive_budget
// (tests/test_unit_server_payload_capacity.cpp). Each stored payload is a full
// received payload: the slot width is the sender's payload capacity, two
// compile-time constants, so the relation is checked at compile time.

static_assert( ROCKETNET_RECEIVE_PAYLOAD_BYTES == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES,
               "the receive payload slot width is the sender's payload capacity" );

void rocketnet_test_client_rtt_handshake()
{
    // the handshake's round trips under different imposed delays, on mocked
    // time: the cookie is in the clear and is never a sample (TRANSPORT.md
    // t11.1); the challenge and the first keep-alive are each sampled
    // first-send-to-first-answer, the estimate keeps the minimum, and
    // traffic after the handshake never moves it

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xC0FFEEULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    // cookie round trip: the request goes out at 100.0 and its answer is
    // delivered 50ms later. no sample: the cookie's salt is in the clear

    rocketnet_client_protocol_update( &client, ROCKETNET_TIME_SECONDS( 100 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes > 0 );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ),
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, ROCKETNET_TIME_MS( 100050 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

    // challenge round trip at 30ms, from the first request of sending
    // connection request at 100.2 (never from the attempt's first request at
    // 100.0): the first sample

    rocketnet_client_protocol_update( &client, ROCKETNET_TIME_MS( 100200 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes > 0 );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 100200 ),
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, ROCKETNET_TIME_MS( 100230 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == ROCKETNET_TIME_MS( 100230 ) - ROCKETNET_TIME_MS( 100200 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( fabs( client.rtt_estimate - 0.03 ) < 1e-9 );
#endif // #if ROCKETNET_FIXED_POINT

    // response round trip at 40ms: the first keep-alive answers it, the
    // connection confirms, and the minimum holds

    rocketnet_client_protocol_update( &client, ROCKETNET_TIME_MS( 100400 ), packet, &packet_bytes );
    rocketnet_check( packet_bytes > 0 );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 100400 ),
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, ROCKETNET_TIME_MS( 100440 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == ROCKETNET_TIME_MS( 100230 ) - ROCKETNET_TIME_MS( 100200 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( fabs( client.rtt_estimate - 0.03 ) < 1e-9 );
#endif // #if ROCKETNET_FIXED_POINT

    // a paced keep-alive long after the handshake is not an answer to
    // anything and never moves the estimate

    int keep_alive_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_SECONDS( 101 ), response );
    rocketnet_check( keep_alive_bytes > 0 );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, keep_alive_bytes, ROCKETNET_TIME_SECONDS( 105 ), payload, sizeof( payload ), &payload_bytes ) );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.rtt_estimate == ROCKETNET_TIME_MS( 100230 ) - ROCKETNET_TIME_MS( 100200 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( fabs( client.rtt_estimate - 0.03 ) < 1e-9 );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_payload_size_sweep()
{
    // every payload size from one byte to the maximum, both directions,
    // every byte verified from the packet alone -- the whole pipeline
    // proven against corruption and truncation at every length, including
    // the boundary

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );
    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x51EE9ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    uint8_t payload[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t delivered[ROCKETNET_RECEIVE_CEILING];
    int delivered_bytes = 0;
    int delivered_client_index = -1;

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 200 );

    for ( int size = 1; size <= ROCKETNET_MAX_PACKET_PAYLOAD_BYTES; size++ )
    {
        time += ROCKETNET_TIME_MS( 1 );

        // client to server: the wire carries the fixed overhead, the
        // minimum ack block (a clean link has no loss events), and the bytes

        rocketnet_test_generate_payload( payload, size );
        int packet_bytes = rocketnet_client_protocol_write_payload( &client, payload, size, time, packet );
        rocketnet_check( packet_bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + size );
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                   delivered, &delivered_bytes, &delivered_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
        rocketnet_check( delivered_bytes == size );
        rocketnet_check( rocketnet_test_verify_payload( delivered, delivered_bytes ) );

        // server to client

        rocketnet_test_generate_payload( payload, size );
        packet_bytes = rocketnet_server_protocol_write_payload( &test.server, 0, payload, size, time, packet );
        rocketnet_check( packet_bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + size );
        rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, packet_bytes, time, delivered, sizeof( delivered ), &delivered_bytes ) );
        rocketnet_check( delivered_bytes == size );
        rocketnet_check( rocketnet_test_verify_payload( delivered, delivered_bytes ) );
    }

    // one past the maximum refuses to build, both sides

    rocketnet_check( rocketnet_client_protocol_write_payload( &client, payload, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES + 1, time, packet ) == 0 );
    rocketnet_check( rocketnet_server_protocol_write_payload( &test.server, 0, payload, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES + 1, time, packet ) == 0 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_platform_mutex()
{
    rocketnet_platform_mutex_t mutex;
    bool result = rocketnet_platform_mutex_create( &mutex );
    rocketnet_check( result );

    // the mutex is not recursive, so while held try_acquire fails, even for
    // the holder; once released it succeeds

    rocketnet_platform_mutex_acquire( &mutex );
    rocketnet_check( !rocketnet_platform_mutex_try_acquire( &mutex ) );
    rocketnet_platform_mutex_release( &mutex );

    rocketnet_check( rocketnet_platform_mutex_try_acquire( &mutex ) );
    rocketnet_check( !rocketnet_platform_mutex_try_acquire( &mutex ) );
    rocketnet_platform_mutex_release( &mutex );

    {
        rocketnet_platform_mutex_guard( &mutex );
        rocketnet_check( !rocketnet_platform_mutex_try_acquire( &mutex ) );
    }

    rocketnet_check( rocketnet_platform_mutex_try_acquire( &mutex ) );
    rocketnet_platform_mutex_release( &mutex );

    rocketnet_platform_mutex_destroy( &mutex );
}

void rocketnet_test_value_tracker()
{
    // initial values without any samples added should be 0/0/0
    {
        rocketnet_value_tracker_t tracker;
        rocketnet_value_tracker_reset( &tracker );
#if ROCKETNET_FIXED_POINT
        rocketnet_fixed_t min_value, max_value, avg_value;
#else // #if ROCKETNET_FIXED_POINT
        float min_value, max_value, avg_value;
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 0 );
        rocketnet_check( avg_value == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 0.0f );
        rocketnet_check( avg_value == 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // add just one sample and min/max/avg should be set to that sample value
    {
        rocketnet_value_tracker_t tracker;
        rocketnet_value_tracker_reset( &tracker );
#if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_add_sample( &tracker, ROCKETNET_FIXED_ONE );
        rocketnet_fixed_t min_value, max_value, avg_value;
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_add_sample( &tracker, 1.0f );
        float min_value, max_value, avg_value;
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == ROCKETNET_FIXED_ONE );
        rocketnet_check( max_value == ROCKETNET_FIXED_ONE );
        rocketnet_check( avg_value == ROCKETNET_FIXED_ONE );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 1.0f );
        rocketnet_check( max_value == 1.0f );
        rocketnet_check( avg_value == 1.0f );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 0 );
        rocketnet_check( avg_value == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 0.0f );
        rocketnet_check( avg_value == 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // add a bunch of samples and we should see min/max/avg
    {
        rocketnet_value_tracker_t tracker;
        rocketnet_value_tracker_reset( &tracker );
        for ( int i = 0; i < 100; i++ )
        {
#if ROCKETNET_FIXED_POINT
            rocketnet_value_tracker_add_sample( &tracker, ( i % 10 ) * ROCKETNET_FIXED_ONE );
        }

        rocketnet_fixed_t min_value, max_value, avg_value;
#else // #if ROCKETNET_FIXED_POINT
            rocketnet_value_tracker_add_sample( &tracker, float( i % 10 ) );
        }

        float min_value, max_value, avg_value;
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 9 * ROCKETNET_FIXED_ONE );
        rocketnet_check( avg_value == 9 * ROCKETNET_FIXED_ONE / 2 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 9.0f );
        rocketnet_check( avg_value == 4.5f );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 0 );
        rocketnet_check( avg_value == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 0.0f );
        rocketnet_check( avg_value == 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // add more samples than history size and it should still work
    {
        rocketnet_value_tracker_t tracker;
        rocketnet_value_tracker_reset( &tracker );
        for ( int i = 0; i < ROCKETNET_VALUE_TRACKER_HISTORY * 2; i++ )
        {
#if ROCKETNET_FIXED_POINT
            rocketnet_value_tracker_add_sample( &tracker, ( i % 10 ) * ROCKETNET_FIXED_ONE );
        }

        rocketnet_fixed_t min_value, max_value, avg_value;
#else // #if ROCKETNET_FIXED_POINT
            rocketnet_value_tracker_add_sample( &tracker, float( i % 10 ) );
        }

        float min_value, max_value, avg_value;
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 9 * ROCKETNET_FIXED_ONE );
        rocketnet_check( avg_value > 9 * ROCKETNET_FIXED_ONE / 2 - ROCKETNET_FIXED_ONE / 10 && avg_value < 9 * ROCKETNET_FIXED_ONE / 2 + ROCKETNET_FIXED_ONE / 10 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 9.0f );
        rocketnet_check( fabsf( 4.5f - avg_value ) < 0.1f );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_value_tracker_calculate( &tracker, &min_value, &max_value, &avg_value );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0 );
        rocketnet_check( max_value == 0 );
        rocketnet_check( avg_value == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( min_value == 0.0f );
        rocketnet_check( max_value == 0.0f );
        rocketnet_check( avg_value == 0.0f );
#endif // #if ROCKETNET_FIXED_POINT
    }
}

void rocketnet_test_wire_server_packet_valid()
{
    // the same rule the server_xdp kernel program applies, from the shared
    // header -- held against the protocol's own truths here so the kernel
    // filter and the userspace refusal check sequence can never drift apart.

    // every server-inbound type passes at its exact wire size, the payload
    // across its whole range

    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_REQUEST_PACKET, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_RESPONSE_PACKET, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_RECEIVE_CEILING ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_DISCONNECT_PACKET, ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_DISCONNECT_PACKET, ROCKETNET_RECEIVE_CEILING ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_RECEIVE_CEILING ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_ACK_PACKET, ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES ) );
    rocketnet_check( ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_ACK_PACKET, ROCKETNET_RECEIVE_CEILING ) );

    // and refuses one byte off the fixed sizes in either direction, below
    // every session floor, and above the shared ceiling

    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_REQUEST_PACKET, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_REQUEST_PACKET, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES + 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_RESPONSE_PACKET, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_RESPONSE_PACKET, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES + 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_RECEIVE_CEILING + 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_DISCONNECT_PACKET, ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_DISCONNECT_PACKET, ROCKETNET_RECEIVE_CEILING + 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_RECEIVE_CEILING + 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_ACK_PACKET, ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES - 1 ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_ACK_PACKET, ROCKETNET_RECEIVE_CEILING + 1 ) );

    // the server-to-client types never pass, including at their own sizes

    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_DENIED_PACKET, ROCKETNET_CONNECTION_DENIED_WIRE_BYTES ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_CHALLENGE_PACKET, ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES ) );
    rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_CONNECTION_COOKIE_PACKET, ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES ) );

    // the first reserved type never passes, at any size

    for ( int bytes = 0; bytes <= ROCKETNET_RECEIVE_CEILING; bytes++ )
    {
        rocketnet_check( !ROCKETNET_WIRE_SERVER_PACKET_VALID( ROCKETNET_FIRST_RESERVED_PACKET_TYPE, bytes ) );
    }

    // exhaustive: over every type and every size to the ceiling, exactly the
    // two fixed sizes, the four session ranges and the connection probe's
    // range are accepted, nothing else

    int accepted = 0;
    for ( int type = 0; type < 256; type++ )
    {
        for ( int bytes = 0; bytes <= ROCKETNET_RECEIVE_CEILING; bytes++ )
        {
            if ( ROCKETNET_WIRE_SERVER_PACKET_VALID( type, bytes ) )
            {
                accepted++;
            }
        }
    }

    const int expected = 2 + ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES + 1 ) + ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES + 1 ) + ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES + 1 ) + ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES + 1 ) + ( ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES - ROCKETNET_CONNECTION_PROBE_MIN_WIRE_BYTES + 1 );
    rocketnet_check( accepted == expected );
}

void rocketnet_test_platform_inet6_round_trip()
{
    // pins the return convention of the platform pton6/ntop6 pair. the linux
    // ntop6 arm shipped with its NULL check inverted and nothing caught it,
    // because every caller ignored the return and the ipv6 path is lightly
    // exercised. success is true, on every platform, checked here.

    uint16_t address[8];
    rocketnet_check( rocketnet_platform_inet_pton6( "2001:db8:85a3::8a2e:370:7334", address ) );

    char address_string[64];
    rocketnet_check( rocketnet_platform_inet_ntop6( address, address_string, sizeof( address_string ) ) );

    uint16_t round_trip[8];
    rocketnet_check( rocketnet_platform_inet_pton6( address_string, round_trip ) );
    rocketnet_check( memcmp( address, round_trip, sizeof( address ) ) == 0 );
}

// a counting allocator: a create that reached allocation would move it. the
// library is uninitialized with no live allocations when it is installed, so
// the install is accepted.

static uint64_t rocketnet_test_allocator_calls = 0;

static void * rocketnet_test_allocator_malloc( void * context, size_t bytes )
{
    (void) context;
    rocketnet_test_allocator_calls++;
    return malloc( bytes );
}

static void rocketnet_test_allocator_free( void * context, void * p )
{
    (void) context;
    free( p );
}

void rocketnet_test_create_before_init_is_refused()
{
    // the worker's init is live; stop it so the creates see no library

    rocketnet_check( rocketnet_test_loopback_hub_release() );
    rocketnet_term();

    // a refused create must allocate nothing: install a counting allocator and
    // assert it is never called. both callbacks, uninitialized, nothing live.

    rocketnet_test_allocator_calls = 0;
    rocketnet_check( rocketnet_allocator_internal( rocketnet_test_allocator_malloc, rocketnet_test_allocator_free ) == ROCKETNET_STATUS_OK );

    const uint64_t before = rocketnet_api_misuse_count();

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    memset( connect_token, 0, sizeof( connect_token ) );

#if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create( NULL, connect_token, NULL, 0 ) == NULL );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create( NULL, connect_token, NULL, 0.0 ) == NULL );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:40000", NULL ) == NULL );

    rocketnet_check( rocketnet_api_misuse_count() == before + 2 );
    rocketnet_check( rocketnet_test_allocator_calls == 0 );

    // restore the default allocator, then the library, for the worker's term

    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
}

void rocketnet_test_allocator_refusal_is_returned()
{
    // after init, a second init with another allocator is refused and
    // counted as API misuse (init refuses its allocator); a second init with
    // the allocator already installed is refused and not counted

    const uint64_t before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_init( NULL, rocketnet_test_allocator_malloc, rocketnet_test_allocator_free ) == ROCKETNET_STATUS_ALREADY_INITIALIZED );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );
    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_ALREADY_INITIALIZED );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // terminated with no live allocations: a partial pair is refused and
    // counted, and both functions are taken

    rocketnet_check( rocketnet_test_loopback_hub_release() );
    rocketnet_term();
    rocketnet_check( rocketnet_init( NULL, NULL, rocketnet_test_allocator_free ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_init( NULL, rocketnet_test_allocator_malloc, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_api_misuse_count() == before + 3 );

    rocketnet_check( rocketnet_init( NULL, rocketnet_test_allocator_malloc, rocketnet_test_allocator_free ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_test_loopback_hub_release() );
    rocketnet_check( rocketnet_term() == ROCKETNET_STATUS_OK );

    // the system allocator, then the library, for the worker's term

    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
}

static int rocketnet_test_null_asserts = 0;

static void rocketnet_test_null_assert_hook( const char * condition, const char * function, const char * file, int line )
{
    (void) condition;
    (void) function;
    (void) file;
    (void) line;
    rocketnet_test_null_asserts++;
}

// Every exported entry point checks each pointer it would dereference once, at
// the boundary. A NULL is a counted no-op that returns the documented value and,
// in a debug build, fires rocketnet_assert. This suite installs a non-aborting
// hook for its duration, calls each entry point with the pointer NULL, and
// checks both the return and the misuse count's rise. A NULL handle is refused
// before any I/O, so no socket opens.

// The export audit: a mirror of every ROCKETNET_EXPORT entry point of
// rocketnet.h compiled into the non-development library, in header order.
// Every name is either exercised in rocketnet_test_public_api_null below (a
// NULL case) or exempt (no NULL-able pointer, or NULL is a valid value: the
// defaults), each exactly once. tools/check_exports.py derives the set of
// exported entry points from sdk/rocketnet.h and refuses any name missing
// here, any table name the header does not declare, and any duplicate.
static const char * rocketnet_test_exports[] = {
    "rocketnet_version",
    "rocketnet_init",
    "rocketnet_term",
    "rocketnet_status_name",
    "rocketnet_assert_function",
    "rocketnet_quiet",
    "rocketnet_log_level",
    "rocketnet_thread_priority",
    "rocketnet_log_level_name",
    "rocketnet_log_function",
    "rocketnet_time",
    "rocketnet_sleep",
    "rocketnet_loopback_hub_create",
    "rocketnet_loopback_hub_destroy",
    "rocketnet_generate_key",
    "rocketnet_derive_server_key",
    "rocketnet_connect_token_default_config_internal",
    "rocketnet_create_connect_token",
    "rocketnet_verify_connect_token",
    "rocketnet_max_unfragmented_message_bytes",
    "rocketnet_client_default_config_internal",
    "rocketnet_client_light_config_internal",
    "rocketnet_client_required_memory",
    "rocketnet_client_create",
    "rocketnet_client_connect",
    "rocketnet_client_destroy",
    "rocketnet_client_update",
    "rocketnet_client_send_packets",
    "rocketnet_client_disconnect",
    "rocketnet_client_disconnected",
    "rocketnet_client_state",
    "rocketnet_client_state_name",
    "rocketnet_client_index",
    "rocketnet_client_max_packet_bytes",
    "rocketnet_client_max_unreliable_message_bytes",
    "rocketnet_client_link_mtu",
    "rocketnet_client_transport_name",
    "rocketnet_client_start_message",
    "rocketnet_client_finish_message",
    "rocketnet_client_abort_message",
    "rocketnet_client_can_send_message",
    "rocketnet_client_receive_messages",
    "rocketnet_client_receipts",
    "rocketnet_client_set_send_kbps",
    "rocketnet_client_set_ack_of_ack",
    "rocketnet_client_set_short_messages",
    "rocketnet_client_ack_stats",
    "rocketnet_client_stats",
    "rocketnet_client_conditions",
    "rocketnet_server_default_config_internal",
    "rocketnet_server_light_config_internal",
    "rocketnet_server_required_memory",
    "rocketnet_server_create",
    "rocketnet_server_start",
    "rocketnet_server_stop",
    "rocketnet_server_stopped",
    "rocketnet_server_running",
    "rocketnet_server_destroy",
    "rocketnet_server_update",
    "rocketnet_server_update_receive",
    "rocketnet_server_update_client",
    "rocketnet_server_update_finish",
    "rocketnet_server_send_packets",
    "rocketnet_server_port",
    "rocketnet_server_ipv4_address",
    "rocketnet_server_ipv6_address",
    "rocketnet_server_transport_name",
    "rocketnet_server_max_clients",
    "rocketnet_server_num_connected_clients",
    "rocketnet_server_client_connected",
    "rocketnet_server_client_max_packet_bytes",
    "rocketnet_server_client_max_unreliable_message_bytes",
    "rocketnet_server_client_link_mtu",
    "rocketnet_server_client_id",
    "rocketnet_server_client_connection_id",
    "rocketnet_server_client_user_data",
    "rocketnet_server_client_address",
    "rocketnet_server_disconnect_client",
    "rocketnet_server_disconnect_all_clients",
    "rocketnet_server_disconnect_reason",
    "rocketnet_disconnect_reason_name",
    "rocketnet_server_start_message",
    "rocketnet_server_finish_message",
    "rocketnet_server_abort_message",
    "rocketnet_server_finish_client_message",
    "rocketnet_server_abort_client_message",
    "rocketnet_server_can_send_message",
    "rocketnet_server_receive_messages",
    "rocketnet_server_receipts",
    "rocketnet_server_set_send_kbps",
    "rocketnet_server_set_ack_of_ack",
    "rocketnet_server_set_short_messages",
    "rocketnet_server_set_takeover",
    "rocketnet_server_set_parallel_for",
    "rocketnet_server_client_ack_stats",
    "rocketnet_server_stats",
    "rocketnet_server_client_stats",
    "rocketnet_server_client_conditions",
    "rocketnet_server_set_datagram_hooks",
};

static const char * rocketnet_test_public_null_case_exports[] = {
    "rocketnet_loopback_hub_destroy",
    "rocketnet_generate_key",
    "rocketnet_derive_server_key",
    "rocketnet_connect_token_default_config_internal",
    "rocketnet_create_connect_token",
    "rocketnet_verify_connect_token",
    "rocketnet_client_default_config_internal",
    "rocketnet_client_light_config_internal",
    "rocketnet_client_connect",
    "rocketnet_client_destroy",
    "rocketnet_client_update",
    "rocketnet_client_send_packets",
    "rocketnet_client_disconnect",
    "rocketnet_client_disconnected",
    "rocketnet_client_state",
    "rocketnet_client_index",
    "rocketnet_client_max_packet_bytes",
    "rocketnet_client_max_unreliable_message_bytes",
    "rocketnet_client_link_mtu",
    "rocketnet_client_transport_name",
    "rocketnet_client_start_message",
    "rocketnet_client_finish_message",
    "rocketnet_client_abort_message",
    "rocketnet_client_can_send_message",
    "rocketnet_client_receive_messages",
    "rocketnet_client_receipts",
    "rocketnet_client_set_send_kbps",
    "rocketnet_client_set_ack_of_ack",
    "rocketnet_client_set_short_messages",
    "rocketnet_client_ack_stats",
    "rocketnet_client_stats",
    "rocketnet_client_conditions",
    "rocketnet_server_default_config_internal",
    "rocketnet_server_light_config_internal",
    "rocketnet_server_create",
    "rocketnet_server_start",
    "rocketnet_server_stop",
    "rocketnet_server_stopped",
    "rocketnet_server_running",
    "rocketnet_server_destroy",
    "rocketnet_server_update",
    "rocketnet_server_update_receive",
    "rocketnet_server_update_client",
    "rocketnet_server_update_finish",
    "rocketnet_server_send_packets",
    "rocketnet_server_port",
    "rocketnet_server_ipv4_address",
    "rocketnet_server_ipv6_address",
    "rocketnet_server_transport_name",
    "rocketnet_server_max_clients",
    "rocketnet_server_num_connected_clients",
    "rocketnet_server_client_connected",
    "rocketnet_server_client_max_packet_bytes",
    "rocketnet_server_client_max_unreliable_message_bytes",
    "rocketnet_server_client_link_mtu",
    "rocketnet_server_client_id",
    "rocketnet_server_client_connection_id",
    "rocketnet_server_client_user_data",
    "rocketnet_server_client_address",
    "rocketnet_server_disconnect_client",
    "rocketnet_server_disconnect_all_clients",
    "rocketnet_server_disconnect_reason",
    "rocketnet_server_start_message",
    "rocketnet_server_finish_message",
    "rocketnet_server_abort_message",
    "rocketnet_server_finish_client_message",
    "rocketnet_server_abort_client_message",
    "rocketnet_server_can_send_message",
    "rocketnet_server_receive_messages",
    "rocketnet_server_receipts",
    "rocketnet_server_set_send_kbps",
    "rocketnet_server_set_ack_of_ack",
    "rocketnet_server_set_short_messages",
    "rocketnet_server_set_takeover",
    "rocketnet_server_set_parallel_for",
    "rocketnet_server_client_ack_stats",
    "rocketnet_server_stats",
    "rocketnet_server_client_stats",
    "rocketnet_server_client_conditions",
    "rocketnet_server_set_datagram_hooks",
};

static const char * rocketnet_test_public_null_exempt_exports[] = {
    "rocketnet_version",
    "rocketnet_init",
    "rocketnet_term",
    "rocketnet_status_name",
    "rocketnet_assert_function",
    "rocketnet_quiet",
    "rocketnet_log_level",
    "rocketnet_thread_priority",
    "rocketnet_log_level_name",
    "rocketnet_log_function",
    "rocketnet_time",
    "rocketnet_sleep",
    "rocketnet_loopback_hub_create",
    "rocketnet_max_unfragmented_message_bytes",
    "rocketnet_client_required_memory",
    "rocketnet_client_create",
    "rocketnet_client_state_name",
    "rocketnet_server_required_memory",
    "rocketnet_disconnect_reason_name",
};

// The layer audit: every entry point of the SDK's layers (rocketnet_layers.h,
// and the public calls they share), each exercised with NULL or exempt.
// The public audit, rocketnet_test_exports below, mirrors rocketnet.h, and
// tools/check_exports.py holds that table to the header (a missing name, an
// undeclared name or a duplicate is refused). This layer table is kept by
// hand, in header order: no tool compares it with rocketnet_layers.h. Every
// name in it is either in the NULL-case list (and called with NULL in
// rocketnet_test_public_api_null_is_a_counted_no_op) or exempt (no NULL-able
// pointer, or NULL is a valid value), each exactly once.
static const char * rocketnet_test_layer_exports[] = {
    "rocketnet_init",
    "rocketnet_init_internal",
    "rocketnet_term",
    "rocketnet_term_internal",
    "rocketnet_assert_function",
    "rocketnet_quiet",
    "rocketnet_log_level",
    "rocketnet_log_level_current",
    "rocketnet_log_level_name",
    "rocketnet_log_function",
    "rocketnet_printf",
    "rocketnet_info",
    "rocketnet_warn",
    "rocketnet_error",
    "rocketnet_debug",
    "rocketnet_spam",
    "rocketnet_allocator_internal",
    "rocketnet_api_misuse_count",
    "rocketnet_get_thread_priority",
    "rocketnet_get_thread_priority_refusals",
    "rocketnet_malloc",
    "rocketnet_free",
    "rocketnet_random_uint64",
    "rocketnet_random_bytes",
    "rocketnet_time",
    "rocketnet_sleep",
    "rocketnet_copy_string",
    "rocketnet_client_transport_state_name",
    "rocketnet_client_transport_default_config",
    "rocketnet_client_transport_required_memory",
    "rocketnet_client_transport_default_config_sized",
    "rocketnet_client_transport_create",
    "rocketnet_client_transport_create_internal",
    "rocketnet_client_transport_create_sized",
    "rocketnet_client_transport_stop",
    "rocketnet_client_transport_stopped",
    "rocketnet_client_transport_destroy",
    "rocketnet_client_transport_update",
    "rocketnet_client_transport_send_packet",
    "rocketnet_client_transport_receive_packet",
    "rocketnet_client_transport_max_payload_bytes",
    "rocketnet_client_transport_packet_bytes",
    "rocketnet_client_transport_num_payloads",
    "rocketnet_client_transport_payload",
    "rocketnet_client_transport_payloads",
    "rocketnet_client_transport_start_packet",
    "rocketnet_client_transport_packet_payload",
    "rocketnet_client_transport_finish_packet",
    "rocketnet_client_transport_abort_packet",
    "rocketnet_client_transport_send_packets",
    "rocketnet_client_transport_state",
    "rocketnet_client_transport_io_name",
    "rocketnet_client_transport_client_index",
    "rocketnet_client_transport_disconnect",
    "rocketnet_client_transport_counters",
    "rocketnet_client_transport_stats",
    "rocketnet_client_transport_set_ack_of_ack",
    "rocketnet_client_transport_ack_stats",
    "rocketnet_client_transport_acked_packets",
    "rocketnet_server_transport_default_config",
    "rocketnet_server_transport_default_config_sized",
    "rocketnet_server_transport_dev_config",
    "rocketnet_server_transport_required_memory",
    "rocketnet_server_transport_host_memory_estimate",
    "rocketnet_server_transport_create",
    "rocketnet_server_transport_create_internal",
    "rocketnet_server_transport_create_sized",
    "rocketnet_server_transport_destroy",
    "rocketnet_server_transport_stop",
    "rocketnet_server_transport_stopped",
    "rocketnet_server_transport_state",
    "rocketnet_server_transport_port",
    "rocketnet_server_transport_io_name",
    "rocketnet_forbid_xdp_commit",
    "rocketnet_server_transport_update",
    "rocketnet_server_transport_num_payloads",
    "rocketnet_server_transport_payload",
    "rocketnet_server_transport_payloads",
    "rocketnet_server_transport_payload_connection_ids",
    "rocketnet_server_transport_start_packet",
    "rocketnet_server_transport_packet_payload",
    "rocketnet_server_transport_finish_packet",
    "rocketnet_server_transport_abort_packet",
    "rocketnet_server_transport_send_packets",
    "rocketnet_server_transport_send_packet",
    "rocketnet_server_transport_disconnect_client",
    "rocketnet_server_transport_num_connected_clients",
    "rocketnet_server_transport_is_client_connected",
    "rocketnet_server_transport_client_id",
    "rocketnet_server_transport_client_user_data",
    "rocketnet_server_transport_client_address",
    "rocketnet_server_transport_client_connection_id",
    "rocketnet_server_transport_connections_assigned",
    "rocketnet_server_transport_client_end_reason",
    "rocketnet_server_transport_counters",
    "rocketnet_server_transport_max_payload_bytes",
    "rocketnet_server_transport_client_max_payload_bytes",
    "rocketnet_server_transport_client_packet_bytes",
    "rocketnet_server_transport_stats",
    "rocketnet_server_transport_client_stats",
    "rocketnet_server_transport_set_ack_of_ack",
    "rocketnet_server_transport_set_takeover",
    "rocketnet_server_transport_set_parallel_for",
    "rocketnet_server_transport_client_ack_stats",
    "rocketnet_server_transport_acked_packets",
    "rocketnet_server_transport_acked_connection_ids",
    "rocketnet_message_default_config",
    "rocketnet_message_default_config_sized",
    "rocketnet_message_validate_config",
    "rocketnet_message_validate_config_internal",
    "rocketnet_message_connection_bytes",
    "rocketnet_message_connection_sizing",
    "rocketnet_message_print_connection_sizing",
    "rocketnet_status_name",
    "rocketnet_num_counters",
    "rocketnet_counter_value",
    "rocketnet_counter_name",
    "rocketnet_counter_class",
    "rocketnet_counter_class_name",
    "rocketnet_counters_conserved",
    "rocketnet_message_client_required_memory",
    "rocketnet_message_client_create",
    "rocketnet_message_client_create_sized",
    "rocketnet_message_client_destroy",
    "rocketnet_message_client_transport",
    "rocketnet_message_client_state",
    "rocketnet_message_client_max_packet_bytes",
    "rocketnet_message_client_max_unreliable_message_bytes",
    "rocketnet_message_client_link_mtu",
    "rocketnet_message_client_update",
    "rocketnet_message_client_send_packets",
    "rocketnet_message_client_start",
    "rocketnet_message_client_finish",
    "rocketnet_message_client_abort",
    "rocketnet_message_client_send",
    "rocketnet_message_client_receive",
    "rocketnet_message_client_receive_messages",
    "rocketnet_message_client_receipts",
    "rocketnet_message_client_release",
    "rocketnet_message_client_set_send_kbps",
    "rocketnet_message_client_disconnect_reason",
    "rocketnet_message_client_counters",
    "rocketnet_message_server_required_memory",
    "rocketnet_message_server_create",
    "rocketnet_message_server_create_sized",
    "rocketnet_message_server_destroy",
    "rocketnet_message_server_transport",
    "rocketnet_message_server_update",
    "rocketnet_message_server_send_packets",
    "rocketnet_message_server_start",
    "rocketnet_message_server_finish",
    "rocketnet_message_server_abort",
    "rocketnet_message_server_send",
    "rocketnet_message_server_receive",
    "rocketnet_message_server_receive_messages",
    "rocketnet_message_server_receipts",
    "rocketnet_message_server_release",
    "rocketnet_message_server_set_send_kbps",
    "rocketnet_message_server_disconnect_reason",
    "rocketnet_message_server_client_connected",
    "rocketnet_message_server_client_max_packet_bytes",
    "rocketnet_message_server_client_max_unreliable_message_bytes",
    "rocketnet_message_server_client_link_mtu",
    "rocketnet_message_server_counters",
};

// the entry points this suite gives a NULL case (a misuse that increments the
// count), and the ones that are exempt (no NULL-able pointer, or NULL valid).

static const char * rocketnet_test_layer_null_case_exports[] = {
    "rocketnet_printf",
    "rocketnet_info",
    "rocketnet_warn",
    "rocketnet_error",
    "rocketnet_debug",
    "rocketnet_spam",
    "rocketnet_allocator_internal",
    "rocketnet_random_bytes",
    "rocketnet_copy_string",
    "rocketnet_client_transport_default_config",
    "rocketnet_client_transport_default_config_sized",
    "rocketnet_client_transport_create",
    "rocketnet_client_transport_create_internal",
    "rocketnet_client_transport_create_sized",
    "rocketnet_client_transport_stop",
    "rocketnet_client_transport_stopped",
    "rocketnet_client_transport_destroy",
    "rocketnet_client_transport_update",
    "rocketnet_client_transport_send_packet",
    "rocketnet_client_transport_receive_packet",
    "rocketnet_client_transport_max_payload_bytes",
    "rocketnet_client_transport_packet_bytes",
    "rocketnet_client_transport_num_payloads",
    "rocketnet_client_transport_payload",
    "rocketnet_client_transport_payloads",
    "rocketnet_client_transport_start_packet",
    "rocketnet_client_transport_packet_payload",
    "rocketnet_client_transport_finish_packet",
    "rocketnet_client_transport_abort_packet",
    "rocketnet_client_transport_send_packets",
    "rocketnet_client_transport_state",
    "rocketnet_client_transport_io_name",
    "rocketnet_client_transport_client_index",
    "rocketnet_client_transport_disconnect",
    "rocketnet_client_transport_counters",
    "rocketnet_client_transport_stats",
    "rocketnet_client_transport_set_ack_of_ack",
    "rocketnet_client_transport_ack_stats",
    "rocketnet_client_transport_acked_packets",
    "rocketnet_server_transport_default_config",
    "rocketnet_server_transport_default_config_sized",
    "rocketnet_server_transport_dev_config",
    "rocketnet_server_transport_host_memory_estimate",
    "rocketnet_server_transport_create",
    "rocketnet_server_transport_create_internal",
    "rocketnet_server_transport_create_sized",
    "rocketnet_server_transport_destroy",
    "rocketnet_server_transport_stop",
    "rocketnet_server_transport_stopped",
    "rocketnet_server_transport_state",
    "rocketnet_server_transport_port",
    "rocketnet_server_transport_io_name",
    "rocketnet_server_transport_update",
    "rocketnet_server_transport_num_payloads",
    "rocketnet_server_transport_payload",
    "rocketnet_server_transport_payloads",
    "rocketnet_server_transport_payload_connection_ids",
    "rocketnet_server_transport_start_packet",
    "rocketnet_server_transport_packet_payload",
    "rocketnet_server_transport_finish_packet",
    "rocketnet_server_transport_abort_packet",
    "rocketnet_server_transport_send_packets",
    "rocketnet_server_transport_send_packet",
    "rocketnet_server_transport_disconnect_client",
    "rocketnet_server_transport_num_connected_clients",
    "rocketnet_server_transport_is_client_connected",
    "rocketnet_server_transport_client_id",
    "rocketnet_server_transport_client_user_data",
    "rocketnet_server_transport_client_address",
    "rocketnet_server_transport_client_connection_id",
    "rocketnet_server_transport_connections_assigned",
    "rocketnet_server_transport_client_end_reason",
    "rocketnet_server_transport_counters",
    "rocketnet_server_transport_max_payload_bytes",
    "rocketnet_server_transport_client_max_payload_bytes",
    "rocketnet_server_transport_client_packet_bytes",
    "rocketnet_server_transport_stats",
    "rocketnet_server_transport_client_stats",
    "rocketnet_server_transport_set_ack_of_ack",
    "rocketnet_server_transport_set_takeover",
    "rocketnet_server_transport_set_parallel_for",
    "rocketnet_server_transport_client_ack_stats",
    "rocketnet_server_transport_acked_packets",
    "rocketnet_server_transport_acked_connection_ids",
    "rocketnet_message_default_config",
    "rocketnet_message_default_config_sized",
    "rocketnet_counter_value",
    "rocketnet_counters_conserved",
    "rocketnet_message_client_create",
    "rocketnet_message_client_create_sized",
    "rocketnet_message_client_destroy",
    "rocketnet_message_client_transport",
    "rocketnet_message_client_state",
    "rocketnet_message_client_max_packet_bytes",
    "rocketnet_message_client_max_unreliable_message_bytes",
    "rocketnet_message_client_link_mtu",
    "rocketnet_message_client_update",
    "rocketnet_message_client_send_packets",
    "rocketnet_message_client_start",
    "rocketnet_message_client_finish",
    "rocketnet_message_client_abort",
    "rocketnet_message_client_send",
    "rocketnet_message_client_receive",
    "rocketnet_message_client_receive_messages",
    "rocketnet_message_client_receipts",
    "rocketnet_message_client_release",
    "rocketnet_message_client_set_send_kbps",
    "rocketnet_message_client_disconnect_reason",
    "rocketnet_message_client_counters",
    "rocketnet_message_server_create",
    "rocketnet_message_server_create_sized",
    "rocketnet_message_server_destroy",
    "rocketnet_message_server_transport",
    "rocketnet_message_server_update",
    "rocketnet_message_server_send_packets",
    "rocketnet_message_server_start",
    "rocketnet_message_server_finish",
    "rocketnet_message_server_abort",
    "rocketnet_message_server_send",
    "rocketnet_message_server_receive",
    "rocketnet_message_server_receive_messages",
    "rocketnet_message_server_receipts",
    "rocketnet_message_server_release",
    "rocketnet_message_server_set_send_kbps",
    "rocketnet_message_server_disconnect_reason",
    "rocketnet_message_server_client_connected",
    "rocketnet_message_server_client_max_packet_bytes",
    "rocketnet_message_server_client_max_unreliable_message_bytes",
    "rocketnet_message_server_client_link_mtu",
    "rocketnet_message_server_counters",
};

static const char * rocketnet_test_layer_null_exempt_exports[] = {
    "rocketnet_init",
    "rocketnet_init_internal",
    "rocketnet_term",
    "rocketnet_term_internal",
    "rocketnet_assert_function",
    "rocketnet_quiet",
    "rocketnet_log_level",
    "rocketnet_log_level_current",
    "rocketnet_log_level_name",
    "rocketnet_log_function",
    "rocketnet_api_misuse_count",
    "rocketnet_get_thread_priority",
    "rocketnet_get_thread_priority_refusals",
    "rocketnet_malloc",
    "rocketnet_free",
    "rocketnet_random_uint64",
    "rocketnet_time",
    "rocketnet_sleep",
    "rocketnet_client_transport_state_name",
    "rocketnet_client_transport_required_memory",
    "rocketnet_server_transport_required_memory",
    "rocketnet_forbid_xdp_commit",
    "rocketnet_message_validate_config",
    "rocketnet_message_validate_config_internal",
    "rocketnet_message_connection_bytes",
    "rocketnet_message_connection_sizing",
    "rocketnet_message_print_connection_sizing",
    "rocketnet_status_name",
    "rocketnet_num_counters",
    "rocketnet_counter_name",
    "rocketnet_counter_class",
    "rocketnet_counter_class_name",
    "rocketnet_message_client_required_memory",
    "rocketnet_message_server_required_memory",
};

static bool rocketnet_test_name_in( const char * name, const char * const * list, int count )
{
    for ( int i = 0; i < count; i++ )
    {
        if ( strcmp( name, list[i] ) == 0 )
        {
            return true;
        }
    }
    return false;
}

#define RN_TEST_ONE_MISUSE( call ) do { const uint64_t misuse_before = rocketnet_api_misuse_count(); call; rocketnet_check( rocketnet_api_misuse_count() == misuse_before + 1 ); } while ( 0 )

// destroy on NULL is silent, as free(NULL) is: no misuse counted, no assert fired
#define RN_TEST_SILENT_NULL( call ) do { const uint64_t misuse_before = rocketnet_api_misuse_count(); const int asserts_before = rocketnet_test_null_asserts; call; rocketnet_check( rocketnet_api_misuse_count() == misuse_before ); rocketnet_check( rocketnet_test_null_asserts == asserts_before ); } while ( 0 )

void rocketnet_test_public_api_null()
{
    void ( *saved_assert )( const char * condition, const char * function, const char * file, int line ) = rn_assert_function;
    rocketnet_assert_function( rocketnet_test_null_assert_hook );

    struct rocketnet_receipt_t receipts[2];
    struct rocketnet_client_config_t client_config;
    struct rocketnet_server_config_t server_config;
    const char * production_address[] = { "127.0.0.1:40000" };
    char token_string[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES] = { 0 };
    char address_string[ROCKETNET_MAX_ADDRESS_STRING_BYTES] = { 0 };

    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_init( NULL, NULL, rocketnet_default_free_function ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_allocator_internal( NULL, NULL ) );
    {
        const uint8_t server_id[4] = { 's', 'r', 'v', '1' };
        uint8_t key[ROCKETNET_SERVER_KEY_BYTES];
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_generate_key( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_derive_server_key( NULL, server_id, (int) sizeof( server_id ), key ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_derive_server_key( rocketnet_test_server_key, NULL, (int) sizeof( server_id ), key ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_derive_server_key( rocketnet_test_server_key, server_id, (int) sizeof( server_id ), NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    }
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_write_production_connect_token( rocketnet_test_server_key, 1, production_address, 1,
                                                                                   1, 0, 1, 10, NULL, NULL,
                                                                                   ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_connect_token_default_config_internal( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_connect_token_default_config( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    {
        struct rocketnet_connect_token_config_t token_config;
        rocketnet_check( rocketnet_connect_token_default_config( &token_config ) == ROCKETNET_STATUS_OK );
        rocketnet_verified_connect_token_t verified;
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_verify_connect_token( NULL, rocketnet_test_server_key, &verified ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_verify_connect_token( token_string, NULL, &verified ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_verify_connect_token( token_string, rocketnet_test_server_key, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_create_connect_token( NULL, token_string ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_create_connect_token( &token_config, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    }

    // the inline default_config and the exported fill it calls: a NULL config
    // is one counted misuse either way

    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_default_config_internal( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_default_config( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_light_config_internal( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
#if ROCKETNET_DEV
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_create_dev_connect_token( "127.0.0.1:40000", NULL, 30, 10, 1, ROCKETNET_DEV_PROTOCOL_ID, 0, NULL, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
#endif // #if ROCKETNET_DEV
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_connect( NULL, token_string ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_SILENT_NULL( rocketnet_check( rocketnet_loopback_hub_destroy( NULL ) == ROCKETNET_STATUS_OK ) );
    RN_TEST_SILENT_NULL( rocketnet_client_destroy( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_client_update( NULL, ROCKETNET_TIME_SECONDS( 1000 ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_client_send_packets( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_client_disconnect( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_state( NULL ) == ROCKETNET_CLIENT_STATE_DISCONNECTED ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_index( NULL ) == -1 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_max_packet_bytes( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_max_unreliable_message_bytes( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_link_mtu( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_transport_name( NULL ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_start_message( NULL, 0, ROCKETNET_RELIABILITY_RELIABLE, 4 ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_finish_message( NULL, 4 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_client_abort_message( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_client_can_send_message( NULL, 0, ROCKETNET_RELIABILITY_RELIABLE, 4 ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_receive_messages( NULL ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_receipts( NULL, receipts, 2 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_client_set_send_kbps( NULL, 1000 ) != ROCKETNET_STATUS_OK ) );

    RN_TEST_ONE_MISUSE( rocketnet_client_set_ack_of_ack( NULL, true ) );
    RN_TEST_ONE_MISUSE( rocketnet_client_set_short_messages( NULL, true ) );
    {
        struct rocketnet_ack_stats_t stats;
        RN_TEST_ONE_MISUSE( rocketnet_client_ack_stats( NULL, NULL ) );
        memset( &stats, 0xA5, sizeof( stats ) );
        RN_TEST_ONE_MISUSE( rocketnet_client_ack_stats( NULL, &stats ) );
        rocketnet_check( stats.messages_resent == 0 && stats.standalone_acks_sent == 0 && stats.ack_block_bytes_sent == 0 );
    }

    // stats: a NULL stats pointer is one counted misuse and writes nothing; a
    // NULL client is one counted misuse that zeroes the struct except the two
    // process-wide fields, read after the misuse is counted
    {
        struct rocketnet_client_stats_t client_stats;
        RN_TEST_ONE_MISUSE( rocketnet_client_stats( NULL, NULL ) );
        memset( &client_stats, 0xA5, sizeof( client_stats ) );
        RN_TEST_ONE_MISUSE( rocketnet_client_stats( NULL, &client_stats ) );
        rocketnet_check( client_stats.api_misuses == rocketnet_api_misuse_count() );
        rocketnet_check( client_stats.thread_priority_refusals == rocketnet_get_thread_priority_refusals() );
        rocketnet_check( client_stats.packets_sent == 0 && client_stats.packets_received == 0 && client_stats.bytes_sent == 0 && client_stats.bytes_received == 0 );
        rocketnet_check( client_stats.payloads_received == 0 && client_stats.messages_resent == 0 && client_stats.messages_duplicated == 0 );
        rocketnet_check( client_stats.receipts_acked == 0 && client_stats.receipts_lost == 0 && client_stats.messages_dropped_over_budget == 0 );
        rocketnet_check( client_stats.messages_dropped_not_connected == 0 );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( client_stats.rtt == 0 && client_stats.jitter == 0 && client_stats.packet_loss_percent_q16 == 0 );
        rocketnet_check( client_stats.packets_sent_per_second_q16 == 0 && client_stats.packets_received_per_second_q16 == 0 );
        rocketnet_check( client_stats.bandwidth_sent_kbps_q16 == 0 && client_stats.bandwidth_received_kbps_q16 == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( client_stats.rtt_ms == 0.0 && client_stats.jitter_ms == 0.0 && client_stats.packet_loss_percent == 0.0 );
        rocketnet_check( client_stats.packets_sent_per_second == 0.0 && client_stats.packets_received_per_second == 0.0 );
        rocketnet_check( client_stats.bandwidth_sent_kbps == 0.0 && client_stats.bandwidth_received_kbps == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    }

    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_default_config_internal( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_default_config( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_light_config_internal( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_create( NULL, NULL, NULL, NULL, NULL ) == NULL ) );
    RN_TEST_SILENT_NULL( rocketnet_server_destroy( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_start( NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_stop( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_running( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_update( NULL, ROCKETNET_TIME_SECONDS( 1000 ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_update_receive( NULL, ROCKETNET_TIME_SECONDS( 1000 ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_update_client( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_update_finish( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_send_packets( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_port( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_ipv4_address( NULL, address_string, sizeof( address_string ) ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_ipv6_address( NULL, address_string, sizeof( address_string ) ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_transport_name( NULL ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_max_clients( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_num_connected_clients( NULL ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_connected( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_max_packet_bytes( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_max_unreliable_message_bytes( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_link_mtu( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_id( NULL, 0 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_client_connection_id( NULL, 0 ) == 0 ) );
    {
        uint8_t user_data[ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES];
        memset( user_data, 0xA5, sizeof( user_data ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_user_data( NULL, 0, user_data ) ) );
        rocketnet_check( user_data[0] == 0 && user_data[ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES - 1] == 0 );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_user_data( NULL, 0, NULL ) ) );
    }
    {
        char client_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
        memset( client_address, 'x', sizeof( client_address ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_address( NULL, 0, client_address, sizeof( client_address ) ) ) );
        rocketnet_check( client_address[0] == '\0' );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_address( NULL, 0, NULL, sizeof( client_address ) ) ) );
    }
    RN_TEST_ONE_MISUSE( rocketnet_server_disconnect_client( NULL, 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_disconnect_all_clients( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_disconnect_reason( NULL, 0 ) == ROCKETNET_DISCONNECT_REASON_NONE ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_start_message( NULL, 0, 0, ROCKETNET_RELIABILITY_RELIABLE, 4 ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_finish_message( NULL, 4 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_abort_message( NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_finish_client_message( NULL, 0, 4 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_abort_client_message( NULL, 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_can_send_message( NULL, 0, 0, ROCKETNET_RELIABILITY_RELIABLE, 4 ) ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_receive_messages( NULL ) == NULL ) );
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_receipts( NULL, 0, receipts, 2 ) == 0 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_set_ack_of_ack( NULL, true ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_set_short_messages( NULL, true ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_set_takeover( NULL, 500 ) );
    RN_TEST_ONE_MISUSE( rocketnet_server_set_parallel_for( NULL, NULL, NULL ) );
    {
        struct rocketnet_ack_stats_t stats;
        RN_TEST_ONE_MISUSE( rocketnet_server_client_ack_stats( NULL, 0, NULL ) );
        memset( &stats, 0xA5, sizeof( stats ) );
        RN_TEST_ONE_MISUSE( rocketnet_server_client_ack_stats( NULL, 0, &stats ) );
        rocketnet_check( stats.messages_resent == 0 && stats.standalone_acks_sent == 0 && stats.ack_block_bytes_sent == 0 );
    }
    RN_TEST_ONE_MISUSE( rocketnet_check( rocketnet_server_set_send_kbps( NULL, 0, 1000 ) != ROCKETNET_STATUS_OK ) );

    {
        struct rocketnet_server_stats_t server_stats;
        RN_TEST_ONE_MISUSE( rocketnet_server_stats( NULL, NULL ) );
        memset( &server_stats, 0xA5, sizeof( server_stats ) );
        RN_TEST_ONE_MISUSE( rocketnet_server_stats( NULL, &server_stats ) );
        rocketnet_check( server_stats.api_misuses == rocketnet_api_misuse_count() );
        rocketnet_check( server_stats.thread_priority_refusals == rocketnet_get_thread_priority_refusals() );
        rocketnet_check( server_stats.packets_sent == 0 && server_stats.packets_received == 0 && server_stats.bytes_sent == 0 && server_stats.bytes_received == 0 );
        rocketnet_check( server_stats.connections_accepted == 0 && server_stats.connections_denied_full == 0 && server_stats.handshakes_dropped_over_budget == 0 );
        rocketnet_check( server_stats.payloads_received == 0 && server_stats.messages_resent == 0 && server_stats.messages_duplicated == 0 );
        rocketnet_check( server_stats.receipts_acked == 0 && server_stats.receipts_lost == 0 && server_stats.messages_dropped_over_budget == 0 && server_stats.messages_dropped_not_connected == 0 );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( server_stats.packets_sent_per_second_q16 == 0 && server_stats.packets_received_per_second_q16 == 0 );
        rocketnet_check( server_stats.bandwidth_sent_kbps_q16 == 0 && server_stats.bandwidth_received_kbps_q16 == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( server_stats.packets_sent_per_second == 0.0 && server_stats.packets_received_per_second == 0.0 );
        rocketnet_check( server_stats.bandwidth_sent_kbps == 0.0 && server_stats.bandwidth_received_kbps == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT

        // the per-client struct has no process-wide fields: a NULL server zeroes all of it

        struct rocketnet_server_client_stats_t slot_stats;
        RN_TEST_ONE_MISUSE( rocketnet_server_client_stats( NULL, 0, NULL ) );
        memset( &slot_stats, 0xA5, sizeof( slot_stats ) );
        RN_TEST_ONE_MISUSE( rocketnet_server_client_stats( NULL, 0, &slot_stats ) );
        rocketnet_check( slot_stats.packets_sent == 0 && slot_stats.packets_received == 0 && slot_stats.bytes_sent == 0 && slot_stats.bytes_received == 0 );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( slot_stats.rtt == 0 && slot_stats.jitter == 0 && slot_stats.packet_loss_percent_q16 == 0 );
        rocketnet_check( slot_stats.bandwidth_sent_kbps_q16 == 0 && slot_stats.bandwidth_received_kbps_q16 == 0 && slot_stats.bandwidth_acked_kbps_q16 == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( slot_stats.rtt_ms == 0.0 && slot_stats.jitter_ms == 0.0 && slot_stats.packet_loss_percent == 0.0 );
        rocketnet_check( slot_stats.bandwidth_sent_kbps == 0.0 && slot_stats.bandwidth_received_kbps == 0.0 && slot_stats.bandwidth_acked_kbps == 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    }

    {
        // conditions: a NULL struct or a NULL owner is one misuse, returns false and zeroes what it was given

        // every field starts nonzero, set field by field
        const struct rocketnet_conditions_t garbage = { ROCKETNET_TIME_SECONDS( 7 ), ROCKETNET_TIME_SECONDS( 7 ), 7, 7, 7, 7 };
        struct rocketnet_conditions_t conditions = garbage;
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_client_conditions( NULL, NULL, (int) sizeof( conditions ) ) ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_client_conditions( NULL, &conditions, (int) sizeof( conditions ) ) ) );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( conditions.since_heard == 0 && conditions.since_progress == 0 && conditions.reliable_in_flight == 0 && conditions.send_refused == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( conditions.seconds_since_heard == 0.0 && conditions.seconds_since_progress == 0.0 && conditions.reliable_in_flight == 0 && conditions.send_refused == 0 );
#endif // #if ROCKETNET_FIXED_POINT
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_conditions( NULL, 0, NULL, (int) sizeof( conditions ) ) ) );
        conditions = garbage;
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_client_conditions( NULL, 0, &conditions, (int) sizeof( conditions ) ) ) );
        RN_TEST_ONE_MISUSE( rocketnet_check( !rocketnet_server_set_datagram_hooks( NULL, NULL, 0 ) ) );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( conditions.since_heard == 0 && conditions.since_progress == 0 && conditions.reliable_in_flight == 0 && conditions.send_refused == 0 );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( conditions.seconds_since_heard == 0.0 && conditions.seconds_since_progress == 0.0 && conditions.reliable_in_flight == 0 && conditions.send_refused == 0 );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // the exempt: NULL is the defaults, or there is no pointer

    const uint64_t before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_version() == ROCKETNET_VERSION );
    rocketnet_check( rocketnet_client_required_memory( NULL ) > 0 );
    rocketnet_check( rocketnet_server_required_memory( NULL ) > 0 );
    rocketnet_check( rocketnet_client_state_name( ROCKETNET_CLIENT_STATE_CONNECTED ) != NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before );

    // a config_bytes below the first field is refused before anything else

    rocketnet_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_default_config( &server_config ) == ROCKETNET_STATUS_OK );
    client_config.config_bytes = sizeof( size_t ) - 1;
    server_config.config_bytes = sizeof( size_t ) - 1;
    rocketnet_check( rocketnet_client_default_config_internal( &client_config ) == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    rocketnet_check( rocketnet_server_default_config_internal( &server_config ) == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    enum rocketnet_status_t create_status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_client_create( NULL, &client_config, &create_status ) == NULL && create_status == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    create_status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &create_status ) == NULL && create_status == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    rocketnet_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_default_config( &server_config ) == ROCKETNET_STATUS_OK );

    // the audit itself: every export is a case or exempt, exactly once

    const int num_exports = (int) ( sizeof( rocketnet_test_exports ) / sizeof( rocketnet_test_exports[0] ) );
    const int num_cases = (int) ( sizeof( rocketnet_test_public_null_case_exports ) / sizeof( rocketnet_test_public_null_case_exports[0] ) );
    const int num_exempt = (int) ( sizeof( rocketnet_test_public_null_exempt_exports ) / sizeof( rocketnet_test_public_null_exempt_exports[0] ) );
    for ( int i = 0; i < num_exports; i++ )
    {
        const bool in_case = rocketnet_test_name_in( rocketnet_test_exports[i], rocketnet_test_public_null_case_exports, num_cases );
        const bool in_exempt = rocketnet_test_name_in( rocketnet_test_exports[i], rocketnet_test_public_null_exempt_exports, num_exempt );
        rocketnet_check( in_case != in_exempt );
    }

    rocketnet_check( num_cases + num_exempt == num_exports );

    rocketnet_assert_function( saved_assert );
}

// The version is one integer, and the library and the header agree on it.
// The text form is "v", the integers and the prerelease: "v1.0.0-preview-1"
// for this release, "dev" in a development build.

void rocketnet_test_version_is_one_integer()
{
    rocketnet_check( rocketnet_version() == ROCKETNET_VERSION );
    rocketnet_check( ROCKETNET_VERSION == ROCKETNET_VERSION_MAJOR * 10000 + ROCKETNET_VERSION_MINOR * 100 + ROCKETNET_VERSION_PATCH );
#if ROCKETNET_DEV
    rocketnet_check( strcmp( ROCKETNET_VERSION_FULL, "dev" ) == 0 );
#endif // #if ROCKETNET_DEV
}

void rocketnet_test_public_api_null_is_a_counted_no_op()
{
    void ( *saved_assert )( const char * condition, const char * function, const char * file, int line ) = rn_assert_function;
    rocketnet_assert_function( rocketnet_test_null_assert_hook );
    rocketnet_test_null_asserts = 0;

    uint64_t before;
    uint8_t packet[64];
    memset( packet, 0, sizeof( packet ) );
    struct rocketnet_packet_context_t context;
    memset( &context, 0, sizeof( context ) );
    struct rocketnet_client_transport_stats_t client_stats;
    struct rocketnet_server_transport_stats_t server_stats;
    int payload_bytes = 0;
    int capacity = 0;
    int client_index = 0;
    const int * client_ids = NULL;
    uint8_t * const * payload_data = NULL;
    const int * payload_sizes = NULL;
    const uint64_t * acked = NULL;

    // client transport

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_destroy( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
#if ROCKETNET_FIXED_POINT
    rocketnet_client_transport_update( NULL, 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_client_transport_update( NULL, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_send_packet( NULL, packet, 4 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_receive_packet( NULL, packet, 64 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_max_payload_bytes( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_packet_bytes( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_num_payloads( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_payload( NULL, 0, &payload_bytes ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_payloads( NULL, &payload_data, &payload_sizes ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_start_packet( NULL, 4, &context ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_packet_payload( NULL, &context, &capacity ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_abort_packet( NULL, &context );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_finish_packet( NULL, &context, 4 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_send_packets( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_state( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_io_name( NULL ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_client_index( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_disconnect( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_counters( NULL ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_acked_packets( NULL, &acked ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_stats( NULL, &client_stats );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_set_ack_of_ack( NULL, true );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_ack_stats( NULL, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_stop( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( !rocketnet_client_transport_stopped( NULL ) );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // server transport

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_destroy( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_stop( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( !rocketnet_server_transport_stopped( NULL ) );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_state( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_port( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_io_name( NULL ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
#if ROCKETNET_FIXED_POINT
    rocketnet_server_transport_update( NULL, 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_server_transport_update( NULL, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_num_payloads( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_num_connected_clients( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_is_client_connected( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_client_id( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    {
        uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
        rocketnet_check( !rocketnet_server_transport_client_user_data( NULL, 0, user_data ) );
    }
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    {
        struct rocketnet_address_t client_address;
        rocketnet_check( !rocketnet_server_transport_client_address( NULL, 0, &client_address ) );
    }
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_client_connection_id( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_connections_assigned( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_client_end_reason( NULL, 0 ) == ROCKETNET_DISCONNECT_REASON_NONE );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_max_payload_bytes( NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_client_max_payload_bytes( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_client_packet_bytes( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_counters( NULL ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_send_packets( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_send_packet( NULL, 0, packet, 4 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_disconnect_client( NULL, 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_stats( NULL, &server_stats );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_acked_packets( NULL, &client_ids, &acked ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_acked_connection_ids( NULL, &acked ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_payload( NULL, 0, &client_index, &payload_bytes ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_payloads( NULL, &client_ids, &payload_data, &payload_sizes ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_payload_connection_ids( NULL, &acked ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_start_packet( NULL, 0, 4, &context ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_packet_payload( NULL, &context, &capacity ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_finish_packet( NULL, &context, 4 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_abort_packet( NULL, &context );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_client_stats( NULL, 0, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_set_ack_of_ack( NULL, true );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_set_takeover( NULL, 500 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_set_parallel_for( NULL, NULL, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_client_ack_stats( NULL, 0, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_default_config( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_server_transport_dev_config( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // config defaults and introspection

    before = rocketnet_api_misuse_count();
    rocketnet_client_transport_default_config( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_message_default_config( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // the sized defaults (docs/ABI-EVOLUTION.md): a NULL config is a counted
    // no-op that returns 0, at a known size

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_default_config_sized( NULL, sizeof( struct rocketnet_client_transport_config_t ) ) == 0 );
    rocketnet_check( rocketnet_server_transport_default_config_sized( NULL, sizeof( struct rocketnet_server_transport_config_t ) ) == 0 );
    rocketnet_check( rocketnet_message_default_config_sized( NULL, sizeof( struct rocketnet_message_config_t ) ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 3 );

    // required_memory documents NULL config as defaults, so NULL is a valid
    // value here, not a misuse; the same call must not raise the count.

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_required_memory( NULL, "portable" ) > 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before );
    rocketnet_check( rocketnet_server_transport_required_memory( NULL, NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_transport_required_memory( NULL, "portable" ) > 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before );
    rocketnet_check( rocketnet_client_transport_required_memory( NULL, NULL ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before );

    before = rocketnet_api_misuse_count();
    rocketnet_check( !rocketnet_server_transport_host_memory_estimate( NULL, "portable", NULL ) );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_counter_value( NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_counters_conserved( NULL, NULL, 0 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // the log entry points refuse a NULL format

    before = rocketnet_api_misuse_count();
    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_info( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_warn( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_error( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_debug( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_spam( NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // the remaining pointer-taking entry points

    before = rocketnet_api_misuse_count();
    rocketnet_random_bytes( NULL, 4 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_copy_string( NULL, "x", 4 ) == 0 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();

    {
        char dest[4];
        rocketnet_check( rocketnet_copy_string( dest, NULL, 4 ) == 0 );
    }

    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
#if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create( NULL, NULL, NULL, 0 ) == NULL );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create( NULL, NULL, NULL, 0.0 ) == NULL );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
#if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create_internal( NULL, NULL, NULL, 0, NULL ) == NULL );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create_internal( NULL, NULL, NULL, 0.0, NULL ) == NULL );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_create( NULL, NULL, NULL ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // the sized creates: a NULL config is the defaults, so the NULL token or
    // address is the one counted misuse, as unsized

    before = rocketnet_api_misuse_count();
#if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create_sized( NULL, NULL, NULL, 0, 0 ) == NULL );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_client_transport_create_sized( NULL, NULL, NULL, 0, 0.0 ) == NULL );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_server_transport_create_sized( NULL, NULL, NULL, 0 ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_message_client_create_sized( NULL, NULL, NULL, 0, NULL, 0, NULL, 0, 0 ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_message_server_create_sized( NULL, NULL, NULL, 0, NULL, 0, NULL, 0, 0 ) == NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // rocketnet_init refuses a partial allocator pair

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_init( NULL, rocketnet_default_malloc_function, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_allocator_internal( NULL, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    // rocketnet_free already treats NULL p as a no-op; it is not a misuse,
    // so the count must not move.

    before = rocketnet_api_misuse_count();
    rocketnet_free( NULL, NULL );
    rocketnet_check( rocketnet_api_misuse_count() == before );

    // message sizing and validation document NULL config as defaults, not a
    // misuse; each must not raise the count and must not dereference NULL.

    before = rocketnet_api_misuse_count();
    rocketnet_message_validate_config( NULL );
    rocketnet_message_connection_bytes( NULL );
    rocketnet_message_connection_sizing( NULL, 1, NULL, 0 );
    rocketnet_message_print_connection_sizing( NULL, 1 );
    rocketnet_check( rocketnet_api_misuse_count() == before );

    // the message objects

    {
        const uint8_t * view = NULL;
        int view_bytes = 0;

        before = rocketnet_api_misuse_count();
        rocketnet_check( rocketnet_message_client_create( NULL, NULL, NULL, NULL, NULL, 0, 0 ) == NULL );
        rocketnet_message_client_destroy( NULL );
        rocketnet_check( rocketnet_message_client_transport( NULL ) == NULL );
        rocketnet_check( rocketnet_message_client_state( NULL ) == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
        rocketnet_check( rocketnet_message_client_max_packet_bytes( NULL ) == 0 );
        rocketnet_check( rocketnet_message_client_max_unreliable_message_bytes( NULL ) == 0 );
        rocketnet_check( rocketnet_message_client_link_mtu( NULL ) == 0 );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( rocketnet_message_client_update( NULL, 0 ) == ROCKETNET_UPDATE_OK );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( rocketnet_message_client_update( NULL, 0.0 ) == ROCKETNET_UPDATE_OK );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_message_client_send_packets( NULL );
        rocketnet_check( rocketnet_message_client_start( NULL, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 4 ) == NULL );
        rocketnet_check( rocketnet_message_client_finish( NULL, 4 ) == 0 );
        rocketnet_message_client_abort( NULL );
        rocketnet_check( rocketnet_message_client_send( NULL, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, packet, 4 ) == 0 );
        rocketnet_check( rocketnet_message_client_receive( NULL, NULL, &view, &view_bytes ) == 0 );
        rocketnet_check( rocketnet_message_client_receive_messages( NULL, NULL ) == 0 );
        rocketnet_check( rocketnet_message_client_receipts( NULL, NULL, 0 ) == 0 );
        rocketnet_message_client_release( NULL, packet );
        rocketnet_check( rocketnet_message_client_set_send_kbps( NULL, 1000 ) == 0 );
        rocketnet_check( rocketnet_message_client_disconnect_reason( NULL ) == ROCKETNET_DISCONNECT_REASON_NONE );
        rocketnet_check( rocketnet_message_client_counters( NULL ) == NULL );
        rocketnet_check( rocketnet_api_misuse_count() == before + 20 );

        before = rocketnet_api_misuse_count();
        rocketnet_check( rocketnet_message_server_create( NULL, NULL, NULL, NULL, NULL, 0, 0 ) == NULL );
        rocketnet_message_server_destroy( NULL );
        rocketnet_check( rocketnet_message_server_transport( NULL ) == NULL );
#if ROCKETNET_FIXED_POINT
        rocketnet_check( rocketnet_message_server_update( NULL, 0 ) == ROCKETNET_UPDATE_OK );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_check( rocketnet_message_server_update( NULL, 0.0 ) == ROCKETNET_UPDATE_OK );
#endif // #if ROCKETNET_FIXED_POINT
        rocketnet_message_server_send_packets( NULL );
        rocketnet_check( rocketnet_message_server_start( NULL, 0, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 4 ) == NULL );
        rocketnet_check( rocketnet_message_server_finish( NULL, 0, 4 ) == 0 );
        rocketnet_message_server_abort( NULL, 0 );
        rocketnet_check( rocketnet_message_server_send( NULL, 0, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, packet, 4 ) == 0 );
        rocketnet_check( rocketnet_message_server_receive( NULL, NULL, NULL, &view, &view_bytes ) == 0 );
        rocketnet_check( rocketnet_message_server_receive_messages( NULL, NULL ) == 0 );
        rocketnet_check( rocketnet_message_server_receipts( NULL, 0, NULL, 0 ) == 0 );
        rocketnet_message_server_release( NULL, packet );
        rocketnet_check( rocketnet_message_server_set_send_kbps( NULL, 0, 1000 ) == 0 );
        rocketnet_check( rocketnet_message_server_disconnect_reason( NULL, 0 ) == ROCKETNET_DISCONNECT_REASON_NONE );
        rocketnet_check( rocketnet_message_server_client_connected( NULL, 0 ) == 0 );
        rocketnet_check( rocketnet_message_server_client_max_packet_bytes( NULL, 0 ) == 0 );
        rocketnet_check( rocketnet_message_server_client_max_unreliable_message_bytes( NULL, 0 ) == 0 );
        rocketnet_check( rocketnet_message_server_client_link_mtu( NULL, 0 ) == 0 );
        rocketnet_check( rocketnet_message_server_counters( NULL ) == NULL );
        rocketnet_check( rocketnet_api_misuse_count() == before + 20 );

        // the sizing calls take NULL configs as the defaults: not a misuse

        before = rocketnet_api_misuse_count();
        rocketnet_check( rocketnet_message_client_required_memory( NULL, 0 ) > 0 );
        rocketnet_check( rocketnet_message_server_required_memory( NULL, NULL, 0 ) > 0 );
        rocketnet_check( rocketnet_api_misuse_count() == before );
    }

    // the export audit: every ROCKETNET_EXPORT entry point is either
    // exercised in this suite with a NULL case or exempt (no NULL-able pointer, or NULL
    // is a valid value), each exactly once, and nothing else is claimed. the
    // lists compare names only: the calls above are what exercise each NULL
    // case. the layer table is kept by hand (no tool compares it with
    // rocketnet_layers.h), so a new layer entry point needs its row, its list
    // and its NULL call added together.

    const int num_exports = (int) ( sizeof( rocketnet_test_layer_exports ) / sizeof( rocketnet_test_layer_exports[0] ) );
    const int num_null_case = (int) ( sizeof( rocketnet_test_layer_null_case_exports ) / sizeof( rocketnet_test_layer_null_case_exports[0] ) );
    const int num_null_exempt = (int) ( sizeof( rocketnet_test_layer_null_exempt_exports ) / sizeof( rocketnet_test_layer_null_exempt_exports[0] ) );
    for ( int i = 0; i < num_exports; i++ )
    {
        const bool in_case = rocketnet_test_name_in( rocketnet_test_layer_exports[i], rocketnet_test_layer_null_case_exports, num_null_case );
        const bool in_exempt = rocketnet_test_name_in( rocketnet_test_layer_exports[i], rocketnet_test_layer_null_exempt_exports, num_null_exempt );
        rocketnet_check( in_case != in_exempt );
    }

    for ( int i = 0; i < num_null_case; i++ )
    {
        rocketnet_check( rocketnet_test_name_in( rocketnet_test_layer_null_case_exports[i], rocketnet_test_layer_exports, num_exports ) );
    }
    for ( int i = 0; i < num_null_exempt; i++ )
    {
        rocketnet_check( rocketnet_test_name_in( rocketnet_test_layer_null_exempt_exports[i], rocketnet_test_layer_exports, num_exports ) );
    }

    rocketnet_check( rocketnet_counter_name( 0 ) != NULL );
    rocketnet_check( rocketnet_client_transport_state_name( 0 ) != NULL );

    // the contract's debug clause: in a build with asserts on, every refused
    // NULL above fires rocketnet_assert through the installed hook; in a
    // release build (ROCKETNET_ASSERTS 0) the hook stays quiet because the
    // assert compiles out. Either way the hook's tally proves the boundary.
#if ROCKETNET_ASSERTS
    rocketnet_check( rocketnet_test_null_asserts > 0 );
#else // #if ROCKETNET_ASSERTS
    rocketnet_check( rocketnet_test_null_asserts == 0 );
#endif // #if ROCKETNET_ASSERTS

    (void) client_index;

    rocketnet_assert_function( saved_assert );
}

// --- the general acks ---

static int rocketnet_test_popcount64_reference( uint64_t v )
{
    int count = 0;
    for ( int bit = 0; bit < 64; bit++ )
    {
        count += (int) ( ( v >> bit ) & 1 );
    }
    return count;
}

void rocketnet_test_ack_popcount64()
{
    const uint64_t values[] = { 0ull, 1ull, 2ull, 3ull, 0x8000000000000000ull, 0xffffffffffffffffull,
                                0x5555555555555555ull, 0xaaaaaaaaaaaaaaaaull, 0x00000000ffffffffull,
                                0xffffffff00000000ull, 0x0123456789abcdefull, 0xfedcba9876543210ull,
                                0x8000000000000001ull, 0x0f0f0f0f0f0f0f0full, 0x7fffffffffffffffull };
    for ( size_t i = 0; i < sizeof( values ) / sizeof( values[0] ); i++ )
    {
        int expected = rocketnet_test_popcount64_reference( values[i] );
        rocketnet_check( rocketnet_ack_popcount64_portable( values[i] ) == expected );
    }

    rocketnet_check( rocketnet_ack_popcount64_portable( 0ull ) == 0 );
    rocketnet_check( rocketnet_ack_popcount64_portable( 0xffffffffffffffffull ) == 64 );

    for ( int bit = 0; bit < 64; bit++ )
    {
        rocketnet_check( rocketnet_ack_popcount64_portable( 1ull << bit ) == 1 );
        rocketnet_check( rocketnet_ack_popcount64_portable( ~( 1ull << bit ) ) == 63 );
    }

    uint64_t x = 0x9e3779b97f4a7c15ull;
    for ( int i = 0; i < 1000; i++ )
    {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        int expected = rocketnet_test_popcount64_reference( x );
        rocketnet_check( rocketnet_ack_popcount64_portable( x ) == expected );
    }
}

void rocketnet_test_ack_block_encoding()
{
    // every Appendix A block encoding reproduces byte for byte from its
    // stated fields, and decodes back to them

    uint8_t encoded[ROCKETNET_ACK_BLOCK_MAX_BYTES];
    struct rocketnet_ack_block_t block;
    struct rocketnet_ack_block_t decoded;

    // fresh connection, nothing received

    memset( &block, 0, sizeof( block ) );
    rocketnet_check( rocketnet_ack_block_write( encoded, &block ) == 7 );
    rocketnet_check( memcmp( encoded, rocketnet_test_ack_block_fresh, 7 ) == 0 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, encoded, 7, 0 ) == 7 );
    rocketnet_check( decoded.largest == 0 && decoded.first_range_length == 0 && decoded.num_ranges == 0 );

    // fully received through 1000

    memset( &block, 0, sizeof( block ) );
    block.largest = 1000;
    block.first_range_length = 1000;
    rocketnet_check( rocketnet_ack_block_write( encoded, &block ) == 7 );
    rocketnet_check( memcmp( encoded, rocketnet_test_ack_block_fully_received, 7 ) == 0 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, encoded, 7, 1000 ) == 7 );
    rocketnet_check( decoded.largest == 1000 && decoded.first_range_length == 1000 && decoded.num_ranges == 0 );

    // one loss event: received 991..1000, lost 990, received 900..989

    memset( &block, 0, sizeof( block ) );
    block.largest = 1000;
    block.first_range_length = 10;
    block.num_ranges = 1;
    block.range_gap[0] = 1;
    block.range_length[0] = 90;
    rocketnet_check( rocketnet_ack_block_write( encoded, &block ) == 11 );
    rocketnet_check( memcmp( encoded, rocketnet_test_ack_block_one_loss, 11 ) == 0 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, encoded, 11, 1005 ) == 11 );
    rocketnet_check( decoded.largest == 1000 && decoded.first_range_length == 10 && decoded.num_ranges == 1 );
    rocketnet_check( decoded.range_gap[0] == 1 && decoded.range_length[0] == 90 );

    // two loss events, exercising the u32 field

    memset( &block, 0, sizeof( block ) );
    block.largest = 70000;
    block.first_range_length = 100;
    block.num_ranges = 2;
    block.range_gap[0] = 3;
    block.range_length[0] = 500;
    block.range_gap[1] = 1000;
    block.range_length[1] = 2000;
    rocketnet_check( rocketnet_ack_block_write( encoded, &block ) == 15 );
    rocketnet_check( memcmp( encoded, rocketnet_test_ack_block_two_losses, 15 ) == 0 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, encoded, 15, 70000 ) == 15 );
    rocketnet_check( decoded.largest == 70000 && decoded.first_range_length == 100 && decoded.num_ranges == 2 );
    rocketnet_check( decoded.range_gap[0] == 3 && decoded.range_length[0] == 500 );
    rocketnet_check( decoded.range_gap[1] == 1000 && decoded.range_length[1] == 2000 );

    // a decode consumes only its declared geometry: trailing type data
    // behind the block is untouched

    uint8_t with_tail[7 + 8];
    memcpy( with_tail, rocketnet_test_ack_block_fully_received, 7 );
    memset( with_tail + 7, 0xAB, 8 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, with_tail, sizeof( with_tail ), 1000 ) == 7 );
}

void rocketnet_test_ack_block_validity()
{
    struct rocketnet_ack_block_t decoded;
    uint8_t data[ROCKETNET_ACK_BLOCK_MAX_BYTES];

    // NEGATIVE: shorter than the 7-byte minimum refuses

    memset( data, 0, sizeof( data ) );
    for ( int size = 0; size < 7; size++ )
    {
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, size, 0 ) == 0 );
    }

    // NEGATIVE: the declared geometry exceeding the opened size refuses

    memcpy( data, rocketnet_test_ack_block_one_loss, 11 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, data, 10, 1000 ) == 0 );

    // NEGATIVE: first range length zero while largest is nonzero
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 1000 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 0 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 1000 ) == 0 );
    }

    // NEGATIVE: first range length nonzero while largest is zero
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 0 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 1 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 0 ) == 0 );
    }

    // NEGATIVE: a range entry on a fresh block refuses -- with largest
    // zero the walk cannot exist
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 0 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 0 );
        rocketnet_write_uint16( &p, 1 );
        rocketnet_write_uint16( &p, 1 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 0 ) == 0 );
    }

    // NEGATIVE: first range length exceeding largest
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 10 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 11 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 10 ) == 0 );
    }

    // a block describing everything down to sequence one exactly is valid
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 10 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 10 ) == 7 );
    }

    // NEGATIVE: a zero gap entry refuses
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 100 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_write_uint16( &p, 0 );
        rocketnet_write_uint16( &p, 5 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 100 ) == 0 );
    }

    // NEGATIVE: a zero length entry refuses
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 100 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_write_uint16( &p, 5 );
        rocketnet_write_uint16( &p, 0 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 100 ) == 0 );
    }

    // NEGATIVE: the walk going out of bounds refuses -- 10 + 5 + 90 > 100
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 100 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_write_uint16( &p, 5 );
        rocketnet_write_uint16( &p, 90 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 100 ) == 0 );
    }

    // NEGATIVE: and one past the bound exactly refuses -- 10 + 5 + 86 ==
    // largest + 1, the walk's lowest sequence would be zero
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 100 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_write_uint16( &p, 5 );
        rocketnet_write_uint16( &p, 86 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 100 ) == 0 );
    }

    // and the walk touching sequence one exactly is valid -- 10 + 5 + 85
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 100 );
        rocketnet_write_uint8( &p, 1 );
        rocketnet_write_uint16( &p, 10 );
        rocketnet_write_uint16( &p, 5 );
        rocketnet_write_uint16( &p, 85 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 11, 100 ) == 11 );
    }

    // a genuine sequence whose low 32 bits are zero does not read as a fresh
    // connection -- wire zero against a highest sent near the epoch boundary
    // reconstructs to 2^32 when the first range is nonzero, and the all-zero
    // wire block is the empty block at any highest sent
    // (proofs/tla/AckBlockWrap.tla ReadBlock)
    {
        uint8_t * p = data;
        rocketnet_write_uint32( &p, 0 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 16 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 0xFFFFFFF0ULL ) == 7 );
        rocketnet_check( decoded.largest == 0x100000000ULL );

        p = data;
        rocketnet_write_uint32( &p, 0 );
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 0 );
        rocketnet_check( rocketnet_ack_block_read( &decoded, data, 7, 0xFFFFFFF0ULL ) == 7 );
        rocketnet_check( decoded.largest == 0 );
    }

    // the ack largest reconstruction is the wire rule with expected = the
    // highest sent directly

    rocketnet_check( rocketnet_reconstruct_ack_largest( 0, 0 ) == 0 );
    rocketnet_check( rocketnet_reconstruct_ack_largest( 100, 0 ) == 100 );
    rocketnet_check( rocketnet_reconstruct_ack_largest( 100, 105 ) == 100 );
    rocketnet_check( rocketnet_reconstruct_ack_largest( 0xFFFFFFFF, 0x100000005ULL ) == 0xFFFFFFFFULL );
    rocketnet_check( rocketnet_reconstruct_ack_largest( 5, 0xFFFFFFFFULL ) == 0x100000005ULL );
}

void rocketnet_test_ack_block_build()
{
    struct rocketnet_replay_protection_t replay;
    memset( &replay, 0, sizeof( replay ) );

    uint8_t built[ROCKETNET_ACK_BLOCK_MAX_BYTES];
    struct rocketnet_ack_block_t decoded;

    // a fresh receive state builds the all-zero minimum block

    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MAX_BYTES, &replay ) == 7 );
    rocketnet_check( memcmp( built, rocketnet_test_ack_block_fresh, 7 ) == 0 );

    // everything received: one run, no ranges, capped at the window depth

    for ( uint64_t s = 1; s <= 100; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MAX_BYTES, &replay ) == 7 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 7, 100 ) == 7 );
    rocketnet_check( decoded.largest == 100 && decoded.first_range_length == 100 && decoded.num_ranges == 0 );

    // one hole: received 1..100 and 102..110 -- first run 9, gap 1, run 100

    for ( uint64_t s = 102; s <= 110; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MAX_BYTES, &replay ) == 11 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 11, 110 ) == 11 );
    rocketnet_check( decoded.largest == 110 && decoded.first_range_length == 9 && decoded.num_ranges == 1 );
    rocketnet_check( decoded.range_gap[0] == 1 && decoded.range_length[0] == 100 );

    // truncate-oldest to fit: with room for the minimum only, the range is
    // dropped and the block still always fits

    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MIN_BYTES, &replay ) == 7 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 7, 110 ) == 7 );
    rocketnet_check( decoded.largest == 110 && decoded.first_range_length == 9 && decoded.num_ranges == 0 );

    // capacity for one entry keeps the newest loss event when two exist

    memset( &replay, 0, sizeof( replay ) );
    for ( uint64_t s = 1; s <= 50; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    for ( uint64_t s = 52; s <= 60; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    for ( uint64_t s = 63; s <= 70; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MAX_BYTES, &replay ) == 15 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 15, 70 ) == 15 );
    rocketnet_check( decoded.first_range_length == 8 && decoded.num_ranges == 2 );
    rocketnet_check( decoded.range_gap[0] == 2 && decoded.range_length[0] == 9 );
    rocketnet_check( decoded.range_gap[1] == 1 && decoded.range_length[1] == 50 );
    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MIN_BYTES + 4, &replay ) == 11 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 11, 70 ) == 11 );
    rocketnet_check( decoded.num_ranges == 1 );
    rocketnet_check( decoded.range_gap[0] == 2 && decoded.range_length[0] == 9 );

    // deep in the sequence space the block speaks only for the window: the
    // walk stops at the floor and everything below is unspoken

    memset( &replay, 0, sizeof( replay ) );
    rocketnet_replay_advance( &replay, 10000 );
    for ( uint64_t s = 10002; s <= 10005; s++ )
    {
        rocketnet_replay_advance( &replay, s );
    }
    rocketnet_check( rocketnet_ack_block_build( built, ROCKETNET_ACK_BLOCK_MAX_BYTES, &replay ) == 11 );
    rocketnet_check( rocketnet_ack_block_read( &decoded, built, 11, 10005 ) == 11 );
    rocketnet_check( decoded.largest == 10005 && decoded.first_range_length == 4 && decoded.num_ranges == 1 );
    rocketnet_check( decoded.range_gap[0] == 1 && decoded.range_length[0] == 1 );

    // every built block is valid by construction: a randomized soak of
    // arrival patterns, every one decoding cleanly against its own state. The
    // patterns come from a fixed seed, printed with the trial on a failure,
    // so a red run replays

    const uint64_t ack_seed = 0x41434B424C4B5331ULL;
    uint64_t ack_rng = ack_seed;
#define ROCKETNET_ACK_BLOCK_RANDOM() ( ack_rng ^= ack_rng << 13, ack_rng ^= ack_rng >> 7, ack_rng ^= ack_rng << 17, ack_rng )

    for ( int trial = 0; trial < 100; trial++ )
    {
        memset( &replay, 0, sizeof( replay ) );
        uint64_t s = 1 + ( ROCKETNET_ACK_BLOCK_RANDOM() % 1000 );
        for ( int n = 0; n < 400; n++ )
        {
            rocketnet_replay_advance( &replay, s );
            s += (uint64_t) ( 1 + ROCKETNET_ACK_BLOCK_RANDOM() % 3 );       // skips leave holes
        }

        int capacity = ROCKETNET_ACK_BLOCK_MIN_BYTES + 4 * (int) ( ROCKETNET_ACK_BLOCK_RANDOM() % 64 );
        int built_bytes = rocketnet_ack_block_build( built, capacity, &replay );
        const int read_bytes = rocketnet_ack_block_read( &decoded, built, built_bytes, replay.highest_opened );
        if ( built_bytes < ROCKETNET_ACK_BLOCK_MIN_BYTES || built_bytes > capacity || read_bytes != built_bytes )
        {
            printf( "ack block trial %d failed: seed 0x%016llx, capacity %d, built %d, read %d\n", trial, (unsigned long long) ack_seed, capacity, built_bytes, read_bytes );
        }
        rocketnet_check( built_bytes >= ROCKETNET_ACK_BLOCK_MIN_BYTES );
        rocketnet_check( built_bytes <= capacity );
        rocketnet_check( read_bytes == built_bytes );
    }

#undef ROCKETNET_ACK_BLOCK_RANDOM
}

void rocketnet_test_ack_apply_skips_acked_range()
{
    // Re-applying a full-window ack block whose records are all already acked
    // is idempotent: nothing is newly acked, no packet id is appended, no
    // unknown sequence is counted, and every record in range is visited once.

    struct rocketnet_ack_endpoint_t * endpoint = (struct rocketnet_ack_endpoint_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_check( endpoint );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    uint64_t acked[64];
    int acked_count = 0;
    uint64_t unknown = 0;
    uint64_t batch_full = 0;

    // record 11 packets at sequences 100-110 (within the retained window)

    for ( uint64_t s = 100; s <= 110; s++ )
    {
#if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, 99 + s, 1, ROCKETNET_TIME_SECONDS( 10 ) + rocketnet_time_from_seconds( (int64_t) s ) );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, 99 + s, 1, 10.0 + (double) s );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // build an ack block acknowledging all 11 packets

    struct rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = 110;
    block.first_range_length = 11;  // Covers 100-110

    // first apply: should visit and ack all 11 records

    rocketnet_ack_visit_count_reset();
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 30 ), acked, 64, &acked_count, &unknown, &batch_full ) == 11 );
    rocketnet_check( acked_count == 11 );
    rocketnet_check( rocketnet_ack_visit_count() == 11 );

    // reset counters for second apply

    acked_count = 0;
    unknown = 0;
    batch_full = 0;

    // Second apply: every record in range is already acked, so nothing is
    // newly acked, no packet id is appended, no unknown sequence is counted,
    // and the walk visits no record in the range (an acknowledged record is
    // not visited)

    rocketnet_ack_visit_count_reset();
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 31 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 );
    rocketnet_check( unknown == 0 );
    rocketnet_check( batch_full == 0 );
    rocketnet_check( rocketnet_ack_visit_count() == 0 );

    rocketnet_free( NULL, endpoint );
}

void rocketnet_test_ack_apply_counts_unknown_in_acked_run()
{
    // A run whose named records are all already acked and which hides a hole
    // is walked to its end, and the hole is counted on the unknown_sequence
    // side counter.

    struct rocketnet_ack_endpoint_t * endpoint = (struct rocketnet_ack_endpoint_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_check( endpoint );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    uint64_t acked[64];
    int acked_count = 0;
    uint64_t unknown = 0;
    uint64_t batch_full = 0;

    // sequences 100 and 102 sent, 101 named by a later block but never recorded

    rocketnet_ack_endpoint_record_sent( endpoint, 100, 100, 199, 1, ROCKETNET_TIME_SECONDS( 10 ) );
    rocketnet_ack_endpoint_record_sent( endpoint, 102, 100, 201, 1, ROCKETNET_TIME_SECONDS( 12 ) );

    // a block naming 100 and 102 -- not 101 -- acks both recorded packets

    struct rocketnet_ack_block_t sparse;
    memset( &sparse, 0, sizeof( sparse ) );
    sparse.largest = 102;
    sparse.first_range_length = 1;              // 102
    sparse.num_ranges = 1;
    sparse.range_gap[0] = 1;                    // skip 101
    sparse.range_length[0] = 1;                 // 100

    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &sparse, ROCKETNET_TIME_SECONDS( 30 ), acked, 64, &acked_count, &unknown, &batch_full ) == 2 );
    rocketnet_check( acked_count == 2 );
    rocketnet_check( unknown == 0 );

    // a single run naming 100 through 102 counts the hole at 101 unknown: the
    // held count yields it arithmetically (nothing new is acked, no packet id
    // is appended, the return is 0, and the unknown counter rises by one). the
    // walk visits nothing: 100 and 102 are already acked, and 101 was never
    // held

    struct rocketnet_ack_block_t full;
    memset( &full, 0, sizeof( full ) );
    full.largest = 102;
    full.first_range_length = 3;                // 100, 101, 102
    full.num_ranges = 0;

    uint64_t unknown_before = unknown;
    acked_count = 0;
    batch_full = 0;
    rocketnet_ack_visit_count_reset();
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &full, ROCKETNET_TIME_SECONDS( 31 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 );
    rocketnet_check( unknown == unknown_before + 1 );
    rocketnet_check( batch_full == 0 );
    rocketnet_check( rocketnet_ack_visit_count() == 0 );

    // a run naming only the already-acked 100 does not move the counter

    struct rocketnet_ack_block_t one;
    memset( &one, 0, sizeof( one ) );
    one.largest = 100;
    one.first_range_length = 1;
    one.num_ranges = 0;

    unknown_before = unknown;
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &one, ROCKETNET_TIME_SECONDS( 32 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 );
    rocketnet_check( unknown == unknown_before );

    rocketnet_free( NULL, endpoint );
}

void rocketnet_test_ack_endpoint_processing()
{
    struct rocketnet_ack_endpoint_t * endpoint = (struct rocketnet_ack_endpoint_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_ack_endpoint_t ) + sizeof( rn_full_history_t ) );
    rocketnet_check( endpoint );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );

    uint64_t acked[64];
    int acked_count = 0;
    uint64_t unknown = 0;
    uint64_t batch_full = 0;

    // Only a confirmed, complete carrier can retire older runs. The
    // first carrier is lost and a payload crowds out the second block.
    {
        struct rocketnet_replay_protection_t accepted = {};
        rocketnet_replay_advance( &accepted, 1 );
        rocketnet_replay_advance( &accepted, 5 );
        rocketnet_replay_advance( &accepted, 8 );
        uint8_t bytes[ROCKETNET_ACK_BLOCK_MAX_BYTES];
        uint64_t through = 0;
        struct rocketnet_ack_block_t reply = {};
        reply.first_range_length = 1;
        const rocketnet_time_t sent = ROCKETNET_TIME_SECONDS( 1 );
        const rocketnet_time_t now = ROCKETNET_TIME_SECONDS( 2 );

        rocketnet_check( rocketnet_ack_block_build( bytes, 15, &accepted, 0, &through ) == 15 && through == 8 );
        rocketnet_ack_endpoint_record_sent_classified( endpoint, 1, 64, 0, 0, sent, 15, true, through );
        rocketnet_check( rocketnet_ack_block_build( bytes, 11, &accepted, 0, &through ) == 11 && through == 0 );
        rocketnet_ack_endpoint_record_sent_classified( endpoint, 2, 64, 0, 0, sent, 11, false, through );
        reply.largest = 2;
        rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &reply, now, acked, 64, &acked_count, &unknown, &batch_full ) == 1 );
        rocketnet_check( endpoint->confirmed == 0 );

        // A late arrival before confirmation must survive even a delayed
        // ACK of a block that did not include it.
        rocketnet_check( rocketnet_ack_block_build( bytes, 15, &accepted, endpoint->confirmed, &through ) == 15 );
        rocketnet_ack_endpoint_record_sent_classified( endpoint, 3, 64, 0, 0, sent, 15, true, through );
        rocketnet_ack_endpoint_accept( endpoint, 6 );
        rocketnet_replay_advance( &accepted, 6 );
        reply.largest = 3;
        rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &reply, now, acked, 64, &acked_count, &unknown, &batch_full ) == 1 );
        rocketnet_check( endpoint->confirmed == 5 );
        rocketnet_check( rocketnet_ack_block_build( bytes, 11, &accepted, endpoint->confirmed, &through ) == 11 && through == 8 );
        struct rocketnet_ack_block_t report;
        rocketnet_check( rocketnet_ack_block_read( &report, bytes, 11, 8 ) == 11 );
        rocketnet_check( report.range_gap[0] == 1 && report.range_length[0] == 2 );
        rocketnet_ack_endpoint_record_sent_classified( endpoint, 4, 64, 42, 1, sent, 11, false, through );

        // An old carrier cannot confirm a new checkpoint. A full delivery
        // batch also cannot confirm it until the record is actually applied.
        reply.largest = 1;
        rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &reply, now, acked, 64, &acked_count, &unknown, &batch_full ) == 1 );
        rocketnet_check( endpoint->confirmed == 5 );
        reply.largest = 4;
        rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &reply, now, acked, 0, &acked_count, &unknown, &batch_full ) == 0 );
        rocketnet_check( endpoint->confirmed == 5 && batch_full == 1 );
        rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &reply, now, acked, 64, &acked_count, &unknown, &batch_full ) == 1 );
        rocketnet_check( endpoint->confirmed == 8 && acked_count == 1 && acked[0] == 42 );
        rocketnet_check( rocketnet_ack_block_build( bytes, 7, &accepted, endpoint->confirmed, &through ) == 7 );

        // Reopen an already confirmed suffix. Turning off the optimization
        // still shows the intact history, including the newly filled hole.
        rocketnet_ack_endpoint_accept( endpoint, 3 );
        rocketnet_replay_advance( &accepted, 3 );
        rocketnet_check( rocketnet_ack_block_build( bytes, 19, &accepted, endpoint->confirmed, &through ) == 15 );
        rocketnet_check( rocketnet_ack_block_build( bytes, 19, &accepted ) == 19 );
        rocketnet_check( endpoint->standalone_acks_sent == 2 && endpoint->ack_block_bytes_sent == 52 );
        rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
        rocketnet_check( !endpoint->confirmed && !endpoint->checkpoint && !endpoint->standalone_acks_sent && !endpoint->ack_block_bytes_sent );
        acked_count = 0;
        batch_full = 0;
    }

    // ten sent packets, ids 100..109, sequences 1..10

    for ( uint64_t s = 1; s <= 10; s++ )
    {
#if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, 99 + s, 1, ROCKETNET_TIME_SECONDS( 10 ) + rocketnet_time_from_seconds( (int64_t) s ) );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, 99 + s, 1, 10.0 + (double) s );
#endif // #if ROCKETNET_FIXED_POINT
    }

    // a block acknowledging 1..10 marks all ten, surfaces all ten ids, and
    // yields an rtt sample per sequence

    struct rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = 10;
    block.first_range_length = 10;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 30 ), acked, 64, &acked_count, &unknown, &batch_full ) == 10 );
    rocketnet_check( acked_count == 10 );
    for ( int i = 0; i < 10; i++ )
    {
        rocketnet_check( acked[i] == 109 - (uint64_t) i );          // newest first, the walk is descending
    }
    rocketnet_check( unknown == 0 && batch_full == 0 );
    rocketnet_check( endpoint->has_rtt_sample );

    // acknowledgment is once per sequence: the same block again surfaces
    // nothing -- delivery information is idempotent

    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 31 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 && unknown == 0 );

    // sequences named that were never sent count on the side counter and
    // are otherwise ignored: 1..10 already acked, 11..14 never sent

    memset( &block, 0, sizeof( block ) );
    block.largest = 14;
    block.first_range_length = 14;
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 32 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 );
    rocketnet_check( unknown == 4 );

    // the walk is bounded by the retained window, never by the block's
    // claims: a block naming sixteen million sequences below the window is
    // skipped arithmetically -- this returns immediately rather than
    // iterating what the sender asserts

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    for ( uint64_t s = 20000000; s <= 20000009; s++ )
    {
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, s, 1, ROCKETNET_TIME_SECONDS( 50 ) );
    }
    memset( &block, 0, sizeof( block ) );
    block.largest = 17000000;                   // room for the full 255-range walk above sequence one
    block.first_range_length = 65535;
    block.num_ranges = ROCKETNET_ACK_BLOCK_MAX_RANGES;

    for ( int i = 0; i < ROCKETNET_ACK_BLOCK_MAX_RANGES; i++ )
    {
        block.range_gap[i] = 1;
        block.range_length[i] = 65535;
    }

    unknown = 0;
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 51 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 && unknown == 0 );

    // a burned sequence -- consumed by an aborted send, never on the wire --
    // named inside the window counts unknown without disturbing neighbors

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    rocketnet_ack_endpoint_record_sent( endpoint, 1, 100, 500, 1, ROCKETNET_TIME_SECONDS( 60 ) );
    rocketnet_ack_endpoint_record_sent( endpoint, 3, 100, 501, 1, ROCKETNET_TIME_SECONDS( 60 ) );    // sequence 2 burned
    memset( &block, 0, sizeof( block ) );
    block.largest = 3;
    block.first_range_length = 3;
    unknown = 0;
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 61 ), acked, 64, &acked_count, &unknown, &batch_full ) == 2 );
    rocketnet_check( acked_count == 2 );
    rocketnet_check( unknown == 1 );

    // A full batch defers the overflow. Repeating the same block after
    // the batch drains surfaces the deferred ids.

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    for ( uint64_t s = 1; s <= 8; s++ )
    {
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, s, 1, ROCKETNET_TIME_SECONDS( 70 ) );
    }
    memset( &block, 0, sizeof( block ) );
    block.largest = 8;
    block.first_range_length = 8;
    acked_count = 0;
    batch_full = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 71 ), acked, 4, &acked_count, &unknown, &batch_full ) == 4 );
    rocketnet_check( acked_count == 4 );
    rocketnet_check( batch_full == 4 );
    for ( uint64_t s = 8; s >= 5; s-- )
    {
        rocketnet_check( endpoint->sent[s % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );       // the walk is descending: newest four landed
    }
    for ( uint64_t s = 4; s >= 1; s-- )
    {
        rocketnet_check( !endpoint->sent[s % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );      // the overflow deferred, not lost
    }
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 72 ), acked, 4, &acked_count, &unknown, &batch_full ) == 4 );
    rocketnet_check( acked_count == 4 );
    for ( uint64_t s = 1; s <= 8; s++ )
    {
        rocketnet_check( endpoint->sent[s % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );
    }

    // ranges with gaps mark exactly the described sequences

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    for ( uint64_t s = 1; s <= 20; s++ )
    {
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, s, 1, ROCKETNET_TIME_SECONDS( 80 ) );
    }
    memset( &block, 0, sizeof( block ) );
    block.largest = 20;
    block.first_range_length = 5;           // 16..20
    block.num_ranges = 1;
    block.range_gap[0] = 3;                 // 13..15 missing
    block.range_length[0] = 2;              // 11..12
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 81 ), acked, 64, &acked_count, &unknown, &batch_full ) == 7 );

    for ( uint64_t s = 1; s <= 20; s++ )
    {
        int expect_acked = ( s >= 16 && s <= 20 ) || s == 11 || s == 12;
        rocketnet_check( (int) endpoint->sent[s % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked == expect_acked );
    }

    // the stats recompute: loss over the older half, rtt the minimum sample,
    // acked bandwidth counting only acknowledged bytes

    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1 );
    for ( uint64_t s = 1; s <= (uint64_t) ROCKETNET_SENT_PACKET_BUFFER_SIZE; s++ )
    {
#if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, s, 1, ROCKETNET_TIME_SECONDS( 100 ) + (int64_t) s * ROCKETNET_TIME_MS( 1 ) );
#else // #if ROCKETNET_FIXED_POINT
        rocketnet_ack_endpoint_record_sent( endpoint, s, 100, s, 1, 100.0 + (double) s * 0.001 );
#endif // #if ROCKETNET_FIXED_POINT
    }
    memset( &block, 0, sizeof( block ) );
    block.largest = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 2;
    block.first_range_length = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 4;       // the newer quarter of the older half

    // a batch admits at most 64 of the ROCKETNET_SENT_PACKET_BUFFER_SIZE / 4
    // acknowledged sequences: one drain per sequence is room at any history,
    // and the block is drained before the bound

    const int max_drains = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 4 + 1;
    int drain = 0;
    for ( ; drain < max_drains; drain++ )
    {
        acked_count = 0;                    // each drained batch admits more; overflow defers to the next
        if ( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 110 ), acked, 64, &acked_count, &unknown, &batch_full ) == 0 )
        {
            break;
        }
    }
    rocketnet_check( drain < max_drains );

    rocketnet_ack_endpoint_update_stats( endpoint );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( endpoint->packet_loss_q16 > RN_TEST_PERCENT( 40 ) );           // half the older half unacknowledged
    rocketnet_check( endpoint->packet_loss_q16 < RN_TEST_PERCENT( 60 ) );
    rocketnet_check( endpoint->rtt > 0 );
    rocketnet_check( endpoint->bandwidth_sent_kbps_q16 > 0 );
    rocketnet_check( endpoint->bandwidth_acked_kbps_q16 > 0 );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( endpoint->packet_loss > 40.0f );           // half the older half unacknowledged
    rocketnet_check( endpoint->packet_loss < 60.0f );
    rocketnet_check( endpoint->rtt > 0.0f );
    rocketnet_check( endpoint->bandwidth_sent_kbps > 0.0f );
    rocketnet_check( endpoint->bandwidth_acked_kbps > 0.0f );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_free( NULL, endpoint );
}

void rocketnet_test_ack_reconcile_u64max()
{
    // rn_ack_reconcile must terminate without uint64_t wrap when
    // highest_sequence == UINT64_MAX, both on the first reconcile and on a
    // subsequent call when sent_bits_checked == UINT64_MAX.

    struct rocketnet_ack_endpoint_t * endpoint = (struct rocketnet_ack_endpoint_t *)
        rocketnet_malloc( NULL, sizeof( struct rocketnet_ack_endpoint_t ) + sizeof( rn_sparse_history_t ) );
    rocketnet_check( endpoint );
    rocketnet_ack_endpoint_reset( endpoint, endpoint + 1, true );

    const uint64_t packet_id = 42;
    rocketnet_ack_endpoint_record_sent( endpoint, UINT64_MAX, 64, packet_id, 1, ROCKETNET_TIME_SECONDS( 1 ) );

    struct rocketnet_ack_block_t block;
    memset( &block, 0, sizeof( block ) );
    block.largest = UINT64_MAX;
    block.first_range_length = 1;

    uint64_t acked[8];
    int acked_count = 0;
    uint64_t unknown = 0;
    uint64_t batch_full = 0;

    // First call: highest_sequence == UINT64_MAX, sent_bits_checked == 0.
    rocketnet_check( rocketnet_ack_endpoint_process_block( endpoint, &block, ROCKETNET_TIME_SECONDS( 2 ), acked, 8, &acked_count, &unknown, &batch_full ) == 1 );
    rocketnet_check( acked_count == 1 );
    rocketnet_check( acked[0] == packet_id );
    rocketnet_check( unknown == 0 );
    rocketnet_check( batch_full == 0 );
    rocketnet_check( endpoint->sent_bits_checked == UINT64_MAX );

    // Second call (bypassing memo via process_block_full): sent_bits_checked == UINT64_MAX.
    acked_count = 0;
    rocketnet_check( rocketnet_ack_endpoint_process_block_full( endpoint, &block, ROCKETNET_TIME_SECONDS( 3 ), acked, 8, &acked_count, &unknown, &batch_full ) == 0 );
    rocketnet_check( acked_count == 0 );
    rocketnet_check( unknown == 0 );
    rocketnet_check( batch_full == 0 );
    rocketnet_check( endpoint->sent_bits_checked == UINT64_MAX );

    rocketnet_free( NULL, endpoint );
}

// establishes a connected client against the protocol-level test server

static void rocketnet_test_ack_connect( struct rocketnet_test_server_t * test,
                                        struct rocketnet_client_protocol_t * client,
                                        struct rocketnet_counters_t * client_counters,
                                        uint64_t client_id )
{
    memset( client_counters, 0, sizeof( *client_counters ) );
    rocketnet_client_protocol_init( client, client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, client_id, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    rocketnet_check( rocketnet_test_pump( test, client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
}

// a payload of one plain unreliable message leaves in the SINGLE form and reads as the same message; two records, or one
// of another code, keep the RECORDS form to the byte

void rocketnet_test_message_shortest_form()
{
    struct rocketnet_message_limits_t limits = {};
    limits.enabled_codes = ( 1u << ROCKETNET_MESSAGE_CODE_UNRELIABLE ) | ( 1u << ROCKETNET_MESSAGE_CODE_UNRELIABLE_SEQUENCED );
    limits.max_message_bytes = ROCKETNET_MESSAGE_SINGLE_BYTES;
    limits.num_channels = 2;

    uint8_t message[ROCKETNET_MESSAGE_SINGLE_BYTES];
    for ( int i = 0; i < (int) sizeof( message ); i++ )
    {
        message[i] = (uint8_t) ( i * 7 + 1 );
    }

    const int sizes[] = { 1, 2, 3, 4, 100, ROCKETNET_MESSAGE_SINGLE_BYTES - ROCKETNET_MESSAGE_RECORD_FIXED_BYTES };
    for ( int bytes : sizes )
    {
        for ( int kind = 0; kind < 3; kind++ )
        {
            if ( kind && bytes > 100 )
            {
                continue;
            }
            uint8_t payload[2][ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
            int length[2];
            for ( int form = 0; form < 2; form++ )
            {
                struct rocketnet_message_writer_t writer;
                rocketnet_message_writer_begin( &writer, payload[form], ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
                struct rocketnet_message_record_t record = {};
                record.code = kind == 1 ? ROCKETNET_MESSAGE_CODE_UNRELIABLE_SEQUENCED : ROCKETNET_MESSAGE_CODE_UNRELIABLE;
                record.data = message;
                record.bytes = bytes;
                rocketnet_check( rocketnet_message_writer_add( &writer, &record ) );
                if ( kind == 2 )
                {
                    rocketnet_check( rocketnet_message_writer_add( &writer, &record ) );
                }
                length[form] = form ? rocketnet_message_writer_finish_shortest( &writer ) : rocketnet_message_writer_finish( &writer );
            }
            if ( kind )
            {
                rocketnet_check( length[0] == length[1] && memcmp( payload[0], payload[1], (size_t) length[0] ) == 0 );
                continue;
            }
            rocketnet_check( length[1] == bytes + 1 && length[1] == length[0] - ROCKETNET_MESSAGE_RECORD_FIXED_BYTES );
            struct rocketnet_message_reader_t reader;
            struct rocketnet_message_record_t record;
            rocketnet_check( rocketnet_message_reader_begin( &reader, payload[1], length[1], &limits ) == ROCKETNET_MESSAGE_VIOLATION_NONE );
            rocketnet_check( rocketnet_message_reader_next( &reader, &record ) );
            rocketnet_check( record.code == ROCKETNET_MESSAGE_CODE_UNRELIABLE && (int) record.bytes == bytes && memcmp( record.data, message, (size_t) bytes ) == 0 );
            rocketnet_check( !rocketnet_message_reader_next( &reader, &record ) );
        }
    }
}

void rocketnet_test_ack_debt()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0xDEB7ULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 200 );
    test.server.acks->endpoints[0].ack_debt = 0;

    // --- the server side: eliciting packets received with nothing sent
    // back arm the debt, and one eliciting packet makes exactly one type 8 due ---

    const uint8_t data[4] = { 1, 2, 3, 4 };

    // At a threshold of 1 the two "threshold - 1" loops below run no times:
    // the "below the threshold" state is zero eliciting packets, which the
    // first "not due" check covers. A threshold above 1 brings the loops to
    // life and needs its own below-threshold case: this assert says so.

    static_assert( ROCKETNET_ACK_DEBT_THRESHOLD == 1, "test_ack_debt: a threshold above 1 needs a case with eliciting packets below it" );

    for ( int i = 0; i < ROCKETNET_ACK_DEBT_THRESHOLD - 1; i++ )
    {
        time += ROCKETNET_TIME_MS( 1 );
        int bytes = rocketnet_client_protocol_write_payload( &client, data, 4, time, packet );
        rocketnet_check( bytes > 0 );
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    }

    // no eliciting packet: not due

    rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, packet ) == 0 );

    // one eliciting packet: the standalone ack goes out, and the debt resets

    time += ROCKETNET_TIME_MS( 1 );
    int bytes = rocketnet_client_protocol_write_payload( &client, data, 4, time, packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );

    uint8_t ack_packet[ROCKETNET_RECEIVE_CEILING];
    int ack_bytes = rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, ack_packet );
    rocketnet_check( ack_bytes >= ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );
    rocketnet_check( ack_packet[0] == ROCKETNET_CONNECTION_ACK_PACKET );
    rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, packet ) == 0 );

    // the client accepts it: positive path, both counters move

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, ack_packet, ack_bytes, time, payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED] == 1 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ACCEPTED] == 1 );

    uint8_t reset_ack_unused[ROCKETNET_RECEIVE_CEILING];

    // --- any sent block resets the debt: a keep-alive going out clears it ---
    //
    // The debt is made positive first (one eliciting packet: at threshold 1
    // a standalone ack is now due), so the keep-alive has a debt to clear.
    // Then no standalone ack is due: the keep-alive's block paid it.

    rocketnet_check( test.server.acks->endpoints[0].ack_debt == 0 );

    time += ROCKETNET_TIME_MS( 1 );
    bytes = rocketnet_client_protocol_write_payload( &client, data, 4, time, packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.server.acks->endpoints[0].ack_debt == ROCKETNET_ACK_DEBT_THRESHOLD );

    rocketnet_check( rocketnet_server_write_keep_alive( &test.server, 0, time, packet ) >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );

    rocketnet_check( test.server.acks->endpoints[0].ack_debt == 0 );
    rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, reset_ack_unused ) == 0 );

    // and the debt counts again from zero: one more eliciting packet makes
    // the standalone ack due

    time += ROCKETNET_TIME_MS( 1 );
    bytes = rocketnet_client_protocol_write_payload( &client, data, 4, time, packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    uint8_t reset_ack[ROCKETNET_RECEIVE_CEILING];
    rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, reset_ack ) >= ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );

    // --- the client side: one keep-alive makes an ack due on the next
    // protocol update, outside the scheduled send rate ---

    rocketnet_time_t client_time = client.last_send_time + ROCKETNET_TIME_MS( 20 );      // inside the rate gate: no scheduled send is due

    for ( int i = 0; i < ROCKETNET_ACK_DEBT_THRESHOLD; i++ )
    {
        int ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, time, packet );
        rocketnet_check( ka_bytes >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
        rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, client_time, payload, sizeof( payload ), &payload_bytes ) );
    }

    int out_bytes = 0;
    rocketnet_client_protocol_update( &client, client_time, packet, &out_bytes );
    rocketnet_check( out_bytes >= ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );
    rocketnet_check( packet[0] == ROCKETNET_CONNECTION_ACK_PACKET );

    // the server accepts it, and it acknowledged the keep-alives just
    // received -- the block is built from everything opened

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, out_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_RECEIVED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_ACCEPTED] == 1 );

    // and the debt is spent: the next gated update emits nothing

    out_bytes = 12345;
    rocketnet_client_protocol_update( &client, client_time + ROCKETNET_TIME_MS( 10 ), packet, &out_bytes );
    rocketnet_check( out_bytes == 0 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// TRANSPORT.md t13 state table, connected: "any session packet sent | stamp
// the send clock". A standalone ack is a session packet, so it stamps the
// client's send clock as a payload or a keep-alive does, and the scheduled
// keep-alive is due a whole interval after it, not after the last packet
// before it.
void rocketnet_test_client_standalone_ack_stamps_send_clock()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x5E17DULL );
    client.ack.ack_debt = 0;

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;

    const rocketnet_time_t interval = ROCKETNET_TIME_ONE / client.send_rate;
#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t ack_time = client.last_send_time + interval / 4;        // inside the rate gate: no scheduled send is due
#else // #if ROCKETNET_FIXED_POINT
    const double ack_time = client.last_send_time + 0.25 * interval;        // inside the rate gate: no scheduled send is due
#endif // #if ROCKETNET_FIXED_POINT

    for ( int i = 0; i < ROCKETNET_ACK_DEBT_THRESHOLD; i++ )
    {
        const int ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ack_time, packet );
        rocketnet_check( ka_bytes >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
        rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, ack_time, payload, sizeof( payload ), &payload_bytes ) );
    }

    int out_bytes = 0;
    rocketnet_client_protocol_update( &client, ack_time, packet, &out_bytes );
    rocketnet_check( out_bytes >= ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );
    rocketnet_check( packet[0] == ROCKETNET_CONNECTION_ACK_PACKET );
    rocketnet_check( client.last_send_time == ack_time );

    // one interval after the earlier packet, but not after the ack: nothing is due

    out_bytes = 12345;
#if ROCKETNET_FIXED_POINT
    rocketnet_client_protocol_update( &client, ack_time + interval * 85 / 100, packet, &out_bytes );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_client_protocol_update( &client, ack_time + 0.85 * interval, packet, &out_bytes );
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_check( out_bytes == 0 );

    // a whole interval after the ack: the keep-alive

    rocketnet_client_protocol_update( &client, ack_time + interval, packet, &out_bytes );
    rocketnet_check( out_bytes >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
    rocketnet_check( packet[0] == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_ack_non_elicitation()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0xE11C17ULL );
    client.ack.ack_debt = 0;
    test.server.acks->endpoints[0].ack_debt = 0;

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    // Type 8 never elicits. Even when an ack is due after one other packet,
    // a flood of type 8 packets adds no debt and cannot start an ack loop.

    struct rocketnet_encryption_mapping_t * mapping =
        rocketnet_encryption_map_entry( test.server.encryption_map,
                                        rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) );
    rocketnet_check( mapping );

    rocketnet_time_t client_time = client.last_send_time + ROCKETNET_TIME_MS( 20 );      // inside the rate gate

    for ( int i = 0; i < 2 * ROCKETNET_ACK_DEBT_THRESHOLD; i++ )
    {
        int bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_ACK_PACKET,
                                                                mapping->send_sequence_session + (uint64_t) i,
                                                                NULL, 0, client.connection_salt,
                                                                mapping->keys.session_server_to_client );
        rocketnet_check( bytes == ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );
        rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, client_time, payload, sizeof( payload ), &payload_bytes ) );
    }

    mapping->send_sequence_session += (uint64_t) ( 2 * ROCKETNET_ACK_DEBT_THRESHOLD );     // the hand-built packets spent these
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ACCEPTED] == (uint64_t) ( 2 * ROCKETNET_ACK_DEBT_THRESHOLD ) );

    int out_bytes = 12345;
    rocketnet_client_protocol_update( &client, client_time, packet, &out_bytes );
    rocketnet_check( out_bytes == 0 );

    // the mirror at the server: type 8 packets never create server ack debt

    for ( int i = 0; i < 2 * ROCKETNET_ACK_DEBT_THRESHOLD; i++ )
    {
        int bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_ACK_PACKET,
                                                                client.send_sequence_session + (uint64_t) i,
                                                                NULL, 0, client.connection_salt,
                                                                client.keys.session_client_to_server );
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, client_time, response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    }

    client.send_sequence_session += (uint64_t) ( 2 * ROCKETNET_ACK_DEBT_THRESHOLD );        // the hand-built packets spent these
    rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, client_time, packet ) == 0 );

    // and a balanced idle connection sends no ack in response to an ack: both
    // ends exchange keep-alives, and each eliciting keep-alive may receive one
    // standalone ack on the next update. Time continues from the connection's
    // own clock so neither
    // end's idle timeout fires.

    rocketnet_time_t time = client_time;
    for ( int step = 0; step < 3000; step++ )
    {
        time += ROCKETNET_TIME_MS( 10 );
        int bytes = 0;
        rocketnet_client_protocol_update( &client, time, packet, &bytes );
        if ( bytes > 0 )
        {
            rocketnet_check( packet[0] == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET || packet[0] == ROCKETNET_CONNECTION_ACK_PACKET );
            rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                                       ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                       payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
        }

        bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, time, packet );
        if ( bytes == 0 )
        {
            bytes = rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, packet );
        }
        if ( bytes > 0 )
        {
            rocketnet_check( packet[0] == ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET || packet[0] == ROCKETNET_CONNECTION_ACK_PACKET );
            rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) );
        }
    }

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_ack_replay_protection()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x8E91A4ULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    // the standalone ack rides the session sequence space and replay
    // protection applies: the first copy is accepted, the byte-identical
    // replay is refused before the open

    int bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_ACK_PACKET,
                                                            client.send_sequence_session, NULL, 0,
                                                            client.connection_salt,
                                                            client.keys.session_client_to_server );
    client.send_sequence_session++;
    rocketnet_check( bytes == ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 200 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_RECEIVED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_ACCEPTED] == 1 );

    // NEGATIVE: the replay -- the arrival counts, the refusal names replay

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_RECEIVED] == 2 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_ALREADY_RECEIVED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_ACCEPTED] == 1 );

    // and at the client, the same discipline

    struct rocketnet_encryption_mapping_t * mapping =
        rocketnet_encryption_map_entry( test.server.encryption_map,
                                        rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) );
    rocketnet_check( mapping );

    bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_ACK_PACKET,
                                                        mapping->send_sequence_session, NULL, 0,
                                                        client.connection_salt,
                                                        mapping->keys.session_server_to_client );
    mapping->send_sequence_session++;

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 200200 ), payload, sizeof( payload ), &payload_bytes ) );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED] == 1 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ACCEPTED] == 1 );

    // NEGATIVE: the replay at the client

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 200300 ), payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED] == 2 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ALREADY_RECEIVED] == 1 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_ACCEPTED] == 1 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// seals a session packet whose plaintext is exactly the given bytes -- for
// crafting malformed ack blocks that still open authentically

static int rocketnet_test_write_raw_session_packet( uint8_t * packet, uint8_t packet_type, uint64_t sequence,
                                                    const uint8_t * plaintext, int plaintext_bytes,
                                                    const uint8_t * salt, const uint8_t * key )
{
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    return rocketnet_write_sealed_packet( packet, packet_type, tag, sequence, NULL,
                                          plaintext, plaintext_bytes,
                                          ROCKETNET_TEST_PROTOCOL_ID, salt, NULL, key );
}

void rocketnet_test_ack_bad_block_refusals()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0xBADB1ULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    uint8_t plaintext[64];
    uint8_t * p;
    int bytes;

    // NEGATIVE: a keep-alive whose block declares first range length zero
    // with largest nonzero refuses the whole packet as BAD_ACK_BLOCK; the
    // type data behind it is never examined

    p = plaintext;
    rocketnet_write_uint32( &p, 5 );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, 0 );
    rocketnet_write_uint32( &p, 0 );
    rocketnet_write_uint32( &p, 4 );
    uint64_t sequence = client.send_sequence_session++;
    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, sequence,
                                                     plaintext, 15, client.connection_salt, client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 200 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_RECEIVED] >= 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_BAD_ACK_BLOCK] == 1 );

    // the refusal had no effect beyond its replay-window mark: the same
    // sequence again is refused as already received, per the reading order

    bytes = rocketnet_test_write_session_packet_salted( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, sequence,
                                                        plaintext + 7, 8, client.connection_salt,
                                                        client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 200 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_ALREADY_RECEIVED] == 1 );

    // NEGATIVE: a payload whose block geometry exceeds the opened size

    p = plaintext;
    rocketnet_write_uint32( &p, 0 );
    rocketnet_write_uint8( &p, 200 );                   // declares 807 bytes of block in a tiny packet
    rocketnet_write_uint16( &p, 0 );
    plaintext[7] = 0x55;
    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_PAYLOAD_PACKET, client.send_sequence_session++,
                                                     plaintext, 8, client.connection_salt, client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200100 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_PAYLOAD_BAD_ACK_BLOCK] == 1 );
    rocketnet_check( payload_bytes == 0 );

    // NEGATIVE: a disconnect with a zero gap entry refuses -- and does NOT
    // disconnect the client

    p = plaintext;
    rocketnet_write_uint32( &p, 100 );
    rocketnet_write_uint8( &p, 1 );
    rocketnet_write_uint16( &p, 10 );
    rocketnet_write_uint16( &p, 0 );
    rocketnet_write_uint16( &p, 5 );

    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_DISCONNECT_PACKET, client.send_sequence_session++,
                                                     plaintext, 11, client.connection_salt, client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200200 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_DISCONNECT_BAD_ACK_BLOCK] == 1 );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    // NEGATIVE: a standalone ack whose walk goes out of bounds

    p = plaintext;
    rocketnet_write_uint32( &p, 100 );
    rocketnet_write_uint8( &p, 1 );
    rocketnet_write_uint16( &p, 10 );
    rocketnet_write_uint16( &p, 50 );
    rocketnet_write_uint16( &p, 60 );                   // 10 + 50 + 60 > 100

    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_ACK_PACKET, client.send_sequence_session++,
                                                     plaintext, 11, client.connection_salt, client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200300 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_RECEIVED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_BAD_ACK_BLOCK] == 1 );

    // NEGATIVE: a VALID block behind a wrong opened size is NOT applied --
    // delivery information waits for both checks, so the named sequence
    // stays unacknowledged, nothing surfaces, and the packet has no effect
    // beyond its replay-window mark: the idle timeout is not refreshed
    {
        struct rocketnet_encryption_mapping_t * m =
            rocketnet_encryption_map_entry( test.server.encryption_map,
                                            rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) );
        rocketnet_check( m );

        uint64_t target_sequence = m->send_sequence_session;
        rocketnet_check( rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_MS( 200350 ), packet ) >= ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES );
        rocketnet_check( !test.server.acks->endpoints[0].sent[target_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );

        p = plaintext;
        rocketnet_write_uint32( &p, (uint32_t) ( target_sequence & 0xFFFFFFFF ) );      // a valid block acking the keep-alive just sent
        rocketnet_write_uint8( &p, 0 );
        rocketnet_write_uint16( &p, 1 );
        memset( p, 0x77, 9 );                                                           // nine bytes where the keep-alive fields want eight

        rocketnet_time_t last_receive_before = m->control->last_receive_time;
        int num_acked_before = test.server.acks->num_acked;

        bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, client.send_sequence_session++,
                                                         plaintext, 16, client.connection_salt, client.keys.session_client_to_server );
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200360 ), response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_WRONG_OPENED_SIZE] == 1 );
        rocketnet_check( !test.server.acks->endpoints[0].sent[target_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );
        rocketnet_check( test.server.acks->num_acked == num_acked_before );
        rocketnet_check( m->control->last_receive_time == last_receive_before );

        // the same block behind the right size applies: the withholding was
        // the size gate, not the block

        uint8_t keep_alive_fields[8] = { 0 };
        memcpy( plaintext + 7, keep_alive_fields, 8 );
        bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, client.send_sequence_session++,
                                                         plaintext, 15, client.connection_salt, client.keys.session_client_to_server );
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200370 ), response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
        rocketnet_check( test.server.acks->endpoints[0].sent[target_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );
        rocketnet_check( m->control->last_receive_time == ROCKETNET_TIME_MS( 200370 ) );
    }

    // NEGATIVE: below the type's wire floor is WRONG_SIZE, never a later
    // refusal -- one byte under each session floor, with a real prefilter

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    struct
    {
        uint8_t packet_type;
        int floor;
        int received_counter;
        int wrong_size_counter;
    } floors[4] = {
        { ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES,
          ROCKETNET_COUNTER_KEEP_ALIVE_RECEIVED, ROCKETNET_COUNTER_KEEP_ALIVE_WRONG_SIZE },
        { ROCKETNET_CONNECTION_PAYLOAD_PACKET, ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES,
          ROCKETNET_COUNTER_PAYLOAD_RECEIVED, ROCKETNET_COUNTER_PAYLOAD_WRONG_SIZE },
        { ROCKETNET_CONNECTION_DISCONNECT_PACKET, ROCKETNET_CONNECTION_DISCONNECT_MIN_WIRE_BYTES,
          ROCKETNET_COUNTER_DISCONNECT_RECEIVED, ROCKETNET_COUNTER_DISCONNECT_WRONG_SIZE },
        { ROCKETNET_CONNECTION_ACK_PACKET, ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES,
          ROCKETNET_COUNTER_ACK_RECEIVED, ROCKETNET_COUNTER_ACK_WRONG_SIZE },
    };

    for ( int i = 0; i < 4; i++ )
    {
        memset( packet, 0, sizeof( packet ) );
        p = packet;
        rocketnet_write_prefilter_header( &p, floors[i].packet_type, tag );
        uint64_t received_before = test.counters.values[floors[i].received_counter];
        rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, floors[i].floor - 1,
                                                                   ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200400 ), response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( test.counters.values[floors[i].received_counter] == received_before + 1 );
        rocketnet_check( test.counters.values[floors[i].wrong_size_counter] == 1 );
    }

    // NEGATIVE: the first reserved type, at a session packet's size, is the
    // reserved drop before any session check sequence runs

    memset( packet, 0, sizeof( packet ) );
    p = packet;
    rocketnet_write_prefilter_header( &p, ROCKETNET_FIRST_RESERVED_PACKET_TYPE, tag );
    const uint64_t reserved_before = test.counters.values[ROCKETNET_COUNTER_RESERVED_TYPE];
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, ROCKETNET_CONNECTION_PAYLOAD_MIN_WIRE_BYTES,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200500 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_RESERVED_TYPE] == reserved_before + 1 );

    // the ACK_UNKNOWN_SEQUENCE side counter: a keep-alive whose valid block
    // acknowledges sequences this server never sent is still accepted --
    // the packet succeeds, the side counter records the hostile claims

    struct rocketnet_encryption_mapping_t * mapping =
        rocketnet_encryption_map_entry( test.server.encryption_map,
                                        rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) );
    uint64_t claim = mapping->send_sequence_session - 1 + 40;       // 40 sequences beyond anything sent
    p = plaintext;
    rocketnet_write_uint32( &p, (uint32_t) ( claim & 0xFFFFFFFF ) );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, 40 );
    rocketnet_write_uint32( &p, 0 );
    rocketnet_write_uint32( &p, 4 );
    uint64_t accepted_before = test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_ACCEPTED];
    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, client.send_sequence_session++,
                                                     plaintext, 15, client.connection_salt, client.keys.session_client_to_server );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200600 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_KEEP_ALIVE_ACCEPTED] == accepted_before + 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_UNKNOWN_SEQUENCE] >= 40 );

    // the client-side mirrors: a bad block and a floor refusal, both
    // counted in the client's own families

    struct rocketnet_encryption_mapping_t * m = mapping;
    p = plaintext;
    rocketnet_write_uint32( &p, 5 );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, 0 );                    // first range length zero, largest nonzero

    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_ACK_PACKET, m->send_sequence_session++,
                                                     plaintext, 7, client.connection_salt, m->keys.session_server_to_client );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_SECONDS( 210 ), payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED] == 1 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_BAD_ACK_BLOCK] == 1 );

    memset( packet, 0, sizeof( packet ) );
    p = packet;
    rocketnet_write_prefilter_header( &p, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, tag );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ROCKETNET_CONNECTION_KEEP_ALIVE_MIN_WIRE_BYTES - 1, ROCKETNET_TIME_MS( 210100 ), payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_SIZE] == 1 );

    // and the client's wrong opened size: a valid fresh block behind nine
    // bytes where the keep-alive fields want eight

    p = plaintext;
    memset( p, 0, 7 );
    memset( p + 7, 0x77, 9 );

    bytes = rocketnet_test_write_raw_session_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, m->send_sequence_session++,
                                                     plaintext, 16, client.connection_salt, m->keys.session_server_to_client );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 210200 ), payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_RECEIVED] >= 1 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE] == 1 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_ack_asymmetric_rate()
{
    // The asymmetric case the standalone ack exists for: a fast sender
    // against a slow return path. The client sends a full debt threshold of
    // payloads per round; the server's only traffic back is the one type 8
    // the threshold obliges -- a 64:1 rate asymmetry -- and every packet id
    // the client sent is surfaced acknowledged exactly once. There is no
    // structural packets-per-second cap: the block widens with loss, not
    // with rate, and the standalone ack supplies return capacity whenever
    // the traffic itself does not.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0xA5F31ULL );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    const int num_rounds = 30;
    const int sends_per_round = ROCKETNET_ACK_DEBT_THRESHOLD;
    const int total_sends = num_rounds * sends_per_round;

    uint8_t * acked_seen = (uint8_t *) rocketnet_malloc( NULL, (size_t) total_sends );
    rocketnet_check( acked_seen );
    memset( acked_seen, 0, (size_t) total_sends );

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 200 );
    uint64_t next_packet_id = 1;
    int total_acked = 0;

    client.num_acked = 0;

    for ( int round = 0; round < num_rounds; round++ )
    {
        for ( int i = 0; i < sends_per_round; i++ )
        {
            time += ROCKETNET_TIME_US( 200 );                                 // 5000 packets per second

            uint64_t sequence = 0;
            rocketnet_check( rocketnet_client_protocol_start_payload( &client, &sequence ) );

            alignas( 16 ) uint8_t frame[ROCKETNET_FRAME_STRIDE];
            const uint8_t bytes_out[4] = { 0xAA, 0xBB, 0xCC, 0xDD };
            memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, bytes_out, 4 );

            int wire_bytes = rocketnet_client_protocol_seal_payload_frame( &client, sequence, next_packet_id++, frame, 4, time );
            rocketnet_check( wire_bytes > 0 );

            rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, frame, wire_bytes,
                                                                       ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                       payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
        }

        // the slow return path: the debt threshold fires exactly one
        // standalone ack for the round

        uint8_t ack_packet[ROCKETNET_RECEIVE_CEILING];
        int ack_bytes = rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, ack_packet );
        rocketnet_check( ack_bytes >= ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES );
        rocketnet_check( rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, ack_packet ) == 0 );

        rocketnet_check( rocketnet_client_protocol_process_packet( &client, ack_packet, ack_bytes, time, payload, sizeof( payload ), &payload_bytes ) );

        // drain the batch: every id surfaced once, none invented

        for ( int i = 0; i < client.num_acked; i++ )
        {
            uint64_t id = client.acked_packet_ids[i];
            rocketnet_check( id >= 1 && id <= (uint64_t) total_sends );
            rocketnet_check( !acked_seen[id - 1] );
            acked_seen[id - 1] = 1;
            total_acked++;
        }

        client.num_acked = 0;
    }

    // complete notification: every packet sent was acknowledged

    rocketnet_check( total_acked == total_sends );
    for ( int i = 0; i < total_sends; i++ )
    {
        rocketnet_check( acked_seen[i] );
    }
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACK_UNKNOWN_SEQUENCE] == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_ACKED_BATCH_FULL] == 0 );

    // No elapsed time or return traffic while more than two complete history
    // windows are sent. Both directions must keep transmitting on overflow;
    // one later ACK surfaces exactly the still-retained application IDs.

    for ( int direction = 0; direction < 2; ++direction )
    {
        client.num_acked = 0;
        test.server.acks->num_acked = 0;
        const int burst = 2 * ROCKETNET_SENT_PACKET_BUFFER_SIZE;
        for ( int i = 0; i < burst; ++i )
        {
            uint64_t sequence = 0;
            alignas( 16 ) uint8_t frame[ROCKETNET_FRAME_STRIDE]{};
            int bytes = 0;
            if ( direction == 0 )
            {
                rocketnet_check( rocketnet_client_protocol_start_payload( &client, &sequence ) );

                bytes = rocketnet_client_protocol_seal_payload_frame( &client, sequence, (uint64_t) ( 100000 + i ), frame, 4, time );
                rocketnet_check( bytes > 0 );
                rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                                           frame, bytes, ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                           payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
            }
            else
            {
                rocketnet_address_t to;
                rocketnet_check( rocketnet_server_protocol_start_payload( &test.server, 0, &to, &sequence ) );

                bytes = rocketnet_server_protocol_seal_payload_frame( &test.server, 0, sequence, (uint64_t) ( 200000 + i ), frame, 4, time );
                rocketnet_check( bytes > 0 );
                rocketnet_check( rocketnet_client_protocol_process_packet( &client, frame, bytes, time, payload, sizeof( payload ), &payload_bytes ) );
            }
        }

        uint8_t ack[ROCKETNET_RECEIVE_CEILING];
        int bytes = 0;
        const uint64_t * ids = NULL;
        int count = 0;
        if ( direction == 0 )
        {
            bytes = rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time + ROCKETNET_TIME_MS( 10 ), ack );
            rocketnet_check( bytes > 0 );
            rocketnet_check( rocketnet_client_protocol_process_packet( &client, ack, bytes, time + ROCKETNET_TIME_MS( 10 ), payload, sizeof( payload ), &payload_bytes ) );
            ids = client.acked_packet_ids;
            count = client.num_acked;
            rocketnet_check( client_counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] > 0 );
        }
        else
        {
            rocketnet_client_protocol_update( &client, time + ROCKETNET_TIME_MS( 20 ), ack, &bytes );
            rocketnet_check( bytes > 0 );
            rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                                       ack, bytes, ROCKETNET_TEST_CREATE_TS, time + ROCKETNET_TIME_MS( 20 ), response, &response_bytes,
                                                                       payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
            ids = test.server.acks->acked_packet_ids;
            count = test.server.acks->num_acked;
            rocketnet_check( test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] > 0 );
        }

        rocketnet_check( count == ROCKETNET_SENT_PACKET_BUFFER_SIZE );
        for ( int i = 0; i < count; ++i )
        {
            rocketnet_check( ids[i] == (uint64_t) ( 100000 * ( direction + 1 ) + burst - 1 - i ) );
        }
    }

    rocketnet_free( NULL, acked_seen );
    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// --- the send history on a lossy, long path ---

// A fake path with a fixed one-way delay: sealed packets are copied in and
// released once the test clock reaches write time plus delay. No sockets and
// no real time; the test advances the clock itself.

#define ROCKETNET_TEST_DELAY_QUEUE_SLOTS    256

struct rocketnet_test_delayed_packet_t
{
    rocketnet_time_t release_time;
    int bytes;
    uint8_t data[ROCKETNET_RECEIVE_CEILING];
};

struct rocketnet_test_delay_queue_t
{
    int head;
    int count;
    struct rocketnet_test_delayed_packet_t packets[ROCKETNET_TEST_DELAY_QUEUE_SLOTS];
};

static void rocketnet_test_delay_queue_push( struct rocketnet_test_delay_queue_t * queue, rocketnet_time_t release_time,
                                             const uint8_t * data, int bytes )
{
    rocketnet_check( queue->count < ROCKETNET_TEST_DELAY_QUEUE_SLOTS );
    rocketnet_check( bytes > 0 && bytes <= ROCKETNET_RECEIVE_CEILING );

    struct rocketnet_test_delayed_packet_t * packet = &queue->packets[( queue->head + queue->count ) % ROCKETNET_TEST_DELAY_QUEUE_SLOTS];
    packet->release_time = release_time;
    packet->bytes = bytes;
    memcpy( packet->data, data, (size_t) bytes );
    queue->count++;
}

// pops the oldest packet whose release time has come; the queue is a fifo
// because the delay is fixed

static struct rocketnet_test_delayed_packet_t * rocketnet_test_delay_queue_pop_due( struct rocketnet_test_delay_queue_t * queue, rocketnet_time_t now )
{
    if ( queue->count == 0 || queue->packets[queue->head].release_time > now )
    {
        return NULL;
    }
    struct rocketnet_test_delayed_packet_t * packet = &queue->packets[queue->head];
    queue->head = ( queue->head + 1 ) % ROCKETNET_TEST_DELAY_QUEUE_SLOTS;
    queue->count--;

    return packet;
}

// the connected pair behind the fake path: the server sends one payload per
// step toward the client, a packet is lost on the path when the caller says
// so, the client's own sends (the acks ride them) return over the same
// delay. step() advances the test clock by 10 ms.

#if ROCKETNET_FIXED_POINT
#define ROCKETNET_TEST_PATH_STEP_SECONDS    ROCKETNET_TIME_MS( 10 )
#else // #if ROCKETNET_FIXED_POINT
#define ROCKETNET_TEST_PATH_STEP_SECONDS    0.010
#endif // #if ROCKETNET_FIXED_POINT
#define ROCKETNET_TEST_PATH_DELAY_SECONDS   ROCKETNET_TIME_MS( 78 )

struct rocketnet_test_lossy_path_t
{
    struct rocketnet_test_server_t test;
    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    struct rocketnet_test_delay_queue_t * to_client;
    struct rocketnet_test_delay_queue_t * to_server;
    rocketnet_time_t time;
    uint64_t next_packet_id;
    uint64_t last_sequence;                         // the session sequence of the latest server payload
    uint64_t num_sent;
    uint64_t num_dropped;
    uint64_t num_delivered;
    uint64_t dropped_sequences[512];                // the sequences lost on the path, oldest first
    uint8_t held[ROCKETNET_RECEIVE_CEILING];        // a packet held back, released late by release_held
    int held_bytes;
};

#define ROCKETNET_TEST_PATH_CARRY   0               // the packet crosses the path
#define ROCKETNET_TEST_PATH_LOSE    1               // the packet is lost on the path
#define ROCKETNET_TEST_PATH_HOLD    2               // the packet is held back and released late

static void rocketnet_test_lossy_path_setup( struct rocketnet_test_lossy_path_t * path, uint64_t client_id )
{
    memset( path, 0, sizeof( *path ) );
    rocketnet_test_server_setup( &path->test );
    rocketnet_test_ack_connect( &path->test, &path->client, &path->client_counters, client_id );

    path->to_client = (struct rocketnet_test_delay_queue_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_test_delay_queue_t ) );
    path->to_server = (struct rocketnet_test_delay_queue_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_test_delay_queue_t ) );
    rocketnet_check( path->to_client && path->to_server );

    memset( path->to_client, 0, sizeof( struct rocketnet_test_delay_queue_t ) );
    memset( path->to_server, 0, sizeof( struct rocketnet_test_delay_queue_t ) );

    path->time = ROCKETNET_TIME_SECONDS( 101 );
    path->next_packet_id = 1;
}

static void rocketnet_test_lossy_path_teardown( struct rocketnet_test_lossy_path_t * path )
{
    rocketnet_free( NULL, path->to_client );
    rocketnet_free( NULL, path->to_server );
    rocketnet_test_server_teardown( &path->test );
}

// one step: release what is due on both directions, let the client send if
// it is due, then (when send_payload) the server seals one payload and the
// path either carries it or loses it. returns the sequence sealed, or zero

static uint64_t rocketnet_test_lossy_path_step( struct rocketnet_test_lossy_path_t * path, int send_payload, int fate )
{
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    path->time += ROCKETNET_TEST_PATH_STEP_SECONDS;
    const rocketnet_time_t time = path->time;

    while ( struct rocketnet_test_delayed_packet_t * due = rocketnet_test_delay_queue_pop_due( path->to_client, time ) )
    {
        rocketnet_client_protocol_process_packet( &path->client, due->data, due->bytes, time, payload, sizeof( payload ), &payload_bytes );
        path->num_delivered++;
    }

    while ( struct rocketnet_test_delayed_packet_t * due = rocketnet_test_delay_queue_pop_due( path->to_server, time ) )
    {
        rocketnet_server_protocol_process_packet( &path->test.server, &path->test.client_address, due->data, due->bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );
    }

    uint8_t client_packet[ROCKETNET_RECEIVE_CEILING];
    int client_packet_bytes = 0;
    rocketnet_client_protocol_update( &path->client, time, client_packet, &client_packet_bytes );
    rocketnet_check( path->client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    if ( client_packet_bytes > 0 )
    {
        rocketnet_test_delay_queue_push( path->to_server, time + ROCKETNET_TEST_PATH_DELAY_SECONDS, client_packet, client_packet_bytes );
    }

    if ( !send_payload )
    {
        return 0;
    }

    rocketnet_address_t to;
    uint64_t sequence = 0;
    rocketnet_check( rocketnet_server_protocol_start_payload( &path->test.server, 0, &to, &sequence ) );

    alignas( 16 ) uint8_t frame[ROCKETNET_FRAME_STRIDE]{};
    int bytes = rocketnet_server_protocol_seal_payload_frame( &path->test.server, 0, sequence, path->next_packet_id++, frame, 4, time );
    rocketnet_check( bytes > 0 );
    path->num_sent++;
    path->last_sequence = sequence;

    if ( fate == ROCKETNET_TEST_PATH_LOSE )
    {
        rocketnet_check( path->num_dropped < 512 );
        path->dropped_sequences[path->num_dropped++] = sequence;
    }
    else if ( fate == ROCKETNET_TEST_PATH_HOLD )
    {
        rocketnet_check( path->held_bytes == 0 );
        memcpy( path->held, frame, (size_t) bytes );
        path->held_bytes = bytes;
    }
    else
    {
        rocketnet_test_delay_queue_push( path->to_client, time + ROCKETNET_TEST_PATH_DELAY_SECONDS, frame, bytes );
    }

    return sequence;
}

// the held packet crosses the path now, one delay from this step

static void rocketnet_test_lossy_path_release_held( struct rocketnet_test_lossy_path_t * path )
{
    rocketnet_check( path->held_bytes > 0 );
    rocketnet_test_delay_queue_push( path->to_client, path->time + ROCKETNET_TEST_PATH_DELAY_SECONDS, path->held, path->held_bytes );
    path->held_bytes = 0;
}

void rocketnet_test_send_history_lossy_long_path()
{
    // The long, lossy path the transport is played over: a 156 ms round
    // trip (78 ms each way), one server payload every 10 ms for about three
    // laps of the sent history, every 100th payload lost on the path plus
    // one burst of three in a row, the client's acks returning over the same
    // delay. Every packet either arrives and is acknowledged within a round
    // trip or is lost for good: the history is never full of records whose
    // fate is unknown, so the overflow count (a refusal of history) stays
    // zero on this healthy path, while path loss is its own count.

    struct rocketnet_test_lossy_path_t * path = (struct rocketnet_test_lossy_path_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_test_lossy_path_t ) );
    rocketnet_check( path );
    rocketnet_test_lossy_path_setup( path, 0x11057ULL );

    // about three laps of the history: 12000 payloads, every 100th lost, at
    // the default 4096; a larger history spaces both by the same factor, so
    // the losses and the laps stay the same

    const int lap_scale = ROCKETNET_SENT_PACKET_BUFFER_SIZE / 4096;
    const int total_payloads = 12000 * lap_scale;
    const int burst_start = 6000 * lap_scale;
    const int loss_period = 100 * lap_scale;

    for ( int i = 0; i < total_payloads; i++ )
    {
        const int lose = ( i % loss_period ) == loss_period - 1 || ( i >= burst_start && i < burst_start + 3 );
        rocketnet_test_lossy_path_step( path, 1, lose ? ROCKETNET_TEST_PATH_LOSE : ROCKETNET_TEST_PATH_CARRY );
    }

    // let the last round trip complete

    for ( int i = 0; i < 40; i++ )
    {
        rocketnet_test_lossy_path_step( path, 0, ROCKETNET_TEST_PATH_CARRY );
    }

    rocketnet_check( path->num_sent == (uint64_t) total_payloads );
    rocketnet_check( path->num_dropped == 123 );
    rocketnet_check( path->num_delivered == path->num_sent - path->num_dropped );

    // every lost sequence a full lap behind the newest send has been
    // evicted, and each of those is a known path loss: counted lost, and
    // the history refused nothing

    const uint64_t newest = path->test.server.acks->endpoints[0].highest_sequence;
    uint64_t expected_lost = 0;
    for ( uint64_t i = 0; i < path->num_dropped; i++ )
    {
        if ( path->dropped_sequences[i] + ROCKETNET_SENT_PACKET_BUFFER_SIZE <= newest )
        {
            expected_lost++;
        }
    }

    rocketnet_check( expected_lost > 0 && expected_lost < path->num_dropped );

    // a passing test prints its name and nothing else; a failing one keeps
    // the counts that failed it

    if ( path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] != 0 ||
         path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST] != expected_lost )
    {
        printf( "send history lossy long path: sent %llu lost on path %llu evicted %llu SEND_HISTORY_OVERFLOW %llu SEND_HISTORY_LOST %llu\n",
                (unsigned long long) path->num_sent, (unsigned long long) path->num_dropped, (unsigned long long) expected_lost,
                (unsigned long long) path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW],
                (unsigned long long) path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST] );
    }

    rocketnet_check( path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] == 0 );
    rocketnet_check( path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST] == expected_lost );

    rocketnet_test_lossy_path_teardown( path );
    rocketnet_free( NULL, path );
}

void rocketnet_test_send_history_silent_receiver_overflows()
{
    // A receiver that never acknowledges: more than a full lap of sends with no
    // ack block coming back. Every eviction replaces a record whose fate is
    // unknown, so each one counts SEND_HISTORY_OVERFLOW, and none is a known
    // loss -- there is no later acknowledgment to say so. Every send is still
    // sealed.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x51137ULL );

    struct rocketnet_ack_endpoint_t * endpoint = &test.server.acks->endpoints[0];
    const uint64_t lost_before = test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST];
    const uint64_t overflow_before = test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW];

    const int num_sends = 2 * ROCKETNET_SENT_PACKET_BUFFER_SIZE + 500;
    uint64_t expected_overflow = 0;
    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 200 );

    for ( int i = 0; i < num_sends; i++ )
    {
        time += ROCKETNET_TIME_MS( 10 );
        rocketnet_address_t to;
        uint64_t sequence = 0;
        rocketnet_check( rocketnet_server_protocol_start_payload( &test.server, 0, &to, &sequence ) );

        // the record this send replaces, read before the send: unacknowledged
        // and no acknowledgment above it is an eviction of unknown fate

        const uint64_t replaced_slot = sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE;
        const struct rocketnet_sent_packet_record_t * replaced = &endpoint->sent[replaced_slot];
        const bool replaced_written = ( endpoint->sent_written[replaced_slot >> 6] >> ( replaced_slot & 63 ) ) & 1;
        if ( replaced_written && replaced->sequence && !replaced->acked )
        {
            rocketnet_check( replaced->sequence + ROCKETNET_LOSS_PACKET_THRESHOLD > endpoint->largest_acked_sequence );
            expected_overflow++;
        }

        alignas( 16 ) uint8_t frame[ROCKETNET_FRAME_STRIDE]{};
        rocketnet_check( rocketnet_server_protocol_seal_payload_frame( &test.server, 0, sequence, 1 + (uint64_t) i, frame, 4, time ) > 0 );
    }

    rocketnet_check( expected_overflow >= (uint64_t) ( ROCKETNET_SENT_PACKET_BUFFER_SIZE + 400 ) );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] - overflow_before == expected_overflow );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST] == lost_before );
    rocketnet_check( lost_before == 0 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_send_history_late_ack_before_eviction()
{
    // A packet the receiver acknowledges late: it is past the loss threshold
    // (the receiver has acknowledged a sequence above it) and still unacked, so
    // it is a known loss in waiting -- then it arrives after all and is
    // acknowledged before its lap. Its eviction is a clean write: neither
    // lost nor overflow.

    struct rocketnet_test_lossy_path_t * path = (struct rocketnet_test_lossy_path_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_test_lossy_path_t ) );
    rocketnet_check( path );
    rocketnet_test_lossy_path_setup( path, 0x1A7E5ULL );

    const struct rocketnet_ack_endpoint_t * endpoint = &path->test.server.acks->endpoints[0];

    uint64_t late_sequence = 0;
    for ( int i = 0; i < 200; i++ )
    {
        const uint64_t sequence = rocketnet_test_lossy_path_step( path, 1, i == 5 ? ROCKETNET_TEST_PATH_HOLD : ROCKETNET_TEST_PATH_CARRY );
        if ( i == 5 )
        {
            late_sequence = sequence;
        }
    }

    for ( int i = 0; i < 40; i++ )
    {
        rocketnet_test_lossy_path_step( path, 0, ROCKETNET_TEST_PATH_CARRY );
    }

    // past the threshold, still unacknowledged, nothing counted yet

    const struct rocketnet_sent_packet_record_t * record = &endpoint->sent[late_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE];
    rocketnet_check( record->sequence == late_sequence );
    rocketnet_check( !record->acked );
    rocketnet_check( endpoint->largest_acked_sequence >= late_sequence + ROCKETNET_LOSS_PACKET_THRESHOLD );

    // it arrives, and the client's next ack block states it

    rocketnet_test_lossy_path_release_held( path );
    for ( int i = 0; i < 60; i++ )
    {
        rocketnet_test_lossy_path_step( path, 0, ROCKETNET_TEST_PATH_CARRY );
    }
    rocketnet_check( record->sequence == late_sequence );
    rocketnet_check( record->acked );

    // more than a lap of clean sends: the late packet's slot is rewritten

    for ( int i = 0; i < ROCKETNET_SENT_PACKET_BUFFER_SIZE + 500; i++ )
    {
        rocketnet_test_lossy_path_step( path, 1, ROCKETNET_TEST_PATH_CARRY );
    }
    rocketnet_check( record->sequence > late_sequence );

    rocketnet_check( path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW] == 0 );
    rocketnet_check( path->test.counters.values[ROCKETNET_COUNTER_SEND_HISTORY_LOST] == 0 );

    rocketnet_test_lossy_path_teardown( path );
    rocketnet_free( NULL, path );
}

void rocketnet_test_ack_rtt_freshness()
{
    // rtt rides the acks continuously: the handshake seeds it, and every
    // first ack of a sent sequence yields a fresh sample -- a faster path
    // shows up in the estimate instead of holding the handshake's number

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x877F4ULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    rocketnet_check( !client.ack.has_rtt_sample );

    // a slow round trip: sent at 200.0, the acknowledging block arrives at
    // 200.35 -- one sample of 350ms

    const uint8_t data[4] = { 9, 9, 9, 9 };
    int bytes = rocketnet_client_protocol_write_payload( &client, data, 4, ROCKETNET_TIME_SECONDS( 200 ), packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200350 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );

    int ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_MS( 200350 ), packet );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, ROCKETNET_TIME_MS( 200350 ), payload, sizeof( payload ), &payload_bytes ) );

    rocketnet_check( client.ack.has_rtt_sample );
    rocketnet_ack_endpoint_update_stats( &client.ack );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.ack.rtt > ROCKETNET_TIME_MS( 300 ) && client.ack.rtt < ROCKETNET_TIME_MS( 400 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( client.ack.rtt > 300.0f && client.ack.rtt < 400.0f );
#endif // #if ROCKETNET_FIXED_POINT

    // a faster path later refreshes the estimate down

    bytes = rocketnet_client_protocol_write_payload( &client, data, 4, ROCKETNET_TIME_SECONDS( 300 ), packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 300020 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );

    ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_MS( 300020 ), packet );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, ROCKETNET_TIME_MS( 300020 ), payload, sizeof( payload ), &payload_bytes ) );

    rocketnet_ack_endpoint_update_stats( &client.ack );
#if ROCKETNET_FIXED_POINT
    rocketnet_check( client.ack.rtt > ROCKETNET_TIME_MS( 15 ) && client.ack.rtt < ROCKETNET_TIME_MS( 25 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_check( client.ack.rtt > 15.0f && client.ack.rtt < 25.0f );
#endif // #if ROCKETNET_FIXED_POINT

    // the server samples from the client's blocks the same way: its
    // keep-alives were acknowledged by the client's traffic during the pump
    // and above, so its per-slot estimate is live too

    bytes = rocketnet_client_protocol_write_payload( &client, data, 4, ROCKETNET_TIME_MS( 300050 ), packet );
    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 300060 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( test.server.acks->endpoints[0].has_rtt_sample );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_ack_payload_seal_with_ranges()
{
    // The in-place payload seal's loss branch: when the block carries
    // ranges it exceeds the 7-byte minimum the frame reserves, and the
    // payload moves up inside the frame before sealing. A hole punched in
    // the receive state forces exactly that, at full payload capacity, and
    // the packet must still round-trip byte-exact with nothing written
    // outside its wire region.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x5B1F7ULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    struct rocketnet_encryption_mapping_t * mapping =
        rocketnet_encryption_map_entry( test.server.encryption_map,
                                        rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address ) );
    rocketnet_check( mapping );

    // punch the hole: a keep-alive, a burned server sequence, a keep-alive
    // -- the client's replay window now has a gap, so its next block
    // carries one range and is 11 bytes, not the minimum 7

    int ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_SECONDS( 200 ), packet );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, ROCKETNET_TIME_SECONDS( 200 ), payload, sizeof( payload ), &payload_bytes ) );

    uint64_t low_acked_sequence = mapping->send_sequence_session - 1;    // the keep-alive just opened

    mapping->send_sequence_session++;                                    // the hole: burned, never sent

    ka_bytes = rocketnet_server_write_keep_alive( &test.server, 0, ROCKETNET_TIME_MS( 200100 ), packet );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, ka_bytes, ROCKETNET_TIME_MS( 200100 ), payload, sizeof( payload ), &payload_bytes ) );

    uint64_t high_acked_sequence = mapping->send_sequence_session - 1;
    rocketnet_check( high_acked_sequence == low_acked_sequence + 2 );

    // seal, in place in a sentinel-filled frame, the largest payload whose
    // block still carries the one range: the budget less the overhead and
    // the 11-byte block. A full-capacity payload leaves less room than one
    // range needs, so its block truncates to the minimum.

    const int full = ROCKETNET_SEND_BUDGET - ROCKETNET_PACKET_OVERHEAD_BYTES - ROCKETNET_ACK_BLOCK_MIN_BYTES - 4;
    rocketnet_check( full <= ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );

    uint8_t frame[2048];
    memset( frame, 0xEE, sizeof( frame ) );

    uint8_t expected[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    rocketnet_test_generate_payload( expected, full );
    memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, expected, (size_t) full );

    uint64_t sequence = 0;
    rocketnet_check( rocketnet_client_protocol_start_payload( &client, &sequence ) );

    int wire_bytes = rocketnet_client_protocol_seal_payload_frame( &client, sequence, 777, frame, full, ROCKETNET_TIME_MS( 200200 ) );

    // the wire carries the fixed overhead, the 11-byte one-range block, and
    // the payload -- the loss branch moved the payload up four bytes, to
    // the send budget's last byte

    rocketnet_check( wire_bytes == ROCKETNET_PACKET_OVERHEAD_BYTES + ROCKETNET_ACK_BLOCK_MIN_BYTES + 4 + full );
    rocketnet_check( wire_bytes == ROCKETNET_SEND_BUDGET );

    // nothing outside the wire region was touched

    for ( int i = wire_bytes; i < (int) sizeof( frame ); i++ )
    {
        rocketnet_check( frame[i] == 0xEE );
    }

    // the packet round-trips byte-exact, and its block applied: both
    // keep-alives acknowledged, the burned sequence in the gap untouched

    rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &test.client_address, frame, wire_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 200300 ), response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );
    rocketnet_check( payload_bytes == full );
    rocketnet_check( memcmp( payload, expected, (size_t) full ) == 0 );

    struct rocketnet_ack_endpoint_t * endpoint = &test.server.acks->endpoints[0];
    rocketnet_check( endpoint->sent[low_acked_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );
    rocketnet_check( endpoint->sent[high_acked_sequence % ROCKETNET_SENT_PACKET_BUFFER_SIZE].acked );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_ACK_UNKNOWN_SEQUENCE] == 0 );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// a connected protocol pair on mocked time: the three-round-trip handshake
// from the rtt test, so a test starts from a live session in a few lines

struct rocketnet_test_connected_pair_t
{
    struct rocketnet_test_server_t test;
    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_time_t time;
};

static void rocketnet_test_connected_pair_setup( struct rocketnet_test_connected_pair_t * pair )
{
    rocketnet_test_server_setup( &pair->test );

    memset( &pair->client_counters, 0, sizeof( pair->client_counters ) );
    rocketnet_client_protocol_init( &pair->client, &pair->client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xF4A6ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &pair->client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    rocketnet_time_t times[3] = { ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TIME_MS( 100200 ), ROCKETNET_TIME_MS( 100400 ) };
    for ( int i = 0; i < 3; i++ )
    {
        rocketnet_client_protocol_update( &pair->client, times[i], packet, &packet_bytes );
        rocketnet_check( packet_bytes > 0 );
        rocketnet_check( rocketnet_server_protocol_process_packet( &pair->test.server, &pair->test.client_address, packet, packet_bytes,
                                                                   ROCKETNET_TEST_CREATE_TS, times[i],
                                                                   response, &response_bytes,
                                                                   payload, &payload_bytes, &payload_client_index ) != ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( rocketnet_client_protocol_process_packet( &pair->client, response, response_bytes, times[i] + ROCKETNET_TIME_MS( 50 ), payload, sizeof( payload ), &payload_bytes ) );
    }

    rocketnet_check( pair->client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( pair->client.client_index == 0 );

    pair->time = ROCKETNET_TIME_SECONDS( 101 );
}

static void rocketnet_test_connected_pair_teardown( struct rocketnet_test_connected_pair_t * pair )
{
    rocketnet_counters_assert_conserved( &pair->client_counters );
    rocketnet_test_server_teardown( &pair->test );
}

// The receive takes its buffer's capacity: a capacity below the largest
// ordinary payload is refused at entry, before the packet is read, counted as
// RECEIVE_CURSOR_TOO_SMALL, and leaves both the buffer and the protocol state
// untouched -- so the call can never overrun the caller's buffer.

void rocketnet_test_client_protocol_refuses_a_small_capacity()
{
    static struct rocketnet_test_connected_pair_t pair;
    rocketnet_test_connected_pair_setup( &pair );

    const uint64_t * counters = pair.client_counters.values;

    uint8_t payload[100];
    rocketnet_test_generate_payload( payload, (int) sizeof( payload ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = rocketnet_server_protocol_write_payload( &pair.test.server, 0, payload, (int) sizeof( payload ),
                                                                pair.time, packet );
    rocketnet_check( packet_bytes > 0 );

    // a 16-byte buffer with a trailing canary is refused before anything is
    // written: the canary and the payload bytes beside it are untouched

    struct
    {
        uint8_t buffer[16];
        uint8_t canary[8];
    } short_buffer;

    memset( &short_buffer, 0xA5, sizeof( short_buffer ) );
    int payload_bytes = 12345;

    const uint64_t too_small_before = counters[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL];
    rocketnet_check( rocketnet_client_protocol_process_packet( &pair.client, packet, packet_bytes, pair.time,
                                                               short_buffer.buffer, (int) sizeof( short_buffer.buffer ), &payload_bytes ) == 0 );
    rocketnet_check( payload_bytes == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL] == too_small_before + 1 );
    for ( int i = 0; i < (int) sizeof( short_buffer ); i++ )
    {
        rocketnet_check( ( (uint8_t *) &short_buffer )[i] == 0xA5 );
    }

    // the refusal precedes any read of the packet: a packet that would not
    // survive the prefilter is refused here instead, only the capacity
    // counter moves, and no protocol state does

    uint8_t one_byte[1] = { 0 };
    uint64_t counters_before[ROCKETNET_NUM_COUNTERS];
    memcpy( counters_before, counters, sizeof( counters_before ) );
    const int state_before = pair.client.state;
    const uint64_t received_sequence_before = pair.client.received_session_sequence;

    payload_bytes = 12345;
    rocketnet_check( rocketnet_client_protocol_process_packet( &pair.client, one_byte, (int) sizeof( one_byte ), pair.time,
                                                               short_buffer.buffer, (int) sizeof( short_buffer.buffer ), &payload_bytes ) == 0 );
    rocketnet_check( payload_bytes == 0 );
    for ( int i = 0; i < ROCKETNET_NUM_COUNTERS; i++ )
    {
        rocketnet_check( counters[i] == counters_before[i] + ( i == ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL ? 1 : 0 ) );
    }
    rocketnet_check( pair.client.state == state_before );
    rocketnet_check( pair.client.received_session_sequence == received_sequence_before );
    for ( int i = 0; i < (int) sizeof( short_buffer ); i++ )
    {
        rocketnet_check( ( (uint8_t *) &short_buffer )[i] == 0xA5 );
    }

    // the same packet, untouched by the refused call, is accepted whole into a
    // full buffer and lands byte-exact

    uint8_t full[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
    payload_bytes = 0;
    rocketnet_check( rocketnet_client_protocol_process_packet( &pair.client, packet, packet_bytes, pair.time,
                                                               full, (int) sizeof( full ), &payload_bytes ) );
    rocketnet_check( payload_bytes == (int) sizeof( payload ) );
    rocketnet_check( memcmp( full, payload, sizeof( payload ) ) == 0 );

    rocketnet_test_connected_pair_teardown( &pair );
}

// --- a live client id waits for its slot to end ---

// builds a connection request around a freshly minted token for one client
// id, with the caller's token lifetime fields -- a second client's token,
// not the connected pair's own

static void rocketnet_test_build_fresh_request( uint8_t * request, uint64_t client_id,
                                                uint64_t create, uint64_t expire, int32_t timeout,
                                                const uint8_t * salt )
{
    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );
    token_fields.create_timestamp = create;
    token_fields.expire_timestamp = expire;
    token_fields.timeout_seconds = timeout;
    private_fields.client_id = client_id;

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    rocketnet_write_connection_request_packet( request, tag, NULL, salt, rocketnet_test_client_eph_public,
                                               token.connect_data );
}

// runs a connection request from an explicit source address, so a second
// client sits beside the pair's own without sharing its address

static int rocketnet_test_process_from( struct rocketnet_test_server_t * test,
                                        const struct rocketnet_address_t * from,
                                        const uint8_t * request, int request_bytes,
                                        uint64_t current_timestamp, rocketnet_time_t current_time,
                                        uint8_t * response, int * response_bytes )
{
    return rocketnet_server_protocol_process_connection_request( &test->server, from,
                                                                 request, request_bytes,
                                                                 current_timestamp, current_time,
                                                                 response, response_bytes );
}

// the cookie exchange for an explicit source address

static void rocketnet_test_pass_cookie_gate_from( struct rocketnet_test_server_t * test,
                                                  const struct rocketnet_address_t * from,
                                                  uint8_t * request )
{
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    int result = rocketnet_test_process_from( test, from, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES,
                                              ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_SECONDS( 100 ), response, &response_bytes );
    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES );

    memcpy( request + ROCKETNET_PREFILTER_BYTES, response + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES, ROCKETNET_COOKIE_FIELD_BYTES );
}

// The first address to present a valid request owns its token until the
// handshake deadline (standard/TRANSPORT.md t12;
// proofs/tla/ReceiveOrder.tla, Claim). An on-path attacker copies the real client's
// cookie-bearing request off the in-memory wire, earns a cookie at its own
// address, and replays the request from there ahead of the real one. The
// replay claims the token and reaches a challenge it cannot open, so the real
// client's retransmitted requests are refused as TOKEN_ALREADY_USED until the
// claim and the attacker's mapping both die at the handshake deadline; then
// the real client connects and the token is bound to its address at the
// response. Time is an argument throughout; there are no sockets.

void rocketnet_test_token_bound_at_response_open()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "203.0.113.10:40000" ) );
    struct rocketnet_address_t attacker_address;
    rocketnet_check( rocketnet_address_parse( &attacker_address, "198.51.100.66:40001" ) );
    const struct rocketnet_address_t client_address = test.client_address;

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 64, 0x70CE7B17DULL );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );

    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xB17DB17DULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int packet_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_address_t from;

    static const uint8_t zero_cookie[ROCKETNET_COOKIE_FIELD_BYTES] = { 0 };
    uint8_t captured[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    int replayed = 0;

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );
    while ( time < ROCKETNET_TIME_SECONDS( 103 ) && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        rocketnet_check( client.state > ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

        if ( packet_bytes > 0 )
        {
            // the attacker, on path: the first request carrying a cookie is
            // copied, and its replay reaches the server first

            if ( !replayed && packet_bytes == ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES &&
                 packet[0] == ROCKETNET_CONNECTION_REQUEST_PACKET &&
                 memcmp( packet + ROCKETNET_PREFILTER_BYTES, zero_cookie, ROCKETNET_COOKIE_FIELD_BYTES ) != 0 )
            {
                replayed = 1;
                memcpy( captured, packet, sizeof( captured ) );

                // the client's cookie is bound to the client's address; the
                // attacker earns its own by receiving at the address it sends from

                uint8_t replay[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
                memcpy( replay, captured, sizeof( replay ) );
                memset( replay + ROCKETNET_PREFILTER_BYTES, 0, ROCKETNET_COOKIE_FIELD_BYTES );

                rocketnet_check( rocketnet_server_protocol_process_packet( &test.server, &attacker_address, replay, sizeof( replay ),
                                                                           ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                                           payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_COOKIE );

                rocketnet_network_simulator_send( simulator, &server_address, &attacker_address, response, response_bytes, time );

                uint8_t cookie[ROCKETNET_RECEIVE_CEILING];
                rocketnet_check( rocketnet_network_simulator_receive( simulator, &attacker_address, time, &from, cookie ) == ROCKETNET_CONNECTION_COOKIE_WIRE_BYTES );
                memcpy( replay + ROCKETNET_PREFILTER_BYTES, cookie + ROCKETNET_PREFILTER_BYTES + ROCKETNET_CONNECTION_SALT_BYTES,
                        ROCKETNET_COOKIE_FIELD_BYTES );

                // the replay claims the token before the real request and is
                // answered with a challenge the attacker cannot open

                rocketnet_network_simulator_send( simulator, &attacker_address, &server_address, replay, sizeof( replay ), time );
            }

            rocketnet_network_simulator_send( simulator, &client_address, &server_address, packet, packet_bytes, time );
        }

        // the server's receive batch: the replay was queued first

        int bytes;
        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &from, response, response_bytes, time );
            }
        }

        // the attacker drains what reaches its address and cannot answer it

        while ( rocketnet_network_simulator_receive( simulator, &attacker_address, time, &from, packet ) > 0 )
        {
        }

        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &client_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes );
        }

        time += ROCKETNET_TIME_MS( 50 );
    }

    rocketnet_check( replayed );

    // the attacker's replay claimed the token: the real client was refused
    // for it and holds no slot or mapping, while the attacker's half-open
    // mapping is the one live claim

    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_TOKEN_ALREADY_USED] > 0 );
    rocketnet_check( client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 0 );
    rocketnet_check( rocketnet_encryption_map_num_mappings( test.server.encryption_map ) == 1 );

    {
        int attacker_mapping = rocketnet_encryption_map_find( test.server.encryption_map, &attacker_address );
        rocketnet_check( attacker_mapping != -1 );
        rocketnet_check( rocketnet_encryption_map_entry( test.server.encryption_map, attacker_mapping )->control->client_index == -1 );
    }

    // the handshake deadline removes the attacker's mapping and its claim;
    // the real client's next request is then answered and the response binds
    // the token to the client's address

    time += ROCKETNET_TIME_SECONDS( 5 );
    rocketnet_server_protocol_update( &test.server, time );

    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &attacker_address ) == -1 );

    while ( time < ROCKETNET_TIME_SECONDS( 110 ) && client.state != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        time += ROCKETNET_TIME_MS( 50 );
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        rocketnet_check( client.state > ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

        if ( packet_bytes > 0 )
        {
            rocketnet_network_simulator_send( simulator, &client_address, &server_address, packet, packet_bytes, time );
        }

        int bytes;
        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                      ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                      payload, &payload_bytes, &payload_client_index );
            if ( response_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &from, response, response_bytes, time );
            }
        }

        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &client_address, time, &from, packet ) ) > 0 )
        {
            rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes );
        }
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_check( rocketnet_client_slots_client_id( test.server.client_slots, 0 ) == 0xB17DB17DULL );

    // the token is bound to the client's address at the response, and no
    // attacker record exists

    const uint8_t * token_identifier = NULL;
    {
        int client_mapping = rocketnet_encryption_map_find( test.server.encryption_map, &client_address );
        rocketnet_check( client_mapping != -1 );
        token_identifier = rocketnet_encryption_map_entry( test.server.encryption_map, client_mapping )->token_identifier;
    }

    rocketnet_check( rocketnet_used_token_history_check( test.server.used_token_history, token_identifier, &client_address, ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( !rocketnet_used_token_history_check( test.server.used_token_history, token_identifier, &attacker_address, ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_encryption_map_find( test.server.encryption_map, &attacker_address ) == -1 );

    rocketnet_network_simulator_destroy( simulator );
    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_live_client_id_refused_until_timeout()
{
    // a client id on the connected pair holds its slot: a second client,
    // from another address, with a fresh token for the same id, is refused
    // and counted with no response at every update until the first slot's
    // timeout releases it -- then the same request proceeds.

    static struct rocketnet_test_connected_pair_t pair;
    rocketnet_test_connected_pair_setup( &pair );

    struct rocketnet_address_t second_address;
    rocketnet_check( rocketnet_address_parse( &second_address, "198.51.100.9:56789" ) );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_fresh_request( request, 0xF4A6ULL, ROCKETNET_TEST_CREATE_TS + 1, ROCKETNET_TEST_EXPIRE_TS, 10, rocketnet_test_salt );
    rocketnet_test_pass_cookie_gate_from( &pair.test, &second_address, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    // the live slot's last receive was at 100.4 with a 10 s timeout, so it
    // survives every update below 110.4: each one refuses the request and
    // answers nothing, counting the refusal every time

    uint64_t expected = pair.test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED];
#if ROCKETNET_FIXED_POINT
    for ( rocketnet_time_t t = ROCKETNET_TIME_SECONDS( 101 ); t < ROCKETNET_TIME_MS( 110400 ); t += ROCKETNET_TIME_SECONDS( 1 ) )
#else // #if ROCKETNET_FIXED_POINT
    for ( double t = 101.0; t < 110.4; t += 1.0 )
#endif // #if ROCKETNET_FIXED_POINT
    {
        rocketnet_server_protocol_update( &pair.test.server, t );

        rocketnet_check( rocketnet_test_process_from( &pair.test, &second_address, request, sizeof( request ),
                                                      ROCKETNET_TEST_CREATE_TS, t, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_check( response_bytes == 0 );

        expected++;
        rocketnet_check( pair.test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED] == expected );
    }

    rocketnet_check( rocketnet_client_slots_find( pair.test.server.client_slots, 0xF4A6ULL ) != -1 );

    // the silent first slot times out (CLIENT_TIMED_OUT +1), releasing the
    // id; the same request now proceeds to a challenge

    rocketnet_server_protocol_update( &pair.test.server, ROCKETNET_TIME_MS( 110500 ) );

    rocketnet_check( pair.test.counters.values[ROCKETNET_COUNTER_CLIENT_TIMED_OUT] == 1 );
    rocketnet_check( rocketnet_client_slots_find( pair.test.server.client_slots, 0xF4A6ULL ) == -1 );

    response_bytes = 0;

    rocketnet_check( rocketnet_test_process_from( &pair.test, &second_address, request, sizeof( request ),
                                                  ROCKETNET_TEST_CREATE_TS, ROCKETNET_TIME_MS( 110500 ), response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );

    rocketnet_test_connected_pair_teardown( &pair );
}

void rocketnet_test_client_id_free_after_clean_disconnect()
{
    // the slot a live client id holds is freed the moment the client's
    // disconnect packets reach the server: the same request that was
    // refused proceeds from the next update, at the same time value.

    static struct rocketnet_test_connected_pair_t pair;
    rocketnet_test_connected_pair_setup( &pair );

    struct rocketnet_address_t second_address;
    rocketnet_check( rocketnet_address_parse( &second_address, "198.51.100.9:56789" ) );

    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_test_build_fresh_request( request, 0xF4A6ULL, ROCKETNET_TEST_CREATE_TS + 1, ROCKETNET_TEST_EXPIRE_TS, 10, rocketnet_test_salt );
    rocketnet_test_pass_cookie_gate_from( &pair.test, &second_address, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;

    // while the first client holds the slot the same request is refused

    rocketnet_check( rocketnet_test_process_from( &pair.test, &second_address, request, sizeof( request ),
                                                  ROCKETNET_TEST_CREATE_TS, pair.time, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_check( pair.test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED] == 1 );

    // the first client disconnects: its packets reach the server, which
    // releases the slot at once

    uint8_t burst[ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;
    rocketnet_client_protocol_disconnect( &pair.client, burst, &burst_count, &burst_bytes );

    rocketnet_check( burst_count == ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS );
    rocketnet_check( pair.client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    rocketnet_check( rocketnet_server_protocol_process_packet( &pair.test.server, &pair.test.client_address, burst, burst_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, pair.time,
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED );

    rocketnet_check( !rocketnet_client_slots_connected( pair.test.server.client_slots, 0 ) );
    rocketnet_check( pair.test.counters.values[ROCKETNET_COUNTER_CLIENT_DISCONNECTED] == 1 );

    // within the update that refused it the token is held (t12 rule 9 item
    // 6): the same request is ignored again with no verify, counted under
    // its first reason; the next update, at the same time value, verifies it
    // again and it proceeds

    response_bytes = 0;

    rocketnet_check( rocketnet_test_process_from( &pair.test, &second_address, request, sizeof( request ),
                                                  ROCKETNET_TEST_CREATE_TS, pair.time, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( response_bytes == 0 );
    rocketnet_check( pair.test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED] == 2 );

    rocketnet_server_protocol_update( &pair.test.server, pair.time );

    rocketnet_check( rocketnet_test_process_from( &pair.test, &second_address, request, sizeof( request ),
                                                  ROCKETNET_TEST_CREATE_TS, pair.time, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_CHALLENGE_WIRE_BYTES );

    rocketnet_test_connected_pair_teardown( &pair );
}

// ----------------------------------------------------------------
//        the config table and the transport list
// ----------------------------------------------------------------

// Each case restores the in-memory table state it found, so cases remain
// independent even when they exercise the same configuration name.

#if ROCKETNET_DEV
// the installed in-memory value of name at any length; false when name is unset
static bool rocketnet_test_getenv_string( const char * name, std::string * value )
{
    std::vector<char> buffer( 256 );

    for ( ;; )
    {
        const int found = rocketnet_platform_getenv( name, buffer.data(), buffer.size() );
        if ( found == 0 )
        {
            return false;
        }

        if ( found > 0 )
        {
            *value = buffer.data();
            return true;
        }

        buffer.resize( buffer.size() * 2 );
    }
}

static bool rocketnet_test_env_is_set( const char * name )
{
    std::string value;
    return rocketnet_test_getenv_string( name, &value );
}

struct rocketnet_test_env_guard_t
{
    const char * name;
    bool was_set;
    char saved[1024];
};

static void rocketnet_test_env_save( struct rocketnet_test_env_guard_t * guard, const char * name )
{
    guard->name = name;

    std::string value;
    guard->was_set = rocketnet_test_getenv_string( name, &value );

    guard->saved[0] = '\0';

    if ( guard->was_set )
    {
        snprintf( guard->saved, sizeof( guard->saved ), "%s", value.c_str() );
    }
}

// save the variable, then clear it for the test; env_restore puts it back
static void rocketnet_test_env_clear( struct rocketnet_test_env_guard_t * guard, const char * name )
{
    rocketnet_test_env_save( guard, name );
    rocketnet_test_env_unsetenv( name );
}

static void rocketnet_test_env_restore( struct rocketnet_test_env_guard_t * guard )
{
    if ( guard->was_set )
    {
        rocketnet_test_env_setenv( guard->name, guard->saved, 1 );
    }
    else
    {
        rocketnet_test_env_unsetenv( guard->name );
    }
}

#endif // #if ROCKETNET_DEV

// the log capture sink, shared by the tests that assert a log line rather
// than trusting it (config validation's empty-value case, and the override
// logging test's redaction MUSTs)

static char rocketnet_test_captured_log[16384];

static void rocketnet_test_capture_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) length;
    (void) level;

    char line[1024];
    snprintf( line, sizeof( line ), "%s", message );

    const size_t used = strlen( rocketnet_test_captured_log );
    snprintf( rocketnet_test_captured_log + used, sizeof( rocketnet_test_captured_log ) - used, "%s\n", line );
}

#if ROCKETNET_DEV
// THE COMPLETENESS TEST: walk both config tables and prove every declared
// field round-trips from environment -- set the derived env var to a value
// the default is not, apply, read the field back. a field added to a table
// without env support cannot pass here, so the env mirror stays complete
// by check rather than by memory.

static void rocketnet_test_config_table_round_trip( const char * transport_name, void * config, void ( *default_config )( void * ),
                                                    const struct rocketnet_config_field_t * fields, int num_fields )
{
    rocketnet_check( num_fields > 0 );

    for ( int i = 0; i < num_fields; i++ )
    {
        const struct rocketnet_config_field_t * field = &fields[i];
        if ( ( field->flags & ROCKETNET_CONFIG_NO_ENV ) != 0 )
        {
            continue;                                   // a field with no env form
        }

        char env_name[128];
        rocketnet_check( rocketnet_config_env_var_name_for( transport_name, field->name, env_name, sizeof( env_name ) ) );

        struct rocketnet_test_env_guard_t guard;
        rocketnet_test_env_save( &guard, env_name );

        default_config( config );

        char value_string[256];
        uint8_t expected_bytes[256];
        int64_t expected_int = 0;
        uint64_t expected_uint64 = 0;
        int expected_list[2] = { 0, 0 };

        switch ( field->kind )
        {
            case ROCKETNET_CONFIG_KIND_INT:
            {
                int current;
                memcpy( &current, (uint8_t *) config + field->offset, sizeof( current ) );

                expected_int = field->min_value != (int64_t) current ? field->min_value : field->min_value + 1;
                if ( expected_int > field->max_value )
                {
                    // one legal value in this build (num_channels when ROCKETNET_MAX_CHANNELS
                    // is 1): the env carries it, and the field starts one below it, so the
                    // read back still proves the env was applied
                    expected_int = field->min_value;
                    const int start = (int) ( field->min_value - 1 );
                    memcpy( (uint8_t *) config + field->offset, &start, sizeof( start ) );
                }
                rocketnet_check( expected_int <= field->max_value );

                snprintf( value_string, sizeof( value_string ), "%" PRId64, expected_int );
            }
            break;

            case ROCKETNET_CONFIG_KIND_UINT64:
            {
                // a ranged row (step_driven's 0 .. 1,
                // sdk/rocketnet_config.cpp (rocketnet_client_config_fields)) takes its max; a 0 .. 0 row
                // takes any value of the full width

                expected_uint64 = field->max_value > field->min_value ? (uint64_t) field->max_value : 9876543210987654321ULL;
                snprintf( value_string, sizeof( value_string ), "%" PRIu64, expected_uint64 );
            }
            break;

            case ROCKETNET_CONFIG_KIND_BYTES:
            {
                rocketnet_check( field->size <= (int) sizeof( expected_bytes ) );

                for ( int j = 0; j < field->size; j++ )
                {
                    expected_bytes[j] = (uint8_t) ( j * 37 + 11 + field->offset );
                }

                rocketnet_check( rocketnet_base64_encode_data( expected_bytes, (size_t) field->size, value_string, sizeof( value_string ) ) > 0 );
            }
            break;

            case ROCKETNET_CONFIG_KIND_STRING:
            {
                // one value for every string field: the table's validate
                // checks termination only (the transport list's CONTENT is
                // parsed by the transport order at create, which this walk never
                // reaches), so a per-field special case here would be
                // decoration. the value is cut to the field's capacity, so
                // the 16-byte interface_name row takes "value-under-tes"

                const size_t capacity = (size_t) field->size < sizeof( value_string ) ? (size_t) field->size : sizeof( value_string );
                snprintf( value_string, capacity, "value-under-test" );
            }
            break;

            case ROCKETNET_CONFIG_KIND_INT_LIST:
            {
                // two entries, the row's largest then its smallest: a count
                // and entries the one-entry default is not

                expected_list[0] = (int) field->max_value;
                expected_list[1] = (int) field->min_value;
                (void) snprintf( value_string, sizeof( value_string ), "%d,%d", expected_list[0], expected_list[1] );
            }
            break;

            default:
            {
                rocketnet_check( false && "unknown config field kind" );
            }
            break;
        }

        rocketnet_test_env_setenv( env_name, value_string, 1 );

        rocketnet_check( rocketnet_config_apply_env( transport_name, config, fields, num_fields ) );
        rocketnet_check( rocketnet_config_validate( transport_name, config, fields, num_fields ) );

        const uint8_t * base = (const uint8_t *) config + field->offset;

        switch ( field->kind )
        {
            case ROCKETNET_CONFIG_KIND_INT:
            {
                int applied;
                memcpy( &applied, base, sizeof( applied ) );

                rocketnet_check( (int64_t) applied == expected_int );
            }
            break;

            case ROCKETNET_CONFIG_KIND_UINT64:
            {
                uint64_t applied;
                memcpy( &applied, base, sizeof( applied ) );

                rocketnet_check( applied == expected_uint64 );
            }
            break;

            case ROCKETNET_CONFIG_KIND_BYTES:
            {
                rocketnet_check( memcmp( base, expected_bytes, (size_t) field->size ) == 0 );
            }
            break;

            case ROCKETNET_CONFIG_KIND_STRING:
            {
                rocketnet_check( strcmp( (const char *) base, value_string ) == 0 );
            }
            break;

            case ROCKETNET_CONFIG_KIND_INT_LIST:
            {
                const int max_entries = field->size / (int) sizeof( int ) - 1;
                const int * list = reinterpret_cast<const int *>( base );

                rocketnet_check( list[max_entries] == 2 );
                rocketnet_check( list[0] == expected_list[0] && list[1] == expected_list[1] );
            }
            break;
        }

        rocketnet_test_env_restore( &guard );
    }
}

static void rocketnet_test_client_default_config_erased( void * config )
{
    rocketnet_client_transport_default_config_current( (struct rocketnet_client_transport_config_t *) config );
}

static void rocketnet_test_server_default_config_erased( void * config )
{
    rocketnet_server_transport_default_config_current( (struct rocketnet_server_transport_config_t *) config );
}

static void rocketnet_test_message_default_config_erased( void * config )
{
    rocketnet_message_default_config( (struct rocketnet_message_config_t *) config );
}

static void rocketnet_test_budget_default_erased( void * config )
{
    *(int *) config = 1000;
}

static const struct rocketnet_config_field_t * rocketnet_test_find_field( const char * name, const struct rocketnet_config_field_t * fields, int num_fields )
{
    for ( int i = 0; i < num_fields; i++ )
    {
        if ( strcmp( fields[i].name, name ) == 0 )
        {
            return &fields[i];
        }
    }
    return NULL;
}

// Every field of a public config struct, walked from the local descriptor
// tables below (one row per field, offsetof and sizeof), is one row of the
// tables the env overlay reads -- the endpoint's transport table, the message
// table or the budget table -- except config_bytes, the two callbacks
// (state_change_callback, time_callback), loopback_hub and the server
// config's reserved_0 (the slot that keeps 1.3's offsets), which have no env
// form. The descriptors are proven complete first: there are as
// many as the struct has members (rn_test_has_exactly_members, which a field
// hidden in existing padding cannot pass), and sorted by offset they tile the
// struct up to alignment padding and end at its size. So a field added to the
// struct without a table row, or to the struct without a descriptor, fails
// here; and each table's rows round-trip
// from the environment in rocketnet_test_config_table_round_trip.

struct rn_test_config_field_t
{
    const char * name;
    size_t offset;
    size_t size;
};

#define RN_TEST_CONFIG_FIELD( type, field ) { #field, offsetof( struct type, field ), sizeof( ( (struct type *) NULL )->field ) }

static const struct rn_test_config_field_t rn_test_client_config_fields[] = {
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, config_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, transport ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, state_change_callback ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, packet_filter ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, send_kbps ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, num_channels ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, reliable_messages_in_flight ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, receive_message_buffer_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, max_message_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, send_message_buffer_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, send_queue_messages ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, packets_in_flight ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, packets_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, unreliable_messages_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, sequenced_messages_held ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, max_message_receipts ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, message_resend_delay_initial_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, message_resend_delay_min_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, message_resend_delay_max_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, reliable_message_timeout_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, loopback_hub ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, time_callback ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, step_driven ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, token_epoch_unix_seconds ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, link_mtus ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, num_link_mtus ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, reserved_0 ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, low_bandwidth ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, low_bandwidth_padding ),
    RN_TEST_CONFIG_FIELD( rocketnet_client_config_t, low_bandwidth_outstanding_events ),
};

static const struct rn_test_config_field_t rn_test_server_config_fields[] = {
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, config_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, protocol_id ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, max_clients ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, packet_filter ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, server_key ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_xdp_threads ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_os_cpus ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, max_timeout_seconds ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, handshake_deadline_seconds ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, transport ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, per_client_send_kbps ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_channels ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, reliable_messages_in_flight ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, receive_message_buffer_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, max_message_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, send_message_buffer_bytes ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, send_queue_messages ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, packets_in_flight ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, packets_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, unreliable_messages_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, sequenced_messages_held ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, max_message_receipts ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, message_resend_delay_initial_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, message_resend_delay_min_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, message_resend_delay_max_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, reliable_message_timeout_ms ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, disconnect_packets_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, handshakes_per_update ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, loopback_hub ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, reserved_0 ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, token_epoch_unix_seconds ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, bind_ipv4_address ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, bind_ipv6_address ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_gso_workers ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_io_uring_workers ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_rio_lanes ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_iocp_completion_workers ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_iocp_send_threads ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_msgx_transmit_workers ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, gso_reserve_cpu_0 ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, io_uring_reserve_cpu_0 ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, portable_reserve_cpu_0 ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, link_mtus ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, num_link_mtus ),
#if ROCKETNET_FIXED_POINT
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, payload_ring_packets ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, reserved_1 ),
#endif // #if ROCKETNET_FIXED_POINT
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, low_bandwidth ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, low_bandwidth_padding ),
    RN_TEST_CONFIG_FIELD( rocketnet_server_config_t, low_bandwidth_outstanding_events ),
};

#undef RN_TEST_CONFIG_FIELD

// The member count of a public config struct, independent of its layout: an
// aggregate takes one braced initializer per member and refuses one more
// ("too many initializers"). The offset walk below cannot see a field added in
// padding the struct already has (before an 8-aligned pointer, say), because
// such a field moves no offset and no size; this count can. Each member gets
// its own braces, so an array member is one initializer, not one per element.

struct rn_test_any_member_t
{
    template <class U> operator U() const;
};

template <size_t... I> struct rn_test_index_list_t
{
};

template <size_t N, size_t... I> struct rn_test_make_index_list_t : rn_test_make_index_list_t<N - 1, N - 1, I...>
{
};

template <size_t... I> struct rn_test_make_index_list_t<0, I...>
{
    typedef rn_test_index_list_t<I...> type;
};

template <class T, size_t... I>
static constexpr auto rn_test_takes_members( rn_test_index_list_t<I...>, int ) -> decltype( (void) T{ { ( (void) I, rn_test_any_member_t() ) }... }, true )
{
    return true;
}

template <class T, size_t... I>
static constexpr bool rn_test_takes_members( rn_test_index_list_t<I...>, long )
{
    return false;
}

// true when T has exactly n members: n braced initializers are accepted and n + 1 are refused

template <class T, size_t N>
static constexpr bool rn_test_has_exactly_members()
{
    return rn_test_takes_members<T>( typename rn_test_make_index_list_t<N>::type(), 0 ) &&
           !rn_test_takes_members<T>( typename rn_test_make_index_list_t<N + 1>::type(), 0 );
}

static void rocketnet_test_public_config_fields_have_env( const char * type, const char * endpoint,
                                                          const struct rn_test_config_field_t * descriptors, int count, size_t type_size,
                                                          const struct rocketnet_config_field_t * transport_fields, int num_transport_fields,
                                                          const struct rocketnet_config_field_t * message_fields, int num_message_fields,
                                                          const struct rocketnet_config_field_t * budget_fields, int num_budget_fields )
{
    rocketnet_check( count > 0 && count <= 64 );

    // config_bytes is the first field, at offset 0, the size of a size_t

    rocketnet_check( strcmp( descriptors[0].name, "config_bytes" ) == 0 );
    rocketnet_check( descriptors[0].offset == 0 && descriptors[0].size == sizeof( size_t ) );

    size_t offsets[64];
    size_t sizes[64];
    for ( int i = 0; i < count; i++ )
    {
        const char * name = descriptors[i].name;
        rocketnet_check( name != NULL );

        // the link MTU count is set with its list: one variable,
        // ROCKETNET_<SIDE>_LINK_MTUS, the list row's

        if ( strcmp( name, "num_link_mtus" ) == 0 )
        {
            const struct rocketnet_config_field_t * list = rocketnet_test_find_field( "link_mtus", transport_fields, num_transport_fields );
            rocketnet_check( list != NULL && list->kind == ROCKETNET_CONFIG_KIND_INT_LIST );
            name = "link_mtus";
        }

        offsets[i] = descriptors[i].offset;
        sizes[i] = descriptors[i].size;

        if ( strcmp( name, "config_bytes" ) == 0 || strcmp( name, "low_bandwidth_padding" ) == 0 || strcmp( name, "state_change_callback" ) == 0 || strcmp( name, "time_callback" ) == 0 || strcmp( name, "loopback_hub" ) == 0 || strcmp( name, "reserved_0" ) == 0 || strcmp( name, "reserved_1" ) == 0 )
        {
            continue;
        }

        const bool found = rocketnet_test_find_field( name, transport_fields, num_transport_fields ) != NULL ||
                           rocketnet_test_find_field( name, message_fields, num_message_fields ) != NULL ||
                           rocketnet_test_find_field( name, budget_fields, num_budget_fields ) != NULL;
        if ( !found )
        {
            printf( "%s field %s has no env var\n", type, name );
        }
        rocketnet_check( found );

        char env_name[128];
        rocketnet_check( rocketnet_config_env_var_name_for( endpoint, name, env_name, sizeof( env_name ) ) );

        char expected[128];
        snprintf( expected, sizeof( expected ), "ROCKETNET_%s_", strcmp( endpoint, "client" ) == 0 ? "CLIENT" : "SERVER" );

        for ( const char * c = name; *c; c++ )
        {
            const size_t used = strlen( expected );
            expected[used] = (char) toupper( (unsigned char) *c );
            expected[used + 1] = '\0';
        }

        rocketnet_check( strcmp( env_name, expected ) == 0 );
    }

    // the descriptors tile the struct: walk the fields in offset order

    size_t end = 0;
    for ( int done = 0; done < count; done++ )
    {
        int next = -1;
        for ( int i = 0; i < count; i++ )
        {
            if ( offsets[i] >= end && ( next < 0 || offsets[i] < offsets[next] ) )
            {
                next = i;
            }
        }
        rocketnet_check( next >= 0 );

        const size_t align = sizes[next] >= 8 ? 8 : ( sizes[next] >= 4 ? 4 : 1 );
        rocketnet_check( offsets[next] - end < align || ( offsets[next] == end ) );

        end = offsets[next] + sizes[next];
    }

    // a field missing from the descriptors at the end shows here too: only
    // the struct's tail padding may follow the last field

    rocketnet_check( type_size == ROCKETNET_CONFIG_REVISION_BYTES( end, alignof( uint64_t ) ) );
}

#endif // #if ROCKETNET_DEV

// the defaults, then the published development keys set by hand, explicitly:
// there is no dev_config helper
static void rocketnet_test_server_dev_keys_config( struct rocketnet_server_config_t * config )
{
    rocketnet_check( rocketnet_server_default_config( config ) == ROCKETNET_STATUS_OK );
    config->protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( config->server_key, rocketnet_dev_server_key, 32 );
}

static void rocketnet_test_resolve_state_change( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state )
{
    (void) context;
    (void) previous_state;
    (void) current_state;
}

// The split create makes: every public field lands in its layer field, the
// strings are copied, a budget of 0 is the default rate and a negative one is
// refused, the ceiling is asked for explicitly, a string too long
// for its layer field is refused, and the env overrides displace the struct
// (DEFAULT < STRUCT < ENV) for the fields the split owns. No socket.

void rocketnet_test_public_config_resolve()
{
#if ROCKETNET_DEV
    struct rocketnet_test_env_guard_t channels_guard, kbps_guard, server_channels_guard, max_clients_guard, server_kbps_guard;
    rocketnet_test_env_save( &channels_guard, "ROCKETNET_CLIENT_NUM_CHANNELS" );
    rocketnet_test_env_save( &kbps_guard, "ROCKETNET_CLIENT_SEND_KBPS" );
    rocketnet_test_env_save( &server_channels_guard, "ROCKETNET_SERVER_NUM_CHANNELS" );
    rocketnet_test_env_save( &max_clients_guard, "ROCKETNET_SERVER_MAX_CLIENTS" );
    rocketnet_test_env_save( &server_kbps_guard, "ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS" );

    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_NUM_CHANNELS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_SEND_KBPS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_NUM_CHANNELS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_MAX_CLIENTS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS" );

#endif // #if ROCKETNET_DEV

    struct rocketnet_client_transport_config_t client_transport;
    struct rocketnet_server_transport_config_t server_transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;

    // NULL is the defaults

    rocketnet_check( rocketnet_client_config_resolve( NULL, true, &client_transport, &message, &kbps ) );
    rocketnet_check( kbps == ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS && message.num_channels == ROCKETNET_DEFAULT_NUM_CHANNELS && strcmp( client_transport.transport, "auto" ) == 0 );

    rocketnet_check( rocketnet_server_config_resolve( NULL, true, &server_transport, &message, &kbps ) );
    rocketnet_check( kbps == ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS && server_transport.max_clients == ROCKETNET_DEFAULT_MAX_CLIENTS && server_transport.public_address[0] == '\0' );

    // every client field lands

    struct rocketnet_client_config_t client;
    rocketnet_client_default_config( &client );

    const uint8_t filter[4] = { 1, 2, 3, 4 };
    memcpy( client.packet_filter, filter, 4 );

    client.transport = "portable";
    client.state_change_callback = rocketnet_test_resolve_state_change;
    client.send_kbps = 1234;
    client.num_channels = 7;
    client.reliable_messages_in_flight = 128;
    client.receive_message_buffer_bytes = 8192;
    client.max_message_bytes = 4096;
    client.send_message_buffer_bytes = 20000;
    client.send_queue_messages = 32;
    client.packets_in_flight = 160;
    client.packets_per_update = 2;
    client.unreliable_messages_per_update = 17;
    client.sequenced_messages_held = 5;
    client.max_message_receipts = 32;
    client.message_resend_delay_initial_ms = 200;
    client.message_resend_delay_min_ms = 20;
    client.message_resend_delay_max_ms = 300;
    client.reliable_message_timeout_ms = 5000;

    rocketnet_check( rocketnet_client_config_resolve( &client, true, &client_transport, &message, &kbps ) );
    rocketnet_check( memcmp( client_transport.packet_filter, filter, 4 ) == 0 );
    rocketnet_check( strcmp( client_transport.transport, "portable" ) == 0 );
    rocketnet_check( client_transport.state_change_callback == rocketnet_test_resolve_state_change );
    rocketnet_check( kbps == 1234 );
    rocketnet_check( message.num_channels == 7 && message.reliable_messages_in_flight == 128 && message.receive_message_buffer_bytes == 8192 && message.max_message_bytes == 4096 );
    rocketnet_check( message.send_message_buffer_bytes == 20000 && message.send_queue_messages == 32 && message.packets_in_flight == 160 && message.packets_per_update == 2 );
    rocketnet_check( message.unreliable_messages_per_update == 17 && message.sequenced_messages_held == 5 && message.max_message_receipts == 32 && message.message_resend_delay_initial_ms == 200 );
    rocketnet_check( message.message_resend_delay_min_ms == 20 && message.message_resend_delay_max_ms == 300 && message.reliable_message_timeout_ms == 5000 );

#if ROCKETNET_DEV
    // the env displaces the struct

    rocketnet_test_env_setenv( "ROCKETNET_CLIENT_NUM_CHANNELS", "9", 1 );
    rocketnet_test_env_setenv( "ROCKETNET_CLIENT_SEND_KBPS", "777", 1 );

    rocketnet_check( rocketnet_client_config_resolve( &client, true, &client_transport, &message, &kbps ) );
    rocketnet_check( message.num_channels == 9 && kbps == 777 );

    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) );
    rocketnet_check( message.num_channels == 7 && kbps == 1234 );

    rocketnet_test_env_setenv( "ROCKETNET_CLIENT_SEND_KBPS", "lots", 1 );
    rocketnet_check( !rocketnet_client_config_resolve( &client, true, &client_transport, &message, &kbps ) );

    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_SEND_KBPS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_NUM_CHANNELS" );

#endif // #if ROCKETNET_DEV

    // 0 is the default rate, ROCKETNET_SEND_KBPS_UNLIMITED is no budget (0 to
    // the message layer, uncapped), and a negative rate is refused

    client.send_kbps = 0;
    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) && kbps == ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS );

    client.send_kbps = ROCKETNET_SEND_KBPS_UNLIMITED;
    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) && kbps == 0 && message.client_send_kbps == 0 );

    client.send_kbps = -5;
    rocketnet_check( !rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) );

    client.send_kbps = 1234;

    // a string longer than its layer field is refused, never cut

    char long_list[128];
    memset( long_list, 'a', sizeof( long_list ) - 1 );
    long_list[sizeof( long_list ) - 1] = '\0';

    client.transport = long_list;
    rocketnet_check( !rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) );

    client.transport = NULL;
    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) && strcmp( client_transport.transport, "auto" ) == 0 );

    // every server field lands

    // the defaults with the published development keys set by hand:
    // rocketnet_server_config_resolve reads the whole struct

    struct rocketnet_server_config_t server;
    rocketnet_test_server_dev_keys_config( &server );

    server.protocol_id = 0x1122334455667788ULL;
    server.max_clients = 5;
    memcpy( server.packet_filter, filter, 4 );
    server.num_xdp_threads = 2;
    server.num_gso_workers = 3;
    server.num_io_uring_workers = 4;
    server.num_rio_lanes = 5;
    server.num_iocp_completion_workers = 6;
    server.num_iocp_send_threads = 7;
    server.num_msgx_transmit_workers = 8;
    server.num_os_cpus = 3;
    server.gso_reserve_cpu_0 = ROCKETNET_CPU_0_NOT_RESERVED;
    server.io_uring_reserve_cpu_0 = ROCKETNET_CPU_0_RESERVED;
    server.portable_reserve_cpu_0 = ROCKETNET_CPU_0_NOT_RESERVED;
    server.max_timeout_seconds = 30;
    server.handshake_deadline_seconds = 7;
    server.transport = "gso,portable";
    server.per_client_send_kbps = 4321;
    server.num_channels = 6;
    server.reliable_message_timeout_ms = 6000;

    struct rocketnet_server_config_t dev;
    rocketnet_test_server_dev_keys_config( &dev );
    rocketnet_check( rocketnet_server_config_resolve( &server, true, &server_transport, &message, &kbps ) );
    rocketnet_check( server_transport.protocol_id == 0x1122334455667788ULL && server_transport.max_clients == 5 );
    rocketnet_check( memcmp( server_transport.packet_filter, filter, 4 ) == 0 );
    rocketnet_check( memcmp( server_transport.server_key, dev.server_key, ROCKETNET_SERVER_KEY_BYTES ) == 0 );
    rocketnet_check( server_transport.num_xdp_threads == 2 && server_transport.num_os_cpus == 3 );
    rocketnet_check( server_transport.num_gso_workers == 3 && server_transport.num_io_uring_workers == 4 );
    rocketnet_check( server_transport.num_rio_lanes == 5 && server_transport.num_iocp_completion_workers == 6 );
    rocketnet_check( server_transport.num_iocp_send_threads == 7 && server_transport.num_msgx_transmit_workers == 8 );
    rocketnet_check( server_transport.gso_reserve_cpu_0 == ROCKETNET_CPU_0_NOT_RESERVED && server_transport.io_uring_reserve_cpu_0 == ROCKETNET_CPU_0_RESERVED &&
                     server_transport.portable_reserve_cpu_0 == ROCKETNET_CPU_0_NOT_RESERVED );
    rocketnet_check( server_transport.max_timeout_seconds == 30 && server_transport.handshake_deadline_seconds == 7 );
    rocketnet_check( strcmp( server_transport.transport, "gso,portable" ) == 0 );
    rocketnet_check( kbps == 4321 && message.num_channels == 6 && message.reliable_message_timeout_ms == 6000 );

#if ROCKETNET_DEV
    // max_clients sizes both layers, so its override applies in the split

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "3", 1 );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_NUM_CHANNELS", "4", 1 );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS", "0", 1 );

    rocketnet_check( rocketnet_server_config_resolve( &server, true, &server_transport, &message, &kbps ) );
    rocketnet_check( server_transport.max_clients == 3 && message.num_channels == 4 && kbps == ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS );

#endif // #if ROCKETNET_DEV

    char long_transport[300];
    memset( long_transport, 'p', sizeof( long_transport ) - 1 );
    long_transport[sizeof( long_transport ) - 1] = '\0';

    server.transport = long_transport;
    rocketnet_check( !rocketnet_server_config_resolve( &server, false, &server_transport, &message, &kbps ) );

#if ROCKETNET_DEV
    rocketnet_test_env_restore( &server_kbps_guard );
    rocketnet_test_env_restore( &max_clients_guard );
    rocketnet_test_env_restore( &server_channels_guard );
    rocketnet_test_env_restore( &kbps_guard );
    rocketnet_test_env_restore( &channels_guard );
#endif // #if ROCKETNET_DEV
}

#if ROCKETNET_DEV
void rocketnet_test_public_config_env_round_trip()
{
    int num_message_fields = 0;
    const struct rocketnet_config_field_t * message_fields = rocketnet_message_config_fields( &num_message_fields );

    int num_client_budget = 0;
    const struct rocketnet_config_field_t * client_budget = rocketnet_client_budget_config_fields( &num_client_budget );

    int num_server_budget = 0;
    const struct rocketnet_config_field_t * server_budget = rocketnet_server_budget_config_fields( &num_server_budget );

    int num_client_fields = 0;
    const struct rocketnet_config_field_t * client_fields = rocketnet_client_transport_config_fields( &num_client_fields );

    int num_server_fields = 0;
    const struct rocketnet_config_field_t * server_fields = rocketnet_server_transport_config_fields( &num_server_fields );

    // the message fields and the budgets round-trip under both endpoints' names

    struct rocketnet_message_config_t message;
    rocketnet_test_config_table_round_trip( "client", &message, rocketnet_test_message_default_config_erased, message_fields, num_message_fields );
    rocketnet_test_config_table_round_trip( "server", &message, rocketnet_test_message_default_config_erased, message_fields, num_message_fields );

    int kbps = 0;
    rocketnet_test_config_table_round_trip( "client", &kbps, rocketnet_test_budget_default_erased, client_budget, num_client_budget );
    rocketnet_test_config_table_round_trip( "server", &kbps, rocketnet_test_budget_default_erased, server_budget, num_server_budget );

    // the descriptor tables name every member: as many members as rows, by a
    // count that does not depend on the layout

    rocketnet_check( ( rn_test_has_exactly_members<struct rocketnet_client_config_t, sizeof( rn_test_client_config_fields ) / sizeof( rn_test_client_config_fields[0] )>() ) );
    rocketnet_check( ( rn_test_has_exactly_members<struct rocketnet_server_config_t, sizeof( rn_test_server_config_fields ) / sizeof( rn_test_server_config_fields[0] )>() ) );

    // and every public field is a row of one of those tables

    rocketnet_test_public_config_fields_have_env( "rocketnet_client_config_t", "client",
                                                  rn_test_client_config_fields, (int) ( sizeof( rn_test_client_config_fields ) / sizeof( rn_test_client_config_fields[0] ) ),
                                                  sizeof( struct rocketnet_client_config_t ),
                                                  client_fields, num_client_fields, message_fields, num_message_fields, client_budget, num_client_budget );

    rocketnet_test_public_config_fields_have_env( "rocketnet_server_config_t", "server",
                                                  rn_test_server_config_fields, (int) ( sizeof( rn_test_server_config_fields ) / sizeof( rn_test_server_config_fields[0] ) ),
                                                  sizeof( struct rocketnet_server_config_t ),
                                                  server_fields, num_server_fields, message_fields, num_message_fields, server_budget, num_server_budget );
}

#endif // #if ROCKETNET_DEV

// A memset-zero config was never filled: create refuses it with
// CONFIG_NOT_INITIALIZED and required_memory reads 0, for both endpoints, and
// the fill itself refuses it and writes nothing. No socket: a refused create
// allocates nothing and a server binds only at start.

// true when every byte of the object is zero, padding included: a refused
// fill writes nothing, so the bytes are checked, not the members

static bool rn_test_bytes_zero( const void * object, size_t bytes )
{
    const uint8_t * p = (const uint8_t *) object;
    for ( size_t i = 0; i < bytes; i++ )
    {
        if ( p[i] != 0 )
        {
            return false;
        }
    }
    return true;
}

void rocketnet_test_public_config_zeroed_refused()
{
    struct rocketnet_client_config_t client_config;
    memset( &client_config, 0, sizeof( client_config ) );

    rocketnet_check( rocketnet_client_required_memory( &client_config ) == 0 );

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_client_create( NULL, &client_config, &status ) == NULL );
    rocketnet_check( status == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );

    rocketnet_check( rocketnet_client_default_config_internal( &client_config ) == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    rocketnet_check( rn_test_bytes_zero( &client_config, sizeof( client_config ) ) );

    struct rocketnet_server_config_t server_config;
    memset( &server_config, 0, sizeof( server_config ) );

    rocketnet_check( rocketnet_server_required_memory( &server_config ) == 0 );

    status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status ) == NULL );
    rocketnet_check( status == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );

    rocketnet_check( rocketnet_server_default_config_internal( &server_config ) == ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED );
    rocketnet_check( rn_test_bytes_zero( &server_config, sizeof( server_config ) ) );

    rocketnet_check( strcmp( rocketnet_status_name( ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED ), "CONFIG_NOT_INITIALIZED" ) == 0 );
}

// The header's inline default_config sets config_bytes to the size of the
// struct this file compiled against, and a config filled that way creates.
// The server is created stopped and binds nothing.

// These SDK fixtures are pristine handles or explicitly caller-stepped
// loopback endpoints. Shutdown progress is a bounded number of synthetic
// update steps; no socket, sleeping or real-time wait belongs in this suite.
static void rn_test_client_shutdown( struct rocketnet_client_t * client )
{
    rocketnet_client_disconnect( client );

    for ( int i = 0; i < 8 && !rocketnet_client_disconnected( client ); ++i )
    {
        rocketnet_client_update( client, ROCKETNET_TIME_SECONDS( 1000 ) );
    }

    rocketnet_check( rocketnet_client_disconnected( client ) );
    rocketnet_client_destroy( client );
}

static void rn_test_server_shutdown( struct rocketnet_server_t * server )
{
    rocketnet_server_stop( server );

    for ( int i = 0; i < 8 && !rocketnet_server_stopped( server ); ++i )
    {
        rocketnet_server_update( server, ROCKETNET_TIME_SECONDS( 1000 ) );
    }

    rocketnet_check( rocketnet_server_stopped( server ) );
    rocketnet_server_destroy( server );
}

void rocketnet_test_public_default_config_sets_config_bytes()
{
    struct rocketnet_client_config_t client_config;
    memset( &client_config, 0, sizeof( client_config ) );
    rocketnet_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( client_config.config_bytes == sizeof( struct rocketnet_client_config_t ) );

    rocketnet_check( rocketnet_client_required_memory( &client_config ) > 0 );

    enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &status );
    rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );

    rn_test_client_shutdown( client );

    struct rocketnet_server_config_t server_config;
    memset( &server_config, 0, sizeof( server_config ) );
    rocketnet_check( rocketnet_server_default_config( &server_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( server_config.config_bytes == sizeof( struct rocketnet_server_config_t ) );

    server_config.max_clients = 4;
    rocketnet_check( rocketnet_server_required_memory( &server_config ) > 0 );

    status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status );
    rocketnet_check( server != NULL && status == ROCKETNET_STATUS_OK );
    rocketnet_check( !rocketnet_server_running( server ) );
    rocketnet_check( rocketnet_server_max_clients( server ) == 4 );

    rn_test_server_shutdown( server );
#if ROCKETNET_FIXED_POINT
}

// A buffered server can reserve a whole world broadcast between flushes.
// Check the public and transport plans against each other and the actual
// capacity of the loopback transport, with no sockets or worker threads.
void rocketnet_test_server_payload_ring_packets()
{
    rocketnet_server_config_t config;
    rocketnet_test_server_dev_keys_config( &config );
    rocketnet_check( config.payload_ring_packets == 0 );
    config.transport = "loopback";
    config.loopback_hub = rocketnet_test_loopback_hub();
    config.max_clients = 4;
    const size_t normal = rocketnet_server_required_memory( &config );
    rocketnet_check( normal > 0 );
    config.payload_ring_packets = 1;
    rocketnet_check( rocketnet_server_required_memory( &config ) == normal );
    config.payload_ring_packets = 16000;
    const size_t expanded = rocketnet_server_required_memory( &config );
    rocketnet_check( expanded > normal );

    rocketnet_server_transport_config_t transport;
    rocketnet_message_config_t message;
    uint32_t kbps;
    rocketnet_check( rocketnet_server_config_resolve( &config, false, &transport, &message, &kbps ) );
    rocketnet_check( transport.payload_ring_packets == 16000 );
    rocketnet_server_memory_plan_t small_plan, large_plan;
    rocketnet_check( rocketnet_server_transport_memory_plan( &transport, "loopback", large_plan ) );
    transport.payload_ring_packets = 0;
    rocketnet_check( rocketnet_server_transport_memory_plan( &transport, "loopback", small_plan ) );
    rocketnet_check( large_plan.transport_bytes - small_plan.transport_bytes == expanded - normal );
    rocketnet_check( large_plan.total_bytes - small_plan.total_bytes == expanded - normal );

    // The preceding revision stops before the new field, even if the
    // caller's storage has a nonzero value immediately after its prefix.
    config.config_bytes = ROCKETNET_SERVER_CONFIG_BYTES_9;
    rocketnet_check( rocketnet_server_required_memory( &config ) == normal );
    config.config_bytes = sizeof( config );
    transport.payload_ring_packets = 16000;
    for ( size_t bytes : { size_t( ROCKETNET_SERVER_TRANSPORT_CONFIG_BYTES_9 ), sizeof( transport ) } )
    {
        auto * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1:40000", &transport, bytes );
        rocketnet_check( server );
        const int expected = bytes == sizeof( transport ) ? 16000 : 256;
        rocketnet_check( rocketnet_server_transport_send_capacity( server ) == expected );
        rocketnet_check( rocketnet_server_transport_send_capacity_available( server ) == expected );
        rocketnet_server_transport_stop( server );
        for ( int i = 0; i < 8 && !rocketnet_server_transport_stopped( server ); ++i )
        {
            rocketnet_server_transport_update( server, ROCKETNET_TIME_SECONDS( 1000 ) );
        }
        rocketnet_check( rocketnet_server_transport_stopped( server ) );
        rocketnet_server_transport_destroy( server );
    }
    config.payload_ring_packets = ROCKETNET_SERVER_MAX_PAYLOAD_RING_PACKETS;
    rocketnet_check( rocketnet_server_required_memory( &config ) > expanded );
    for ( int invalid : { -1, ROCKETNET_SERVER_MAX_PAYLOAD_RING_PACKETS + 1 } )
    {
        config.payload_ring_packets = invalid;
        rocketnet_check( rocketnet_server_required_memory( &config ) == 0 );
        transport.payload_ring_packets = invalid;
        rocketnet_check( !rocketnet_server_transport_memory_plan( &transport, "loopback", large_plan ) );
    }
#endif // #if ROCKETNET_FIXED_POINT
}

// docs/ABI-EVOLUTION.md at the exported fill: an older caller's smaller
// config_bytes is filled only below that size (every byte at and past it
// keeps the caller's sentinel), and a newer caller's larger struct is filled
// in every field this library knows while its tail is never touched. Create
// accepts both sizes. The bytes written equal the current defaults byte for
// byte, padding included, because the library fills from a zeroed struct.

#define RN_TEST_CONFIG_SENTINEL 0xA5

static bool rn_test_bytes_are( const void * p, size_t bytes, uint8_t value )
{
    const uint8_t * b = (const uint8_t *) p;
    for ( size_t i = 0; i < bytes; i++ )
    {
        if ( b[i] != value )
        {
            return false;
        }
    }
    return true;
}

struct rn_test_newer_client_config_t
{
    struct rocketnet_client_config_t config;
    uint8_t tail[64];
};

struct rn_test_newer_server_config_t
{
    struct rocketnet_server_config_t config;
    uint8_t tail[64];
};

void rocketnet_test_public_config_bytes_older_and_newer()
{
    // client: the current defaults, the reference

    struct rocketnet_client_config_t client_defaults;
    rocketnet_check( rocketnet_client_default_config( &client_defaults ) == ROCKETNET_STATUS_OK );

    // older and smaller: everything from message_resend_delay_initial_ms on is past it
    {
        const size_t cut = offsetof( struct rocketnet_client_config_t, message_resend_delay_initial_ms );
        struct rocketnet_client_config_t older;
        memset( &older, RN_TEST_CONFIG_SENTINEL, sizeof( older ) );
        older.config_bytes = cut;

        rocketnet_check( rocketnet_client_default_config_internal( &older ) == ROCKETNET_STATUS_OK );
        rocketnet_check( older.config_bytes == cut );
        rocketnet_check( memcmp( (const uint8_t *) &older + sizeof( size_t ), (const uint8_t *) &client_defaults + sizeof( size_t ), cut - sizeof( size_t ) ) == 0 );
        rocketnet_check( rn_test_bytes_are( (const uint8_t *) &older + cut, sizeof( older ) - cut, RN_TEST_CONFIG_SENTINEL ) );

        enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
        struct rocketnet_client_t * client = rocketnet_client_create( NULL, &older, &status );
        rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );

        rn_test_client_shutdown( client );
        rocketnet_check( rocketnet_client_required_memory( &older ) == rocketnet_client_required_memory( &client_defaults ) );
    }

    // newer and larger: every field filled, the tail untouched
    {
        struct rn_test_newer_client_config_t newer;
        memset( &newer, RN_TEST_CONFIG_SENTINEL, sizeof( newer ) );
        newer.config.config_bytes = sizeof( newer );

        rocketnet_check( rocketnet_client_default_config_internal( &newer.config ) == ROCKETNET_STATUS_OK );
        rocketnet_check( newer.config.config_bytes == sizeof( newer ) );
        rocketnet_check( memcmp( (const uint8_t *) &newer.config + sizeof( size_t ), (const uint8_t *) &client_defaults + sizeof( size_t ),
                                 sizeof( struct rocketnet_client_config_t ) - sizeof( size_t ) ) == 0 );
        rocketnet_check( rn_test_bytes_are( newer.tail, sizeof( newer.tail ), RN_TEST_CONFIG_SENTINEL ) );

        enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
        struct rocketnet_client_t * client = rocketnet_client_create( NULL, &newer.config, &status );
        rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );

        rn_test_client_shutdown( client );
        rocketnet_check( rn_test_bytes_are( newer.tail, sizeof( newer.tail ), RN_TEST_CONFIG_SENTINEL ) );
    }

    // server: the same, with a small max_clients so create stays small

    struct rocketnet_server_config_t server_defaults;
    rocketnet_check( rocketnet_server_default_config( &server_defaults ) == ROCKETNET_STATUS_OK );

    {
        const size_t cut = offsetof( struct rocketnet_server_config_t, message_resend_delay_initial_ms );
        struct rocketnet_server_config_t older;
        memset( &older, RN_TEST_CONFIG_SENTINEL, sizeof( older ) );
        older.config_bytes = cut;

        rocketnet_check( rocketnet_server_default_config_internal( &older ) == ROCKETNET_STATUS_OK );
        rocketnet_check( older.config_bytes == cut );
        rocketnet_check( memcmp( (const uint8_t *) &older + sizeof( size_t ), (const uint8_t *) &server_defaults + sizeof( size_t ), cut - sizeof( size_t ) ) == 0 );
        rocketnet_check( rn_test_bytes_are( (const uint8_t *) &older + cut, sizeof( older ) - cut, RN_TEST_CONFIG_SENTINEL ) );

        older.max_clients = 4;

        enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
        struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &older, &status );
        rocketnet_check( server != NULL && status == ROCKETNET_STATUS_OK );

        rocketnet_check( rocketnet_server_max_clients( server ) == 4 );
        rn_test_server_shutdown( server );
    }

    {
        struct rn_test_newer_server_config_t newer;
        memset( &newer, RN_TEST_CONFIG_SENTINEL, sizeof( newer ) );
        newer.config.config_bytes = sizeof( newer );

        rocketnet_check( rocketnet_server_default_config_internal( &newer.config ) == ROCKETNET_STATUS_OK );
        rocketnet_check( newer.config.config_bytes == sizeof( newer ) );
        rocketnet_check( memcmp( (const uint8_t *) &newer.config + sizeof( size_t ), (const uint8_t *) &server_defaults + sizeof( size_t ),
                                 sizeof( struct rocketnet_server_config_t ) - sizeof( size_t ) ) == 0 );
        rocketnet_check( rn_test_bytes_are( newer.tail, sizeof( newer.tail ), RN_TEST_CONFIG_SENTINEL ) );

        newer.config.max_clients = 4;
        enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
        struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &newer.config, &status );
        rocketnet_check( server != NULL && status == ROCKETNET_STATUS_OK );

        rn_test_server_shutdown( server );
        rocketnet_check( rn_test_bytes_are( newer.tail, sizeof( newer.tail ), RN_TEST_CONFIG_SENTINEL ) );
    }
}

#undef RN_TEST_CONFIG_SENTINEL

// rocketnet_client_index is -1 for a NULL client (a counted misuse) and for a
// client that is not CONNECTED: only a CONNECTED client holds a server slot.

void rocketnet_test_public_client_index_not_connected()
{
    void ( *saved_assert )( const char * condition, const char * function, const char * file, int line ) = rn_assert_function;
    rocketnet_assert_function( rocketnet_test_null_assert_hook );

    const uint64_t before = rocketnet_api_misuse_count();
    rocketnet_check( rocketnet_client_index( NULL ) == -1 );
    rocketnet_check( rocketnet_api_misuse_count() == before + 1 );

    rocketnet_assert_function( saved_assert );

    struct rocketnet_client_config_t config;
    rocketnet_check( rocketnet_client_default_config( &config ) == ROCKETNET_STATUS_OK );

    enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &config, &status );
    rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );

    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );
    rocketnet_check( rocketnet_client_index( client ) == -1 );

    rocketnet_client_update( client, ROCKETNET_TIME_SECONDS( 1000 ) );
    rocketnet_check( rocketnet_client_index( client ) == -1 );

    rn_test_client_shutdown( client );
}

// Send rates: 0 is the endpoint's default rate, never the ceiling, and
// creates; a negative rate is refused at create with INVALID_ARGUMENT. The
// setters check the rate before the connection: a negative rate is
// INVALID_ARGUMENT even on a client or slot that is not CONNECTED, and any
// rate from 0 to ROCKETNET_SEND_KBPS_UNLIMITED there (that ceiling is
// INT_MAX, so no int rate lies past it; 0 and the ceiling are the ones
// called) is OK and a no-op (no connection to set it on;
// sdk/rocketnet_api.cpp rn_send_kbps_runtime). This file has no CONNECTED
// public client fixture, so the order is what is tested. The environment's
// rate overrides are cleared for the test.

void rocketnet_test_public_send_kbps_default_and_negative()
{
#if ROCKETNET_DEV
    struct rocketnet_test_env_guard_t client_kbps_guard, server_kbps_guard;
    rocketnet_test_env_clear( &client_kbps_guard, "ROCKETNET_CLIENT_SEND_KBPS" );
    rocketnet_test_env_clear( &server_kbps_guard, "ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS" );

#endif // #if ROCKETNET_DEV

    struct rocketnet_client_transport_config_t client_transport;
    struct rocketnet_server_transport_config_t server_transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;

    // client: 0 resolves to the default rate and creates

    struct rocketnet_client_config_t client_config;
    rocketnet_check( rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( client_config.send_kbps == ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS );

    client_config.send_kbps = 0;
    rocketnet_check( rocketnet_client_config_resolve( &client_config, true, &client_transport, &message, &kbps ) );
    rocketnet_check( kbps == ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS && message.client_send_kbps == ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS );

    enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &status );
    rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );

    rocketnet_client_update( client, ROCKETNET_TIME_SECONDS( 1000 ) );
    rocketnet_client_send_packets( client );
    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );

    // the setter: the rate is checked first, then the connection

    rocketnet_check( rocketnet_client_set_send_kbps( client, -1 ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_client_set_send_kbps( client, ROCKETNET_SEND_KBPS_UNLIMITED ) == ROCKETNET_STATUS_OK );   // in range, not CONNECTED: a no-op
    rocketnet_check( rocketnet_client_set_send_kbps( client, 0 ) == ROCKETNET_STATUS_OK );

    rn_test_client_shutdown( client );

    // client: a negative rate is refused at create

    client_config.send_kbps = -1;
    rocketnet_check( !rocketnet_client_config_resolve( &client_config, true, &client_transport, &message, &kbps ) );

    status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_client_create( NULL, &client_config, &status ) == NULL );
    rocketnet_check( status == ROCKETNET_STATUS_INVALID_ARGUMENT );

    // server: the same for per_client_send_kbps

    struct rocketnet_server_config_t server_config;
    rocketnet_check( rocketnet_server_default_config( &server_config ) == ROCKETNET_STATUS_OK );
    rocketnet_check( server_config.per_client_send_kbps == ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS );

    server_config.max_clients = 4;
    server_config.per_client_send_kbps = 0;

    rocketnet_check( rocketnet_server_config_resolve( &server_config, true, &server_transport, &message, &kbps ) );
    rocketnet_check( kbps == ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS && message.server_send_kbps == ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS );

    status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status );
    rocketnet_check( server != NULL && status == ROCKETNET_STATUS_OK );

    rocketnet_check( rocketnet_server_set_send_kbps( server, 0, -1 ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_server_set_send_kbps( server, 0, ROCKETNET_SEND_KBPS_UNLIMITED ) == ROCKETNET_STATUS_OK );   // in range, no CONNECTED client: a no-op
    rocketnet_check( rocketnet_server_set_send_kbps( server, 0, 0 ) == ROCKETNET_STATUS_OK );

    rn_test_server_shutdown( server );

    server_config.per_client_send_kbps = -1;
    rocketnet_check( !rocketnet_server_config_resolve( &server_config, true, &server_transport, &message, &kbps ) );

    status = ROCKETNET_STATUS_OK;
    rocketnet_check( rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status ) == NULL );
    rocketnet_check( status == ROCKETNET_STATUS_INVALID_ARGUMENT );

#if ROCKETNET_DEV
    rocketnet_test_env_restore( &server_kbps_guard );
    rocketnet_test_env_restore( &client_kbps_guard );
#endif // #if ROCKETNET_DEV
}

// A refused finish aborts the pending start (rn_message_object_finish, the
// one path under rocketnet_client_finish_message and
// rocketnet_server_finish_message; proofs/tla/RNSlots.tla FinishPending): finish with
// 0 bytes, or more than were started, returns 0 and leaves no start pending,
// so the next start is never refused as one already pending. A bare client
// message object on an empty link: no transport, no socket, no clock.

void rocketnet_test_refused_finish_aborts_pending_start()
{
    rn_message_link_t link;
    memset( &link, 0, sizeof( link ) );
    rn_message_object_t * object = rn_message_object_create( NULL, &link, 0, 1, NULL, NULL, 0, 1, ROCKETNET_TIME_SECONDS( 1000 ) );
    rocketnet_check( object != NULL );
    if ( !object )
    {
        return;
    }

    // bytes_written 0 is refused: the start is aborted

    uint8_t * pointer = rn_message_object_start( object, 0, 0, ROCKETNET_RELIABILITY_RELIABLE, 8 );
    rocketnet_check( pointer != NULL );

    rocketnet_check( object->connections[0].open.pending );
    rocketnet_check( rn_message_object_finish( object, 0, 0 ) == 0 );
    rocketnet_check( rn_message_open_count( object ) == 0 );

    // a new start is not refused as one already pending; bytes_written past
    // the start's bytes is refused and aborts it too

    pointer = rn_message_object_start( object, 0, 0, ROCKETNET_RELIABILITY_RELIABLE, 8 );
    rocketnet_check( pointer != NULL );

    rocketnet_check( rn_message_object_finish( object, 0, 9 ) == 0 );
    rocketnet_check( rn_message_open_count( object ) == 0 );

    // a finish with nothing pending asserts in a debug build and returns 0 in a release build

    void ( *saved_assert )( const char * condition, const char * function, const char * file, int line ) = rn_assert_function;
    rocketnet_assert_function( rocketnet_test_null_assert_hook );
    rocketnet_test_null_asserts = 0;

    rocketnet_check( rn_message_object_finish( object, 0, 8 ) == 0 );

    rocketnet_assert_function( saved_assert );
    rocketnet_check( rocketnet_test_null_asserts == ( ROCKETNET_ASSERTS ? 1 : 0 ) );

    // and the next start and a valid finish send

    pointer = rn_message_object_start( object, 0, 0, ROCKETNET_RELIABILITY_RELIABLE, 8 );
    rocketnet_check( pointer != NULL );
    if ( pointer )
    {
        memset( pointer, 0x5a, 8 );
    }

    rocketnet_check( rn_message_object_finish( object, 0, 8 ) != 0 );
    rocketnet_check( rn_message_open_count( object ) == 0 );

    rn_message_object_destroy( object );
}

#if ROCKETNET_DEV
void rocketnet_test_config_env_round_trip()
{
    // the derivation is mechanical: field name uppercased under the prefix

    char derived[128];
    rocketnet_check( rocketnet_config_env_var_name_for( "server", "transport", derived, sizeof( derived ) ) );
    rocketnet_check( strcmp( derived, "ROCKETNET_SERVER_TRANSPORT" ) == 0 );

    rocketnet_check( rocketnet_config_env_var_name_for( "client", "transport", derived, sizeof( derived ) ) );
    rocketnet_check( strcmp( derived, "ROCKETNET_CLIENT_TRANSPORT" ) == 0 );

    // each transport's network thread count has its own variable
    {
        const char * fields[] = { "num_xdp_threads", "num_gso_workers", "num_io_uring_workers", "num_rio_lanes",
                                  "num_iocp_completion_workers", "num_iocp_send_threads", "num_msgx_transmit_workers" };
        const char * names[] = { "ROCKETNET_SERVER_NUM_XDP_THREADS", "ROCKETNET_SERVER_NUM_GSO_WORKERS",
                                 "ROCKETNET_SERVER_NUM_IO_URING_WORKERS", "ROCKETNET_SERVER_NUM_RIO_LANES",
                                 "ROCKETNET_SERVER_NUM_IOCP_COMPLETION_WORKERS", "ROCKETNET_SERVER_NUM_IOCP_SEND_THREADS",
                                 "ROCKETNET_SERVER_NUM_MSGX_TRANSMIT_WORKERS" };
        for ( int i = 0; i < 7; ++i )
        {
            rocketnet_check( rocketnet_config_env_var_name_for( "server", fields[i], derived, sizeof( derived ) ) );
            rocketnet_check( strcmp( derived, names[i] ) == 0 );
        }
    }

    int num_client_fields = 0;
    const struct rocketnet_config_field_t * client_fields = rocketnet_client_transport_config_fields( &num_client_fields );
    struct rocketnet_client_transport_config_t client_config;
    rocketnet_test_config_table_round_trip( "client", &client_config, rocketnet_test_client_default_config_erased, client_fields, num_client_fields );

    int num_server_fields = 0;
    const struct rocketnet_config_field_t * server_fields = rocketnet_server_transport_config_fields( &num_server_fields );
    struct rocketnet_server_transport_config_t server_config;
    rocketnet_test_config_table_round_trip( "server", &server_config, rocketnet_test_server_default_config_erased, server_fields, num_server_fields );

    // both tables carry the transport field, as a string

    bool client_has_transport = false;
    for ( int i = 0; i < num_client_fields; i++ )
    {
        if ( strcmp( client_fields[i].name, "transport" ) == 0 && client_fields[i].kind == ROCKETNET_CONFIG_KIND_STRING )
        {
            client_has_transport = true;
        }
    }
    rocketnet_check( client_has_transport );

    bool server_has_transport = false;
    for ( int i = 0; i < num_server_fields; i++ )
    {
        if ( strcmp( server_fields[i].name, "transport" ) == 0 && server_fields[i].kind == ROCKETNET_CONFIG_KIND_STRING )
        {
            server_has_transport = true;
        }
    }
    rocketnet_check( server_has_transport );
}

// Each config field has one environment name per endpoint. The server table
// reads ROCKETNET_SERVER_<FIELD> and the client table reads
// ROCKETNET_CLIENT_<FIELD>, so a server and client in one process never share
// a variable. apply_env runs on structs; no socket is opened.

void rocketnet_test_config_env_names_are_per_endpoint()
{
    struct rocketnet_test_env_guard_t server_guard;
    rocketnet_test_env_save( &server_guard, "ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS" );

    struct rocketnet_test_env_guard_t client_guard;
    rocketnet_test_env_save( &client_guard, "ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS" );

    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS" );
    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS" );

    int num_server_fields = 0;
    const struct rocketnet_config_field_t * server_fields = rocketnet_server_transport_config_fields( &num_server_fields );

    int num_client_fields = 0;
    const struct rocketnet_config_field_t * client_fields = rocketnet_client_transport_config_fields( &num_client_fields );

    struct rocketnet_server_transport_config_t server_config;
    struct rocketnet_client_transport_config_t client_config;

    // the server name moves only the server config

    rocketnet_server_transport_default_config( &server_config );
    rocketnet_client_transport_default_config( &client_config );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS", "19", 1 );

    rocketnet_check( rocketnet_config_apply_env( "server", &server_config, server_fields, num_server_fields ) );
    rocketnet_check( rocketnet_config_apply_env( "client", &client_config, client_fields, num_client_fields ) );
    rocketnet_check( server_config.token_epoch_unix_seconds == 19 );
    rocketnet_check( client_config.token_epoch_unix_seconds == 0 );

    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS" );

    // the client name moves only the client config

    rocketnet_server_transport_default_config( &server_config );
    rocketnet_client_transport_default_config( &client_config );
    rocketnet_test_env_setenv( "ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS", "17", 1 );

    rocketnet_check( rocketnet_config_apply_env( "server", &server_config, server_fields, num_server_fields ) );
    rocketnet_check( rocketnet_config_apply_env( "client", &client_config, client_fields, num_client_fields ) );
    rocketnet_check( client_config.token_epoch_unix_seconds == 17 );
    rocketnet_check( server_config.token_epoch_unix_seconds == 0 );

    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS" );

    // a hand-built config gets no state-change callback it did not set: the
    // default-config function zeroes the struct and the table carries no
    // callback field, so the callback is NULL unless the caller set it

    struct rocketnet_client_transport_config_t hand_built;
    memset( &hand_built, 0, sizeof( hand_built ) );

    rocketnet_check( hand_built.state_change_callback == NULL );

    rocketnet_client_transport_default_config( &client_config );
    rocketnet_check( client_config.state_change_callback == NULL );

    rocketnet_test_env_restore( &server_guard );
    rocketnet_test_env_restore( &client_guard );
}

#endif // #if ROCKETNET_DEV

void rocketnet_test_handshake_deadline_is_configured()
{
    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config_current( &config );
    rocketnet_check( config.handshake_deadline_seconds == 5 );

    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_server_transport_config_fields( &num_fields );
    rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.handshake_deadline_seconds = 0;
    rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.handshake_deadline_seconds = 61;
    rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.handshake_deadline_seconds = 1;
    rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.handshake_deadline_seconds = 60;
    rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );
}

static void rocketnet_test_compact_acks()
{
    rocketnet_ack_block_t block = {};
    rocketnet_replay_protection_t replay = {};
    uint8_t bytes[ROCKETNET_ACK_BLOCK_MAX_BYTES] = {};
    rocketnet_check( rn_sparse_ack_build( bytes, 6, &replay ) == 0 );
    rocketnet_check( rn_sparse_ack_build( bytes, 7, &replay ) == 7 );
    rocketnet_check( rn_sparse_ack_read( &block, bytes, 7, UINT64_C( 1 ) << 32 ) == 7 && block.largest == 0 );
    rocketnet_check( !rocketnet_ack_block_read( &block, bytes, sizeof( bytes ), 0 ) );
    rocketnet_check( rocketnet_ack_block_build( bytes, sizeof( bytes ), &replay ) == 7 );
    rocketnet_check( !rn_sparse_ack_read( &block, bytes, 7, 0 ) );

    const uint64_t largest_values[] = { 64, 65, 4096, 4097, 0xffffffffULL, 0x100000000ULL, 0x100000001ULL };
    const uint64_t masks[] = { 1, 3, UINT64_MAX, 0x8000000000000001ULL, 0x5555555555555555ULL, 0x82001f07ULL };
    for ( uint64_t largest : largest_values )
    {
        for ( uint64_t mask : masks )
        {
            replay = {};
            for ( unsigned i = 64; i > 0; --i )
            {
                if ( mask & ( UINT64_C( 1 ) << ( i - 1 ) ) )
                {
                    rocketnet_replay_advance( &replay, largest - ( i - 1 ) );
                }
            }
            for ( int capacity : { 7, 15 } )
            {
                const int n = rn_sparse_ack_build( bytes, capacity, &replay );
                rocketnet_check( n == 7 || n == 15 );
                rocketnet_check( !rocketnet_ack_block_read( &block, bytes, sizeof( bytes ), largest ) );
                for ( int i = 0; i < n; ++i )
                {
                    rocketnet_check( !rn_sparse_ack_read( &block, bytes, i, largest ) );
                }
                rocketnet_check( !rn_sparse_ack_read( &block, bytes, n, largest - 1 ) );
                rocketnet_check( rn_sparse_ack_read( &block, bytes, n, largest ) == n && block.largest == largest );
                uint64_t received = 0;
                unsigned offset = 0;
                for ( int i = -1; i < block.num_ranges; ++i )
                {
                    if ( i >= 0 )
                    {
                        offset += block.range_gap[i];
                    }
                    const unsigned length = i < 0 ? block.first_range_length : block.range_length[i];
                    rocketnet_check( offset + length <= 64 );
                    for ( unsigned j = 0; j < length; ++j )
                    {
                        received |= UINT64_C( 1 ) << offset++;
                    }
                }
                rocketnet_check( received == ( capacity == 7 ? mask & ~( mask + 1 ) : mask ) );
            }
        }
    }
}

static void rocketnet_test_low_bandwidth_buffers()
{
    rocketnet_check( rocketnet_server_receive_buffer_request( 20000, false ) == 500000000 );
    rocketnet_check( rocketnet_server_receive_buffer_request( 20000, true ) == 60000000 );
    rocketnet_check( rocketnet_server_receive_buffer_request( INT_MAX, true ) == INT_MAX );
    rocketnet_check( rocketnet_server_receive_buffer_request( 1, true ) == 65536 );
    rocketnet_check( rocketnet_server_send_buffer_request( 1, true ) == 65536 );
    rocketnet_check( rocketnet_server_send_buffer_request( 20000, true ) == 262144 );
    rocketnet_check( rocketnet_server_transport_receive_buffer_request( "xdp", 20000, true ) == 0 );
    rocketnet_check( rocketnet_server_transport_receive_buffer_request( "custom", 20000, true ) == 0 );

    rocketnet_message_config_t message;
    rocketnet_client_transport_config_t client_transport;
    rocketnet_client_config_t client;
    uint32_t kbps = 0;
    rocketnet_check( rocketnet_client_default_config( &client ) == ROCKETNET_STATUS_OK );
    rocketnet_client_transport_io_config_t io = {};
    io.transport = &client_transport;
    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) );
    rocketnet_check( rocketnet_client_socket_send_buffer( &io ) == ROCKETNET_SOCKET_SEND_BUFFER_SIZE );
    rocketnet_check( rocketnet_client_socket_receive_buffer( &io ) == ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    client.low_bandwidth = 1;
    rocketnet_check( rocketnet_client_config_resolve( &client, false, &client_transport, &message, &kbps ) );
    rocketnet_check( rocketnet_client_socket_send_buffer( &io ) == 65536 );
    rocketnet_check( rocketnet_client_socket_receive_buffer( &io ) == 65536 );

    rocketnet_server_config_t server;
    rocketnet_test_server_dev_keys_config( &server );
    server.low_bandwidth = 1;
    rocketnet_server_transport_config_t config;
    rocketnet_check( rocketnet_server_config_resolve( &server, false, &config, &message, &kbps ) );
    rocketnet_check( config.low_bandwidth == 1 );
#if ROCKETNET_DEV
    rocketnet_test_env_guard_t client_mode, server_mode;
    rocketnet_test_env_save( &client_mode, "ROCKETNET_CLIENT_LOW_BANDWIDTH" );
    rocketnet_test_env_save( &server_mode, "ROCKETNET_SERVER_LOW_BANDWIDTH" );
    rocketnet_test_env_setenv( client_mode.name, "2", 1 );
    rocketnet_test_env_setenv( server_mode.name, "2", 1 );
    rocketnet_check( rocketnet_client_config_resolve( &client, true, &client_transport, &message, &kbps ) );
    rocketnet_check( client_transport.low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT && message.num_channels == 1 );
    rocketnet_check( rocketnet_server_config_resolve( &server, true, &config, &message, &kbps ) );
    rocketnet_check( config.low_bandwidth == ROCKETNET_LOW_BANDWIDTH_COMPACT && message.packets_in_flight == 64 );
    rocketnet_test_env_setenv( client_mode.name, "3", 1 );
    rocketnet_test_env_setenv( server_mode.name, "3", 1 );
    rocketnet_check( !rocketnet_client_config_resolve( &client, true, &client_transport, &message, &kbps ) );
    rocketnet_check( !rocketnet_server_config_resolve( &server, true, &config, &message, &kbps ) );
    rocketnet_test_env_restore( &server_mode );
    rocketnet_test_env_restore( &client_mode );
    rocketnet_check( rocketnet_server_config_resolve( &server, false, &config, &message, &kbps ) );
#endif // #if ROCKETNET_DEV
    const char * transports[] = { "portable", "msgx", "gso", "io_uring", "iocp", "rio", "xdp" };
    for ( const char * transport : transports )
    {
        const bool xdp = strcmp( transport, "xdp" ) == 0;
        rocketnet_check( rocketnet_server_transport_receive_buffer_request( transport, 20000, true ) == ( xdp ? 0 : 60000000 ) );
        rocketnet_host_memory_estimate_t regular, low;
        config.low_bandwidth = 0;
        if ( !rocketnet_server_transport_host_memory_estimate( &config, transport, &regular ) )
        {
            continue;
        }
        config.low_bandwidth = 1;
        rocketnet_check( rocketnet_server_transport_host_memory_estimate( &config, transport, &low ) );
        rocketnet_check( low.total_bytes < regular.total_bytes );
        rocketnet_check( low.sockets == regular.sockets );
        if ( xdp )
        {
            rocketnet_check( low.umem_bytes * 4 == regular.umem_bytes );
            rocketnet_check( low.xdp_ring_bytes * 4 == regular.xdp_ring_bytes );
            rocketnet_check( low.allocator_bytes < regular.allocator_bytes );
        }
        else
        {
            rocketnet_check( low.socket_send_buffer_bytes < regular.socket_send_buffer_bytes );
            rocketnet_check( low.socket_receive_buffer_bytes < regular.socket_receive_buffer_bytes );
        }
    }
}

static void rocketnet_test_low_bandwidth_timing()
{
    rn_window_ack_t ack = {};
    ack.resend_delay_max = ROCKETNET_TIME_MS( 2000 );
    ack.resend_delay = ack.resend_delay_max;
    rocketnet_check( rn_window_ack_resend_delay( &ack ) == ack.resend_delay );
    ack.low_bandwidth = true;
    rocketnet_check( rn_window_ack_resend_delay( &ack ) > ROCKETNET_TIME_MS( 99 ) );
    rocketnet_check( rn_window_ack_resend_delay( &ack ) <= ROCKETNET_TIME_MS( 100 ) );
    ack.has_rtt = 1;
    ack.resend_delay = ROCKETNET_TIME_MS( 350 );
    rocketnet_check( rn_window_ack_resend_delay( &ack ) > ROCKETNET_TIME_MS( 349 ) );
    rocketnet_check( rn_window_ack_resend_delay( &ack ) <= ack.resend_delay );
    ack.resend_delay_min = ack.resend_delay_max = ROCKETNET_TIME_MS( 50 );
    rocketnet_check( rn_window_ack_resend_delay( &ack ) > ROCKETNET_TIME_MS( 49 ) );
    rocketnet_check( rn_window_ack_resend_delay( &ack ) <= ROCKETNET_TIME_MS( 50 ) );
}

void rocketnet_test_config_validation()
{
    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_server_transport_config_fields( &num_fields );

    // ranges refuse loudly, never clamp; zero passes only where the field
    // declares it means the default

    struct rocketnet_server_transport_config_t config;

    rocketnet_server_transport_default_config_current( &config );
    rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.max_clients = 0;
    rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.max_clients = ROCKETNET_MAX_CLIENTS + 1;
    rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );

    config.max_clients = ROCKETNET_MAX_CLIENTS;
    rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );

    // each network thread count's range is its transport's own: zero (the
    // default) and 1 .. the limit pass, one past the limit and below zero
    // are refused

    {
        struct rn_test_thread_range_t
        {
            int * field;
            int max;
        };
        rocketnet_server_transport_default_config_current( &config );
        const rn_test_thread_range_t ranges[] = {
            { &config.num_xdp_threads, ROCKETNET_XDP_MAX_THREADS },
            { &config.num_gso_workers, ROCKETNET_GSO_MAX_WORKERS },
            { &config.num_io_uring_workers, ROCKETNET_IO_URING_MAX_WORKERS },
            { &config.num_rio_lanes, ROCKETNET_RIO_MAX_LANES },
            { &config.num_iocp_completion_workers, ROCKETNET_IOCP_MAX_COMPLETION_WORKERS },
            { &config.num_iocp_send_threads, ROCKETNET_IOCP_MAX_SEND_THREADS },
            { &config.num_msgx_transmit_workers, ROCKETNET_MSGX_MAX_TRANSMIT_WORKERS },
        };
        for ( const rn_test_thread_range_t & range : ranges )
        {
            rocketnet_server_transport_default_config_current( &config );
            for ( int value : { 0, 1, range.max } )
            {
                *range.field = value;
                rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );
            }
            for ( int value : { -1, range.max + 1 } )
            {
                *range.field = value;
                rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );
            }
        }
    }

    // each Linux transport's cpu 0 setting: zero (the default, reserved),
    // ROCKETNET_CPU_0_RESERVED and ROCKETNET_CPU_0_NOT_RESERVED pass; below
    // zero and past NOT_RESERVED are refused

    {
        rocketnet_server_transport_default_config_current( &config );
        rocketnet_check( config.gso_reserve_cpu_0 == 0 && config.io_uring_reserve_cpu_0 == 0 && config.portable_reserve_cpu_0 == 0 );
        int * reserve[] = { &config.gso_reserve_cpu_0, &config.io_uring_reserve_cpu_0, &config.portable_reserve_cpu_0 };
        for ( int * field : reserve )
        {
            rocketnet_server_transport_default_config_current( &config );
            for ( int value : { 0, ROCKETNET_CPU_0_RESERVED, ROCKETNET_CPU_0_NOT_RESERVED } )
            {
                *field = value;
                rocketnet_check( rocketnet_config_validate( "server", &config, fields, num_fields ) );
            }
            for ( int value : { -1, ROCKETNET_CPU_0_NOT_RESERVED + 1 } )
            {
                *field = value;
                rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );
            }
        }
    }

    // an unterminated transport string is refused, not read past

    rocketnet_server_transport_default_config_current( &config );
    memset( config.transport, 'x', sizeof( config.transport ) );
    rocketnet_check( !rocketnet_config_validate( "server", &config, fields, num_fields ) );

#if ROCKETNET_DEV
    // env parses are strict: the whole value or a loud failure

    struct rocketnet_test_env_guard_t guard;

    rocketnet_test_env_save( &guard, "ROCKETNET_SERVER_MAX_CLIENTS" );

    rocketnet_server_transport_default_config_current( &config );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "abc", 1 );
    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "12x", 1 );
    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    // strtoll's lenient spellings are refused before it ever runs: no
    // leading whitespace, no '+', digits only

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "+5", 1 );
    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", " 5", 1 );
    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "99999999999999999999", 1 );
    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    // the empty value is ignored as unset, with a log line, leaving the
    // field untouched -- and the LOG LINE is asserted, not assumed: the
    // return value and the field alone cannot tell "set to empty" from
    // "not set at all", so without the capture this case would still pass
    // if the empty branch vanished entirely. the unit environment table
    // stores the empty value present on every platform, windows included

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "", 1 );
    rocketnet_server_transport_default_config_current( &config );

    rocketnet_test_captured_log[0] = '\0';
    const enum rocketnet_log_level_t empty_saved_level = rocketnet_log_level_current();
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_check( rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_log_level( empty_saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    rocketnet_check( config.max_clients == ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( strstr( rocketnet_test_captured_log, "config ignores empty ROCKETNET_SERVER_MAX_CLIENTS" ) != NULL );

    rocketnet_test_env_restore( &guard );

    rocketnet_test_env_save( &guard, "ROCKETNET_SERVER_PROTOCOL_ID" );
    rocketnet_server_transport_default_config_current( &config );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_PROTOCOL_ID", "-5", 1 );

    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_test_env_restore( &guard );

    // byte fields demand base64 of exactly the field's length

    rocketnet_test_env_save( &guard, "ROCKETNET_SERVER_PACKET_FILTER" );
    rocketnet_server_transport_default_config_current( &config );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_PACKET_FILTER", "zzzz", 1 );                  // decodes to 3 bytes, not 4

    rocketnet_check( !rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_PACKET_FILTER", "AAECAw==", 1 );              // 4 bytes: 00 01 02 03
    rocketnet_server_transport_default_config_current( &config );
    rocketnet_check( rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    const uint8_t expected_filter[4] = { 0x00, 0x01, 0x02, 0x03 };
    rocketnet_check( memcmp( config.packet_filter, expected_filter, 4 ) == 0 );

    rocketnet_test_env_restore( &guard );
#endif // #if ROCKETNET_DEV
}

void rocketnet_test_transport_order_parse()
{
    const int linux_server[] = { ROCKETNET_TRANSPORT_XDP, ROCKETNET_TRANSPORT_GSO, ROCKETNET_TRANSPORT_PORTABLE };
    const int mac_endpoint[] = { ROCKETNET_TRANSPORT_MSGX, ROCKETNET_TRANSPORT_PORTABLE };

    struct rocketnet_transport_order_t transport_order;

    // auto -- and its spellings NULL, "", and whitespace -- expands to the
    // availability order

    rocketnet_check( rocketnet_transport_order_parse( NULL, linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 3 && transport_order.num_skipped == 0 );
    rocketnet_check( transport_order.candidates[0] == ROCKETNET_TRANSPORT_XDP && transport_order.candidates[1] == ROCKETNET_TRANSPORT_GSO && transport_order.candidates[2] == ROCKETNET_TRANSPORT_PORTABLE );

    rocketnet_check( rocketnet_transport_order_parse( "auto", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 3 );

    rocketnet_check( rocketnet_transport_order_parse( "", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 3 );

    rocketnet_check( rocketnet_transport_order_parse( "  auto  ", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 3 );

    // a one-element list is a pin; an explicit list is exactly that list,
    // in exactly that order, with no implicit floor appended

    rocketnet_check( rocketnet_transport_order_parse( "gso", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 1 && transport_order.candidates[0] == ROCKETNET_TRANSPORT_GSO );

    rocketnet_check( rocketnet_transport_order_parse( "gso,xdp", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 2 );
    rocketnet_check( transport_order.candidates[0] == ROCKETNET_TRANSPORT_GSO && transport_order.candidates[1] == ROCKETNET_TRANSPORT_XDP );

    rocketnet_check( rocketnet_transport_order_parse( " gso , portable ", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 2 );

    // known names absent here are skipped softly, so one fleet-wide line
    // deploys unmodified to heterogeneous boxes

    rocketnet_check( rocketnet_transport_order_parse( "xdp,gso,msgx,portable", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 3 && transport_order.num_skipped == 1 );
    rocketnet_check( transport_order.skipped[0] == ROCKETNET_TRANSPORT_MSGX );

    rocketnet_check( rocketnet_transport_order_parse( "xdp,gso,msgx,portable", mac_endpoint, 2, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 2 && transport_order.num_skipped == 2 );
    rocketnet_check( transport_order.candidates[0] == ROCKETNET_TRANSPORT_MSGX && transport_order.candidates[1] == ROCKETNET_TRANSPORT_PORTABLE );

    // a list whose every name was skipped names no transport for this
    // endpoint: the parse falls to the availability order, loudly, so a
    // fleet-wide line never bricks an endpoint it was not addressing

    rocketnet_check( rocketnet_transport_order_parse( "xdp", mac_endpoint, 2, &transport_order ) );
    rocketnet_check( transport_order.num_skipped == 1 && transport_order.skipped[0] == ROCKETNET_TRANSPORT_XDP );
    rocketnet_check( transport_order.num_candidates == 2 );
    rocketnet_check( transport_order.candidates[0] == ROCKETNET_TRANSPORT_MSGX && transport_order.candidates[1] == ROCKETNET_TRANSPORT_PORTABLE );

    // typos are not skips: a name in no transport set fails loudly

    rocketnet_check( !rocketnet_transport_order_parse( "protable", linux_server, 3, &transport_order ) );
    rocketnet_check( !rocketnet_transport_order_parse( "GSO", linux_server, 3, &transport_order ) );
    rocketnet_check( !rocketnet_transport_order_parse( "gso,,portable", linux_server, 3, &transport_order ) );
    rocketnet_check( !rocketnet_transport_order_parse( ",", linux_server, 3, &transport_order ) );
    rocketnet_check( !rocketnet_transport_order_parse( "auto,gso", linux_server, 3, &transport_order ) );
    // one past ROCKETNET_MAX_TRANSPORT_CANDIDATES (16), available and skipped
    rocketnet_check( !rocketnet_transport_order_parse( "portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable,portable", linux_server, 3, &transport_order ) );
    rocketnet_check( !rocketnet_transport_order_parse( "msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx,msgx", linux_server, 3, &transport_order ) );

    // duplicates of an available name are allowed: trying a rung twice is
    // the operator's list, honored as written

    rocketnet_check( rocketnet_transport_order_parse( "gso,gso", linux_server, 3, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 2 );
}

void rocketnet_test_portable_server_release_gate()
{
    int server_count = 0;
    int client_count = 0;
    const int * servers = rocketnet_server_transport_io_availability( &server_count );
    const int * clients = rocketnet_client_transport_io_availability( &client_count );

    bool portable_server = false;
    bool portable_client = false;
    for ( int i = 0; i < server_count; ++i )
    {
        portable_server |= servers[i] == ROCKETNET_TRANSPORT_PORTABLE;
    }
    for ( int i = 0; i < client_count; ++i )
    {
        portable_client |= clients[i] == ROCKETNET_TRANSPORT_PORTABLE;
    }

    rocketnet_check( portable_server && portable_client );

    struct rocketnet_transport_order_t transport_order;
    rocketnet_check( rocketnet_transport_order_parse( "auto", servers, server_count, &transport_order ) );

    bool portable_in_auto = false;
    for ( int i = 0; i < transport_order.num_candidates; ++i )
    {
        portable_in_auto |= transport_order.candidates[i] == ROCKETNET_TRANSPORT_PORTABLE;
    }
    rocketnet_check( portable_in_auto );

    rocketnet_check( rocketnet_transport_order_parse( " portable ", servers, server_count, &transport_order ) );
    rocketnet_check( transport_order.num_candidates == 1 && transport_order.candidates[0] == ROCKETNET_TRANSPORT_PORTABLE );
}

// A port-zero public address asks the KERNEL for a port, so it only
// means anything to a transport that discovers what it was granted and hands
// it back. the portable and msgx rungs discover through the platform
// socket's bind_address parameter, the gso rung through its own; the xdp
// rung takes an address STRING and hands nothing back, so a port-zero
// address granted on xdp would advertise port 0 -- connect tokens minted
// from rocketnet_server_transport_port() would name port 0, the cookie gate
// would never match, and nothing would say why.
//
// the question is per TRANSPORT, not per build: create is a loop over
// candidates, so the rule asks every candidate the same question at the
// top of that loop and a rung that cannot discover refuses a port-zero
// address the way every other rung refusal works -- the transport order falls to a
// rung that can, and a PIN on a non-discovering rung refuses the create.
//
// WHAT THIS TEST REACHES, honestly: only the per-transport table below
// (rocketnet_transport_discovers_bound_port). The refusal and its status,
// TRANSPORT_PORT_ZERO_UNSUPPORTED, are checked in
// tests/test_unit_status_server_transport_create_internal.cpp on the legs
// where a non-discovering transport exists (linux). The defect itself -- a GRANTED xdp socket advertising port 0 -- is not
// reachable here at any privilege: the suite installs the commit barrier
// structurally, so the committing xdp create never runs under a test. That
// half is a documented manual reproduction, not an assertion.

void rocketnet_test_server_port_zero_needs_a_discovering_transport()
{
    // every transport answers the question, and the answers are the ones the
    // rungs actually implement -- checked against the code in the table's
    // own comment, rung by rung

    rocketnet_check( rocketnet_transport_discovers_bound_port( ROCKETNET_TRANSPORT_PORTABLE ) );
    rocketnet_check( rocketnet_transport_discovers_bound_port( ROCKETNET_TRANSPORT_MSGX ) );
    rocketnet_check( rocketnet_transport_discovers_bound_port( ROCKETNET_TRANSPORT_GSO ) );
    rocketnet_check( rocketnet_transport_discovers_bound_port( ROCKETNET_TRANSPORT_IO_URING ) );
    rocketnet_check( !rocketnet_transport_discovers_bound_port( ROCKETNET_TRANSPORT_XDP ) );

    // and out of range fails safe rather than reading off the end

    rocketnet_check( !rocketnet_transport_discovers_bound_port( -1 ) );
    rocketnet_check( !rocketnet_transport_discovers_bound_port( ROCKETNET_NUM_TRANSPORTS ) );
}

#if ROCKETNET_XDP

// the R4 matcher against fixture strings of real /proc/interrupts lines:
// transport-prefixed names from the exact families B3 tells operators to
// build, plus the substring traps -- pure string logic, held here so the
// pre-flight's and the script's shared boundary rule cannot drift
// unwitnessed

void rocketnet_test_xdp_interrupt_matcher()
{
    // real transport lines (i40e, ice, ixgbe-style, virtio, and a real mlx5
    // completion vector) plus CONSTRUCTED trap lines -- the VLAN pair and
    // the substring traps are synthetic by design, they exist to pin the
    // boundary rule, and this comment says so rather than calling them
    // real. the honest limit is also pinned: mlx5's completion vectors
    // carry NO netdev name, so no netdev can match them -- the pre-flight
    // states that limit instead of claiming there is nothing to pin. the
    // script's selftest mode holds its awk matcher to the SAME CASE SET,
    // transcribed (the deliberate byte differences are recorded there).

    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 24:  0  0  IR-PCI-MSI 524288-edge      i40e-ens1f0-TxRx-0\n", "ens1f0" ) );
    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 25:  0  0  IR-PCI-MSI 524289-edge      ice-ens1f0-TxRx-1\n", "ens1f0" ) );
    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 26:  0  0  PCI-MSI 49152-edge      eth0-TxRx-0\n", "eth0" ) );
    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 27:  0  0  PCI-MSI 1048577-edge      eth0\n", "eth0" ) );
    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 28:  0  0  PCI-MSI 65536-edge      virtio0-input.0\n", "virtio0" ) );

    // vlan sub-interfaces are their own names: the parent must not claim
    // the child's lines and the child matches its own literally (the dot
    // is a character, never a wildcard)

    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 29:  0  0  PCI-MSI 49153-edge      eth0.100-TxRx-0\n", "eth0" ) );
    rocketnet_check( rocketnet_server_socket_interrupt_line_matches_interface(
        " 29:  0  0  PCI-MSI 49153-edge      eth0.100-TxRx-0\n", "eth0.100" ) );
    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 30:  0  0  PCI-MSI 49154-edge      eth0x100-TxRx-0\n", "eth0.100" ) );

    // the substring traps stay traps

    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 30:  0  0  PCI-MSI 2097152-edge      velocity0-tx\n", "lo" ) );
    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        "LOC:  12345  67890   Local timer interrupts\n", "lo" ) );
    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 31:  0  0  PCI-MSI 2097153-edge      ens1f10-TxRx-0\n", "ens1f0" ) );
    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 32:  0  0  PCI-MSI 2097154-edge      eth00\n", "eth0" ) );
    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 33:  0  0  PCI-MSI 2097156-edge      xeth0-TxRx-0\n", "eth0" ) );

    // the honest limit: a real mlx5 completion vector line names no
    // netdev, so no netdev matches it -- R4 for that class is stated
    // unverifiable-by-name, never silently passed as nothing-to-pin

    rocketnet_check( !rocketnet_server_socket_interrupt_line_matches_interface(
        " 34:  0  0  IR-PCI-MSI 1048580-edge      mlx5_comp0@pci:0000:03:00.0\n", "ens1f0" ) );
}

// the R4 reader over /proc/interrupts lines longer than its buffer, as a host
// with more than about 372 cpus prints them (11 bytes a cpu): each line yields
// its own IRQ once, wherever the read splits the interface name, and a line
// whose number is not followed by ':' is not an IRQ line

static char interrupt_reader_text[65536];

static int interrupt_reader_append( int length, const char * text )
{
    const int written = snprintf( interrupt_reader_text + length, sizeof( interrupt_reader_text ) - (size_t) length, "%s", text );
    rocketnet_check( written >= 0 && length + written < (int) sizeof( interrupt_reader_text ) );
    return length + written;
}

void rocketnet_test_xdp_interrupt_reader_long_lines()
{
    // the name split by the read at each of its bytes

    for ( int split = 1; split <= 12; split++ )
    {
        int length = interrupt_reader_append( 0, "  45:" );
        while ( length < 4095 - split )
        {
            length = interrupt_reader_append( length, " " );
        }
        length = interrupt_reader_append( length, " eth0-TxRx-0\n" );
        length = interrupt_reader_append( length, "98765 eth0\n" );

        FILE * interrupts = fmemopen( interrupt_reader_text, (size_t) length, "r" );
        rocketnet_check( interrupts );

        int irq = 0;
        rocketnet_check( rocketnet_server_socket_interrupt_next_irq( interrupts, "eth0", &irq ) );
        rocketnet_check( irq == 45 );
        rocketnet_check( !rocketnet_server_socket_interrupt_next_irq( interrupts, "eth0", &irq ) );

        (void) fclose( interrupts );
    }

    // 400 cpus in the kernel's layout: the continuation of the line is not
    // an IRQ line of its own

    int length = interrupt_reader_append( 0, "  45:" );
    for ( int cpu = 0; cpu < 400; cpu++ )
    {
        char count[16];
        (void) snprintf( count, sizeof( count ), " %10u", 1000u + (unsigned) cpu );
        length = interrupt_reader_append( length, count );
    }
    length = interrupt_reader_append( length, "  IR-PCI-MSI 524288-edge      eth0-TxRx-0\n" );
    length = interrupt_reader_append( length, "  46:          0  IR-PCI-MSI 524289-edge      eth0-TxRx-1\n" );

    FILE * interrupts = fmemopen( interrupt_reader_text, (size_t) length, "r" );
    rocketnet_check( interrupts );

    int irq = 0;
    rocketnet_check( rocketnet_server_socket_interrupt_next_irq( interrupts, "eth0", &irq ) );
    rocketnet_check( irq == 45 );
    rocketnet_check( rocketnet_server_socket_interrupt_next_irq( interrupts, "eth0", &irq ) );
    rocketnet_check( irq == 46 );
    rocketnet_check( !rocketnet_server_socket_interrupt_next_irq( interrupts, "eth0", &irq ) );

    (void) fclose( interrupts );
}

#endif // #if ROCKETNET_XDP

#if ROCKETNET_DEV
static void rocketnet_test_config_bytes_exact_fields( const char * name, void * config,
                                                      const rocketnet_config_field_t * fields, int num_fields )
{
    for ( int i = 0; i < num_fields; ++i )
    {
        const rocketnet_config_field_t * field = &fields[i];
        if ( field->kind != ROCKETNET_CONFIG_KIND_BYTES || ( field->flags & ROCKETNET_CONFIG_NO_ENV ) != 0 )
        {
            continue;
        }

        rocketnet_check( field->size >= 1 && field->size <= 256 );

        char env_name[256];
        rocketnet_check( rocketnet_config_env_var_name_for( name, field->name, env_name, sizeof( env_name ) ) );

        rocketnet_test_env_guard_t guard;
        rocketnet_test_env_save( &guard, env_name );

        for ( int delta = field->size == 1 ? 0 : -1; delta <= 1; ++delta )
        {
            uint8_t bytes[257];
            for ( int j = 0; j < (int) sizeof( bytes ); ++j )
            {
                bytes[j] = (uint8_t) ( j * 13 + 7 );
            }

            char encoded[512];
            rocketnet_check( rocketnet_base64_encode_data( bytes, (size_t) ( field->size + delta ), encoded, sizeof( encoded ) ) > 0 );
            rocketnet_test_env_setenv( env_name, encoded, 1 );

            uint8_t * destination = (uint8_t *) config + field->offset;
            uint8_t before[256];
            memset( before, 0xA5, (size_t) field->size );
            memcpy( destination, before, (size_t) field->size );

            const bool accepted = rocketnet_config_apply_env( name, config, field, 1 );
            rocketnet_check( accepted == ( delta == 0 ) );
            rocketnet_check( memcmp( destination, accepted ? bytes : before, (size_t) field->size ) == 0 );
        }

        rocketnet_test_env_restore( &guard );
    }
}

void rocketnet_test_config_bytes_exact()
{
    rocketnet_client_transport_config_t client = {};
    rocketnet_server_transport_config_t server = {};

    int count = 0;
    const rocketnet_config_field_t * fields = rocketnet_client_transport_config_fields( &count );
    rocketnet_test_config_bytes_exact_fields( "client", &client, fields, count );

    fields = rocketnet_server_transport_config_fields( &count );
    rocketnet_test_config_bytes_exact_fields( "server", &server, fields, count );

    uint8_t tiny = 0;
    const rocketnet_config_field_t tiny_fields[1] = { { "test_one_byte", ROCKETNET_CONFIG_KIND_BYTES, 0, 1, 0, 0, 0 } };
    rocketnet_test_config_bytes_exact_fields( "one-byte fixture", &tiny, tiny_fields, 1 );
}

// Every override logs the variable and displaced value while keeping secret
// material out of both success and refusal diagnostics.
void rocketnet_test_config_override_logging()
{
    struct rocketnet_test_env_guard_t clients_guard;
    rocketnet_test_env_save( &clients_guard, "ROCKETNET_SERVER_MAX_CLIENTS" );

    struct rocketnet_test_env_guard_t secret_guard;
    rocketnet_test_env_save( &secret_guard, "ROCKETNET_SERVER_SERVER_KEY" );

    uint8_t secret_bytes[32];
    for ( int i = 0; i < 32; i++ )
    {
        secret_bytes[i] = (uint8_t) ( i * 11 + 5 );
    }

    char secret_base64[64];
    rocketnet_check( rocketnet_base64_encode_data( secret_bytes, 32, secret_base64, sizeof( secret_base64 ) ) > 0 );

    rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "77", 1 );
    rocketnet_test_env_setenv( "ROCKETNET_SERVER_SERVER_KEY", secret_base64, 1 );

    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_server_transport_config_fields( &num_fields );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config( &config );

    rocketnet_test_captured_log[0] = '\0';
    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_check( rocketnet_config_apply_env( "server", &config, fields, num_fields ) );

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    rocketnet_check( config.max_clients == 77 );

    // the non-secret override logs the variable, the value, and what it
    // displaced. The server key is a secret field: its variable is read and
    // applied, and the log names the variable with the value and the
    // displaced value redacted, so its encoding appears nowhere in the log

    rocketnet_check( strstr( rocketnet_test_captured_log, "ROCKETNET_SERVER_MAX_CLIENTS=77" ) != NULL );
    char displaced[32];
    (void) snprintf( displaced, sizeof( displaced ), "(displaces %d)", ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( strstr( rocketnet_test_captured_log, displaced ) != NULL );
    rocketnet_check( memcmp( config.server_key, secret_bytes, ROCKETNET_SERVER_KEY_BYTES ) == 0 );
    rocketnet_check( strstr( rocketnet_test_captured_log, "ROCKETNET_SERVER_SERVER_KEY=(redacted) (displaces (redacted))" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log, secret_base64 ) == NULL );

    rocketnet_test_env_restore( &clients_guard );
    rocketnet_test_env_restore( &secret_guard );
}

#endif // #if ROCKETNET_DEV

// the ROCKETNET_LOG_LEVEL override's parse-and-apply step, defined in
// rocketnet.cpp and called by rocketnet_init. internal to the sdk, so it has
// no public header declaration; the suite drives the same function rather
// than a copy of its logic.

void rocketnet_log_level_override_apply( const char * value );

extern "C" void rocketnet_test_c_caller_log_level( int level );

void rocketnet_test_log_level_refuses_out_of_range()
{
    // the level this test found, restored at the end: moving the level must
    // not leak into the next test

    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();

    // the setter takes only a defined level, NONE (0) through SPAM (5). a
    // value outside that range leaves the level in force rather than
    // storing it, so a caller cannot silence the library by accident

    // -1 is what a C caller can pass, so it is passed from C (tests/c_caller.c):
    // in C++ a value outside the enum's range of values cannot be formed

    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );
    rocketnet_test_c_caller_log_level( -1 );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_test_c_caller_log_level( 6 );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    // every defined level round-trips

    for ( int level = ROCKETNET_LOG_LEVEL_NONE; level <= ROCKETNET_LOG_LEVEL_SPAM; level++ )
    {
        rocketnet_log_level( (enum rocketnet_log_level_t) level );
        rocketnet_check( rocketnet_log_level_current() == level );
    }

    // the override path parses strictly and applies only an in-range value:
    // a word, an out-of-range number, a negative and the empty string are
    // all refused, and the level stays where it was

    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_log_level_override_apply( "abc" );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_log_level_override_apply( "9" );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_log_level_override_apply( "-1" );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    rocketnet_log_level_override_apply( "" );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_INFO );

    // a valid override behaves exactly as before

    rocketnet_log_level_override_apply( "4" );
    rocketnet_check( rocketnet_log_level_current() == ROCKETNET_LOG_LEVEL_DEBUG );

    // a refused value is named in the warning, so a mistyped environment
    // variable tells the operator instead of silencing the library

    rocketnet_test_captured_log[0] = '\0';
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level_override_apply( "abc" );

    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log, "abc" ) != NULL );

    rocketnet_log_level( saved_level );
}

#if ROCKETNET_DEV
// The suite isolates config overrides, while preserving the transport's
// deliberate CI pin and the optional verbose-output switch. Names come
// from both descriptor tables; duplicate fields are saved only once.
class rocketnet_test_environment_t
{
    struct entry_t
    {
        std::string name, value;
        bool present = false;
    };
    // the two descriptor tables plus the four named variables, with room
    // to spare; clear refuses to run past it
    static constexpr int max_entries = 512;
    entry_t entries[max_entries];
    int num_entries = 0;
    void clear( const char * name )
    {
        if ( strcmp( name, "ROCKETNET_SERVER_TRANSPORT" ) == 0 )
        {
            return;
        }
        if ( strcmp( name, "ROCKETNET_CLIENT_TRANSPORT" ) == 0 )
        {
            return;
        }

        for ( int i = 0; i < num_entries; ++i )
        {
            if ( entries[i].name == name )
            {
                return;
            }
        }

        rocketnet_check( num_entries < max_entries );
        entry_t & entry = entries[num_entries++];
        entry.name = name;
        entry.present = rocketnet_test_getenv_string( name, &entry.value );

        rocketnet_check( rocketnet_test_env_unsetenv( name ) == 0 );
    }

public:
    rocketnet_test_environment_t()
    {
        for ( int side = 0; side < 2; ++side )
        {
            int count = 0;
            const auto * fields = side ? rocketnet_server_transport_config_fields( &count )
                                       : rocketnet_client_transport_config_fields( &count );

            for ( int i = 0; i < count; ++i )
            {
                char name[128];
                rocketnet_check( rocketnet_config_env_var_name_for( side ? "server" : "client", fields[i].name, name, sizeof( name ) ) );
                clear( name );
            }
        }

        clear( "ROCKETNET_SERVER_IPV4_ADDRESS" );
        clear( "ROCKETNET_SERVER_IPV6_ADDRESS" );
        clear( "ROCKETNET_SERVER_NUM_OS_CPUS" );
        clear( "ROCKETNET_GATEWAY_ETHERNET_ADDRESS" );
    }
    ~rocketnet_test_environment_t()
    {
        for ( int i = 0; i < num_entries; ++i )
        {
            const entry_t & entry = entries[i];
            rocketnet_check( ( entry.present ? rocketnet_test_env_setenv( entry.name.c_str(), entry.value.c_str(), 1 )
                                             : rocketnet_test_env_unsetenv( entry.name.c_str() ) ) == 0 );
        }
    }
};

void rocketnet_test_suite_environment()
{
    std::string original_server;
    const bool server_present = rocketnet_test_getenv_string( "ROCKETNET_SERVER_TRANSPORT", &original_server );

    std::string original_client;
    const bool client_present = rocketnet_test_getenv_string( "ROCKETNET_CLIENT_TRANSPORT", &original_client );

    rocketnet_check( rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_IPV4_ADDRESS" ) == 0 );

    const std::string long_value( 4096, 'x' );
    rocketnet_check( rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", long_value.c_str(), 1 ) == 0 );

    {
        rocketnet_test_environment_t isolated;
        rocketnet_check( !rocketnet_test_env_is_set( "ROCKETNET_SERVER_MAX_CLIENTS" ) );

        rocketnet_check( rocketnet_test_env_setenv( "ROCKETNET_SERVER_IPV4_ADDRESS", "127.0.0.1:1234", 1 ) == 0 );

        std::string server_now;
        rocketnet_check( rocketnet_test_getenv_string( "ROCKETNET_SERVER_TRANSPORT", &server_now ) == server_present );
        if ( server_present )
        {
            rocketnet_check( original_server == server_now );
        }

        std::string client_now;
        rocketnet_check( rocketnet_test_getenv_string( "ROCKETNET_CLIENT_TRANSPORT", &client_now ) == client_present );
        if ( client_present )
        {
            rocketnet_check( original_client == client_now );
        }
    }

    rocketnet_check( !rocketnet_test_env_is_set( "ROCKETNET_SERVER_IPV4_ADDRESS" ) );

    std::string max_clients_now;
    rocketnet_check( rocketnet_test_getenv_string( "ROCKETNET_SERVER_MAX_CLIENTS", &max_clients_now ) );
    rocketnet_check( long_value == max_clients_now );

    char raw[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    raw[0] = 'x';
    rocketnet_check( rocketnet_test_env_getenv( "ROCKETNET_SERVER_MAX_CLIENTS", raw, sizeof( raw ) ) == -1 );
    rocketnet_check( raw[0] == '\0' );

    rocketnet_check( rocketnet_test_env_setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "", 1 ) == 0 );
    raw[0] = 'x';
    rocketnet_check( rocketnet_test_env_getenv( "ROCKETNET_SERVER_MAX_CLIENTS", raw, sizeof( raw ) ) == 1 );
    rocketnet_check( raw[0] == '\0' );

    rocketnet_check( rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_MAX_CLIENTS" ) == 0 );
    raw[0] = 'x';
    rocketnet_check( rocketnet_test_env_getenv( "ROCKETNET_SERVER_MAX_CLIENTS", raw, sizeof( raw ) ) == 0 );
    rocketnet_check( raw[0] == '\0' );
}

#endif // #if ROCKETNET_DEV

void rocketnet_test_server_transport_entries_carry_connection_id()
{
    // standard/MESSAGES.md m1.4 rule 5: a slot released and reassigned
    // inside one update. Client A holds slot 0; A's payload, whose ack block
    // acknowledges three server packets, then A's disconnect, then client B
    // connecting into the freed slot 0, then B's payload -- with no batch
    // drain between them, as within one transport update. A's payload entry
    // and A's acked ids must carry A's connection id, B's payload B's, and
    // the slot's id at the end is B's: reading the slot after the update
    // names only its last owner, so the tag is written when the entry is.
    // The wire between the clients and the server is the in-memory network
    // simulator. Mutation that must bite: tag an entry from the slot at
    // update end (or not at all); the checks on A's entries go red.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // the connection id arrays, as the transport creates them for its slots
    // and its acked batch

    const int max_clients = rocketnet_client_slots_max_clients( test.server.client_slots );
    test.server.connection_ids = (uint64_t *) rocketnet_malloc( NULL, (size_t) max_clients * sizeof( uint64_t ) );
    test.server.acked_connection_ids = (uint64_t *) rocketnet_malloc( NULL, (size_t) test.server.acks->acked_capacity * sizeof( uint64_t ) );

    rocketnet_check( test.server.connection_ids && test.server.acked_connection_ids );
    memset( test.server.connection_ids, 0, (size_t) max_clients * sizeof( uint64_t ) );
    memset( test.server.acked_connection_ids, 0, (size_t) test.server.acks->acked_capacity * sizeof( uint64_t ) );

    // a free slot reads 0, and so does an index out of range

    rocketnet_check( rocketnet_server_protocol_connection_id( &test.server, 0 ) == 0 );
    rocketnet_check( rocketnet_server_protocol_connection_id( &test.server, -1 ) == 0 );
    rocketnet_check( rocketnet_server_protocol_connection_id( &test.server, max_clients ) == 0 );

    struct rocketnet_address_t address_a, address_b, server_address;
    rocketnet_check( rocketnet_address_parse( &address_a, "198.51.100.7:56789" ) );
    rocketnet_check( rocketnet_address_parse( &address_b, "198.51.100.8:56789" ) );
    rocketnet_check( rocketnet_address_parse( &server_address, "203.0.113.10:40000" ) );

    // A connects into slot 0 and takes connection id 1

    struct rocketnet_counters_t counters_a;
    struct rocketnet_client_protocol_t client_a;

    test.client_address = address_a;
    rocketnet_test_ack_connect( &test, &client_a, &counters_a, 0xA0A0ULL );
    rocketnet_check( rocketnet_client_slots_connected( test.server.client_slots, 0 ) );

    const uint64_t connection_a = rocketnet_server_protocol_connection_id( &test.server, 0 );
    rocketnet_check( connection_a == 1 );

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 64, 0xC0A1ULL );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0, 0, RN_TEST_PERCENT( 0 ), RN_TEST_PERCENT( 0 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.0, 0.0, 0.0f, 0.0f );
#endif // #if ROCKETNET_FIXED_POINT

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_address_t from;
    int bytes = 0;

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 1000 );     // the test clock starts at 1000.0

    // the server sends A three payloads with packet ids 7001..7003; A
    // receives them, so A's next packet acknowledges all three

    for ( uint64_t id = 7001; id <= 7003; id++ )
    {
        struct rocketnet_address_t to;
        uint64_t sequence = 0;
        rocketnet_check( rocketnet_server_protocol_start_payload( &test.server, 0, &to, &sequence ) );

        uint8_t frame[ROCKETNET_RECEIVE_CEILING];
        memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, &id, 8 );

        const int wire = rocketnet_server_protocol_seal_payload_frame( &test.server, 0, sequence, id, frame, 8, time );
        rocketnet_check( wire > 0 );

        rocketnet_network_simulator_send( simulator, &server_address, &address_a, frame, wire, time );
    }

    while ( ( bytes = rocketnet_network_simulator_receive( simulator, &address_a, time, &from, packet ) ) > 0 )
    {
        rocketnet_check( rocketnet_client_protocol_process_packet( &client_a, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) );
    }

    // the update begins: the batches are empty

    test.server.acks->num_acked = 0;

    struct entry_t
    {
        int client_index;
        uint64_t connection_id;
        uint8_t first_byte;
    };
    struct entry_t entries[4];
    int num_entries = 0;

    // A's payload, then the first packet of A's disconnect burst, over the wire

    const uint8_t data_a[4] = { 0xAA, 0xAA, 0xAA, 0xAA };
    time += ROCKETNET_TIME_MS( 1 );

    bytes = rocketnet_client_protocol_write_payload( &client_a, data_a, 4, time, packet );
    rocketnet_check( bytes > 0 );

    rocketnet_network_simulator_send( simulator, &address_a, &server_address, packet, bytes, time );

    uint8_t burst[ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS * ROCKETNET_SEND_BUDGET];
    int burst_count = 0;
    int burst_bytes = 0;
    rocketnet_client_protocol_disconnect( &client_a, burst, &burst_count, &burst_bytes );
    rocketnet_check( burst_count == ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS );
    rocketnet_network_simulator_send( simulator, &address_a, &server_address, burst, burst_bytes, time );

    int received = 0;
    while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
    {
        received++;

        rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );

        if ( payload_bytes > 0 )
        {
            rocketnet_check( num_entries < 4 );

            entries[num_entries].client_index = payload_client_index;
            entries[num_entries].connection_id = test.server.payload_connection_id;
            entries[num_entries].first_byte = payload[0];
            num_entries++;
        }
        else
        {
            rocketnet_check( test.server.payload_connection_id == 0 );
        }
    }

    rocketnet_check( received == 2 );

    // A's ack block acknowledged 7001..7003, each tagged with A's connection

    const int acked_by_a = test.server.acks->num_acked;
    rocketnet_check( acked_by_a == 3 );

    // the disconnect released slot 0: its id is 0 again

    rocketnet_check( !rocketnet_client_slots_connected( test.server.client_slots, 0 ) );
    rocketnet_check( rocketnet_server_protocol_connection_id( &test.server, 0 ) == 0 );

    // B connects into the freed slot 0 in the same update and takes id 2

    struct rocketnet_counters_t counters_b;
    struct rocketnet_client_protocol_t client_b;

    test.client_address = address_b;
    rocketnet_test_ack_connect( &test, &client_b, &counters_b, 0xB0B0ULL );
    rocketnet_check( rocketnet_client_slots_connected( test.server.client_slots, 0 ) );

    const uint64_t connection_b = rocketnet_server_protocol_connection_id( &test.server, 0 );
    rocketnet_check( connection_b == 2 );

    // B's payload, over the wire

    const uint8_t data_b[4] = { 0xBB, 0xBB, 0xBB, 0xBB };
    time += ROCKETNET_TIME_MS( 1 );

    bytes = rocketnet_client_protocol_write_payload( &client_b, data_b, 4, time, packet );
    rocketnet_check( bytes > 0 );

    rocketnet_network_simulator_send( simulator, &address_b, &server_address, packet, bytes, time );

    received = 0;
    while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
    {
        received++;

        rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );
        rocketnet_check( payload_bytes == 4 );

        entries[num_entries].client_index = payload_client_index;
        entries[num_entries].connection_id = test.server.payload_connection_id;
        entries[num_entries].first_byte = payload[0];
        num_entries++;
    }

    rocketnet_check( received == 1 );

    // the update ends. both payloads name slot 0; only the tag tells them apart

    rocketnet_check( num_entries == 2 );
    rocketnet_check( entries[0].client_index == 0 );
    rocketnet_check( entries[0].first_byte == 0xAA );
    rocketnet_check( entries[0].connection_id == 1 );
    rocketnet_check( entries[1].client_index == 0 );
    rocketnet_check( entries[1].first_byte == 0xBB );
    rocketnet_check( entries[1].connection_id == 2 );

    // A's acked ids carry A's id, never B's, though slot 0 is B's now

    rocketnet_check( test.server.acks->num_acked == 3 );
    for ( int i = 0; i < test.server.acks->num_acked; i++ )
    {
        rocketnet_check( test.server.acks->acked_client_index[i] == 0 );
        rocketnet_check( test.server.acks->acked_packet_ids[i] >= 7001 && test.server.acks->acked_packet_ids[i] <= 7003 );
        rocketnet_check( test.server.acked_connection_ids[i] == 1 );
    }

    // the slot at update end names its last owner only

    rocketnet_check( rocketnet_server_protocol_connection_id( &test.server, 0 ) == 2 );
    rocketnet_check( connection_a != connection_b );

    rocketnet_network_simulator_destroy( simulator );

    rocketnet_free( NULL, test.server.connection_ids );
    rocketnet_free( NULL, test.server.acked_connection_ids );
    test.server.connection_ids = NULL;
    test.server.acked_connection_ids = NULL;

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_transport_acked_unfragmented_was_in_exactly_one_batch()
{
    // P2 (standard/MESSAGES.md m1.4): for a payload (type 5),
    // an acked packet id means the payload was in exactly one delivered
    // batch at the receiver. Both directions over the in-memory network
    // simulator with loss, duplication and reordering, ten thousand packets
    // each way. Every acked id's payload must have been delivered exactly
    // once, and an id whose payload never arrived must never be acked. The
    // payload body carries its own packet id, so delivery is observed at the
    // ordinary receive batch and the id that rides the ack block is checked
    // against it. Mutation that must bite: ack a payload id without it
    // entering the batch (or enter it twice); the acked-implies-delivered-
    // exactly-once check below goes red.

    const int total = 10000;

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    struct rocketnet_client_protocol_t client;
    rocketnet_test_ack_connect( &test, &client, &client_counters, 0x0B2B2ULL );

    struct rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "203.0.113.10:40000" ) );

    struct rocketnet_network_simulator_t * simulator = rocketnet_network_simulator_create( NULL, 8192, 0x0B2B2B2B2ULL );
    rocketnet_check( simulator );
#if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, ROCKETNET_TIME_MS( 4 ), ROCKETNET_TIME_MS( 2 ), RN_TEST_PERCENT( 3 ), RN_TEST_PERCENT( 2 ) );
#else // #if ROCKETNET_FIXED_POINT
    rocketnet_network_simulator_config( simulator, 0.004, 0.002, 3.0f, 2.0f );
#endif // #if ROCKETNET_FIXED_POINT

    uint8_t * client_delivered = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * client_acked = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * server_delivered = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * server_acked = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    rocketnet_check( client_delivered && client_acked && server_delivered && server_acked );

    memset( client_delivered, 0, (size_t) ( total + 1 ) );
    memset( client_acked, 0, (size_t) ( total + 1 ) );
    memset( server_delivered, 0, (size_t) ( total + 1 ) );
    memset( server_acked, 0, (size_t) ( total + 1 ) );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    struct rocketnet_address_t from;

    client.num_acked = 0;
    test.server.acks->num_acked = 0;

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 101 );
    int sent = 0;

    while ( sent < total )
    {
        time += ROCKETNET_TIME_US( 500 );

        // client to server: one payload carrying its own id
        {
            uint64_t sequence = 0;
            rocketnet_check( rocketnet_client_protocol_start_payload( &client, &sequence ) );

            uint8_t frame[ROCKETNET_RECEIVE_CEILING];
            const uint64_t id = (uint64_t) ( sent + 1 );
            memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, &id, 8 );

            const int wire = rocketnet_client_protocol_seal_payload_frame( &client, sequence, id, frame, 8, time );
            rocketnet_check( wire > 0 );

            rocketnet_network_simulator_send( simulator, &test.client_address, &server_address, frame, wire, time );
            sent++;
        }

        // server to client: one payload carrying its own id
        {
            struct rocketnet_address_t to;
            uint64_t sequence = 0;
            if ( rocketnet_server_protocol_start_payload( &test.server, 0, &to, &sequence ) )
            {
                uint8_t frame[ROCKETNET_RECEIVE_CEILING];
                const uint64_t id = (uint64_t) ( 100000 + sent );
                memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, &id, 8 );

                const int wire = rocketnet_server_protocol_seal_payload_frame( &test.server, 0, sequence, id, frame, 8, time );
                rocketnet_check( wire > 0 );

                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, frame, wire, time );
            }
        }

        // the server's receive batch, then its due traffic

        int bytes;
        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &server_address, time, &from, packet ) ) > 0 )
        {
            if ( rocketnet_server_protocol_process_packet( &test.server, &from, packet, bytes,
                                                           ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                           payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_ACCEPTED &&
                 payload_bytes == 8 )
            {
                uint64_t id = 0;
                memcpy( &id, payload, 8 );
                if ( id >= 1 && id <= (uint64_t) total )
                {
                    client_delivered[id]++;
                }
            }

            if ( response_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &from, response, response_bytes, time );
            }
        }

        rocketnet_server_protocol_update( &test.server, time );

        {
            uint8_t ack[ROCKETNET_RECEIVE_CEILING];
            const int ack_bytes = rocketnet_server_protocol_write_ack_if_due( &test.server, 0, time, ack );
            if ( ack_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, ack, ack_bytes, time );
            }

            const int keep_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test.server, 0, time, ack );
            if ( keep_bytes > 0 )
            {
                rocketnet_network_simulator_send( simulator, &server_address, &test.client_address, ack, keep_bytes, time );
            }
        }

        // the server's acked batch is the acks of the server's sent packets

        for ( int i = 0; i < test.server.acks->num_acked; i++ )
        {
            const uint64_t id = test.server.acks->acked_packet_ids[i];
            if ( id >= 100001 && id <= (uint64_t) ( 100000 + total ) )
            {
                server_acked[id - 100000] = 1;
            }
        }

        test.server.acks->num_acked = 0;

        // the client's receive batch and due traffic
        {
            int client_keep = 0;
            uint8_t client_out[ROCKETNET_RECEIVE_CEILING];
            rocketnet_client_protocol_update( &client, time, client_out, &client_keep );
            if ( client_keep > 0 )
            {
                rocketnet_network_simulator_send( simulator, &test.client_address, &server_address, client_out, client_keep, time );
            }
        }

        while ( ( bytes = rocketnet_network_simulator_receive( simulator, &test.client_address, time, &from, packet ) ) > 0 )
        {
            if ( rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) && payload_bytes == 8 )
            {
                uint64_t id = 0;
                memcpy( &id, payload, 8 );
                if ( id >= 100001 && id <= (uint64_t) ( 100000 + total ) )
                {
                    server_delivered[id - 100000]++;
                }
            }
        }

        // the client's acked batch is the acks of the client's sent packets

        for ( int i = 0; i < client.num_acked; i++ )
        {
            const uint64_t id = client.acked_packet_ids[i];
            if ( id >= 1 && id <= (uint64_t) total )
            {
                client_acked[id] = 1;
            }
        }

        client.num_acked = 0;
    }

    int client_acked_count = 0;
    int server_acked_count = 0;
    for ( int id = 1; id <= total; id++ )
    {
        if ( client_acked[id] )
        {
            client_acked_count++;
            rocketnet_check( client_delivered[id] == 1 );
        }

        if ( server_acked[id] )
        {
            server_acked_count++;
            rocketnet_check( server_delivered[id] == 1 );
        }

        if ( client_delivered[id] == 0 )
        {
            rocketnet_check( !client_acked[id] );
        }
        if ( server_delivered[id] == 0 )
        {
            rocketnet_check( !server_acked[id] );
        }
    }

    // with loss on the wire some payloads never arrive and are never acked;
    // the invariant above is the point. what must hold is that the ack path
    // is exercised in both directions.

    rocketnet_check( client_acked_count > 0 );
    rocketnet_check( server_acked_count > 0 );

    rocketnet_network_simulator_destroy( simulator );

    rocketnet_free( NULL, client_delivered );
    rocketnet_free( NULL, client_acked );
    rocketnet_free( NULL, server_delivered );
    rocketnet_free( NULL, server_acked );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

// P6 (standard/MESSAGES.md m1.4 rule 6): when the other side of the connection
// replies to a packet this end sent in update j, this end opens the reply in
// update j+1 or later, never in update j.
//
// The subject is the real client transport in its public step-driven mode
// (config.step_driven: update and send_packets run the I/O step themselves),
// on a scripted synchronous remote end: the transport's driver. The remote end's send
// hands each datagram straight to an in-process server protocol and queues
// that server's answer (handshake response, ack, keep-alive, and a reply
// carrying the request's id) on the driver's receive side BEFORE send
// returns. So the reply to request r is readable by the transport inside the
// very call that sent r: only the transport's own phase order keeps it out
// of pass j. The fixture orders no receive itself; it reads the client's
// delivered payloads at every point the application can, after update and
// after send_packets.
//
// The case runs twice. On the I/O-core path (a driver with wait and wake;
// a step-driven transport runs that path whenever its link simulator is
// inactive) odd requests are finished after update and leave in
// send_packets, and even ones are finished before update and leave in
// update's own hand-off and trailing step, after its receive batch. The
// controls: the reply is already queued when the call that sent r returns
// (send_packets for odd r, update for even r), so a receive step run after
// send_packets, or a receive batch taken after update's own send, opens it
// in pass j and fails. On the BASE path (the per-packet path a step-driven
// transport takes when created with an active link simulator; here
// simulated_reverse_window = 2, which adds no latency, and a driver with
// receive_batch and no wait or wake) send_packets leaves request r held in
// the link simulator, so the control is that the remote end has not seen r when
// send_packets returns, and that the next update's drain hands r to the remote end,
// which queues the reply before that update's receive step: the reply is
// readable in update j+1 and in no earlier one unless the transport runs a
// receive step inside pass j. Either path's control failing means the case
// is not on the path it names. No thread, no socket, no clock: time is an
// argument, and the receive-stamp clock is the test's own.

enum
{
    ROCKETNET_TEST_SYNC_REMOTE_INBOUND = 64,
    ROCKETNET_TEST_SYNC_REMOTE_ROUNDS = 200
};

struct rocketnet_test_sync_remote_t
{
    struct rocketnet_test_server_t * test;
    struct rocketnet_address_t server_address;
    int pass;
    int inbound_head;
    int inbound_count;
    bool wake;
    struct rocketnet_address_t inbound_from[ROCKETNET_TEST_SYNC_REMOTE_INBOUND];
    int inbound_bytes[ROCKETNET_TEST_SYNC_REMOTE_INBOUND];
    uint8_t inbound[ROCKETNET_TEST_SYNC_REMOTE_INBOUND][ROCKETNET_RECEIVE_CEILING];
    int reply_queued_pass[ROCKETNET_TEST_SYNC_REMOTE_ROUNDS + 1];
};

#if ROCKETNET_FIXED_POINT
static rocketnet_time_t g_rocketnet_test_sync_remote_clock = 0;
#else // #if ROCKETNET_FIXED_POINT
static double g_rocketnet_test_sync_remote_clock = 0.0;
#endif // #if ROCKETNET_FIXED_POINT

static rocketnet_time_t rocketnet_test_sync_remote_clock( void * context )
{
    (void) context;
    return g_rocketnet_test_sync_remote_clock;
}

static void rocketnet_test_sync_remote_push( struct rocketnet_test_sync_remote_t * remote, const uint8_t * data, int bytes )
{
    rocketnet_check( remote->inbound_count < ROCKETNET_TEST_SYNC_REMOTE_INBOUND );
    rocketnet_check( bytes > 0 && bytes <= ROCKETNET_RECEIVE_CEILING );

    const int slot = ( remote->inbound_head + remote->inbound_count ) % ROCKETNET_TEST_SYNC_REMOTE_INBOUND;
    remote->inbound_from[slot] = remote->server_address;
    remote->inbound_bytes[slot] = bytes;
    memcpy( remote->inbound[slot], data, (size_t) bytes );
    remote->inbound_count++;
}

// the server side of one client datagram, run inside the driver's send

static void rocketnet_test_sync_remote_answer( struct rocketnet_test_sync_remote_t * remote, const uint8_t * data, int bytes )
{
    struct rocketnet_test_server_t * test = remote->test;

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;

    const int result = rocketnet_server_protocol_process_packet( &test->server, &test->client_address, data, bytes,
                                                                 ROCKETNET_TEST_CREATE_TS, g_rocketnet_test_sync_remote_clock, response, &response_bytes,
                                                                 payload, &payload_bytes, &payload_client_index );
    if ( response_bytes > 0 )
    {
        rocketnet_test_sync_remote_push( remote, response, response_bytes );
    }

    if ( result == ROCKETNET_SERVER_PROCESS_ACCEPTED && payload_bytes == 8 )
    {
        const uint8_t * q = payload;
        const uint64_t r = rocketnet_read_uint64( &q );

        struct rocketnet_address_t to;
        uint64_t sequence = 0;

        rocketnet_check( r >= 1 && r <= ROCKETNET_TEST_SYNC_REMOTE_ROUNDS );
        rocketnet_check( rocketnet_server_protocol_start_payload( &test->server, 0, &to, &sequence ) );

        uint8_t frame[ROCKETNET_RECEIVE_CEILING];
        memcpy( frame + ROCKETNET_FRAME_PAYLOAD_OFFSET - ROCKETNET_FRAME_WIRE_OFFSET, &r, 8 );

        const int wire = rocketnet_server_protocol_seal_payload_frame( &test->server, 0, sequence, (uint64_t) ( 1000000 + r ), frame, 8, g_rocketnet_test_sync_remote_clock );
        rocketnet_check( wire > 0 );

        rocketnet_test_sync_remote_push( remote, frame, wire );
        remote->reply_queued_pass[r] = remote->pass;
    }

    if ( rocketnet_client_slots_connected( test->server.client_slots, 0 ) )
    {
        uint8_t control[ROCKETNET_RECEIVE_CEILING];
        const int ack_bytes = rocketnet_server_protocol_write_ack_if_due( &test->server, 0, g_rocketnet_test_sync_remote_clock, control );
        if ( ack_bytes > 0 )
        {
            rocketnet_test_sync_remote_push( remote, control, ack_bytes );
        }

        const int keep_bytes = rocketnet_server_protocol_write_keep_alive_if_due( &test->server, 0, g_rocketnet_test_sync_remote_clock, control );
        if ( keep_bytes > 0 )
        {
            rocketnet_test_sync_remote_push( remote, control, keep_bytes );
        }
    }
}

static void * rocketnet_test_sync_remote_create( void * context, const rocketnet_client_transport_io_config_t * config, rocketnet_address_t * bind )
{
    (void) config;
    (void) bind;
    return context;
}

static void rocketnet_test_sync_remote_destroy( void * transport )
{
    (void) transport;
}

static void rocketnet_test_sync_remote_send( void * transport, const rocketnet_address_t * to, const uint8_t * data, int bytes )
{
    (void) to;
    rocketnet_test_sync_remote_answer( (struct rocketnet_test_sync_remote_t *) transport, data, bytes );
}

static void rocketnet_test_sync_remote_send_batch( void * transport, const rocketnet_platform_send_t * sends, int count )
{
    for ( int i = 0; i < count; i++ )
    {
        rocketnet_test_sync_remote_answer( (struct rocketnet_test_sync_remote_t *) transport, sends[i].packet_data, sends[i].packet_bytes );
    }
}

static int rocketnet_test_sync_remote_receive( void * transport, rocketnet_address_t * from, uint8_t * data, int capacity )
{
    struct rocketnet_test_sync_remote_t * remote = (struct rocketnet_test_sync_remote_t *) transport;
    if ( remote->inbound_count == 0 )
    {
        return 0;
    }

    const int slot = remote->inbound_head;
    remote->inbound_head = ( remote->inbound_head + 1 ) % ROCKETNET_TEST_SYNC_REMOTE_INBOUND;
    remote->inbound_count--;

    *from = remote->inbound_from[slot];
    const int bytes = remote->inbound_bytes[slot];
    memcpy( data, remote->inbound[slot], (size_t) ( bytes < capacity ? bytes : capacity ) );
    return bytes;
}

static int rocketnet_test_sync_remote_receive_batch( void * transport, rocketnet_address_t * from, uint8_t * packet_data, int packet_stride, int * packet_bytes, int max_packets )
{
    int got = 0;
    while ( got < max_packets )
    {
        const int bytes = rocketnet_test_sync_remote_receive( transport, &from[got], packet_data + (size_t) got * (size_t) packet_stride, packet_stride );
        if ( bytes == 0 )
        {
            break;
        }
        packet_bytes[got] = bytes;
        got++;
    }
    return got;
}

static bool rocketnet_test_sync_remote_wait( void * transport, bool readable, rocketnet_time_t timeout_seconds )
{
    (void) timeout_seconds;
    struct rocketnet_test_sync_remote_t * remote = (struct rocketnet_test_sync_remote_t *) transport;
    const bool ready = remote->wake || ( readable && remote->inbound_count > 0 );
    remote->wake = false;
    return ready;
}

static void rocketnet_test_sync_remote_wake( void * transport )
{
    ( (struct rocketnet_test_sync_remote_t *) transport )->wake = true;
}

// one request carrying its id r: false when the transport has no room for it
// this pass

static bool rocketnet_test_sync_remote_request( struct rocketnet_client_transport_t * client, uint64_t r )
{
    struct rocketnet_packet_context_t context;
    uint8_t * out = rocketnet_client_transport_start_packet( client, 8, &context );
    if ( !out )
    {
        return false;
    }

    rocketnet_write_uint64( &out, r );
    rocketnet_check( rocketnet_client_transport_finish_packet( client, &context, 8 ) > 0 );
    return true;
}

static void rocketnet_test_reply_opens_a_later_update_on( const rocketnet_client_transport_io_operations_t * operations, bool io_core )
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_test_sync_remote_t * remote = (struct rocketnet_test_sync_remote_t *) rocketnet_malloc( NULL, sizeof( struct rocketnet_test_sync_remote_t ) );
    rocketnet_check( remote );
    memset( remote, 0, sizeof( *remote ) );
    remote->test = &test;
    rocketnet_check( rocketnet_address_parse( &remote->server_address, "203.0.113.10:40000" ) );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0x0B6B7ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );

    struct rocketnet_client_transport_config_t config;
    rocketnet_client_transport_default_config_current( &config );
    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    memcpy( config.packet_filter, tag, ROCKETNET_FILTER_VALUE_BYTES );
    config.step_driven = 1;
    config.time_callback = rocketnet_test_sync_remote_clock;
    if ( !io_core )
    {
        config.simulated_reverse_window = 2;   // an active link simulator with no latency: the BASE path
    }

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );
    const rocketnet_time_t dt = ROCKETNET_TIME_MS( 1 );
    g_rocketnet_test_sync_remote_clock = time;

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_step_driven_at_timestamp( NULL, token_data, &config, time, ROCKETNET_TEST_CREATE_TS, operations, remote );
    rocketnet_check( client );
    rocketnet_check( rocketnet_client_transport_uses_io_thread( operations ) == io_core );

    enum
    {
        ROUNDS = ROCKETNET_TEST_SYNC_REMOTE_ROUNDS
    };

    static int request_opened[ROUNDS + 1];
    static int reply_seen[ROUNDS + 1];
    memset( request_opened, 0, sizeof( request_opened ) );
    memset( reply_seen, 0, sizeof( reply_seen ) );

    int sent_requests = 0;
    int observed = 0;
    int pass = 0;

    uint8_t payload[ROCKETNET_RECEIVE_CEILING];

    for ( pass = 1; pass <= ROUNDS * 60 && observed < ROUNDS; pass++ )
    {
        time += dt;
        g_rocketnet_test_sync_remote_clock = time;
        remote->pass = pass;

        // I/O-core, even r: finished before update, so update's own hand-off
        // and trailing step send it

        const bool sent_before_update = io_core && sent_requests < ROUNDS && ( sent_requests + 1 ) % 2 == 0 &&
                                        rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
                                        rocketnet_test_sync_remote_request( client, (uint64_t) sent_requests + 1 );
        if ( sent_before_update )
        {
            sent_requests++;
            request_opened[sent_requests] = pass;
        }

        rocketnet_client_transport_update( client, time );

        // the I/O-core control for even r: the remote end answered inside update,
        // after update's receive batch, so the reply was readable by the
        // transport before update returned

        if ( sent_before_update )
        {
            rocketnet_check( remote->reply_queued_pass[sent_requests] == pass );
        }

        // the BASE control: the link simulator held the last pass's request,
        // and this update's drain handed it to the remote end, which queued the
        // reply before this update's receive step

        if ( !io_core && sent_requests > 0 && request_opened[sent_requests] == pass - 1 )
        {
            rocketnet_check( remote->reply_queued_pass[sent_requests] == pass );
        }

        // the payloads update opened: the application reads them here, and
        // again after send_packets below. a reply read at either point was
        // opened in this pass.

        for ( int read = 0; read < 2; read++ )
        {
            if ( read == 1 )
            {
                // every r on BASE, odd r on I/O-core: finished after update,
                // sent by send_packets. One request a pass: update exposes
                // one received buffer, so a second reply received in the
                // same pass would open a pass later still (legal, but the
                // case pins the earliest one)

                const bool connected = rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED;
                const bool sent_after_update = connected && !sent_before_update && sent_requests < ROUNDS && ( !io_core || ( sent_requests + 1 ) % 2 == 1 ) &&
                                               rocketnet_test_sync_remote_request( client, (uint64_t) sent_requests + 1 );
                if ( sent_after_update )
                {
                    sent_requests++;
                    request_opened[sent_requests] = pass;
                }

                rocketnet_client_transport_send_packets( client );

                // the I/O-core control: the remote end answered inside send_packets,
                // so the reply to this pass's request was readable by the
                // transport before send_packets returned. On BASE the request
                // is still held in the link simulator.

                if ( sent_after_update )
                {
                    rocketnet_check( remote->reply_queued_pass[sent_requests] == ( io_core ? pass : 0 ) );
                }
            }

            int bytes;
            while ( ( bytes = rocketnet_client_transport_receive_packet( client, payload, sizeof( payload ) ) ) > 0 )
            {
                if ( bytes != 8 )
                {
                    continue;
                }

                uint64_t r = 0;
                memcpy( &r, payload, 8 );
                rocketnet_check( r >= 1 && r <= (uint64_t) sent_requests );
                rocketnet_check( reply_seen[r] == 0 );
                reply_seen[r] = pass;
                observed++;
            }
        }
    }

    rocketnet_check( sent_requests == ROUNDS );
    for ( int r = 1; r <= ROUNDS; r++ )
    {
        rocketnet_check( reply_seen[r] != 0 );
        rocketnet_check( reply_seen[r] > request_opened[r] );
        rocketnet_check( reply_seen[r] == request_opened[r] + 1 );
    }

    rocketnet_client_transport_stop( client );
    for ( int step = 0; step < 1000 && !rocketnet_client_transport_stopped( client ); step++ )
    {
        time += dt;
        g_rocketnet_test_sync_remote_clock = time;
        rocketnet_client_transport_update( client, time );
    }
    rocketnet_check( rocketnet_client_transport_stopped( client ) );
    rocketnet_check( rocketnet_counters_conserved( rocketnet_client_transport_counters( client ), NULL, 0 ) == 1 );
    rocketnet_client_transport_destroy( client );

    rocketnet_free( NULL, remote );

    // the server's slot is still held (the client stopped without a
    // disconnect the remote end forwarded): its counters must balance regardless

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_transport_reply_opens_a_later_update()
{
    // the I/O-core path: the driver has wait and wake

    const rocketnet_client_transport_io_operations_t io_core = {
        rocketnet_test_sync_remote_create, rocketnet_test_sync_remote_destroy,
        rocketnet_test_sync_remote_send, rocketnet_test_sync_remote_receive,
        NULL, NULL, rocketnet_test_sync_remote_wait, rocketnet_test_sync_remote_wake,
        NULL, NULL, NULL, NULL
    };
    rocketnet_test_reply_opens_a_later_update_on( &io_core, true );

    // the BASE path: an active link simulator (set in the case), and a
    // driver with receive_batch and no wait or wake

    const rocketnet_client_transport_io_operations_t base = {
        rocketnet_test_sync_remote_create, rocketnet_test_sync_remote_destroy,
        rocketnet_test_sync_remote_send, rocketnet_test_sync_remote_receive,
        rocketnet_test_sync_remote_send_batch, rocketnet_test_sync_remote_receive_batch, NULL, NULL,
        NULL, NULL, NULL, NULL
    };
    rocketnet_test_reply_opens_a_later_update_on( &base, false );
}

// the server's established mapping for the one test client

static struct rocketnet_encryption_mapping_t * rocketnet_test_established_mapping( struct rocketnet_test_server_t * test )
{
    int iterator = -1;
    while ( rocketnet_encryption_map_next( test->server.encryption_map, &iterator ) )
    {
        struct rocketnet_encryption_mapping_t * m = rocketnet_encryption_map_entry( test->server.encryption_map, iterator );
        if ( m->control->established )
        {
            return m;
        }
    }
    return NULL;
}

// a keep-alive sealed under the mapping's session keys at the given sequence,
// carrying the given index and slot count

static int rocketnet_test_forge_keep_alive( struct rocketnet_test_server_t * test, struct rocketnet_encryption_mapping_t * mapping,
                                            uint64_t sequence, uint32_t client_index, uint32_t max_clients, uint8_t * packet )
{
    uint8_t plaintext[ROCKETNET_ACK_BLOCK_MAX_BYTES + 8];
    int block_bytes = rocketnet_ack_block_build( plaintext, ROCKETNET_ACK_BLOCK_MAX_BYTES, &mapping->replay_session );

    uint8_t * p = plaintext + block_bytes;
    rocketnet_write_uint32( &p, client_index );
    rocketnet_write_uint32( &p, max_clients );

    return rocketnet_write_sealed_packet( packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET,
                                          test->server.packet_filter, sequence,
                                          NULL, plaintext, block_bytes + 8,
                                          test->server.protocol_id, mapping->connection_salt,
                                          NULL, mapping->keys.session_server_to_client );
}

void rocketnet_test_client_index_range_checked()
{
    // An index at or above the slot count is refused at the keep-alive's
    // validator (counted WRONG_OPENED_SIZE) in both states that read one: a
    // connected client, which only checks it, and a client sending its
    // connection response, which adopts the index of the first keep-alive it
    // accepts and so is the state where a bad index would do harm. Each forged
    // packet takes a sequence never used before, so the index rung, not the
    // replay window, is what refuses it.

    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );

    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xBEF0ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    // pump until connected

    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_test_established_mapping( &test );
    rocketnet_check( mapping != NULL );

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    int bytes = rocketnet_test_forge_keep_alive( &test, mapping, mapping->send_sequence_session + 100, 0xFFFFFFFFU, (uint32_t) client.max_clients, packet );
    rocketnet_check( bytes > 0 );

    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;

    const int initial_index = client.client_index;
    uint64_t refused_before = client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE];

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, ROCKETNET_TIME_MS( 102300 ), payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE] == refused_before + 1 );
    rocketnet_check( client.client_index == initial_index );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    rocketnet_test_server_teardown( &test );
    rocketnet_check( rocketnet_counters_conserved( &client_counters, NULL, 0 ) == 1 );

    // the adopting state: the client has sent its connection response and
    // the server has established the session, but no keep-alive has reached
    // the client yet

    rocketnet_test_server_setup( &test );
    memset( &client_counters, 0, sizeof( client_counters ) );
    rocketnet_client_protocol_init( &client, &client_counters );
    rocketnet_test_mint_token( token_data, 0xBEF1ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    int payload_client_index = -1;
    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 100 );

    for ( int step = 0; step < 500 && rocketnet_test_established_mapping( &test ) == NULL; step++ )
    {
#if ROCKETNET_FIXED_POINT
        time = ROCKETNET_TIME_SECONDS( 100 ) + step * ROCKETNET_TIME_MS( 10 );
#else // #if ROCKETNET_FIXED_POINT
        time = 100.0 + 0.01 * (double) step;
#endif // #if ROCKETNET_FIXED_POINT
        int packet_bytes = 0;
        rocketnet_client_protocol_update( &client, time, packet, &packet_bytes );
        if ( packet_bytes <= 0 )
        {
            continue;
        }

        rocketnet_server_protocol_process_packet( &test.server, &test.client_address, packet, packet_bytes,
                                                  ROCKETNET_TEST_CREATE_TS, time, response, &response_bytes,
                                                  payload, &payload_bytes, &payload_client_index );

        // the cookie and the challenge reach the client; nothing the server
        // sends once the client is answering the challenge does

        if ( response_bytes > 0 && client.state < ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE )
        {
            rocketnet_client_protocol_process_packet( &client, response, response_bytes, time, payload, sizeof( payload ), &payload_bytes );
        }
    }

    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );
    rocketnet_check( client.client_index == -1 );

    mapping = rocketnet_test_established_mapping( &test );
    rocketnet_check( mapping != NULL );

    const uint32_t slots = (uint32_t) rocketnet_client_slots_max_clients( test.server.client_slots );

    bytes = rocketnet_test_forge_keep_alive( &test, mapping, mapping->send_sequence_session + 100, slots, slots, packet );
    rocketnet_check( bytes > 0 );

    refused_before = client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE];
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) == 0 );
    rocketnet_check( client_counters.values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE] == refused_before + 1 );
    rocketnet_check( client.client_index == -1 );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE );

    // the control: the same forge with an index in range is adopted, so the
    // refusal above is the index rung's alone

    bytes = rocketnet_test_forge_keep_alive( &test, mapping, mapping->send_sequence_session + 101, slots - 1, slots, packet );
    rocketnet_check( bytes > 0 );
    rocketnet_check( rocketnet_client_protocol_process_packet( &client, packet, bytes, time, payload, sizeof( payload ), &payload_bytes ) == 1 );
    rocketnet_check( client.state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.client_index == (int) ( slots - 1 ) );

    rocketnet_test_server_teardown( &test );
    rocketnet_counters_assert_conserved( &client_counters );
}

void rocketnet_test_token_timeout_clamped()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    // the server takes its clamp from the transport config, whose default is
    // 60 (rocketnet_server_transport_create copies config->max_timeout_seconds);
    // the test server is built without create, so it takes the default here

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config( &config );
    rocketnet_check( config.max_timeout_seconds == 60 );
    test.server.max_timeout_seconds = config.max_timeout_seconds;

    // build a token with maximum timeout (INT32_MAX): should be clamped to 60

    struct rocketnet_connect_data_t token_fields;
    struct rocketnet_connect_token_private_t private_fields;
    rocketnet_test_fill_vector_fields( &token_fields, &private_fields );

    token_fields.timeout_seconds = 2147483647;  // INT32_MAX

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, rocketnet_test_server_key, token_data ) );

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, token_data );

    const uint8_t tag[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    uint8_t request[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    rocketnet_write_connection_request_packet( request, tag, NULL, rocketnet_test_salt,
                                               rocketnet_test_client_eph_public,
                                               token.connect_data );

    rocketnet_test_pass_cookie_gate( &test, request );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    rocketnet_check( rocketnet_test_process( &test, request, ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES, response, &response_bytes ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );

    // verify the timeout was clamped to max_timeout_seconds (default 60)

    int index = rocketnet_encryption_map_find( test.server.encryption_map, &test.client_address );
    rocketnet_check( index != -1 );
    rocketnet_check( rocketnet_encryption_map_entry( test.server.encryption_map, index )->control->timeout_seconds == 60 );

    rocketnet_test_server_teardown( &test );
}

void rocketnet_test_response_wrong_size_counted()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload_out[ROCKETNET_RECEIVE_CEILING];
    int payload_out_bytes = 0;
    int payload_client_index = -1;

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0xDEC1ULL, &client_keys );

    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );

    // send a wrong-sized response (60 bytes instead of 50)

    uint8_t wrong_sized_response[60];
    memcpy( wrong_sized_response, client_response, ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES );
    memset( wrong_sized_response + ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES, 0, 10 );

    rocketnet_check( rocketnet_test_process_packet( &test, wrong_sized_response, 60, response, &response_bytes,
                                                    payload_out, &payload_out_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_WRONG_SIZE] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_MAPPING] == 0 );

    rocketnet_test_server_teardown( &test );
}

// the whole-host estimate bounds the constructor plan: every component is a
// request the transport makes (never a grant), the total is their sum, the total
// covers required_memory, and an XDP estimate's UMEM is the plan's UMEM.

static uint64_t rocketnet_test_host_memory_sum( const struct rocketnet_host_memory_estimate_t & e )
{
    return e.allocator_bytes + e.umem_bytes + e.registered_region_bytes + e.socket_send_buffer_bytes + e.socket_receive_buffer_bytes +
           e.xdp_ring_bytes + e.thread_stack_bytes;
}

void rocketnet_test_server_host_memory_estimate_bounds_the_plan()
{
    uint64_t near_limit = UINT64_MAX - 1;
    rocketnet_check( !rocketnet_memory_add( near_limit, 1, 2 ) );
    rocketnet_check( near_limit == UINT64_MAX - 1 );

    const char * transports[] = { "portable", "msgx", "gso", "io_uring", "xdp", "iocp", "rio" };
    int estimated = 0;
    for ( const char * transport : transports )
    {
        struct rocketnet_host_memory_estimate_t estimate;
        memset( &estimate, 0xff, sizeof( estimate ) );

        const uint64_t required = rocketnet_server_transport_required_memory( NULL, transport );
        const bool ok = rocketnet_server_transport_host_memory_estimate( NULL, transport, &estimate );
        rocketnet_check( ok == ( required > 0 ) );

        if ( !ok )
        {
            rocketnet_check( estimate.total_bytes == 0 );
            continue;
        }

        estimated++;

        rocketnet_check( estimate.sockets >= 0 );
        rocketnet_check( estimate.worker_threads >= 0 );
        rocketnet_check( estimate.num_exclusions > 0 && estimate.num_exclusions <= ROCKETNET_HOST_MEMORY_MAX_EXCLUSIONS );

        for ( int i = 0; i < estimate.num_exclusions; i++ )
        {
            rocketnet_check( estimate.exclusions[i] && estimate.exclusions[i][0] != '\0' );
        }

        // every component is non-negative and no component wrapped past the total

        const uint64_t components[] = { estimate.allocator_bytes, estimate.umem_bytes, estimate.registered_region_bytes, estimate.socket_send_buffer_bytes,
                                        estimate.socket_receive_buffer_bytes, estimate.xdp_ring_bytes, estimate.thread_stack_bytes };
        for ( uint64_t bytes : components )
        {
            rocketnet_check( bytes <= estimate.total_bytes );
        }

        rocketnet_check( estimate.total_bytes == rocketnet_test_host_memory_sum( estimate ) );
        rocketnet_check( estimate.total_bytes >= required );
        rocketnet_check( estimate.allocator_bytes + estimate.umem_bytes + estimate.registered_region_bytes == required );
        rocketnet_check( estimate.thread_stack_bytes == (uint64_t) estimate.worker_threads * estimate.thread_stack_bytes_per_thread );

        if ( estimate.worker_threads > 0 )
        {
            rocketnet_check( estimate.thread_stack_bytes_per_thread > 0 );
        }

        rocketnet_server_memory_plan_t plan;
        rocketnet_check( rocketnet_server_transport_memory_plan( NULL, transport, plan ) );

        rocketnet_check( estimate.umem_bytes == plan.umem_bytes );
        rocketnet_check( estimate.registered_region_bytes == plan.registered_region_bytes );
        rocketnet_check( estimate.sockets == plan.sockets );
        rocketnet_check( estimate.worker_threads == plan.worker_threads );

        // The host plan describes native production resources: the transport's
        // own I/O workers and sockets, and nothing for statistics, which run
        // on the ack path with no thread of their own.

        rocketnet_server_transport_config_t config;
        rocketnet_server_transport_default_config( &config );

        rocketnet_server_memory_plan_t io_plan = {};
        rocketnet_check( rocketnet_builtin_server_memory_plan( &config, transport, io_plan ) );

        rocketnet_check( estimate.sockets == io_plan.sockets );
        rocketnet_check( estimate.worker_threads == io_plan.worker_threads );
        rocketnet_check( estimate.thread_stack_bytes ==
                         (uint64_t) io_plan.worker_threads * estimate.thread_stack_bytes_per_thread );

        if ( strcmp( transport, "xdp" ) == 0 )
        {
            rocketnet_check( estimate.umem_bytes > 0 );
            rocketnet_check( estimate.xdp_ring_bytes > 0 );
            rocketnet_check( estimate.socket_send_buffer_bytes == 0 && estimate.socket_receive_buffer_bytes == 0 );
        }
        else if ( strcmp( transport, "msgx" ) == 0 )
        {
            // msgx's sockets ask for different buffers: the plan's sums, by value below
            rocketnet_check( estimate.umem_bytes == 0 && estimate.xdp_ring_bytes == 0 );
            rocketnet_check( io_plan.socket_buffers_planned );
            rocketnet_check( estimate.socket_send_buffer_bytes == io_plan.socket_send_buffer_bytes );
            rocketnet_check( estimate.socket_receive_buffer_bytes == io_plan.socket_receive_buffer_bytes );
        }
        else
        {
            rocketnet_check( estimate.umem_bytes == 0 && estimate.xdp_ring_bytes == 0 );
            rocketnet_check( estimate.socket_send_buffer_bytes == (uint64_t) estimate.sockets * ROCKETNET_SOCKET_SEND_BUFFER_SIZE );
            rocketnet_check( estimate.socket_receive_buffer_bytes ==
                             (uint64_t) estimate.sockets * (uint64_t) rocketnet_server_transport_receive_buffer_request( transport, ROCKETNET_DEFAULT_MAX_CLIENTS, false ) );
        }

        // portable: its RX and TX workers

        if ( strcmp( transport, "portable" ) == 0 )
        {
            rocketnet_check( estimate.sockets == 1 && estimate.worker_threads == 2 &&
                             estimate.thread_stack_bytes == 2 * estimate.thread_stack_bytes_per_thread );
        }

        // rio: its I/O worker, its registered region and its allocator

        if ( strcmp( transport, "rio" ) == 0 )
        {
            rocketnet_check( estimate.worker_threads == 1 );
            rocketnet_check( estimate.registered_region_bytes > 0 && estimate.allocator_bytes > 0 );
        }
    }

    rocketnet_check( estimated >= 1 );

#if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    // msgx asks for what each kind of socket asks: the shared socket 1,000,000
    // send and the receive request at the client count (25,000 B a client at
    // 1000 kbps over 10 Hz with margin 2, never under 1,000,000), each
    // client's connected socket 65,536 each way. Not one shared socket's
    // request for every socket (review E7: 26,026,000,000 at 1000 clients)
    {
        struct rocketnet_msgx_estimate_case_t
        {
            int max_clients;
            uint64_t send_bytes;
            uint64_t receive_bytes;
        };

        const uint64_t max_clients = (uint64_t) ROCKETNET_REGULAR_BUILD_MAX_CLIENTS;
        const uint64_t max_shared_receive = max_clients * 25000ull > 1000000ull ? max_clients * 25000ull : 1000000ull;
        const struct rocketnet_msgx_estimate_case_t cases[] = {
            { 1, 1065536ull, 1065536ull },
            { 1000, 66536000ull, 90536000ull },
            { ROCKETNET_REGULAR_BUILD_MAX_CLIENTS, 1000000ull + max_clients * 65536ull, max_shared_receive + max_clients * 65536ull },
#if !ROCKETNET_FIXED_POINT
            { ROCKETNET_MSGX_TABLE_MAX_SLOTS + 1, 0, 0 },
#endif // #if !ROCKETNET_FIXED_POINT
        };

        for ( const struct rocketnet_msgx_estimate_case_t & c : cases )
        {
            struct rocketnet_server_transport_config_t config;
            rocketnet_server_transport_default_config( &config );
            config.max_clients = c.max_clients;

            struct rocketnet_host_memory_estimate_t estimate;

            // a row above the build's ROCKETNET_MAX_CLIENTS (the 1000 row in a
            // MAX_CLIENTS=512 build) is no plan: the estimate refuses it and
#if ROCKETNET_FIXED_POINT
            // reports zero, as for any max_clients past the build's bound

            if ( c.max_clients > ROCKETNET_MAX_CLIENTS )
#else // #if ROCKETNET_FIXED_POINT

            // reports zero, as for any max_clients past the build's bound. So
            // is a row above msgx's socket table (ROCKETNET_MSGX_TABLE_MAX_SLOTS,
            // docs/MACOS.md: msgx refuses it and such a server falls to
            // portable), the ROCKETNET_MAX_CLIENTS row in a MAX_CLIENTS=32768 build

            if ( c.max_clients > ROCKETNET_MAX_CLIENTS || c.max_clients > ROCKETNET_MSGX_TABLE_MAX_SLOTS )
#endif // #if ROCKETNET_FIXED_POINT
            {
                rocketnet_check( !rocketnet_server_transport_host_memory_estimate( &config, "msgx", &estimate ) );
                rocketnet_check( estimate.total_bytes == 0 );
                continue;
            }

            rocketnet_check( rocketnet_server_transport_host_memory_estimate( &config, "msgx", &estimate ) );

            rocketnet_check( estimate.sockets == 1 + c.max_clients );
            rocketnet_check( estimate.socket_send_buffer_bytes == c.send_bytes );
            rocketnet_check( estimate.socket_receive_buffer_bytes == c.receive_bytes );
            rocketnet_check( estimate.total_bytes == rocketnet_test_host_memory_sum( estimate ) );
        }
    }
#endif // #if defined( __APPLE__ ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    // The socket requests and transport stacks scale with num_gso_workers:
    // a worker and a socket per queue, nothing else
    {
        struct rocketnet_server_transport_config_t config;
        rocketnet_server_transport_default_config( &config );
        config.num_gso_workers = 8;

        struct rocketnet_host_memory_estimate_t estimate;
        rocketnet_check( rocketnet_server_transport_host_memory_estimate( &config, "gso", &estimate ) );

        rocketnet_check( estimate.sockets == 8 && estimate.worker_threads == 8 );
        rocketnet_check( estimate.socket_send_buffer_bytes == 8ull * ROCKETNET_SOCKET_SEND_BUFFER_SIZE );
        rocketnet_check( estimate.socket_receive_buffer_bytes == (uint64_t) 8 * (uint64_t) rocketnet_server_receive_buffer_request( config.max_clients, false ) );
        rocketnet_check( estimate.thread_stack_bytes == 8ull * estimate.thread_stack_bytes_per_thread );
        rocketnet_check( estimate.total_bytes == rocketnet_test_host_memory_sum( estimate ) );
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

    // no plan, no estimate: candidate lists, custom names and bad geometry
    // report zero and false, the same refusals required_memory gives
    {
        struct rocketnet_host_memory_estimate_t estimate;
        rocketnet_check( !rocketnet_server_transport_host_memory_estimate( NULL, "auto", &estimate ) );
        rocketnet_check( estimate.total_bytes == 0 );

        rocketnet_check( !rocketnet_server_transport_host_memory_estimate( NULL, "custom", &estimate ) );
        rocketnet_check( !rocketnet_server_transport_host_memory_estimate( NULL, NULL, &estimate ) );

        struct rocketnet_server_transport_config_t config;
        rocketnet_server_transport_default_config( &config );
        config.max_clients = ROCKETNET_MAX_CLIENTS + 1;

        rocketnet_check( !rocketnet_server_transport_host_memory_estimate( &config, "portable", &estimate ) );
        rocketnet_check( estimate.total_bytes == 0 );
    }
}

struct rocketnet_unit_test_t
{
    const char * name;
    void ( *function )();
};

void rocketnet_test_public_connect_token_string_refused();
void rocketnet_test_server_probe_confirm_counter_conserved();
void rocketnet_test_client_probe_counters_conserved();

#if ROCKETNET_FIXED_POINT
// the resend delay saturates at its maximum for any round trip the update
// clock accepts: 2 * srtt + 4 * rttvar at 2^30 s each is past a rocketnet_time_t, so a
// term past the maximum's share returns the maximum before any product
void rocketnet_test_resend_delay_saturates()
{
    const rocketnet_time_t max = ROCKETNET_TIME_MS( 2000 );
    const rocketnet_time_t min = ROCKETNET_TIME_MS( 0 );
    const rocketnet_time_t huge = ROCKETNET_UPDATE_CLOCK_LIMIT;
    const rocketnet_time_t largest = ROCKETNET_TIME_MS( 60000 );
    rocketnet_check( rn_window_ack_compute_resend_delay( huge, huge, min, max ) == max );
    rocketnet_check( rn_window_ack_compute_resend_delay( huge, 0, min, max ) == max );
    rocketnet_check( rn_window_ack_compute_resend_delay( 0, huge, min, max ) == max );
    rocketnet_check( rn_window_ack_compute_resend_delay( huge, huge, largest, largest ) == largest );
    rocketnet_check( rn_window_ack_compute_resend_delay( huge, huge, min, largest ) == largest );

    // at and just past each term's share: the same answer the unbounded sum
    // clamped gives
    rocketnet_check( rn_window_ack_compute_resend_delay( max / 2, 0, min, max ) == max );
    rocketnet_check( rn_window_ack_compute_resend_delay( max / 2 + ROCKETNET_TIME_FROM_RAW( 1 ), 0, min, max ) == max );
    rocketnet_check( rn_window_ack_compute_resend_delay( 0, max / 4 + ROCKETNET_TIME_FROM_RAW( 1 ), min, max ) == max );

    // below them the rule is unchanged: 2 * 100 ms + 4 * 10 ms + 30 ms
    rocketnet_check( rn_window_ack_compute_resend_delay( ROCKETNET_TIME_MS( 100 ), ROCKETNET_TIME_MS( 10 ), min, max ) == 2 * ROCKETNET_TIME_MS( 100 ) + 4 * ROCKETNET_TIME_MS( 10 ) + ROCKETNET_TIME_MS( 30 ) );
    rocketnet_check( rn_window_ack_compute_resend_delay( 0, 0, ROCKETNET_TIME_MS( 50 ), max ) == ROCKETNET_TIME_MS( 50 ) );
}

// the time foundation (rocketnet_time.h): every conversion exact, each
// rounding direction at its boundary, negatives and saturation

void rocketnet_test_time_conversions()
{
    const int64_t one = ROCKETNET_TIME_ONE_RAW;

    // from units, rounded to nearest; negatives are the mirror image
    rocketnet_check( rocketnet_time_from_units( 1, 1 ) == ROCKETNET_TIME_ONE );
    rocketnet_check( rocketnet_time_from_ns( 1000000000 ) == ROCKETNET_TIME_ONE );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_units( 1, 3 ) ) == 1431655765 );        // 2^32 / 3 = ...765.33
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_units( 2, 3 ) ) == 2863311531 );        // ...530.67
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_ms( 1 ) ) == 4294967 );                 // 4294967.296
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_ms( -1 ) ) == -4294967 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_ns( 1 ) ) == 4 );                       // 4.29
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_from_ns( -1 ) ) == -4 );
    rocketnet_check( rocketnet_time_from_ms( -1500 ) == -rocketnet_time_from_ms( 1500 ) );
    rocketnet_check( rocketnet_time_from_units( (int64_t) 1 << 31, (int64_t) 1 << 31 ) == ROCKETNET_TIME_ONE );
    rocketnet_check( rocketnet_time_from_seconds( INT32_MAX ) == ROCKETNET_TIME_FROM_RAW( (int64_t) INT32_MAX * one ) );
    rocketnet_check( rocketnet_time_from_ms( (int64_t) INT32_MAX * 1000 ) == rocketnet_time_from_seconds( INT32_MAX ) );
    rocketnet_check( ROCKETNET_TIME_MS( 1 ) == rocketnet_time_from_ms( 1 ) );
    rocketnet_check( ROCKETNET_TIME_US( 1 ) == rocketnet_time_from_us( 1 ) );

    // to units: floor, nearest (half up), ceil
    const rocketnet_time_t just_over = ROCKETNET_TIME_FROM_RAW( one + 1 );
    rocketnet_check( rocketnet_time_to_units_floor( just_over, 1000 ) == 1000 );
    rocketnet_check( rocketnet_time_to_units( just_over, 1000 ) == 1000 );
    rocketnet_check( rocketnet_time_to_units_ceil( just_over, 1000 ) == 1001 );
    const rocketnet_time_t half = ROCKETNET_TIME_FROM_RAW( ROCKETNET_TIME_HALF_RAW );
    rocketnet_check( rocketnet_time_to_units_floor( half, 1 ) == 0 );
    rocketnet_check( rocketnet_time_to_units( half, 1 ) == 1 );
    rocketnet_check( rocketnet_time_to_units_ceil( half, 1 ) == 1 );
    rocketnet_check( rocketnet_time_to_units_floor( -half, 1 ) == -1 );
    rocketnet_check( rocketnet_time_to_units( -half, 1 ) == 0 );
    rocketnet_check( rocketnet_time_to_units_ceil( -half, 1 ) == 0 );
    const rocketnet_time_t tiny_negative = ROCKETNET_TIME_FROM_RAW( -1 );
    rocketnet_check( rocketnet_time_to_units_floor( tiny_negative, 1000 ) == -1 );
    rocketnet_check( rocketnet_time_to_units( tiny_negative, 1000 ) == 0 );
    rocketnet_check( rocketnet_time_to_units_ceil( tiny_negative, 1000 ) == 0 );
    rocketnet_check( rocketnet_time_to_ms( ROCKETNET_TIME_MS( 1234 ) ) == 1234 );
    rocketnet_check( rocketnet_time_to_us( ROCKETNET_TIME_US( 999999 ) ) == 999999 );
    rocketnet_check( rocketnet_time_to_ns( ROCKETNET_TIME_ONE ) == 1000000000 );
    rocketnet_check( rocketnet_time_to_units_floor( ROCKETNET_TIME_MAX, 1 ) == INT32_MAX );
    rocketnet_check( rocketnet_time_whole_seconds( ROCKETNET_TIME_MAX ) == INT32_MAX );
    rocketnet_check( rocketnet_time_whole_seconds( tiny_negative ) == -1 );

    // the ms round trip of every value in a range is exact
    for ( int64_t ms = -3000; ms <= 3000; ms++ )
    {
        rocketnet_check( rocketnet_time_to_ms( rocketnet_time_from_ms( ms ) ) == ms );
    }
}

// a wait handed to the operating system: rounded up, but a constant written
// in whole units waits exactly that long (ROCKETNET_TIME_MS rounds to nearest,
// a hair above the value, and the plain ceiling made 2 ms 3)

void rocketnet_test_time_wait_rounding()
{
    rocketnet_check( rocketnet_time_to_units_ceil( ROCKETNET_TIME_MS( 2 ), 1000 ) == 3 );      // why the wait form exists
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_TIME_MS( 2 ), 1000 ) == 2 );
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_CLIENT_IO_SEND_RETRY_TIMEOUT_SECONDS, 1000 ) == 2 );
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_CLIENT_IO_GUARD_TIMEOUT_SECONDS, 1000 ) == 50 );
    for ( int64_t ms = 1; ms <= 100000; ms++ )
    {
        rocketnet_check( rocketnet_time_to_units_wait( rocketnet_time_from_ms( ms ), 1000 ) == ms );
        rocketnet_check( rocketnet_time_to_units_wait( rocketnet_time_from_ms( ms ), 1000000000 ) == ms * 1000000 );
    }
    for ( int64_t us = 1; us <= 100000; us++ )
    {
        rocketnet_check( rocketnet_time_to_units_wait( rocketnet_time_from_us( us ), 10000000 ) == us * 10 );
    }
    // a time more than a rounding above a unit still waits the next one
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_TIME_MS( 2 ) + ROCKETNET_TIME_FROM_RAW( 1 ), 1000 ) == 3 );
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_TIME_ONE + ROCKETNET_TIME_FROM_RAW( 2 ), 1 ) == 2 );     // one raw step is within the forgiveness at 1 unit a second
    // any positive time waits at least one unit; zero waits none
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_TIME_FROM_RAW( 1 ), 1000 ) == 1 );
    rocketnet_check( rocketnet_time_to_units_wait( ROCKETNET_TIME_FROM_RAW( 1 ), 1000000000 ) == 1 );
    rocketnet_check( rocketnet_time_to_units_wait( 0, 1000 ) == 0 );
}

void rocketnet_test_time_scale_and_ratios()
{
    // a * b / d, rounded to nearest, half up; saturates at INT64_MAX
    rocketnet_check( rocketnet_muldiv_u64( 1, 1, 3 ) == 0 );
    rocketnet_check( rocketnet_muldiv_u64( 2, 1, 3 ) == 1 );
    rocketnet_check( rocketnet_muldiv_u64( 5, 1, 10 ) == 1 );
    rocketnet_check( rocketnet_muldiv_u64( 4, 1, 10 ) == 0 );
    rocketnet_check( rocketnet_muldiv_u64( (uint64_t) 1 << 40, (uint64_t) 1 << 40, (uint64_t) 1 << 20 ) == (uint64_t) 1 << 60 );
    rocketnet_check( rocketnet_muldiv_u64( UINT64_MAX, UINT64_MAX, UINT64_MAX ) == (uint64_t) INT64_MAX );
    rocketnet_check( rocketnet_muldiv_u64( (uint64_t) 1 << 62, 2, 1 ) == (uint64_t) INT64_MAX );
    rocketnet_check( rocketnet_muldiv_u64( (uint64_t) INT64_MAX, 1, 1 ) == (uint64_t) INT64_MAX );
    rocketnet_check( rocketnet_muldiv_u64( (uint64_t) 1 << 63, 4, 1 ) == (uint64_t) INT64_MAX );
    rocketnet_check( rocketnet_muldiv_u64( 0, UINT64_MAX, 1 ) == 0 );
    // a product with a high word below d: the 128 by 64 divide itself (divq under clang-cl, _udiv128 under cl)
    rocketnet_check( rocketnet_muldiv_add( ( (uint64_t) 1 << 63 ) + 1, ( (uint64_t) 1 << 63 ) - 1, 0x4000000000000002ull, ( (uint64_t) 1 << 63 ) + 5 ) == 9223372036854775803ull );
    rocketnet_check( rocketnet_muldiv_add( 0x123456789ABCDEF1ull, 0xFEDCBA9876543211ull, 0x4000000000000000ull, 0x8000000000000001ull ) == 2611876770772346950ull );
    // the rounding add carries into the high word
    rocketnet_check( rocketnet_muldiv_add( 3, 0x5555555555555555ull, 1, 3 ) == 0x5555555555555555ull );
    rocketnet_check( rocketnet_muldiv_add( UINT64_MAX, 0xFFFFFFFFull, (uint64_t) 1 << 39, (uint64_t) 1 << 40 ) == 72057594021150720ull );
    // a high word of exactly d saturates before the divide (it would not fit in 64 bits)
    rocketnet_check( rocketnet_muldiv_add( (uint64_t) 1 << 32, (uint64_t) 1 << 32, 0, 1 ) == (uint64_t) INT64_MAX );

    // t * num / den, half away from zero, saturating at +-INT64_MAX
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( ROCKETNET_TIME_ONE, 1, 3 ) ) == 1431655765 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( -ROCKETNET_TIME_ONE, 1, 3 ) ) == -1431655765 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( ROCKETNET_TIME_FROM_RAW( 1 ), 1, 2 ) ) == 1 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( ROCKETNET_TIME_FROM_RAW( -1 ), 1, 2 ) ) == -1 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( ROCKETNET_TIME_FROM_RAW( 3 ), 1, 2 ) ) == 2 );
    rocketnet_check( ROCKETNET_TIME_RAW( rocketnet_time_scale( ROCKETNET_TIME_FROM_RAW( -3 ), 1, 2 ) ) == -2 );
    rocketnet_check( rocketnet_time_scale( ROCKETNET_TIME_MS( 100 ), 19, 20 ) == ROCKETNET_TIME_FROM_RAW( ( ROCKETNET_TIME_RAW( ROCKETNET_TIME_MS( 100 ) ) * 19 + 10 ) / 20 ) );
    rocketnet_check( rocketnet_time_scale( ROCKETNET_TIME_MAX, 2, 1 ) == ROCKETNET_TIME_MAX );
    rocketnet_check( rocketnet_time_scale( ROCKETNET_TIME_MAX, 4, 1 ) == ROCKETNET_TIME_MAX );
    rocketnet_check( rocketnet_time_scale( -ROCKETNET_TIME_MAX, 4, 1 ) == -ROCKETNET_TIME_MAX );
    rocketnet_check( rocketnet_time_scale( ROCKETNET_TIME_MAX, 0, 1 ) == 0 );

    // num / den as Q48.16, rounded to nearest; 0 for den 0
    rocketnet_check( rocketnet_fixed_ratio( 1, 2 ) == ROCKETNET_FIXED_ONE / 2 );
    rocketnet_check( rocketnet_fixed_ratio( 1, 3 ) == 21845 );                 // 65536 / 3 = 21845.33
    rocketnet_check( rocketnet_fixed_ratio( 2, 3 ) == 43691 );                 // 43690.67
    rocketnet_check( rocketnet_fixed_ratio( 100, 4 ) == 25 * ROCKETNET_FIXED_ONE );
    rocketnet_check( rocketnet_fixed_ratio( 0, 7 ) == 0 );
    rocketnet_check( rocketnet_fixed_ratio( 5, 0 ) == 0 );
    rocketnet_check( rocketnet_fixed_ratio( (uint64_t) 1 << 47, 1 ) == (rocketnet_fixed_t) INT64_MAX );    // saturates

    // bytes over a span as kbps, Q48.16; 0 for a span of zero or less
    rocketnet_check( rocketnet_kbps_fixed( 125, ROCKETNET_TIME_ONE ) == ROCKETNET_FIXED_ONE );
    rocketnet_check( rocketnet_kbps_fixed( 1000, ROCKETNET_TIME_ONE ) == 8 * ROCKETNET_FIXED_ONE );
    rocketnet_check( rocketnet_kbps_fixed( 125, ROCKETNET_TIME_FROM_RAW( ROCKETNET_TIME_HALF_RAW ) ) == 2 * ROCKETNET_FIXED_ONE );
    rocketnet_check( rocketnet_kbps_fixed( 1, ROCKETNET_TIME_ONE ) == 524 );                      // 0.008 kbps = 524.288
    rocketnet_check( rocketnet_kbps_fixed( 125000, ROCKETNET_TIME_MS( 1000 ) ) == 1000 * ROCKETNET_FIXED_ONE );
    rocketnet_check( rocketnet_kbps_fixed( 1000, 0 ) == 0 );
    rocketnet_check( rocketnet_kbps_fixed( 1000, -ROCKETNET_TIME_ONE ) == 0 );
    rocketnet_check( rocketnet_kbps_fixed( 0, ROCKETNET_TIME_ONE ) == 0 );
}

// the update clock: a negative sample and one above the 2^29 s ceiling are
// refused and change nothing; a backwards step keeps the last good time and
// records the offset; the clock and the offset saturate at 2^30 s

void rocketnet_test_update_clock_bounds()
{
    const rocketnet_time_t ceiling = ROCKETNET_UPDATE_TIME_MAX_SECONDS;
    const rocketnet_time_t limit = ROCKETNET_UPDATE_CLOCK_LIMIT;
    rocketnet_check( ceiling == rocketnet_time_from_seconds( (int64_t) 1 << 29 ) );
    rocketnet_check( limit == rocketnet_time_from_seconds( (int64_t) 1 << 30 ) );

    rocketnet_time_t raw = 0;
    rocketnet_time_t offset = 0;
    bool clamped = true;
    rocketnet_time_t good = rocketnet_update_clock_advance( 0, &raw, &offset, ROCKETNET_TIME_SECONDS( 10 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 10 ) && raw == good && offset == 0 && !clamped );

    // negative: refused, nothing moves
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_FROM_RAW( -1 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 10 ) && raw == ROCKETNET_TIME_SECONDS( 10 ) && offset == 0 && clamped );

    // above the ceiling by one step: refused; at the ceiling: taken
    good = rocketnet_update_clock_advance( good, &raw, &offset, ceiling + ROCKETNET_TIME_FROM_RAW( 1 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 10 ) && raw == ROCKETNET_TIME_SECONDS( 10 ) && clamped );
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_MAX, &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 10 ) && clamped );

    // backwards: the last good time stands, the offset records the fall
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_SECONDS( 4 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 10 ) && raw == ROCKETNET_TIME_SECONDS( 4 ) && offset == ROCKETNET_TIME_SECONDS( 6 ) && clamped );
    // still behind: the clock moves by the caller's step
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_SECONDS( 5 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 11 ) && raw == ROCKETNET_TIME_SECONDS( 5 ) && !clamped );
    // caught up: the caller's clock again, bit for bit
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_SECONDS( 20 ) + ROCKETNET_TIME_FROM_RAW( 7 ), &clamped );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 20 ) + ROCKETNET_TIME_FROM_RAW( 7 ) && !clamped );

    // a NULL clamped is allowed
    good = rocketnet_update_clock_advance( good, &raw, &offset, ROCKETNET_TIME_SECONDS( 21 ), NULL );
    rocketnet_check( good == ROCKETNET_TIME_SECONDS( 21 ) );

    // saturation: swing the caller's clock between 0 and just under the
    // ceiling; each forward swing adds to the clamped time, which stops at
    // 2^30 s, and the offset stops there too
    raw = 0;
    offset = 0;
    good = rocketnet_update_clock_advance( 0, &raw, &offset, ceiling, &clamped );
    rocketnet_check( good == ceiling );
    const rocketnet_time_t swing = ceiling - ROCKETNET_TIME_FROM_RAW( 1 );
    for ( int i = 0; i < 4; i++ )
    {
        good = rocketnet_update_clock_advance( good, &raw, &offset, 0, &clamped );
        rocketnet_check( clamped && raw == 0 );
        good = rocketnet_update_clock_advance( good, &raw, &offset, swing, &clamped );
        rocketnet_check( !clamped && good <= limit && offset <= limit );
    }
    rocketnet_check( good == limit );
    rocketnet_check( offset == limit );
    good = rocketnet_update_clock_advance( good, &raw, &offset, 0, &clamped );
    rocketnet_check( good == limit && offset == limit );

    // follow takes a time above the caller's ceiling (an object clock ahead
    // after a backwards step), still refuses a negative, and saturates
    raw = ceiling;
    offset = 0;
    good = rocketnet_update_clock_follow( ceiling, &raw, &offset, ceiling + ROCKETNET_TIME_SECONDS( 1 ), &clamped );
    rocketnet_check( good == ceiling + ROCKETNET_TIME_SECONDS( 1 ) && !clamped );
    good = rocketnet_update_clock_follow( good, &raw, &offset, -ROCKETNET_TIME_ONE, &clamped );
    rocketnet_check( good == ceiling + ROCKETNET_TIME_SECONDS( 1 ) && clamped );
    good = rocketnet_update_clock_follow( good, &raw, &offset, limit, &clamped );
    rocketnet_check( good == limit && !clamped );
}

// the token clock: whole seconds since the epoch, rounded down; nothing for a
// time of zero or less; saturating at UINT64_MAX

void rocketnet_test_platform_token_clock()
{
    rocketnet_check( rocketnet_platform_token_clock( 100, 0 ) == 100 );
    rocketnet_check( rocketnet_platform_token_clock( 100, -ROCKETNET_TIME_ONE ) == 100 );
    rocketnet_check( rocketnet_platform_token_clock( 100, ROCKETNET_TIME_FROM_RAW( 1 ) ) == 100 );
    rocketnet_check( rocketnet_platform_token_clock( 100, ROCKETNET_TIME_MS( 1999 ) ) == 101 );
    rocketnet_check( rocketnet_platform_token_clock( 100, ROCKETNET_TIME_SECONDS( 2 ) ) == 102 );
    rocketnet_check( rocketnet_platform_token_clock( 1800000000ULL, ROCKETNET_TIME_MAX ) == 1800000000ULL + (uint64_t) INT32_MAX );
    rocketnet_check( rocketnet_platform_token_clock( UINT64_MAX - 1, ROCKETNET_TIME_SECONDS( 5 ) ) == UINT64_MAX );
    rocketnet_check( rocketnet_platform_token_clock( UINT64_MAX, ROCKETNET_TIME_SECONDS( 1 ) ) == UINT64_MAX );
}

// a token lifetime as a rocketnet_time_t saturates at the update clock's limit

void rocketnet_test_client_lifetime()
{
    rocketnet_check( rocketnet_client_lifetime( 0 ) == 0 );
    rocketnet_check( rocketnet_client_lifetime( 30 ) == ROCKETNET_TIME_SECONDS( 30 ) );
    rocketnet_check( rocketnet_client_lifetime( ( (uint64_t) 1 << 30 ) - 1 ) == ROCKETNET_UPDATE_CLOCK_LIMIT - ROCKETNET_TIME_ONE );
    rocketnet_check( rocketnet_client_lifetime( (uint64_t) 1 << 30 ) == ROCKETNET_UPDATE_CLOCK_LIMIT );
    rocketnet_check( rocketnet_client_lifetime( (uint64_t) INT32_MAX ) == ROCKETNET_UPDATE_CLOCK_LIMIT );
    rocketnet_check( rocketnet_client_lifetime( UINT64_MAX ) == ROCKETNET_UPDATE_CLOCK_LIMIT );
}

// the Windows sleep as a pure function of the request (rocketnet_platform.cpp):
// the timer's due time in negative 100-ns units and the Sleep fallback in
// milliseconds, each rounded up, never zero, and exact for a request written
// in whole units; zero or less yields only. No clock, no sleeping.

void rocketnet_test_platform_sleep_plan()
{
    struct rocketnet_platform_sleep_plan_t plan;

    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_US( 500 ) );
    rocketnet_check( !plan.yield_only && plan.due_time == -5000 && plan.fallback_milliseconds == 1 );

    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_MS( 1 ) );
    rocketnet_check( !plan.yield_only && plan.due_time == -10000 && plan.fallback_milliseconds == 1 );

    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_MS( 2 ) );
    rocketnet_check( !plan.yield_only && plan.due_time == -20000 && plan.fallback_milliseconds == 2 );

    plan = rocketnet_platform_sleep_plan( rocketnet_time_from_units( 1, 60 ) );
    rocketnet_check( !plan.yield_only && plan.due_time == -166667 && plan.fallback_milliseconds == 17 );

    // a positive request never rounds down to zero
    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_FROM_RAW( 1 ) );
    rocketnet_check( !plan.yield_only && plan.due_time == -1 && plan.fallback_milliseconds == 1 );

    // the largest request: no overflow, the fallback below INFINITE
    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_MAX );
    rocketnet_check( !plan.yield_only );
    rocketnet_check( plan.due_time == -rocketnet_time_to_units_wait( ROCKETNET_TIME_MAX, 10000000 ) );
    rocketnet_check( plan.fallback_milliseconds == 0xFFFFFFFEu );

    plan = rocketnet_platform_sleep_plan( 0 );
    rocketnet_check( plan.yield_only );
    plan = rocketnet_platform_sleep_plan( -ROCKETNET_TIME_ONE );
    rocketnet_check( plan.yield_only );
    plan = rocketnet_platform_sleep_plan( ROCKETNET_TIME_FROM_RAW( -1 ) );
    rocketnet_check( plan.yield_only );

    // the tail yields only for a remainder above 0 and at most 50 us
    rocketnet_check( rocketnet_platform_sleep_tail_yields( ROCKETNET_TIME_US( 50 ) ) );
    rocketnet_check( rocketnet_platform_sleep_tail_yields( ROCKETNET_TIME_US( 10 ) ) );
    rocketnet_check( rocketnet_platform_sleep_tail_yields( ROCKETNET_TIME_FROM_RAW( 1 ) ) );
    rocketnet_check( !rocketnet_platform_sleep_tail_yields( ROCKETNET_TIME_US( 51 ) ) );
    rocketnet_check( !rocketnet_platform_sleep_tail_yields( ROCKETNET_TIME_MS( 1 ) ) );
    rocketnet_check( !rocketnet_platform_sleep_tail_yields( 0 ) );
    rocketnet_check( !rocketnet_platform_sleep_tail_yields( -ROCKETNET_TIME_MS( 1 ) ) );
}

// a token's timeout the server does not clamp (max_timeout_seconds <= 0) can
// be INT32_MAX seconds: the silence is measured by subtraction, so the sum of
// a time and that timeout, which overflows a rocketnet_time_t, is never formed

void rocketnet_test_server_unclamped_token_timeout_no_overflow()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );
    test.server.max_timeout_seconds = 0;

    struct rocketnet_connection_keys_t client_keys;
    rocketnet_test_handshake_to_challenge( &test, 0x7130ULL, &client_keys );
    uint8_t client_response[ROCKETNET_CONNECTION_RESPONSE_WIRE_BYTES];
    rocketnet_test_client_build_response( client_response, &client_keys );
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    rocketnet_check( rocketnet_test_process_packet( &test, client_response, sizeof( client_response ), response, &response_bytes,
                                                    payload, &payload_bytes, &payload_client_index ) == ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_test_established_mapping( &test );
    rocketnet_check( mapping != NULL );
    mapping->control->timeout_seconds = INT32_MAX;
    const rocketnet_time_t heard = mapping->control->last_receive_time;

    // last_receive_time + INT32_MAX seconds is past INT64_MAX: the old sum
    // wrapped negative and timed the client out at once
    rocketnet_server_protocol_update( &test.server, heard + ROCKETNET_TIME_SECONDS( 1 ) );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_server_protocol_update( &test.server, ROCKETNET_UPDATE_CLOCK_LIMIT );
    rocketnet_check( rocketnet_client_slots_num_connected( test.server.client_slots ) == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CLIENT_TIMED_OUT] == 0 );

    rocketnet_test_server_teardown( &test );
}

#endif // #if ROCKETNET_FIXED_POINT
static const struct rocketnet_unit_test_t rocketnet_unit_tests[] = {
#if ROCKETNET_FIXED_POINT
    { "test_resend_delay_saturates", rocketnet_test_resend_delay_saturates },
    { "test_time_conversions", rocketnet_test_time_conversions },
    { "test_time_wait_rounding", rocketnet_test_time_wait_rounding },
    { "test_time_scale_and_ratios", rocketnet_test_time_scale_and_ratios },
    { "test_update_clock_bounds", rocketnet_test_update_clock_bounds },
    { "test_platform_token_clock", rocketnet_test_platform_token_clock },
    { "test_client_lifetime", rocketnet_test_client_lifetime },
    { "test_platform_sleep_plan", rocketnet_test_platform_sleep_plan },
    { "test_server_unclamped_token_timeout_no_overflow", rocketnet_test_server_unclamped_token_timeout_no_overflow },
#endif // #if ROCKETNET_FIXED_POINT
    { "test_token_timeout_clamped", rocketnet_test_token_timeout_clamped },
#if ROCKETNET_DEV
    { "test_suite_environment", rocketnet_test_suite_environment },
#endif // #if ROCKETNET_DEV
#if ROCKETNET_XDP
    { "test_xdp_transport_free_list_refuses_overflow", rocketnet_test_xdp_free_list_refuses_overflow },
#endif // #if ROCKETNET_XDP
    { "test_endian", rocketnet_test_endian },
    { "test_read_write", rocketnet_test_read_write },
    { "test_base64", rocketnet_test_base64 },
    { "test_hash", rocketnet_test_hash },
    { "test_protocol_version_hash", rocketnet_test_protocol_version_hash },
    { "test_copy_string", rocketnet_test_copy_string },
    { "test_copy_string_zero_size_writes_nothing", rocketnet_test_copy_string_zero_size_writes_nothing },
    { "test_address", rocketnet_test_address },
    { "test_platform_inet_pton4_failure_writes_nothing", rocketnet_test_platform_inet_pton4_failure_writes_nothing },
    { "test_address_equal_none_is_false", rocketnet_test_address_equal_none_is_false },
    { "test_v4_mapped_source_canonicalised_on_dual_stack", rocketnet_test_v4_mapped_source_canonicalised_on_dual_stack },
    { "test_v4_mapped_source_dropped", rocketnet_test_v4_mapped_source_dropped },
    { "test_received_native_sources_untouched", rocketnet_test_received_native_sources_untouched },
    { "test_received_source_port_zero_dropped", rocketnet_test_received_source_port_zero_dropped },
    { "test_random_bytes", rocketnet_test_random_bytes },
    { "test_crypto_sizes", rocketnet_test_crypto_sizes },
    { "test_crypto_test_keys", rocketnet_test_crypto_test_keys },
    { "test_crypto_token_seal", rocketnet_test_crypto_token_seal },
    { "test_crypto_aead", rocketnet_test_crypto_aead },
    { "test_crypto_generichash", rocketnet_test_crypto_generichash },
    { "test_crypto_scalarmult", rocketnet_test_crypto_scalarmult },
    { "test_crypto_key_derivation", rocketnet_test_crypto_key_derivation },
    { "test_connect_token_private", rocketnet_test_connect_token_private },
    { "test_connect_data", rocketnet_test_connect_data },
    { "test_connect_token_frozen", rocketnet_test_connect_token_frozen },
    { "test_connect_token_mint", rocketnet_test_connect_token_mint },
    { "test_connect_token_refusals", rocketnet_test_connect_token_refusals },
    { "test_prefilter", rocketnet_test_prefilter },
    { "test_packet_associated_data", rocketnet_test_packet_associated_data },
    { "test_sealed_packets", rocketnet_test_sealed_packets },
    { "test_sealed_packet_refusals", rocketnet_test_sealed_packet_refusals },
    { "test_unsealed_packets", rocketnet_test_unsealed_packets },
    { "test_open_sealed_respects_capacity", rocketnet_test_open_sealed_respects_capacity },
    { "test_sequence_reconstruction", rocketnet_test_sequence_reconstruction },
    { "test_cookie", rocketnet_test_cookie },
    { "test_connection_keys", rocketnet_test_connection_keys },
    { "test_counters", rocketnet_test_counters },
    { "test_response_wrong_size_counted", rocketnet_test_response_wrong_size_counted },
    { "test_used_token_history", rocketnet_test_used_token_history },
    { "test_used_token_claim_cannot_evict_binding", rocketnet_test_used_token_claim_cannot_evict_binding },
    { "test_encryption_map", rocketnet_test_encryption_map },
    { "test_encryption_map_beside", rocketnet_test_encryption_map_beside },
    { "test_encryption_map_iterator", rocketnet_test_encryption_map_iterator },
    { "test_server_update_sweep", rocketnet_test_server_update_sweep },
    { "test_server_keep_alive_pacing", rocketnet_test_server_keep_alive_pacing },
    { "test_client_payload_before_first_keep_alive", rocketnet_test_client_payload_before_first_keep_alive },
    { "test_client_keep_alive_suppression", rocketnet_test_client_keep_alive_suppression },
    { "test_client_keep_alive_invalid_index_has_no_effect", rocketnet_test_client_keep_alive_invalid_index_has_no_effect },
    { "test_keep_alive_unestablished_under_payload_traffic", rocketnet_test_keep_alive_unestablished_under_payload_traffic },
    { "test_keep_alive_pacing_survives_early_ack", rocketnet_test_keep_alive_pacing_survives_early_ack },
    { "test_request_path_happy", rocketnet_test_request_path_happy },
    { "test_challenge_resend_checks_salt", rocketnet_test_challenge_resend_checks_salt },
    { "test_request_creation_skew", rocketnet_test_request_creation_skew },
    { "test_request_path_refusals", rocketnet_test_request_path_refusals },
    { "test_request_path_cookie_gate", rocketnet_test_request_path_cookie_gate },
    { "test_cookie_bounds_token_verifies", rocketnet_test_cookie_bounds_token_verifies },
    { "test_cookie_zero_field_hashes_once", rocketnet_test_cookie_zero_field_hashes_once },
    { "test_request_path_crypto_refusals", rocketnet_test_request_path_crypto_refusals },
    { "test_request_path_state_refusals", rocketnet_test_request_path_state_refusals },
    { "test_token_bound_at_response_open", rocketnet_test_token_bound_at_response_open },
    { "test_request_path_slots_and_denial", rocketnet_test_request_path_slots_and_denial },
    { "test_takeover", rocketnet_test_takeover },
    { "test_takeover_same_address", rocketnet_test_takeover_same_address },
    { "test_takeover_everybody", rocketnet_test_takeover_everybody },
    { "test_takeover_walk", rocketnet_test_takeover_walk },
    { "test_one_token_many_addresses_refused_cheaply", rocketnet_test_one_token_many_addresses_refused_cheaply },
    { "test_full_server_refuses_before_keypair", rocketnet_test_full_server_refuses_before_keypair },
    { "test_request_path_cheap_refusals_spend_no_crypto", rocketnet_test_request_path_cheap_refusals_spend_no_crypto },
    { "test_server_full_connect", rocketnet_test_server_full_connect },
    { "test_server_response_denials", rocketnet_test_server_response_denials },
    { "test_server_receive_refusals", rocketnet_test_server_receive_refusals },
    { "test_client_connect_validations", rocketnet_test_client_connect_validations },
    { "test_client_server_connect", rocketnet_test_client_server_connect },
    { "test_client_token_keys_wiped_on_disconnect", rocketnet_test_client_token_keys_wiped_on_disconnect },
    { "test_client_server_loss_walk", rocketnet_test_client_server_loss_walk },
    { "test_client_denied_when_server_full", rocketnet_test_client_denied_when_server_full },
    { "test_client_terminal_states_wipe_secrets", rocketnet_test_client_terminal_states_wipe_secrets },
    { "test_client_timeout_paths", rocketnet_test_client_timeout_paths },
    { "test_client_cookie_injection", rocketnet_test_client_cookie_injection },
    { "test_client_protocol_refuses_a_small_capacity", rocketnet_test_client_protocol_refuses_a_small_capacity },
    { "test_integrity_limit", rocketnet_test_integrity_limit },
    { "test_network_simulator", rocketnet_test_network_simulator },
    { "test_network_simulator_counts_store_refusals", rocketnet_test_network_simulator_counts_store_refusals },
    { "test_client_server_harsh_wire", rocketnet_test_client_server_harsh_wire },
    { "test_client_server_lossy_wire", rocketnet_test_client_server_lossy_wire },
    { "test_swarm", rocketnet_test_swarm },
    { "test_payload_size_sweep", rocketnet_test_payload_size_sweep },
    { "test_server_keyless_config_has_no_keys", rocketnet_test_server_keyless_config_has_no_keys },
    { "test_client_rtt_handshake", rocketnet_test_client_rtt_handshake },
    { "test_request_path_ordering", rocketnet_test_request_path_ordering },
    { "test_request_path_uncovered_rungs", rocketnet_test_request_path_uncovered_rungs },
    { "test_handshake_work_budget_per_update", rocketnet_test_handshake_work_budget_per_update },
    { "test_request_path_config_branches", rocketnet_test_request_path_config_branches },
    { "test_replay_protection", rocketnet_test_replay_protection },
    { "test_replay_long_skip_clears_whole_window", rocketnet_test_replay_long_skip_clears_whole_window },
    { "test_slotless_session_packet_leaves_window", rocketnet_test_slotless_session_packet_leaves_window },
    { "test_client_slots", rocketnet_test_client_slots },
    { "test_client_slots_free_list", rocketnet_test_client_slots_free_list },
    { "test_table_creates_refuse_overflowing_capacity", rocketnet_test_table_creates_refuse_overflowing_capacity },
    { "test_client_id_out_of_range_returns_zero", rocketnet_test_client_id_out_of_range_returns_zero },
    { "test_platform_mutex", rocketnet_test_platform_mutex },
    { "test_value_tracker", rocketnet_test_value_tracker },
    { "test_wire_server_packet_valid", rocketnet_test_wire_server_packet_valid },
    { "test_server_disconnect_client", rocketnet_test_server_disconnect_client },
    { "test_live_client_id_refused_until_timeout", rocketnet_test_live_client_id_refused_until_timeout },
    { "test_client_id_free_after_clean_disconnect", rocketnet_test_client_id_free_after_clean_disconnect },
    { "test_client_index_range_checked", rocketnet_test_client_index_range_checked },
    { "test_platform_inet6_round_trip", rocketnet_test_platform_inet6_round_trip },
    { "test_create_before_init_is_refused", rocketnet_test_create_before_init_is_refused },
    { "test_allocator_refusal_is_returned", rocketnet_test_allocator_refusal_is_returned },
    { "test_public_api_null_is_a_counted_no_op", rocketnet_test_public_api_null_is_a_counted_no_op },
    { "test_public_api_null", rocketnet_test_public_api_null },
    { "test_version_is_one_integer", rocketnet_test_version_is_one_integer },
    { "test_ack_popcount64", rocketnet_test_ack_popcount64 },
    { "test_ack_block_encoding", rocketnet_test_ack_block_encoding },
    { "test_ack_block_validity", rocketnet_test_ack_block_validity },
    { "test_ack_block_build", rocketnet_test_ack_block_build },
    { "test_ack_endpoint_processing", rocketnet_test_ack_endpoint_processing },
    { "test_ack_apply_skips_acked_range", rocketnet_test_ack_apply_skips_acked_range },
    { "test_ack_apply_counts_unknown_in_acked_run", rocketnet_test_ack_apply_counts_unknown_in_acked_run },
    { "test_ack_reconcile_u64max", rocketnet_test_ack_reconcile_u64max },
    { "test_message_shortest_form", rocketnet_test_message_shortest_form },
    { "test_ack_debt", rocketnet_test_ack_debt },
    { "test_client_standalone_ack_stamps_send_clock", rocketnet_test_client_standalone_ack_stamps_send_clock },
    { "test_ack_non_elicitation", rocketnet_test_ack_non_elicitation },
    { "test_ack_replay_protection", rocketnet_test_ack_replay_protection },
    { "test_ack_bad_block_refusals", rocketnet_test_ack_bad_block_refusals },
    { "test_ack_asymmetric_rate", rocketnet_test_ack_asymmetric_rate },
    { "test_send_history_lossy_long_path", rocketnet_test_send_history_lossy_long_path },
    { "test_send_history_silent_receiver_overflows", rocketnet_test_send_history_silent_receiver_overflows },
    { "test_send_history_late_ack_before_eviction", rocketnet_test_send_history_late_ack_before_eviction },
    { "test_transport_acked_unfragmented_was_in_exactly_one_batch", rocketnet_test_transport_acked_unfragmented_was_in_exactly_one_batch },
    { "test_server_transport_entries_carry_connection_id", rocketnet_test_server_transport_entries_carry_connection_id },
    { "test_transport_reply_opens_a_later_update", rocketnet_test_transport_reply_opens_a_later_update },
    { "test_ack_rtt_freshness", rocketnet_test_ack_rtt_freshness },
    { "test_ack_payload_seal_with_ranges", rocketnet_test_ack_payload_seal_with_ranges },
    { "test_public_connect_token_string_refused", rocketnet_test_public_connect_token_string_refused },
    { "test_server_probe_confirm_counter_conserved", rocketnet_test_server_probe_confirm_counter_conserved },
    { "test_client_probe_counters_conserved", rocketnet_test_client_probe_counters_conserved },
#if ROCKETNET_DEV
    { "test_config_env_round_trip", rocketnet_test_config_env_round_trip },
#endif // #if ROCKETNET_DEV
#if ROCKETNET_DEV
    { "test_public_config_env_round_trip", rocketnet_test_public_config_env_round_trip },
#endif // #if ROCKETNET_DEV
    { "test_public_config_zeroed_refused", rocketnet_test_public_config_zeroed_refused },
    { "test_public_default_config_sets_config_bytes", rocketnet_test_public_default_config_sets_config_bytes },
#if ROCKETNET_FIXED_POINT
    { "test_server_payload_ring_packets", rocketnet_test_server_payload_ring_packets },
#endif // #if ROCKETNET_FIXED_POINT
    { "test_public_config_bytes_older_and_newer", rocketnet_test_public_config_bytes_older_and_newer },
    { "test_public_client_index_not_connected", rocketnet_test_public_client_index_not_connected },
    { "test_public_send_kbps_default_and_negative", rocketnet_test_public_send_kbps_default_and_negative },
    { "test_refused_finish_aborts_pending_start", rocketnet_test_refused_finish_aborts_pending_start },
    { "test_public_config_resolve", rocketnet_test_public_config_resolve },
#if ROCKETNET_DEV
    { "test_config_env_names_are_per_endpoint", rocketnet_test_config_env_names_are_per_endpoint },
#endif // #if ROCKETNET_DEV
#if ROCKETNET_DEV
    { "test_config_bytes_exact", rocketnet_test_config_bytes_exact },
#endif // #if ROCKETNET_DEV
    { "test_handshake_deadline_is_configured", rocketnet_test_handshake_deadline_is_configured },
    { "test_compact_acks", rocketnet_test_compact_acks },
    { "test_low_bandwidth_buffers", rocketnet_test_low_bandwidth_buffers },
    { "test_low_bandwidth_timing", rocketnet_test_low_bandwidth_timing },
    { "test_config_validation", rocketnet_test_config_validation },
    { "test_transport_order_parse", rocketnet_test_transport_order_parse },
    { "test_portable_server_release_gate", rocketnet_test_portable_server_release_gate },
    { "test_server_port_zero_needs_a_discovering_transport", rocketnet_test_server_port_zero_needs_a_discovering_transport },
#if ROCKETNET_XDP
    { "test_xdp_transport_interrupt_matcher", rocketnet_test_xdp_interrupt_matcher },
    { "test_xdp_transport_interrupt_reader_long_lines", rocketnet_test_xdp_interrupt_reader_long_lines },
#endif // #if ROCKETNET_XDP
#if ROCKETNET_DEV
    { "test_config_override_logging", rocketnet_test_config_override_logging },
#endif // #if ROCKETNET_DEV
    { "test_server_host_memory_estimate_bounds_the_plan", rocketnet_test_server_host_memory_estimate_bounds_the_plan },
    { "test_log_level_refuses_out_of_range", rocketnet_test_log_level_refuses_out_of_range },
};

#if ROCKETNET_DEV
// the suite's environment lives in static storage and is never destroyed, so
// the variables it cleared stay cleared for the life of the process
alignas( rocketnet_test_environment_t ) static unsigned char rocketnet_unit_environment_storage[sizeof( rocketnet_test_environment_t )];
static rocketnet_test_environment_t * rocketnet_unit_environment = NULL;
#endif // #if ROCKETNET_DEV

void rocketnet_unit_prepare()
{
    // Passing runs print test names. The library log stays in the ring unless
    // ROCKETNET_TEST_VERBOSE is set. The commit barrier is installed once
    // per process, so no test here can commit an XDP data plane.

    char verbose[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    if ( !rocketnet_test_getenv( "ROCKETNET_TEST_VERBOSE", verbose, sizeof( verbose ) ) )
    {
        rocketnet_test_suite_log_function = rocketnet_test_log_capture;
        rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
    }

    rocketnet_forbid_xdp_commit();

#if ROCKETNET_DEV
    // the unit suite runs over the loopback transport with no sockets, so a
    // transport pin in the environment must not reach it: the pin replaces
    // the candidate list at create and the transport order falls through to a real
    // transport. Both pins are cleared for the run, as posix_pair_create does
    // around its creates (tests/functional/posix_socket_errors.cpp). A case that
    // tests pin handling itself sets and reads its own pins after this.

    rocketnet_test_env_unsetenv( "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_unsetenv( "ROCKETNET_CLIENT_TRANSPORT" );

    if ( rocketnet_unit_environment == NULL )
    {
        rocketnet_unit_environment = new ( rocketnet_unit_environment_storage ) rocketnet_test_environment_t();
    }
#endif // #if ROCKETNET_DEV
}

int rocketnet_unit_test_count()
{
    return (int) ( sizeof( rocketnet_unit_tests ) / sizeof( rocketnet_unit_tests[0] ) );
}

const char * rocketnet_unit_test_name( int index )
{
    return rocketnet_unit_tests[index].name;
}

int rocketnet_unit_run_named( const char * name )
{
    for ( int i = 0; i < rocketnet_unit_test_count(); i++ )
    {
        if ( strcmp( rocketnet_unit_tests[i].name, name ) != 0 )
        {
            continue;
        }

        rocketnet_test_log_ring_clear();
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s", name );
        fflush( stdout );
        rocketnet_unit_tests[i].function();
        return 0;
    }

    fprintf( stderr, "unknown unit test %s\n", name );
    return 2;
}

static struct rocketnet_client_t * rocketnet_test_public_loopback_client()
{
    struct rocketnet_client_config_t config;
    rocketnet_check( rocketnet_client_default_config( &config ) == ROCKETNET_STATUS_OK );

    config.transport = "loopback";
    config.loopback_hub = rocketnet_test_loopback_hub();
    config.step_driven = 1;

    enum rocketnet_status_t status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &config, &status );
    rocketnet_check( client != NULL && status == ROCKETNET_STATUS_OK );

    return client;
}

// rocketnet_client_connect takes the token as a string of exactly
// ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 base64 characters. One
// character too long, one character short, and one non-base64 character are
// each refused with INVALID_CONNECT_TOKEN, uncounted, and leave the client
// DISCONNECTED; a NULL string is a counted misuse refused with
// INVALID_ARGUMENT. The strings are refused before any transport opens: no
// socket, no clock.

void rocketnet_test_public_connect_token_string_refused()
{
    struct rocketnet_client_t * client = rocketnet_test_public_loopback_client();
    rocketnet_check( client != NULL );

    // a well-formed base64 string of the right length: a real development token

    char base[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
#if ROCKETNET_DEV
    rocketnet_check( rocketnet_create_dev_connect_token( "127.0.0.1:40000", NULL, 30, 10, 1, ROCKETNET_DEV_PROTOCOL_ID, 1000, NULL, base ) == ROCKETNET_STATUS_OK );
#endif // #if ROCKETNET_DEV

    rocketnet_check( strlen( base ) == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );

    uint8_t issuer[ROCKETNET_SERVER_KEY_BYTES] = ROCKETNET_DEV_SERVER_KEY;
    rocketnet_verified_connect_token_t verified;
    rocketnet_check( rocketnet_verify_connect_token( base, issuer, &verified ) == ROCKETNET_STATUS_OK );
    rocketnet_check( verified.client_id == 1 && verified.protocol_id == ROCKETNET_DEV_PROTOCOL_ID );
    rocketnet_check( verified.create_timestamp == 1000 && verified.expire_timestamp == 1030 );
    rocketnet_check( verified.has_ipv4 && !verified.has_ipv6 );
    issuer[0] ^= 1;
    rocketnet_check( rocketnet_verify_connect_token( base, issuer, &verified ) == ROCKETNET_STATUS_INVALID_CONNECT_TOKEN );
    rocketnet_check( verified.client_id == 0 && verified.protocol_id == 0 );

    // one character too long

    char too_long[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES + 1];
    memcpy( too_long, base, ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );
    too_long[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1] = 'A';
    too_long[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES] = '\0';

    // truncated by one character

    char truncated[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    memcpy( truncated, base, sizeof( truncated ) );
    truncated[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 2] = '\0';

    // the right length with one character outside the base64 alphabet

    char bad_character[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    memcpy( bad_character, base, sizeof( bad_character ) );
    bad_character[100] = '!';

    const char * refused[] = { too_long, truncated, bad_character };
    for ( int i = 0; i < 3; i++ )
    {
        const uint64_t misuse_before = rocketnet_api_misuse_count();

        rocketnet_check( rocketnet_client_connect( client, refused[i] ) == ROCKETNET_STATUS_INVALID_CONNECT_TOKEN );
        rocketnet_check( rocketnet_api_misuse_count() == misuse_before );
        rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );
    }

    // NULL is counted misuse

    void ( *saved_assert )( const char * condition, const char * function, const char * file, int line ) = rn_assert_function;
    rocketnet_assert_function( rocketnet_test_null_assert_hook );
    const uint64_t misuse_before = rocketnet_api_misuse_count();

    rocketnet_check( rocketnet_client_connect( client, NULL ) == ROCKETNET_STATUS_INVALID_ARGUMENT );
    rocketnet_check( rocketnet_api_misuse_count() == misuse_before + 1 );

    rocketnet_assert_function( saved_assert );
    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );

    rn_test_client_shutdown( client );
}

// A server connection probe of kind ROCKETNET_PROBE_KIND_CONFIRM that raises
// the mapping's packet size must count exactly one outcome in the
// CONNECTION_PROBE_RECEIVED family (CONNECTION_PROBE_CONFIRMED, not both
// CONNECTION_PROBE_CONFIRMED and CONNECTION_PROBE_ANSWERED) so
// rocketnet_counters_conserved holds. A subsequent confirm that does not raise
// packet_bytes and a regular probe each count CONNECTION_PROBE_ANSWERED.

void rocketnet_test_server_probe_confirm_counter_conserved()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    test.server.link_mtus[0] = 1500;
    test.server.link_mtus[1] = 1280;
    test.server.num_link_mtus = 2;

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );

    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );
    client.link_mtus[0] = 1500;
    client.link_mtus[1] = 1280;
    client.num_link_mtus = 2;

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xC04F1ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );

    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_test_established_mapping( &test );
    rocketnet_check( mapping != NULL );

    const int initial_packet_bytes = rocketnet_server_protocol_mapping_packet_bytes( mapping );
    const int raised_packet_bytes = rocketnet_link_mtu_packet_bytes( 1500, test.client_address.type );
    rocketnet_check( raised_packet_bytes > initial_packet_bytes );

    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    char report[256];

    // 1. Confirm that raises mapping->packet_bytes: counts CONNECTION_PROBE_CONFIRMED only.

    rocketnet_time_t time = ROCKETNET_TIME_SECONDS( 106 );
    rocketnet_server_protocol_update( &test.server, time );

    uint8_t plaintext[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    const int plaintext_bytes = ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES - ROCKETNET_PACKET_OVERHEAD_BYTES;
    memset( plaintext, 0, (size_t) plaintext_bytes );
    uint8_t * p = plaintext;
    rocketnet_write_uint8( &p, ROCKETNET_PROBE_KIND_CONFIRM );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, (uint16_t) raised_packet_bytes );
    rocketnet_write_uint32( &p, 0 );

    uint8_t probe_packet[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    uint64_t sequence = rocketnet_session_sequence_take( &client.send_sequence_session );
    int probe_bytes = rocketnet_write_sealed_packet( probe_packet, ROCKETNET_CONNECTION_PROBE_PACKET,
                                                     client.packet_filter, sequence,
                                                     NULL, plaintext, plaintext_bytes,
                                                     client.token_fields.protocol_id, client.connection_salt,
                                                     NULL, client.keys.session_client_to_server );
    rocketnet_check( probe_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );

    int result = rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                           probe_packet, probe_bytes,
                                                           ROCKETNET_TEST_CREATE_TS + 6, time,
                                                           response, &response_bytes,
                                                           payload, &payload_bytes, &payload_client_index );
    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );
    rocketnet_check( rocketnet_server_protocol_mapping_packet_bytes( mapping ) == raised_packet_bytes );
    rocketnet_check( rocketnet_counters_conserved( &test.counters, report, (int) sizeof( report ) ) == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_RECEIVED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_CONFIRMED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_ANSWERED] == 0 );

    // 2. Duplicate confirm (does not raise packet_bytes): counts CONNECTION_PROBE_ANSWERED.

    time = ROCKETNET_TIME_SECONDS( 107 );
    rocketnet_server_protocol_update( &test.server, time );

    sequence = rocketnet_session_sequence_take( &client.send_sequence_session );
    probe_bytes = rocketnet_write_sealed_packet( probe_packet, ROCKETNET_CONNECTION_PROBE_PACKET,
                                                 client.packet_filter, sequence,
                                                 NULL, plaintext, plaintext_bytes,
                                                 client.token_fields.protocol_id, client.connection_salt,
                                                 NULL, client.keys.session_client_to_server );
    rocketnet_check( probe_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );

    result = rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                       probe_packet, probe_bytes,
                                                       ROCKETNET_TEST_CREATE_TS + 7, time,
                                                       response, &response_bytes,
                                                       payload, &payload_bytes, &payload_client_index );
    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
    rocketnet_check( rocketnet_counters_conserved( &test.counters, report, (int) sizeof( report ) ) == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_RECEIVED] == 2 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_CONFIRMED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_ANSWERED] == 1 );

    // 3. Regular probe: counts CONNECTION_PROBE_ANSWERED.

    time = ROCKETNET_TIME_SECONDS( 108 );
    rocketnet_server_protocol_update( &test.server, time );

    memset( plaintext, 0, (size_t) plaintext_bytes );
    p = plaintext;
    rocketnet_write_uint8( &p, ROCKETNET_PROBE_KIND_PROBE );
    rocketnet_write_uint8( &p, 0 );
    rocketnet_write_uint16( &p, (uint16_t) ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );
    rocketnet_write_uint32( &p, 1 );

    sequence = rocketnet_session_sequence_take( &client.send_sequence_session );
    probe_bytes = rocketnet_write_sealed_packet( probe_packet, ROCKETNET_CONNECTION_PROBE_PACKET,
                                                 client.packet_filter, sequence,
                                                 NULL, plaintext, plaintext_bytes,
                                                 client.token_fields.protocol_id, client.connection_salt,
                                                 NULL, client.keys.session_client_to_server );
    rocketnet_check( probe_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );

    result = rocketnet_server_protocol_process_packet( &test.server, &test.client_address,
                                                       probe_packet, probe_bytes,
                                                       ROCKETNET_TEST_CREATE_TS + 8, time,
                                                       response, &response_bytes,
                                                       payload, &payload_bytes, &payload_client_index );
    rocketnet_check( result == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
    rocketnet_check( rocketnet_counters_conserved( &test.counters, report, (int) sizeof( report ) ) == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_RECEIVED] == 3 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_CONFIRMED] == 1 );
    rocketnet_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_PROBE_ANSWERED] == 2 );

    rocketnet_test_server_teardown( &test );
}

// Accepted client probe replies (small probe reply, P0-kept large probe reply,
// packet-size raise reply, and confirm echo reply) each increment
// CLIENT_PROBE_ACCEPTED so the CLIENT_PROBE_RECEIVED counter family balances.

void rocketnet_test_client_probe_counters_conserved()
{
    struct rocketnet_test_server_t test;
    rocketnet_test_server_setup( &test );

    struct rocketnet_counters_t client_counters;
    memset( &client_counters, 0, sizeof( client_counters ) );

    struct rocketnet_client_protocol_t client;
    rocketnet_client_protocol_init( &client, &client_counters );

    test.server.link_mtus[0] = 1500;
    test.server.link_mtus[1] = 1280;
    test.server.num_link_mtus = 2;
    client.link_mtus[0] = 1500;
    client.link_mtus[1] = 1280;
    client.num_link_mtus = 2;

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_test_mint_token( token_data, 0xBEE0ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.probing == 1 && client.num_probe_candidates > 1 );

    uint8_t small_probe[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    int small_bytes = 0;
    uint8_t large_probe[ROCKETNET_CONNECTION_PROBE_MAX_WIRE_BYTES];
    int large_bytes = 0;
    uint8_t response[ROCKETNET_RECEIVE_CEILING];
    int response_bytes = 0;
    uint8_t payload[ROCKETNET_RECEIVE_CEILING];
    int payload_bytes = 0;
    int payload_client_index = -1;
    char report[256];

    rocketnet_time_t now = client.probe_next_time;

    // 1. Small probe replies: deliver only the small probe for ROCKETNET_LINK_MTU_PROBE_STRIKES
    //    pairs so the first candidate above P0 is ruled out and the walk checks P0 itself.

    for ( int strike = 0; strike < ROCKETNET_LINK_MTU_PROBE_STRIKES; strike++ )
    {
        rocketnet_server_protocol_update( &test.server, now );
        rocketnet_client_protocol_probe_update( &client, now, small_probe, &small_bytes, large_probe, &large_bytes );
        rocketnet_check( small_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );
        rocketnet_check( large_bytes > small_bytes );

        response_bytes = 0;
        int action = rocketnet_server_protocol_process_packet( &test.server, &test.client_address, small_probe, small_bytes,
                                                               ROCKETNET_TEST_CREATE_TS, now,
                                                               response, &response_bytes,
                                                               payload, &payload_bytes, &payload_client_index );
        rocketnet_check( action == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
        rocketnet_check( response_bytes == small_bytes );

        rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, now, payload, sizeof( payload ), &payload_bytes ) == 1 );
        rocketnet_check( client.probe_pair_small == 1 );
        rocketnet_check( rocketnet_counters_conserved( &client_counters, report, sizeof( report ) ) == 1 );

        now = client.probe_next_time;
    }

    // 2. P0-kept large probe reply: the walk is now at P0 (num_probe_candidates - 1).

    rocketnet_server_protocol_update( &test.server, now );
    rocketnet_client_protocol_probe_update( &client, now, small_probe, &small_bytes, large_probe, &large_bytes );
    rocketnet_check( client.probe_index == client.num_probe_candidates - 1 );
    rocketnet_check( large_bytes == rocketnet_client_protocol_packet_bytes( &client ) );

    response_bytes = 0;
    int action = rocketnet_server_protocol_process_packet( &test.server, &test.client_address, large_probe, large_bytes,
                                                           ROCKETNET_TEST_CREATE_TS, now,
                                                           response, &response_bytes,
                                                           payload, &payload_bytes, &payload_client_index );
    rocketnet_check( action == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
    rocketnet_check( response_bytes == large_bytes );

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, now, payload, sizeof( payload ), &payload_bytes ) == 1 );
    rocketnet_check( client.probe_waiting == 1 );
    rocketnet_check( rocketnet_counters_conserved( &client_counters, report, sizeof( report ) ) == 1 );

    rocketnet_test_server_teardown( &test );

    // 3. Raise reply + confirm echo reply on a fresh connection.

    rocketnet_test_server_setup( &test );
    memset( &client_counters, 0, sizeof( client_counters ) );
    rocketnet_client_protocol_init( &client, &client_counters );

    test.server.link_mtus[0] = 1500;
    test.server.link_mtus[1] = 1280;
    test.server.num_link_mtus = 2;
    client.link_mtus[0] = 1500;
    client.link_mtus[1] = 1280;
    client.num_link_mtus = 2;

    rocketnet_test_mint_token( token_data, 0xBEE1ULL, ROCKETNET_TEST_CREATE_TS, ROCKETNET_TEST_EXPIRE_TS, 10 );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token_data, ROCKETNET_TIME_SECONDS( 100 ), ROCKETNET_TEST_CREATE_TS ) );
    rocketnet_check( rocketnet_test_pump( &test, &client, -1, ROCKETNET_TIME_SECONDS( 5 ) ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( client.probing == 1 && client.num_probe_candidates > 1 );

    struct rocketnet_encryption_mapping_t * mapping = rocketnet_test_established_mapping( &test );
    rocketnet_check( mapping != NULL );

    now = client.probe_next_time;
    rocketnet_server_protocol_update( &test.server, now );
    rocketnet_client_protocol_probe_update( &client, now, small_probe, &small_bytes, large_probe, &large_bytes );
    rocketnet_check( large_bytes > rocketnet_client_protocol_packet_bytes( &client ) );

    response_bytes = 0;
    action = rocketnet_server_protocol_process_packet( &test.server, &test.client_address, large_probe, large_bytes,
                                                       ROCKETNET_TEST_CREATE_TS, now,
                                                       response, &response_bytes,
                                                       payload, &payload_bytes, &payload_client_index );
    rocketnet_check( action == ROCKETNET_SERVER_PROCESS_SEND_PROBE );
    rocketnet_check( response_bytes == large_bytes );

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, now, payload, sizeof( payload ), &payload_bytes ) == 1 );
    rocketnet_check( client.confirm_bytes == large_bytes );
    rocketnet_check( rocketnet_counters_conserved( &client_counters, report, sizeof( report ) ) == 1 );

    // Seal a confirm echo reply from server to client.

    uint8_t confirm_plain[ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES];
    const int confirm_plain_bytes = ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES - ROCKETNET_PACKET_OVERHEAD_BYTES;
    memset( confirm_plain, 0, (size_t) confirm_plain_bytes );
    uint8_t * cp = confirm_plain;
    rocketnet_write_uint8( &cp, (uint8_t) ROCKETNET_PROBE_KIND_CONFIRM );
    rocketnet_write_uint8( &cp, 0 );
    rocketnet_write_uint16( &cp, (uint16_t) client.confirm_bytes );
    rocketnet_write_uint32( &cp, 0 );

    const uint64_t reply_seq = rocketnet_session_sequence_take( &mapping->send_sequence_session );
    response_bytes = rocketnet_write_sealed_packet( response, ROCKETNET_CONNECTION_PROBE_PACKET,
                                                    test.server.packet_filter, reply_seq,
                                                    NULL, confirm_plain, confirm_plain_bytes,
                                                    test.server.protocol_id, mapping->connection_salt,
                                                    NULL, mapping->keys.session_server_to_client );
    rocketnet_check( response_bytes == ROCKETNET_CONNECTION_PROBE_SMALL_WIRE_BYTES );

    rocketnet_check( rocketnet_client_protocol_process_packet( &client, response, response_bytes, now, payload, sizeof( payload ), &payload_bytes ) == 1 );
    rocketnet_check( client.confirm_bytes == 0 );
    rocketnet_check( rocketnet_counters_conserved( &client_counters, report, sizeof( report ) ) == 1 );

    rocketnet_test_server_teardown( &test );
}
