/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_TIME_H
#define ROCKETNET_SDK_ROCKETNET_TIME_H

#include "rocketnet.h"

#if ROCKETNET_FIXED_POINT

#define ROCKETNET_TIME_FRACTION_BITS 32
#define ROCKETNET_FIXED_FRACTION_BITS 16

// The embedded XDP program (sdk/xdp/server_xdp.c, a freestanding BPF compile)
// reads rocketnet.h for its limits and uses no time: it sees the types only.
#if !defined( __BPF__ )

#include <inttypes.h>

/// A time's int64 bits, and a time from them. Plain casts; the audit build
/// (a syntax-only build with a wrapper header forced in) defines them over a wrapper type
/// that refuses mixing a time with a plain integer, so a unit slip such as
/// time + 5 does not compile there.

#ifndef ROCKETNET_TIME_RAW
#define ROCKETNET_TIME_RAW( t ) ( (int64_t) ( t ) )
#define ROCKETNET_TIME_FROM_RAW( i ) ( (rocketnet_time_t) ( i ) )
#endif // #ifndef ROCKETNET_TIME_RAW

/// One second and half a second as raw int64 bits (FIX_TIME_ONE and
/// FIX_TIME_HALF, written without a cast to rocketnet_time_t).

#define ROCKETNET_TIME_ONE_RAW ( (int64_t) 1 << ROCKETNET_TIME_FRACTION_BITS )
#define ROCKETNET_TIME_HALF_RAW ( (int64_t) 1 << ( ROCKETNET_TIME_FRACTION_BITS - 1 ) )

/// The latest time: "never" for a deadline, the largest value for a minimum.

#define ROCKETNET_TIME_MAX ROCKETNET_TIME_FROM_RAW( INT64_MAX )

/// Constants, exact or rounded to nearest at compile time. s, ms and us must be
/// in [0, 2^31).

#define ROCKETNET_TIME_SECONDS( s ) ROCKETNET_TIME_FROM_RAW( (int64_t) ( s ) * ROCKETNET_TIME_ONE_RAW )
#define ROCKETNET_TIME_MS( ms ) ROCKETNET_TIME_FROM_RAW( ( (int64_t) ( ms ) * ROCKETNET_TIME_ONE_RAW + 500 ) / 1000 )
#define ROCKETNET_TIME_US( us ) ROCKETNET_TIME_FROM_RAW( ( (int64_t) ( us ) * ROCKETNET_TIME_ONE_RAW + 500000 ) / 1000000 )

/// value / units_per_second seconds, rounded to nearest. units_per_second is in
/// [1, 2^31]; value is any int64 whose result fits. A result at or past 2^31
/// seconds does not fit a rocketnet_time_t and wraps, as rocketnet_time_from_seconds
/// does past 2^31 - 1 seconds: no check is made, and every caller is bounded
/// (the update clock below 2^30 seconds, a token lifetime by
/// rocketnet_client_lifetime, configured timeouts by their ranges).

static inline rocketnet_time_t rocketnet_time_from_units( int64_t value, int64_t units_per_second )
{
    int64_t whole = value / units_per_second;
    int64_t rest = value % units_per_second;
    if ( rest < 0 )
    {
        rest += units_per_second;
        whole -= 1;
    }
    // rest < 2^31, so rest << 32 fits
    const uint64_t fraction = ( ( (uint64_t) rest << ROCKETNET_TIME_FRACTION_BITS ) + (uint64_t) ( units_per_second / 2 ) ) / (uint64_t) units_per_second;
    return ROCKETNET_TIME_FROM_RAW( (int64_t) ( ( (uint64_t) whole << ROCKETNET_TIME_FRACTION_BITS ) + fraction ) );
}

static inline rocketnet_time_t rocketnet_time_from_seconds( int64_t seconds ) { return ROCKETNET_TIME_FROM_RAW( (int64_t) ( (uint64_t) seconds << ROCKETNET_TIME_FRACTION_BITS ) ); }
static inline rocketnet_time_t rocketnet_time_from_ms( int64_t ms ) { return rocketnet_time_from_units( ms, 1000 ); }
static inline rocketnet_time_t rocketnet_time_from_us( int64_t us ) { return rocketnet_time_from_units( us, 1000000 ); }
static inline rocketnet_time_t rocketnet_time_from_ns( int64_t ns ) { return rocketnet_time_from_units( ns, 1000000000 ); }

/// t in units of 1 / units_per_second, rounded down, to nearest or up.
/// units_per_second is in [1, 2^31].

