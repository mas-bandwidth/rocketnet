/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The trace check of the share a line of game threads takes from a counter
// (proofs/tla/README-TraceCheck.md, proofs/tla/RNFillShare.tla,
// proofs/tla/TraceRNFillShare.tla).
//
// The code under test is rocketnet_fill_share_t (sdk/rocketnet_fill_phase.h):
// what take and keep answer, and the word they leave. Three threads of one
// line claim slots of a bank as rocketnet_uring_send_queue_claim does. They
// are the walk's own, stepped one at a time in a random order, so a seed is one
// interleaving of whole calls: a compare-and-swap that fails and reads again
// changes nothing and is no step of the model. Each step is one of:
//
//   take   rocketnet_fill_share_t take: Take(t) when it gives a number,
//          Spent(t) when it gives none
//   look   the read of the shared counter that chooses between a share and
//          one number: Look(t)
//   claim  the add on the shared counter: Claim(t)
//   keep   rocketnet_fill_share_t keep: Keep(t), whose answer says whether
//          the thread uses the first of its claim or leaves it
//
// The shared counter, the look and the add are the walk's, written by hand
// from the caller. next and end are the halves of the code's word. used, twice, fell and last
// are the walk's history of the numbers the code gave out.
//
// The plant (ROCKETNET_FILL_SHARE_PLANT) lets a spent line take a claim from
// before its share, as the model's "noend" rule does. Its effect is an end
// that went back, which the clean code never does.

#if defined( ROCKETNET_TLA_PLANT )
#define ROCKETNET_FILL_SHARE_PLANT 1
#endif // #if defined( ROCKETNET_TLA_PLANT )
#include "../sdk/rocketnet_fill_phase.h"

#include <stdint.h>
#include <stdio.h>
#include <algorithm>
#include <string>
#include <vector>

#include "tla_trace_record.h"

#define FS_THREADS 3
// a bank of four shares, with one number at a time from its middle on
#define FS_SLOTS ( 4 * ROCKETNET_FILL_SHARE )
#define FS_SPARE ( 2 * ROCKETNET_FILL_SHARE )

struct fs_thread_t
{
    const char * pc;
    bool big;
    int first;
    int last;
    int uses;
};

struct fs_walk_t
{
    struct rocketnet_fill_share_t share;
    int count;
    fs_thread_t threads[FS_THREADS];
    std::vector<int> used;
    bool twice;
    bool fell;
};

static int fs_next( const fs_walk_t & w )
{
    return (int) (uint32_t) w.share.word.load();
}

static int fs_end( const fs_walk_t & w )
{
    return (int) ( w.share.word.load() >> 32 );
}

static void fs_use( fs_walk_t & w, fs_thread_t & thread, int number )
{
    w.twice = w.twice || std::find( w.used.begin(), w.used.end(), number ) != w.used.end();
    w.fell = w.fell || number <= thread.last;
    w.used.push_back( number );
    thread.last = number;
    thread.uses++;
    thread.pc = "idle";
}

static tla_record_t fs_state( const fs_walk_t & w )
{
    std::vector<std::string> keys, pc, big, first, last, uses, used;
    for ( int t = 0; t < FS_THREADS; t++ )
    {
        keys.push_back( tla_int( t ) );
        pc.push_back( tla_string( w.threads[t].pc ) );
        big.push_back( tla_bool( w.threads[t].big ) );
        first.push_back( tla_int( w.threads[t].first ) );
        last.push_back( tla_int( w.threads[t].last ) );
        uses.push_back( tla_int( w.threads[t].uses ) );
    }
    std::string used_set = "{";
    for ( size_t i = 0; i < w.used.size(); i++ )
    {
        used_set += ( i > 0 ? ", " : "" ) + tla_int( w.used[i] );
    }
    tla_record_t state;
    state.add( "count", tla_int( w.count ) );
    state.add( "next", tla_int( fs_next( w ) ) );
    state.add( "end", tla_int( fs_end( w ) ) );
    state.add( "pc", tla_function( keys, pc ) );
    state.add( "big", tla_function( keys, big ) );
    state.add( "first", tla_function( keys, first ) );
    state.add( "last", tla_function( keys, last ) );
    state.add( "uses", tla_function( keys, uses ) );
    state.add( "used", used_set + "}" );
    state.add( "twice", tla_bool( w.twice ) );
    state.add( "fell", tla_bool( w.fell ) );
    return state;
}

static int trace_fill_share( uint64_t seed, int steps, const char * out )
{
    tla_random_t random = { seed };
    tla_report_t report;
    std::vector<tla_record_t> records;
    fs_walk_t w;
    w.count = 0;
    w.twice = false;
    w.fell = false;
    for ( int t = 0; t < FS_THREADS; t++ )
    {
        w.threads[t] = fs_thread_t{ "idle", false, 0, -1, 0 };
    }
    records.push_back( tla_step( "init", "init", "<<>>", fs_state( w ) ) );

    for ( int step = 0; step < steps; step++ )
    {
        const int t = random.below( FS_THREADS );
        fs_thread_t & thread = w.threads[t];
        const std::string pc = thread.pc;
        const int end_before = fs_end( w );
        const char * op = "take";
        const char * act = "Take";
        if ( pc == "idle" )
        {
            const int64_t number = w.share.take();
            if ( number >= 0 )
            {
                fs_use( w, thread, (int) number );
            }
            else
            {
                act = "Spent";
                thread.pc = "look";
            }
        }
        else if ( pc == "look" )
        {
            op = "look";
            act = "Look";
            thread.big = w.count < FS_SPARE;
            thread.pc = "claim";
        }
        else if ( pc == "claim" )
        {
            op = "claim";
            act = "Claim";
            thread.first = w.count;
            w.count += thread.big ? ROCKETNET_FILL_SHARE : 1;
            thread.pc = thread.first >= FS_SLOTS ? "idle" : "keep";
            thread.uses += thread.first >= FS_SLOTS ? 1 : 0;
        }
        else
        {
            op = "keep";
            act = "Keep";
            const int end = std::min( thread.first + ( thread.big ? ROCKETNET_FILL_SHARE : 1 ), FS_SLOTS );
            thread.pc = "idle";
            if ( w.share.keep( (uint32_t) thread.first, (uint32_t) ( end - thread.first ) ) )
            {
                fs_use( w, thread, thread.first );
            }
        }
        report.act( act );
        records.push_back( tla_step( op, act, tla_sequence( std::vector<std::string>( 1, tla_int( t ) ) ), fs_state( w ) ) );
        if ( fs_end( w ) < end_before )
        {
            report.planted( (int) records.size() );
        }
    }

    char constants[256];
    snprintf( constants, sizeof( constants ), "    Threads = {0, 1, 2}\n    Slots = %d\n    Share = %d\n    Spare = %d\n    MaxUses = %d\n    KeepRule = \"code\"\n",
              FS_SLOTS, ROCKETNET_FILL_SHARE, FS_SPARE, steps );
    report.print();
    return tla_write_trace( out, "MCTraceFillShare", seed, "TraceRNFillShare", "", constants, records ) ? 0 : 1;
}

TLA_TRACE_LAYER( "fill-share", trace_fill_share );
