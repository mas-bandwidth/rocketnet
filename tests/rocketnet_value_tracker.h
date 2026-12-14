/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.  
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_TESTS_ROCKETNET_VALUE_TRACKER_H
#define ROCKETNET_TESTS_ROCKETNET_VALUE_TRACKER_H

#include "rocketnet_internal.h"
#include <memory.h>
#if ROCKETNET_FIXED_POINT
using rn_sample_t = rocketnet_fixed_t;
#else // #if ROCKETNET_FIXED_POINT
#include <float.h>
using rn_sample_t = float;
#endif // #if ROCKETNET_FIXED_POINT

struct rocketnet_value_tracker_t
{
    int index;
    int num_samples;
    rn_sample_t minimum;
    rn_sample_t maximum;

    rn_sample_t values[ROCKETNET_VALUE_TRACKER_HISTORY];
};

inline void rocketnet_value_tracker_reset( rocketnet_value_tracker_t * tracker )
{
    rocketnet_assert( tracker );

    memset( tracker, 0, sizeof( rocketnet_value_tracker_t ) );

#if ROCKETNET_FIXED_POINT
    tracker->maximum = INT64_MIN;
    tracker->minimum = INT64_MAX;
#else // #if ROCKETNET_FIXED_POINT
    tracker->maximum = -FLT_MAX;
    tracker->minimum = +FLT_MAX;
#endif // #if ROCKETNET_FIXED_POINT
}

inline void rocketnet_value_tracker_add_sample( rocketnet_value_tracker_t * tracker, rn_sample_t value )
{
    if ( value > tracker->maximum )
    {
        tracker->maximum = value;
    }

    if ( value < tracker->minimum )
    {
        tracker->minimum = value;
    }

    tracker->values[tracker->index] = value;
    tracker->index = ( tracker->index + 1 ) % ROCKETNET_VALUE_TRACKER_HISTORY;
    tracker->num_samples++;
}

inline void rocketnet_value_tracker_calculate( rocketnet_value_tracker_t * tracker, rn_sample_t * min_value, rn_sample_t * max_value, rn_sample_t * avg_value )
{
    rocketnet_assert( min_value );
    rocketnet_assert( max_value );
    rocketnet_assert( avg_value );

    if ( tracker->num_samples == 0 )
    {
        *min_value = 0;
        *max_value = 0;
        *avg_value = 0;
        return;
    }

    if ( tracker->num_samples > ROCKETNET_VALUE_TRACKER_HISTORY )
    {
        tracker->num_samples = ROCKETNET_VALUE_TRACKER_HISTORY;
    }

    *min_value = tracker->minimum;
    *max_value = tracker->maximum;

    rocketnet_assert( tracker->num_samples > 0 );

#if ROCKETNET_FIXED_POINT
    int64_t sum = 0;
    for ( int i = 0; i < tracker->num_samples; i++ )
    {
        sum += tracker->values[i];
    }
    *avg_value = sum / tracker->num_samples;
#else // #if ROCKETNET_FIXED_POINT
    double sum = 0.0;

    for ( int i = 0; i < tracker->num_samples; i++ )
    {
        sum += (double) tracker->values[i];
    }

    *avg_value = float( sum / double( tracker->num_samples ) );
#endif // #if ROCKETNET_FIXED_POINT

    rocketnet_value_tracker_reset( tracker );
}

#endif // ROCKETNET_TESTS_ROCKETNET_VALUE_TRACKER_H