static inline int64_t rocketnet_time_to_units_rounded( rocketnet_time_t time, int64_t units_per_second, uint64_t add )
{
    const int64_t t = ROCKETNET_TIME_RAW( time );
    const int64_t whole = t >> ROCKETNET_TIME_FRACTION_BITS;   // floor, arithmetic shift
    const uint64_t fraction = (uint64_t) t & ( (uint64_t) ROCKETNET_TIME_ONE_RAW - 1 );
    // fraction < 2^32 and units_per_second <= 2^31: the product fits
    return whole * units_per_second + (int64_t) ( ( fraction * (uint64_t) units_per_second + add ) >> ROCKETNET_TIME_FRACTION_BITS );
}

static inline int64_t rocketnet_time_to_units_floor( rocketnet_time_t t, int64_t units_per_second ) { return rocketnet_time_to_units_rounded( t, units_per_second, 0 ); }
static inline int64_t rocketnet_time_to_units( rocketnet_time_t t, int64_t units_per_second ) { return rocketnet_time_to_units_rounded( t, units_per_second, (uint64_t) ROCKETNET_TIME_HALF_RAW ); }
static inline int64_t rocketnet_time_to_units_ceil( rocketnet_time_t t, int64_t units_per_second ) { return rocketnet_time_to_units_rounded( t, units_per_second, (uint64_t) ROCKETNET_TIME_ONE_RAW - 1 ); }

/// A wait handed to the operating system: t in units of 1 / units_per_second,
/// rounded up so the wait never ends early, forgiving the Q32.32 rounding of t
/// itself (at most half a 2^-32 s step, 2^-33 s, about 0.12 ns):
/// ceil( t * units - units / 2^33 ). So ROCKETNET_TIME_MS( 2 ), a hair above
/// 2 ms, is 2 ms and not 3. With units_per_second of 2 or more any positive t is
/// at least 1; at 1 unit a second, t of a single 2^-32 s step is within the
/// forgiveness and gives 0.

static inline int64_t rocketnet_time_to_units_wait( rocketnet_time_t t, int64_t units_per_second ) { return rocketnet_time_to_units_rounded( t, units_per_second, (uint64_t) ROCKETNET_TIME_ONE_RAW - 1 - (uint64_t) ( ( units_per_second + 1 ) / 2 ) ); }

static inline int64_t rocketnet_time_whole_seconds( rocketnet_time_t t ) { return ROCKETNET_TIME_RAW( t ) >> ROCKETNET_TIME_FRACTION_BITS; }
static inline int64_t rocketnet_time_to_ms( rocketnet_time_t t ) { return rocketnet_time_to_units( t, 1000 ); }
static inline int64_t rocketnet_time_to_us( rocketnet_time_t t ) { return rocketnet_time_to_units( t, 1000000 ); }
static inline int64_t rocketnet_time_to_ns( rocketnet_time_t t ) { return rocketnet_time_to_units( t, 1000000000 ); }

/// a * b / d, rounded to nearest (half up), for d > 0. The product is formed in
/// 128 bits; a quotient above INT64_MAX saturates there, so every caller can
/// cast it to a signed 64-bit time or rocketnet_fixed_t.

#if defined( _MSC_VER ) && defined( _M_X64 )
#include <intrin.h>
#endif // #if defined( _MSC_VER ) && defined( _M_X64 )

static inline uint64_t rocketnet_muldiv_add( uint64_t a, uint64_t b, uint64_t add, uint64_t d )
{
#if defined( _MSC_VER ) && defined( _M_X64 )
    uint64_t high, remainder;
    const uint64_t low = _umul128( a, b, &high ) + add;
    high += low < add ? 1u : 0u;
    if ( high >= d )
    {
        return (uint64_t) INT64_MAX;
    }
#if defined( __clang__ )
    // clang-cl has _umul128 but no _udiv128: the same 128 by 64 divide, as the one x64 instruction.
    // high < d, so the quotient fits in 64 bits and divq cannot fault.
    uint64_t quotient;
    __asm__( "divq %[divisor]" : "=a"( quotient ), "=d"( remainder ) : [divisor] "rm"( d ), "a"( low ), "d"( high ) );
#else // #if defined( __clang__ )
    const uint64_t quotient = _udiv128( high, low, d, &remainder );
#endif // #if defined( __clang__ )
#else // #if defined( _MSC_VER ) && defined( _M_X64 )
    const __uint128_t quotient = ( (__uint128_t) a * b + add ) / d;
#endif // #if defined( _MSC_VER ) && defined( _M_X64 )
    return quotient > (uint64_t) INT64_MAX ? (uint64_t) INT64_MAX : (uint64_t) quotient;
}

static inline uint64_t rocketnet_muldiv_u64( uint64_t a, uint64_t b, uint64_t d )
{
    return rocketnet_muldiv_add( a, b, d / 2, d );
}

