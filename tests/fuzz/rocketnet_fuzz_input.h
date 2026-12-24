/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// What rocketnet_fuzz_hostile_client.cpp and rocketnet_fuzz_payloads.cpp share:
// the input read from its front, numbers a hostile client would try, and the
// oracle's failure.

#pragma once

#ifndef ROCKETNET_TESTS_FUZZ_ROCKETNET_FUZZ_INPUT_H
#define ROCKETNET_TESTS_FUZZ_ROCKETNET_FUZZ_INPUT_H

#include "rocketnet.h"
#include "rocketnet_time.h"

#include "../portable_crt.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// An oracle that fires in every build, NDEBUG included.

static inline void rocketnet_fuzz_require( bool condition, const char * property )
{
    if ( condition )
    {
        return;
    }
    fprintf( stderr, "fuzz oracle failed: %s\n", property );
    fflush( stderr );
    abort();
}

// units / units_per_second seconds, with either clock.

static inline rocketnet_time_t rocketnet_fuzz_time( int64_t units, int64_t units_per_second )
{
#if ROCKETNET_FIXED_POINT
    return rocketnet_time_from_units( units, units_per_second );
#else
    return (double) units / (double) units_per_second;
#endif // #if ROCKETNET_FIXED_POINT
}

// Past its end the input is zeros.

struct rocketnet_fuzz_input_t
{
    const uint8_t * at;
    size_t left;

    bool empty() const
    {
        return left == 0;
    }

    uint8_t byte()
    {
        if ( left == 0 )
        {
            return 0;
        }
        left--;
        return *at++;
    }

    uint64_t number( int bytes )
    {
        uint64_t value = 0;
        for ( int i = 0; i < bytes; i++ )
        {
            value |= (uint64_t) byte() << ( 8 * i );
        }
        return value;
    }

    // A number near one that matters, or at an end of its range.

    uint64_t extreme( uint64_t about )
    {
        const uint8_t kind = byte();
        const uint64_t some = (uint64_t) ( kind >> 3 );
        switch ( kind & 7 )
        {
            case 0:
                return about;
            case 1:
                return about + some;
            case 2:
                return about - some;
            case 3:
                return about + number( 2 );
            case 4:
                return about - number( 2 );
            case 5:
                return some;
            case 6:
                return UINT64_MAX - some;
            default:
                return number( 8 );
        }
    }

    // The next bytes, at most as many as asked for. Returns how many there were.

    int take( uint8_t * out, int most )
    {
        const size_t taken = left < (size_t) most ? left : (size_t) most;
        if ( taken > 0 )
        {
            memcpy( out, at, taken );
        }
        at += taken;
        left -= taken;
        return (int) taken;
    }
};

// Writes one seed. ROCKETNET_FUZZ_WITHHOLD=<seed name> skips that seed and
// reports it unwritten, so the generator ends INCOMPLETE:
// tools/check_fuzz_seeds.sh runs this control to prove the completeness check
// is live.

static inline bool rocketnet_fuzz_write_seed( const char * dir, const char * name, const uint8_t * data, size_t bytes )
{
    char withheld[256];
    if ( rocketnet_test_getenv( "ROCKETNET_FUZZ_WITHHOLD", withheld, sizeof( withheld ) ) && strcmp( withheld, name ) == 0 )
    {
        fprintf( stderr, "seed generator: withholding %s\n", name );
        return false;
    }

    char path[1024];
    if ( snprintf( path, sizeof( path ), "%s/%s", dir, name ) >= (int) sizeof( path ) )
    {
        fprintf( stderr, "seed generator: the seed path for %s does not fit\n", name );
        return false;
    }

    FILE * file = rocketnet_test_fopen( path, "wb" );
    if ( !file )
    {
        fprintf( stderr, "seed generator: cannot write %s\n", path );
        return false;
    }
    const bool ok = fwrite( data, 1, bytes, file ) == bytes;
    const bool closed = fclose( file ) == 0;
    if ( !ok || !closed )
    {
        fprintf( stderr, "seed generator: cannot write %s\n", path );
    }
    return ok && closed;
}

#endif // ROCKETNET_TESTS_FUZZ_ROCKETNET_FUZZ_INPUT_H