/// t * num / den, rounded to nearest (half away from zero), for num >= 0, den > 0.
/// Saturates at +-INT64_MAX.

static inline rocketnet_time_t rocketnet_time_scale( rocketnet_time_t time, uint64_t num, uint64_t den )
{
    const int64_t t = ROCKETNET_TIME_RAW( time );
    const uint64_t magnitude = t < 0 ? (uint64_t) 0 - (uint64_t) t : (uint64_t) t;
    const uint64_t scaled = rocketnet_muldiv_u64( magnitude, num, den );
    const int64_t result = scaled > (uint64_t) INT64_MAX ? INT64_MAX : (int64_t) scaled;
    return ROCKETNET_TIME_FROM_RAW( t < 0 ? -result : result );
}

/// num / den as fixed's rocketnet_fixed_t (Q48.16), rounded to nearest; 0 when den is 0.
/// For the stats' rates and percentages.

static inline rocketnet_fixed_t rocketnet_fixed_ratio( uint64_t num, uint64_t den )
{
    if ( den == 0 )
    {
        return 0;
    }
    return (rocketnet_fixed_t) rocketnet_muldiv_u64( num, (uint64_t) ROCKETNET_FIXED_ONE, den );
}

/// bytes over span as kilobits per second, Q48.16; 0 when span <= 0.

static inline rocketnet_fixed_t rocketnet_kbps_fixed( uint64_t bytes, rocketnet_time_t span_time )
{
    const int64_t span = ROCKETNET_TIME_RAW( span_time );
    if ( span <= 0 )
    {
        return 0;
    }
    // bytes * 8 / 1000 / ( span / 2^32 ) * 2^16 = bytes * 2^48 / ( 125 * span ),
    // formed as ( bytes * 2^32 / span ) * 2^16 / 125 to keep every step in range
    const uint64_t per_second = rocketnet_muldiv_u64( bytes, (uint64_t) ROCKETNET_TIME_ONE_RAW, (uint64_t) span );
    return (rocketnet_fixed_t) rocketnet_muldiv_u64( per_second, (uint64_t) ROCKETNET_FIXED_ONE, 125 );
}

/// Printing a time in seconds with six decimals, integer only (truncated to
/// the microsecond): printf( "at " ROCKETNET_TIME_FORMAT " s", ROCKETNET_TIME_PRINT( t ) ).

static inline uint64_t rocketnet_time_print_magnitude( rocketnet_time_t t )
{
    const int64_t raw = ROCKETNET_TIME_RAW( t );
    return raw < 0 ? (uint64_t) 0 - (uint64_t) raw : (uint64_t) raw;
}

#define ROCKETNET_TIME_FORMAT "%s%" PRIu64 ".%06" PRIu64
#define ROCKETNET_TIME_PRINT( t ) ( ROCKETNET_TIME_RAW( t ) < 0 ? "-" : "" ), \
    ( rocketnet_time_print_magnitude( t ) >> ROCKETNET_TIME_FRACTION_BITS ), \
    ( ( ( rocketnet_time_print_magnitude( t ) & ( (uint64_t) ROCKETNET_TIME_ONE_RAW - 1 ) ) * 1000000 ) >> ROCKETNET_TIME_FRACTION_BITS )

/// Printing a rocketnet_fixed_t (Q48.16) with three decimals, integer only (truncated):
/// printf( ROCKETNET_FIXED_FORMAT "%%", ROCKETNET_FIXED_PRINT( loss ) ).

static inline uint64_t rocketnet_fixed_print_magnitude( rocketnet_fixed_t x )
{
    return x < 0 ? (uint64_t) 0 - (uint64_t) x : (uint64_t) x;
}

#define ROCKETNET_FIXED_FORMAT "%s%" PRIu64 ".%03" PRIu64
#define ROCKETNET_FIXED_PRINT( x ) ( ( x ) < 0 ? "-" : "" ), \
    ( rocketnet_fixed_print_magnitude( x ) >> ROCKETNET_FIXED_FRACTION_BITS ), \
    ( ( ( rocketnet_fixed_print_magnitude( x ) & ( (uint64_t) ROCKETNET_FIXED_ONE - 1 ) ) * 1000 ) >> ROCKETNET_FIXED_FRACTION_BITS )

#endif // #if !defined( __BPF__ )

#else // #if ROCKETNET_FIXED_POINT

#define ROCKETNET_TIME_SECONDS( s ) ( (double) ( s ) )
#define ROCKETNET_TIME_MS( ms ) ( (double) ( ms ) / 1000.0 )
#define ROCKETNET_TIME_US( us ) ( (double) ( us ) / 1000000.0 )

#endif // #if ROCKETNET_FIXED_POINT

#endif // ROCKETNET_SDK_ROCKETNET_TIME_H
