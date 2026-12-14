/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_network_simulator.h"

#if ROCKETNET_DEV
#include "rocketnet_protocol.h"
#include "rocketnet_internal.h"
#include "rocketnet_platform.h"
#include "rocketnet_memory.h"

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#if !ROCKETNET_FIXED_POINT
#include <float.h>
#endif // #if !ROCKETNET_FIXED_POINT
#include <limits.h>

// THE SELECTION RULE
//
// receive( to, now ) delivers the packet in the lowest occupied slot index
// that is due ( delivery_time <= now ) and addressed to `to`; send() places a
// packet in the lowest free slot index. That is the wire's whole observable
// order: it is neither delivery-time order nor FIFO, and every soak and
// functional trace is a function of it, so a selection that changes it is a
// different instrument.
//
// THE INDEX
//
// Each destination shard owns a flat bitmap of occupied physical slots and a
// summary bitmap over its nonempty occupancy words. The shard is a hash of the
// destination address, so every slot addressed to one destination lives in one
// shard. Walking summary words, occupancy words and bits from low to high
// visits the candidates in ascending physical-slot order, the order of the
// full array scan (rocketnet_simulator_select_reference), so both choose the
// same slot. The address predicate still runs because a shard may hold more
// than one destination.
//
// Two exact aids, neither constant cost:
//
//   - free_hint: every slot below it is occupied, so insert starts its scan
//     there and still finds the lowest free slot. Its scan is O(the gap).
//
//   - shard_min_delivery_time: a lower bound on the earliest delivery time in
//     the shard. When it is in the future nothing in the shard is due and
//     receive() returns 0 without a walk, the common case of a drain loop that
//     calls receive() until it comes back empty. Insert lowers it, a walk
//     that finds nothing due sets it to the exact minimum, and a removal
//     leaves it low, which costs a walk and never hides a due packet.
//
// THE AUDIT
//
// A broken index does not crash: it withholds packets, and a soak reads that
// as a hostile wire nobody configured. With the audit on
// (rocketnet_network_simulator_audit) every receive() also runs the full
// array scan, compares the two chosen slots, and checks the whole index
// against the packet arrays; a divergence prints its detail and aborts. It
// does not use rocketnet_assert, which compiles out under NDEBUG, the build
// the soaks run. rocketnet_network_simulator_inject_index_fault is its
// negative control, and scripts/soak-sim-selftest runs both legs.

// proofs/tla/Link.tla: Send, Deliver, Drop, Duplicate, Reorder, ReverseWindow, Delay, Age;
// the drop-every-Nth schedule is Link!Send with Pattern "everynth", the window
// reversal is Link!ReverseWindow (rocketnet_network_simulator_flush_window)
#define ROCKETNET_SIMULATOR_NO_SLOT (-1)
#define ROCKETNET_SIMULATOR_SETTING_PENDING UINT64_C(1)
#define ROCKETNET_SIMULATOR_SETTING_ACTIVE UINT64_C(2)
#define ROCKETNET_SIMULATOR_MAX_REVERSE_WINDOW 64
#define ROCKETNET_SIMULATOR_SHARDS 64

struct rocketnet_simulator_window_entry_t
{
    struct rocketnet_address_t from;
    struct rocketnet_address_t to;
    rocketnet_time_t delivery_time;
    int packet_bytes;
    uint8_t packet_data[ROCKETNET_RECEIVE_CEILING];
};

// The setting of one link, as the config record the caller hands over and
#if ROCKETNET_FIXED_POINT
// the owner takes: latency and jitter as rocketnet_time_t, loss and duplicate as
// percentages in rocketnet_fixed_t (Q48.16).
#else // #if ROCKETNET_FIXED_POINT
// the owner takes: latency and jitter in seconds, loss and duplicate as
// percentages.
#endif // #if ROCKETNET_FIXED_POINT
struct rocketnet_simulator_config_t
{
    rocketnet_time_t latency;
    rocketnet_time_t jitter;
#if ROCKETNET_FIXED_POINT
    rocketnet_fixed_t packet_loss_percent_q16;
    rocketnet_fixed_t duplicate_percent_q16;
#else // #if ROCKETNET_FIXED_POINT
    float packet_loss_percent;
    float duplicate_percent;
#endif // #if ROCKETNET_FIXED_POINT
};

struct rocketnet_network_simulator_t
{
    void * context;
    int capacity;
    rocketnet_time_t latency;
    rocketnet_time_t jitter;
#if ROCKETNET_FIXED_POINT
    rocketnet_fixed_t packet_loss_percent_q16;
    rocketnet_fixed_t duplicate_percent_q16;
#else // #if ROCKETNET_FIXED_POINT
    float packet_loss_percent;
    float duplicate_percent;
#endif // #if ROCKETNET_FIXED_POINT
    // The setting handed over by the caller and the flag that says one is
    // waiting: the caller writes the record under the transport's tiny mutex,
    // the thread that owns the simulator takes it and applies it outside the
    // lock.  The setting in force above is written by that thread alone.
    struct rocketnet_simulator_config_t pending;
    int config_pending;
    // The lock-free view of the setting, so an inactive simulator costs a send
    // no lock: bit 0 says a handed-over setting is waiting, bit 1 says the
    // setting in force changes the packets.  It is written under the mutex by
    // the hand-over and the take (and once, at configure, before any other
    // thread sees the simulator), and read without it before every send.
    volatile uint64_t setting_word;
    // The packets held in the slots, counted by the thread that holds the
    // simulator's lock and read without it, so a drain of an empty simulator
    // takes no lock.
    volatile uint64_t held_count;
    // The packets the slot store refused (no free slot, or a free slot whose
    // generation is exhausted), counted by the thread that holds the lock and
    // read without it. A store refusal is not simulated loss: a run reads this
    // to tell the two apart.
    volatile uint64_t store_refused;
    // Whether any config call has set a nonzero setting.  It latches on the
    // first active config and is never cleared, not even by a later all-zero
    // config.  Production configures once, at create, so there it records the
    // create-time setting; a live change goes through the hand-over
    // (rocketnet_network_simulator_reconfigure and the take), which never
    // touches it.  The transports use it to pick the path a connection runs
    // on, and a connection's path never moves.
    int created_active;
    uint64_t rng_state;
    int audit;
    int drop_every_nth;
    int reverse_window;
    uint64_t send_count;
    int window_count;
    struct rocketnet_simulator_window_entry_t * window;

    // parallel fixed arrays, allocated once at create
    int * used;
    rocketnet_time_t * delivery_time;
    struct rocketnet_address_t * from;
    struct rocketnet_address_t * to;
    int * packet_bytes;
    uint8_t * packet_data;                  // capacity * ROCKETNET_RECEIVE_CEILING

    // The index over occupied slots. Every slot generation changes on reuse;
    // index removal validates it before touching membership. A fixed 64-way
    // shard table keeps bitmap memory linear in capacity instead of making a
    // capacity-by-capacity bit matrix. Each shard row is still an exact flat
    // physical-slot bitmap, summarized one level above its occupancy words.
    uint64_t * generation;                  // per-slot reuse tag, zero before first use
    int * slot_index_shard;                 // membership owner, or NO_SLOT
    int shard_count;                        // ROCKETNET_SIMULATOR_SHARDS, power of two
    int shard_mask;
    int occupancy_words;                    // ceil(capacity / 64)
    int summary_words;                      // ceil(occupancy_words / 64)
    uint64_t * shard_occupancy;             // shard_count * occupancy_words
    uint64_t * shard_summary;               // shard_count * summary_words
    rocketnet_time_t * shard_min_delivery_time;      // lower bound on the shard's earliest delivery
    rocketnet_time_t min_delivery_time;              // lower bound on the earliest delivery in any slot
    int receive_any_hint;                   // first slot not known not-due at receive_any_hint_time
    rocketnet_time_t receive_any_hint_time;
    int free_hint;                          // every slot below this one is occupied
    struct rocketnet_network_simulator_index_stats_t index_stats;
};

static uint64_t rocketnet_simulator_random( struct rocketnet_network_simulator_t * simulator )
{
    // xorshift64: deterministic, seedable, and nowhere near the crypto -- this
    // randomness decides packet fates, never key material

    uint64_t x = simulator->rng_state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;

    simulator->rng_state = x;

    return x;
}

#if ROCKETNET_FIXED_POINT
// a uniform draw in [0, 1) as a 53-bit fraction: the draw is r / 2^53, one
// random step per draw, the same bits the floating point draw used

#define ROCKETNET_SIMULATOR_DRAW_BITS 53

static uint64_t rocketnet_simulator_random_draw( struct rocketnet_network_simulator_t * simulator )
{
    return rocketnet_simulator_random( simulator ) >> ( 64 - ROCKETNET_SIMULATOR_DRAW_BITS );
}

// a draw below percent / 100, exactly: r / 2^53 * 100 < p / 2^16 is
// r * 100 < p * 2^37, both sides below 2^60 for p in 0 .. 100 percent

static bool rocketnet_simulator_draw_below_percent( struct rocketnet_network_simulator_t * simulator, rocketnet_fixed_t percent_q16 )
{
    const uint64_t draw = rocketnet_simulator_random_draw( simulator );
    if ( percent_q16 <= 0 )
    {
        return false;
    }
    if ( percent_q16 >= (rocketnet_fixed_t) 100 << ROCKETNET_FIXED_FRACTION_BITS )
    {
        return true;
    }
    return draw * 100 < (uint64_t) percent_q16 << ( ROCKETNET_SIMULATOR_DRAW_BITS - ROCKETNET_FIXED_FRACTION_BITS );
}

// jitter times a draw in [0, 1), rounded to nearest

static rocketnet_time_t rocketnet_simulator_jitter_draw( struct rocketnet_network_simulator_t * simulator )
{
    return rocketnet_time_scale( simulator->jitter, rocketnet_simulator_random_draw( simulator ), (uint64_t) 1 << ROCKETNET_SIMULATOR_DRAW_BITS );
}
#else // #if ROCKETNET_FIXED_POINT
static double rocketnet_simulator_random_float( struct rocketnet_network_simulator_t * simulator )
{
    return (double) ( rocketnet_simulator_random( simulator ) >> 11 ) / (double) ( 1ULL << 53 );
}
#endif // #if ROCKETNET_FIXED_POINT

static uint32_t rocketnet_simulator_address_hash( const struct rocketnet_address_t * address )
{
    // the shard hash folds EXACTLY the fields rocketnet_address_equal compares,
    // and nothing else. That equivalence is the index's load-bearing property:
    // two addresses that compare equal must land in the same shard, or a packet
    // becomes unreachable. Note the degenerate types -- equal() never considers
    // two addresses of a type that is neither IPv4 nor IPv6 equal, so folding
    // only their type is merely conservative: equal still implies same shard.

    uint32_t hash = 2166136261u;

#define ROCKETNET_SIMULATOR_FOLD( byte )                    \
        do {                                                    \
            hash ^= (uint32_t) (uint8_t) ( byte );              \
            hash *= 16777619u;                                  \
        } while ( 0 )

    ROCKETNET_SIMULATOR_FOLD( address->type );

    if ( address->type == ROCKETNET_ADDRESS_IPV4 || address->type == ROCKETNET_ADDRESS_IPV6 )
    {
        ROCKETNET_SIMULATOR_FOLD( address->port );
        ROCKETNET_SIMULATOR_FOLD( address->port >> 8 );
        const uint8_t * bytes = (const uint8_t *) &address->data;
        const int count = ( address->type == ROCKETNET_ADDRESS_IPV4 ) ? 4 : 16;
        for ( int i = 0; i < count; i++ )
        {
            ROCKETNET_SIMULATOR_FOLD( bytes[i] );
        }
    }

#undef ROCKETNET_SIMULATOR_FOLD

    hash ^= hash >> 15;
    hash *= 2246822519u;
    hash ^= hash >> 13;
    return hash;
}

static int rocketnet_simulator_shard( const struct rocketnet_network_simulator_t * simulator,
                                      const struct rocketnet_address_t * address )
{
    return (int) ( rocketnet_simulator_address_hash( address ) & (uint32_t) simulator->shard_mask );
}

static void rocketnet_simulator_audit_failed( const char * detail )
{
    // the audit's voice. Not rocketnet_error and not rocketnet_assert: the soak
    // runs at log level NONE under NDEBUG, and both of those go silent exactly
    // where this has to be heard. It prints to both streams and aborts, because
    // an instrument that has caught itself lying must not go on producing
    // numbers.

    printf( "\nNETWORK SIMULATOR AUDIT FAILED: %s\n", detail );
    fflush( stdout );
    fprintf( stderr, "NETWORK SIMULATOR AUDIT FAILED: %s\n", detail );
    fflush( stderr );
    abort();
}

struct rocketnet_network_simulator_t * rocketnet_network_simulator_create( void * context,
                                                                           int capacity,
                                                                           uint64_t seed )
{
    rocketnet_assert( capacity > 0 );

    if ( capacity <= 0 )
    {
        return NULL;
    }

    // keep the historical overflow refusal. The bitmap geometry below is
    // computed in 64 bits, then narrowed only after this bound.

    if ( capacity > ( 1 << 30 ) )
    {
        return NULL;
    }

    const int shard_count = ROCKETNET_SIMULATOR_SHARDS;
    const int occupancy_words = (int) ( ( (uint64_t) capacity + 63 ) / 64 );
    const int summary_words = ( occupancy_words + 63 ) / 64;

    struct rocketnet_network_simulator_t * simulator = (struct rocketnet_network_simulator_t *) rocketnet_malloc( context, sizeof( struct rocketnet_network_simulator_t ) );
    if ( !simulator )
    {
        return NULL;
    }

    memset( simulator, 0, sizeof( *simulator ) );

    simulator->context = context;
    simulator->capacity = capacity;
    simulator->rng_state = seed ? seed : 1;
    simulator->free_hint = 0;
#if ROCKETNET_FIXED_POINT
    simulator->min_delivery_time = ROCKETNET_TIME_MAX;
#else // #if ROCKETNET_FIXED_POINT
    simulator->min_delivery_time = DBL_MAX;
#endif // #if ROCKETNET_FIXED_POINT
    simulator->receive_any_hint = 0;
#if ROCKETNET_FIXED_POINT
    simulator->receive_any_hint_time = 0;
#else // #if ROCKETNET_FIXED_POINT
    simulator->receive_any_hint_time = 0.0;
#endif // #if ROCKETNET_FIXED_POINT
    simulator->shard_count = shard_count;
    simulator->shard_mask = shard_count - 1;
    simulator->occupancy_words = occupancy_words;
    simulator->summary_words = summary_words;
    simulator->config_pending = 0;
    simulator->created_active = 0;

    simulator->used = (int *) rocketnet_malloc( context, sizeof( int ) * (size_t) capacity );
    simulator->delivery_time = (rocketnet_time_t *) rocketnet_malloc( context, sizeof( rocketnet_time_t ) * (size_t) capacity );
    simulator->from = (struct rocketnet_address_t *) rocketnet_malloc( context, sizeof( struct rocketnet_address_t ) * (size_t) capacity );
    simulator->to = (struct rocketnet_address_t *) rocketnet_malloc( context, sizeof( struct rocketnet_address_t ) * (size_t) capacity );
    simulator->packet_bytes = (int *) rocketnet_malloc( context, sizeof( int ) * (size_t) capacity );
    simulator->packet_data = (uint8_t *) rocketnet_malloc( context, (size_t) ROCKETNET_RECEIVE_CEILING * (size_t) capacity );
    simulator->generation = (uint64_t *) rocketnet_malloc( context, sizeof( uint64_t ) * (size_t) capacity );
    simulator->slot_index_shard = (int *) rocketnet_malloc( context, sizeof( int ) * (size_t) capacity );
    simulator->shard_occupancy = (uint64_t *) rocketnet_malloc( context, sizeof( uint64_t ) * (size_t) shard_count * (size_t) occupancy_words );
    simulator->shard_summary = (uint64_t *) rocketnet_malloc( context, sizeof( uint64_t ) * (size_t) shard_count * (size_t) summary_words );
    simulator->shard_min_delivery_time = (rocketnet_time_t *) rocketnet_malloc( context, sizeof( rocketnet_time_t ) * (size_t) shard_count );

    if ( !simulator->used || !simulator->delivery_time || !simulator->from || !simulator->to ||
         !simulator->packet_bytes || !simulator->packet_data || !simulator->generation ||
         !simulator->slot_index_shard || !simulator->shard_occupancy ||
         !simulator->shard_summary || !simulator->shard_min_delivery_time )
    {
        rocketnet_network_simulator_destroy( simulator );
        return NULL;
    }

    memset( simulator->used, 0, sizeof( int ) * (size_t) capacity );
    memset( simulator->generation, 0, sizeof( uint64_t ) * (size_t) capacity );
    memset( simulator->shard_occupancy, 0, sizeof( uint64_t ) * (size_t) shard_count * (size_t) occupancy_words );
    memset( simulator->shard_summary, 0, sizeof( uint64_t ) * (size_t) shard_count * (size_t) summary_words );

    for ( int i = 0; i < capacity; i++ )
    {
        simulator->slot_index_shard[i] = ROCKETNET_SIMULATOR_NO_SLOT;
    }

    for ( int i = 0; i < shard_count; i++ )
    {
#if ROCKETNET_FIXED_POINT
        simulator->shard_min_delivery_time[i] = ROCKETNET_TIME_MAX;
#else // #if ROCKETNET_FIXED_POINT
        simulator->shard_min_delivery_time[i] = DBL_MAX;
#endif // #if ROCKETNET_FIXED_POINT
    }

    return simulator;
}

void rocketnet_network_simulator_destroy( struct rocketnet_network_simulator_t * simulator )
{
    rocketnet_assert( simulator );

    rocketnet_free( simulator->context, simulator->used );
    rocketnet_free( simulator->context, simulator->delivery_time );
    rocketnet_free( simulator->context, simulator->from );
    rocketnet_free( simulator->context, simulator->to );
    rocketnet_free( simulator->context, simulator->packet_bytes );
    rocketnet_free( simulator->context, simulator->packet_data );
    rocketnet_free( simulator->context, simulator->generation );
    rocketnet_free( simulator->context, simulator->slot_index_shard );
    rocketnet_free( simulator->context, simulator->shard_occupancy );
    rocketnet_free( simulator->context, simulator->shard_summary );
    rocketnet_free( simulator->context, simulator->shard_min_delivery_time );
    rocketnet_free( simulator->context, simulator->window );
    rocketnet_free( simulator->context, simulator );
}

void rocketnet_network_simulator_config( struct rocketnet_network_simulator_t * simulator,
                                         rocketnet_time_t latency,
                                         rocketnet_time_t jitter,
#if ROCKETNET_FIXED_POINT
                                         rocketnet_fixed_t packet_loss_percent_q16,
                                         rocketnet_fixed_t duplicate_percent_q16 )
#else // #if ROCKETNET_FIXED_POINT
                                         float packet_loss_percent,
                                         float duplicate_percent )
#endif // #if ROCKETNET_FIXED_POINT
{
    rocketnet_assert( simulator );

    simulator->latency = latency;
    simulator->jitter = jitter;
#if ROCKETNET_FIXED_POINT
    simulator->packet_loss_percent_q16 = packet_loss_percent_q16;
    simulator->duplicate_percent_q16 = duplicate_percent_q16;
#else // #if ROCKETNET_FIXED_POINT
    simulator->packet_loss_percent = packet_loss_percent;
    simulator->duplicate_percent = duplicate_percent;
#endif // #if ROCKETNET_FIXED_POINT

    // the setting the simulator was configured with decides the path a
    // connection runs on (the transports read it through
    // rocketnet_network_simulator_created_active).  The flag latches on the
    // first active config and is never cleared here.  Production calls config
    // only at create; a live change goes through the hand-over, which never
    // moves the flag, so a connection's path never moves.

#if ROCKETNET_FIXED_POINT
    const bool active = latency != 0 || jitter != 0 || packet_loss_percent_q16 != 0 || duplicate_percent_q16 != 0;
#else // #if ROCKETNET_FIXED_POINT
    const bool active = latency != 0.0 || jitter != 0.0 || packet_loss_percent != 0.0f || duplicate_percent != 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    if ( !simulator->created_active && active )
    {
        simulator->created_active = 1;
    }

    const uint64_t pending = rocketnet_platform_atomic_load_u64( &simulator->setting_word ) & ROCKETNET_SIMULATOR_SETTING_PENDING;
    rocketnet_platform_atomic_store_u64( &simulator->setting_word, pending | ( active ? ROCKETNET_SIMULATOR_SETTING_ACTIVE : 0 ) );
}

uint64_t rocketnet_network_simulator_memory_bytes( int capacity, int reverse_window )
{
    // the bytes a simulator of this capacity allocates, so a transport's memory
    // plan can cover it: the slot arrays, the index over them and the packet
    // data.  The window of the reverse pattern is counted when the pattern holds
    // one.

    if ( capacity <= 0 )
    {
        return 0;
    }
    if ( capacity > ( 1 << 30 ) )
    {
        return 0;
    }

    const uint64_t shard_count = ROCKETNET_SIMULATOR_SHARDS;
    const uint64_t slots = (uint64_t) capacity;
    const uint64_t occupancy_words = ( slots + 63 ) / 64;
    const uint64_t summary_words = ( occupancy_words + 63 ) / 64;
    uint64_t bytes = rocketnet_memory_allocations( {
        sizeof( struct rocketnet_network_simulator_t ),
        slots * sizeof( int ),
        slots * sizeof( rocketnet_time_t ),
        slots * sizeof( struct rocketnet_address_t ),
        slots * sizeof( struct rocketnet_address_t ),
        slots * sizeof( int ),
        slots * (uint64_t) ROCKETNET_RECEIVE_CEILING,
        slots * sizeof( uint64_t ),
        slots * sizeof( int ),
        shard_count * occupancy_words * sizeof( uint64_t ),
        shard_count * summary_words * sizeof( uint64_t ),
        shard_count * sizeof( rocketnet_time_t ),
    } );

    if ( reverse_window >= 2 )
    {
        const uint64_t window = rocketnet_memory_allocations( { (uint64_t) reverse_window * sizeof( struct rocketnet_simulator_window_entry_t ) } );
        if ( !window || !rocketnet_memory_add( bytes, 1, window ) )
        {
            return 0;
        }
    }

    return bytes;
}

void rocketnet_network_simulator_reconfigure( struct rocketnet_network_simulator_t * simulator,
                                              struct rocketnet_platform_mutex_t * mutex,
                                              rocketnet_time_t latency,
                                              rocketnet_time_t jitter,
#if ROCKETNET_FIXED_POINT
                                              rocketnet_fixed_t packet_loss_percent_q16,
                                              rocketnet_fixed_t duplicate_percent_q16 )
#else // #if ROCKETNET_FIXED_POINT
                                              float packet_loss_percent,
                                              float duplicate_percent )
#endif // #if ROCKETNET_FIXED_POINT
{
    // the live setting.  The caller hands a new setting over as a config record
    // under the simulator's own tiny mutex and returns at once; the thread that
    // owns the simulator takes it before its next send.  No simulator work
    // happens under the lock: the lock covers the record and the flag, and the
    // send, the loss roll and the delivery stay outside it.
    //
    // proofs/tla/MCLinkReconfigure.tla models the change: the setting in force at the
    // send holds the packet (MCSend), and the change itself removes nothing that
    // was already in flight (MCReconfigure, LiveSettingHolds).

    rocketnet_assert( simulator );
    rocketnet_assert( mutex );

    rocketnet_platform_mutex_acquire( mutex );
    simulator->pending.latency = latency;
    simulator->pending.jitter = jitter;
#if ROCKETNET_FIXED_POINT
    simulator->pending.packet_loss_percent_q16 = packet_loss_percent_q16;
    simulator->pending.duplicate_percent_q16 = duplicate_percent_q16;
#else // #if ROCKETNET_FIXED_POINT
    simulator->pending.packet_loss_percent = packet_loss_percent;
    simulator->pending.duplicate_percent = duplicate_percent;
#endif // #if ROCKETNET_FIXED_POINT
    simulator->config_pending = 1;

    rocketnet_platform_atomic_store_u64( &simulator->setting_word,
                                         rocketnet_platform_atomic_load_u64( &simulator->setting_word ) | ROCKETNET_SIMULATOR_SETTING_PENDING );

    rocketnet_platform_mutex_release( mutex );
}

bool rocketnet_network_simulator_take_setting( struct rocketnet_network_simulator_t * simulator,
                                               struct rocketnet_platform_mutex_t * mutex )
{
    // the owner takes the setting that was handed over and applies it, and reads
    // whether the setting in force changes the packets.  A zero setting is a
    // pass-through: it adds no latency and copies nothing.  With nothing handed
    // over the answer is read from the setting word and no lock is taken, so an
    // inactive simulator puts no mutex on the send path.  When a setting is
    // waiting and the mutex is not free, the pending record stays and the call
    // returns the setting already in force.  The next uncontended pass applies
    // it.  A send path must not wait.

    rocketnet_assert( simulator );
    rocketnet_assert( mutex );

    const uint64_t word = rocketnet_platform_atomic_load_u64( &simulator->setting_word );
    if ( !( word & ROCKETNET_SIMULATOR_SETTING_PENDING ) )
    {
        return ( word & ROCKETNET_SIMULATOR_SETTING_ACTIVE ) != 0;
    }

    if ( !rocketnet_platform_mutex_try_acquire( mutex ) )
    {
        return ( word & ROCKETNET_SIMULATOR_SETTING_ACTIVE ) != 0;
    }

    if ( simulator->config_pending )
    {
        simulator->latency = simulator->pending.latency;
        simulator->jitter = simulator->pending.jitter;
#if ROCKETNET_FIXED_POINT
        simulator->packet_loss_percent_q16 = simulator->pending.packet_loss_percent_q16;
        simulator->duplicate_percent_q16 = simulator->pending.duplicate_percent_q16;
#else // #if ROCKETNET_FIXED_POINT
        simulator->packet_loss_percent = simulator->pending.packet_loss_percent;
        simulator->duplicate_percent = simulator->pending.duplicate_percent;
#endif // #if ROCKETNET_FIXED_POINT
        simulator->config_pending = 0;
    }

#if ROCKETNET_FIXED_POINT
    const bool active = simulator->latency != 0 || simulator->jitter != 0 ||
                        simulator->packet_loss_percent_q16 != 0 || simulator->duplicate_percent_q16 != 0;
#else // #if ROCKETNET_FIXED_POINT
    const bool active = simulator->latency != 0.0 || simulator->jitter != 0.0 ||
                        simulator->packet_loss_percent != 0.0f || simulator->duplicate_percent != 0.0f;
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_platform_atomic_store_u64( &simulator->setting_word, active ? ROCKETNET_SIMULATOR_SETTING_ACTIVE : 0 );

    rocketnet_platform_mutex_release( mutex );

    return active;
}

bool rocketnet_network_simulator_created_active( const struct rocketnet_network_simulator_t * simulator )
{
    // whether the simulator was configured with a setting that changes the
    // packets, patterns included.  The configured part latches on the first
    // active config and is never cleared; production configures once, at create,
    // and a live change through the hand-over never moves it, so a connection's
    // path is fixed when it is created.

    if ( !simulator )
    {
        return false;
    }

    return simulator->created_active || rocketnet_network_simulator_patterns_active( simulator );
}

bool rocketnet_network_simulator_patterns( struct rocketnet_network_simulator_t * simulator,
                                           int drop_every_nth,
                                           int reverse_window )
{
    rocketnet_assert( simulator );
    rocketnet_assert( drop_every_nth == 0 || ( drop_every_nth >= 2 && drop_every_nth <= 1000000 ) );
    rocketnet_assert( reverse_window == 0 || ( reverse_window >= 2 && reverse_window <= ROCKETNET_SIMULATOR_MAX_REVERSE_WINDOW ) );

    // the packets the old window holds leave reversed, as a full window's do,
    // before the window goes
    rocketnet_network_simulator_flush_window( simulator );

    rocketnet_free( simulator->context, simulator->window );
    simulator->window = NULL;
    simulator->window_count = 0;
    simulator->send_count = 0;
    simulator->drop_every_nth = drop_every_nth;
    simulator->reverse_window = reverse_window;

    if ( reverse_window >= 2 )
    {
        simulator->window = (struct rocketnet_simulator_window_entry_t *) rocketnet_malloc( simulator->context, sizeof( struct rocketnet_simulator_window_entry_t ) * (size_t) reverse_window );
        if ( !simulator->window )
        {
            simulator->drop_every_nth = 0;
            simulator->reverse_window = 0;
            return false;
        }
    }

    return true;
}

bool rocketnet_network_simulator_holds_any( struct rocketnet_network_simulator_t * simulator )
{
    // whether any packet is held in the slots, read without the lock: a drain
    // that sees none has nothing to take, and a packet held a moment later leaves
    // with the next drain.

    rocketnet_assert( simulator );
    return rocketnet_platform_atomic_load_u64( &simulator->held_count ) != 0;
}

uint64_t rocketnet_network_simulator_store_refused( struct rocketnet_network_simulator_t * simulator )
{
    // the packets the slot store has refused since create, read without the lock

    rocketnet_assert( simulator );
    return rocketnet_platform_atomic_load_u64( &simulator->store_refused );
}

bool rocketnet_network_simulator_patterns_active( const struct rocketnet_network_simulator_t * simulator )
{
    rocketnet_assert( simulator );
    return simulator->drop_every_nth >= 2 || simulator->reverse_window >= 2;
}

static int rocketnet_simulator_ctz64( uint64_t value )
{
    rocketnet_assert( value != 0 );

#if defined( _MSC_VER )
    unsigned long index;
    _BitScanForward64( &index, value );
    return (int) index;
#else
    return __builtin_ctzll( value );
#endif // #if defined( _MSC_VER )
}

static uint64_t * rocketnet_simulator_occupancy_word( struct rocketnet_network_simulator_t * simulator,
                                                      int shard,
                                                      int word )
{
    return &simulator->shard_occupancy[(size_t) shard * (size_t) simulator->occupancy_words + (size_t) word];
}

static const uint64_t * rocketnet_simulator_occupancy_word_const( const struct rocketnet_network_simulator_t * simulator,
                                                                  int shard,
                                                                  int word )
{
    return &simulator->shard_occupancy[(size_t) shard * (size_t) simulator->occupancy_words + (size_t) word];
}

static uint64_t * rocketnet_simulator_summary_word( struct rocketnet_network_simulator_t * simulator,
                                                    int shard,
                                                    int word )
{
    return &simulator->shard_summary[(size_t) shard * (size_t) simulator->summary_words + (size_t) word];
}

static const uint64_t * rocketnet_simulator_summary_word_const( const struct rocketnet_network_simulator_t * simulator,
                                                                int shard,
                                                                int word )
{
    return &simulator->shard_summary[(size_t) shard * (size_t) simulator->summary_words + (size_t) word];
}

static void rocketnet_simulator_record_membership_updates( struct rocketnet_network_simulator_t * simulator,
                                                           uint64_t updates )
{
    simulator->index_stats.membership_word_updates += updates;
    if ( updates > simulator->index_stats.max_membership_word_updates )
    {
        simulator->index_stats.max_membership_word_updates = updates;
    }
}

// proofs/tla/RNSimulatorStoreLayout.tla Send: the slot's bit in its shard's occupancy word, the summary bit
// when that word was empty, the shard's bound lowered to the delivery time
static void rocketnet_simulator_index_add( struct rocketnet_network_simulator_t * simulator, int slot )
{
    // membership is one physical-slot bit and, only when its occupancy word
    // crosses empty/nonempty, one summary bit. Thus insert and remove touch at
    // most two bitmap words regardless of capacity or shard population.

    const int shard = rocketnet_simulator_shard( simulator, &simulator->to[slot] );
    const int word = slot >> 6;
    const uint64_t bit = UINT64_C( 1 ) << ( slot & 63 );
    uint64_t * occupancy = rocketnet_simulator_occupancy_word( simulator, shard, word );
    rocketnet_assert( ( *occupancy & bit ) == 0 );
    rocketnet_assert( simulator->slot_index_shard[slot] == ROCKETNET_SIMULATOR_NO_SLOT );

    const bool word_was_empty = *occupancy == 0;
    *occupancy |= bit;

    uint64_t updates = 1;
    if ( word_was_empty )
    {
        uint64_t * summary = rocketnet_simulator_summary_word( simulator, shard, word >> 6 );
        *summary |= UINT64_C( 1 ) << ( word & 63 );
        updates++;
    }

    simulator->slot_index_shard[slot] = shard;
    rocketnet_simulator_record_membership_updates( simulator, updates );

    if ( simulator->delivery_time[slot] < simulator->shard_min_delivery_time[shard] )
    {
        simulator->shard_min_delivery_time[shard] = simulator->delivery_time[slot];
    }
}

// proofs/tla/RNSimulatorStoreLayout.tla Receive, ReceiveAny and StaleRetire: a stale handle is refused; the
// slot's bit cleared, the summary bit only when its word is empty, the bound left low
static bool rocketnet_simulator_index_remove( struct rocketnet_network_simulator_t * simulator,
                                              const struct rocketnet_network_simulator_slot_handle_t * handle )
{
    if ( handle == NULL || handle->slot < 0 || handle->slot >= simulator->capacity ||
         !simulator->used[handle->slot] || simulator->generation[handle->slot] != handle->generation )
    {
        simulator->index_stats.stale_removals++;
        return false;
    }

    const int slot = handle->slot;
    const int shard = rocketnet_simulator_shard( simulator, &simulator->to[slot] );
    const int word = slot >> 6;
    const uint64_t bit = UINT64_C( 1 ) << ( slot & 63 );
    uint64_t * occupancy = rocketnet_simulator_occupancy_word( simulator, shard, word );
    if ( simulator->slot_index_shard[slot] != shard || ( *occupancy & bit ) == 0 )
    {
        simulator->index_stats.stale_removals++;
        return false;
    }

    *occupancy &= ~bit;

    uint64_t updates = 1;
    if ( *occupancy == 0 )
    {
        uint64_t * summary = rocketnet_simulator_summary_word( simulator, shard, word >> 6 );
        *summary &= ~( UINT64_C( 1 ) << ( word & 63 ) );
        updates++;
    }

    simulator->slot_index_shard[slot] = ROCKETNET_SIMULATOR_NO_SLOT;
    rocketnet_simulator_record_membership_updates( simulator, updates );

    // shard_min_delivery_time is a lower bound. Removing can only raise the
    // true minimum, so leaving it stale-low is safe; a failed selection scan
    // refreshes it exactly.

    return true;
}

// proofs/tla/RNSimulatorStoreLayout.tla Receive, ReceiveAny and StaleRetire: the slot freed and free_hint lowered to it
static bool rocketnet_simulator_retire( struct rocketnet_network_simulator_t * simulator,
                                        const struct rocketnet_network_simulator_slot_handle_t * handle )
{
    if ( !rocketnet_simulator_index_remove( simulator, handle ) )
    {
        return false;
    }

    simulator->used[handle->slot] = 0;
    rocketnet_platform_atomic_add_u64( &simulator->held_count, UINT64_MAX );
    if ( handle->slot < simulator->free_hint )
    {
        simulator->free_hint = handle->slot;
    }

    return true;
}

// proofs/tla/RNSimulatorStoreLayout.tla ReceiveAny: the lowest used slot due now, retired through its handle
int rocketnet_network_simulator_receive_any( struct rocketnet_network_simulator_t * simulator,
                                             rocketnet_time_t current_time,
                                             struct rocketnet_address_t * out_from,
                                             struct rocketnet_address_t * out_to,
                                             uint8_t * out_packet )
{
    rocketnet_assert( simulator );
    rocketnet_assert( out_from );
    rocketnet_assert( out_to );
    rocketnet_assert( out_packet );

    if ( simulator->min_delivery_time > current_time )
    {
        return 0;
    }

    int start = 0;
    if ( simulator->receive_any_hint_time == current_time )
    {
        start = simulator->receive_any_hint;
    }
    else
    {
        simulator->receive_any_hint = 0;
    }

    simulator->receive_any_hint_time = current_time;

    int slot = -1;
    uint64_t scanned = 0;
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t minimum = ROCKETNET_TIME_MAX;
#else // #if ROCKETNET_FIXED_POINT
    double minimum = DBL_MAX;
#endif // #if ROCKETNET_FIXED_POINT
    for ( int i = start; i < simulator->capacity; i++ )
    {
        scanned++;
        if ( !simulator->used[i] )
        {
            continue;
        }
        if ( simulator->delivery_time[i] <= current_time )
        {
            slot = i;
            break;
        }
        if ( simulator->delivery_time[i] < minimum )
        {
            minimum = simulator->delivery_time[i];
        }
    }

    simulator->index_stats.receive_any_slots += scanned;
    if ( scanned > simulator->index_stats.max_receive_any_slots )
    {
        simulator->index_stats.max_receive_any_slots = scanned;
    }

    if ( slot < 0 )
    {
        simulator->receive_any_hint = simulator->capacity;
        if ( start == 0 )
        {
            simulator->min_delivery_time = minimum;
        }
        return 0;
    }

    simulator->receive_any_hint = slot + 1;

    const int bytes = simulator->packet_bytes[slot];
    *out_from = simulator->from[slot];
    *out_to = simulator->to[slot];
    memcpy( out_packet, simulator->packet_data + (size_t) slot * ROCKETNET_RECEIVE_CEILING, (size_t) bytes );

    const struct rocketnet_network_simulator_slot_handle_t handle = { slot, simulator->generation[slot] };
    const bool retired = rocketnet_simulator_retire( simulator, &handle );
    rocketnet_assert( retired );
    (void) retired;

    return bytes;
}

void rocketnet_network_simulator_audit( struct rocketnet_network_simulator_t * simulator, int enabled )
{
    rocketnet_assert( simulator );
    simulator->audit = enabled ? 1 : 0;
}

// --------------------------------------------------------------------------
// selection: two implementations of one rule, so one can check the other

static int rocketnet_simulator_select_reference( const struct rocketnet_network_simulator_t * simulator,
                                                 const struct rocketnet_address_t * to,
                                                 rocketnet_time_t current_time )
{
    // the reference: the full-array scan of the selection rule. It mutates
    // nothing, so the audit runs it beside the fast path on the same state.

    for ( int i = 0; i < simulator->capacity; i++ )
    {
        if ( !simulator->used[i] )
        {
            continue;
        }
        if ( simulator->delivery_time[i] > current_time )
        {
            continue;
        }
        if ( !rocketnet_address_equal( &simulator->to[i], to ) )
        {
            continue;
        }
        return i;
    }

    return ROCKETNET_SIMULATOR_NO_SLOT;
}

// proofs/tla/RNSimulatorStoreLayout.tla Receive: the walk over summary bits, occupancy bits and the bound,
// which must choose the slot rocketnet_simulator_select_reference chooses (SelectMatchesReference)
static int rocketnet_simulator_select_fast( struct rocketnet_network_simulator_t * simulator,
                                            const struct rocketnet_address_t * to,
                                            rocketnet_time_t current_time )
{
    // the fast path: the same rule over the shard's bitmap. Summary words,
    // occupancy words and set bits are all enumerated low-to-high, so this is
    // exactly ascending physical-slot order without a sortable/linkable object.

    const int shard = rocketnet_simulator_shard( simulator, to );

    if ( simulator->shard_min_delivery_time[shard] > current_time )
    {
        return ROCKETNET_SIMULATOR_NO_SLOT;
    }

#if ROCKETNET_FIXED_POINT
    rocketnet_time_t minimum = ROCKETNET_TIME_MAX;
#else // #if ROCKETNET_FIXED_POINT
    double minimum = DBL_MAX;
#endif // #if ROCKETNET_FIXED_POINT
    uint64_t summary_words = 0;
    uint64_t occupancy_words = 0;
    uint64_t slots = 0;

    for ( int summary_index = 0; summary_index < simulator->summary_words; summary_index++ )
    {
        uint64_t summary = *rocketnet_simulator_summary_word( simulator, shard, summary_index );
        summary_words++;
        while ( summary != 0 )
        {
            const int occupancy_index = summary_index * 64 + rocketnet_simulator_ctz64( summary );
            rocketnet_assert( occupancy_index < simulator->occupancy_words );

            uint64_t occupancy = *rocketnet_simulator_occupancy_word( simulator, shard, occupancy_index );
            occupancy_words++;
            while ( occupancy != 0 )
            {
                const int slot = occupancy_index * 64 + rocketnet_simulator_ctz64( occupancy );
                slots++;

                rocketnet_assert( slot >= 0 && slot < simulator->capacity );
                rocketnet_assert( simulator->used[slot] );
                rocketnet_assert( simulator->slot_index_shard[slot] == shard );

                if ( simulator->delivery_time[slot] <= current_time && rocketnet_address_equal( &simulator->to[slot], to ) )
                {
                    simulator->index_stats.selection_summary_words += summary_words;
                    simulator->index_stats.selection_occupancy_words += occupancy_words;
                    simulator->index_stats.selection_slots += slots;

                    if ( summary_words > simulator->index_stats.max_selection_summary_words )
                    {
                        simulator->index_stats.max_selection_summary_words = summary_words;
                    }
                    if ( occupancy_words > simulator->index_stats.max_selection_occupancy_words )
                    {
                        simulator->index_stats.max_selection_occupancy_words = occupancy_words;
                    }
                    if ( slots > simulator->index_stats.max_selection_slots )
                    {
                        simulator->index_stats.max_selection_slots = slots;
                    }

                    return slot;
                }

                if ( simulator->delivery_time[slot] < minimum )
                {
                    minimum = simulator->delivery_time[slot];
                }

                occupancy &= occupancy - 1;
            }

            summary &= summary - 1;
        }
    }

    simulator->index_stats.selection_summary_words += summary_words;
    simulator->index_stats.selection_occupancy_words += occupancy_words;
    simulator->index_stats.selection_slots += slots;

    if ( summary_words > simulator->index_stats.max_selection_summary_words )
    {
        simulator->index_stats.max_selection_summary_words = summary_words;
    }
    if ( occupancy_words > simulator->index_stats.max_selection_occupancy_words )
    {
        simulator->index_stats.max_selection_occupancy_words = occupancy_words;
    }
    if ( slots > simulator->index_stats.max_selection_slots )
    {
        simulator->index_stats.max_selection_slots = slots;
    }

    // nothing was due for this destination, and getting there required
    // looking at every entry in the shard -- so the exact minimum is in hand
    // and the bound is refreshed for free. Until the next insert lowers it,
    // further empty receives on this shard cost nothing at all.

    simulator->shard_min_delivery_time[shard] = minimum;

    return ROCKETNET_SIMULATOR_NO_SLOT;
}

// --------------------------------------------------------------------------
// the audit

static void rocketnet_simulator_audit_index( struct rocketnet_network_simulator_t * simulator )
{
    // walked per slot, O(capacity) like the reference scan beside it. Every slot
    // has one explicit shard-owner tag, which lets the audit prove a free slot has
    // no membership and an occupied slot has exactly the expected bitmap bit
    // without scanning every shard row for every slot.

    char detail[256];

    for ( int i = 0; i < simulator->capacity; i++ )
    {
        if ( !simulator->used[i] )
        {
            if ( simulator->slot_index_shard[i] != ROCKETNET_SIMULATOR_NO_SLOT )
            {
                snprintf( detail, sizeof( detail ), "slot %d is free but still belongs to index shard %d", i, simulator->slot_index_shard[i] );
                rocketnet_simulator_audit_failed( detail );
            }

            if ( i < simulator->free_hint )
            {
                snprintf( detail, sizeof( detail ), "slot %d is free but below the free hint %d -- send would skip it and take a higher slot", i, simulator->free_hint );
                rocketnet_simulator_audit_failed( detail );
            }

            continue;
        }

        const int shard = rocketnet_simulator_shard( simulator, &simulator->to[i] );
        const int word = i >> 6;
        const uint64_t bit = UINT64_C( 1 ) << ( i & 63 );
        const uint64_t occupancy = *rocketnet_simulator_occupancy_word_const( simulator, shard, word );
        const uint64_t summary = *rocketnet_simulator_summary_word_const( simulator, shard, word >> 6 );
        if ( simulator->slot_index_shard[i] != shard || ( occupancy & bit ) == 0 )
        {
            snprintf( detail, sizeof( detail ), "slot %d holds a packet but its shard bitmap membership is missing", i );
            rocketnet_simulator_audit_failed( detail );
        }

        if ( ( summary & ( UINT64_C( 1 ) << ( word & 63 ) ) ) == 0 )
        {
            snprintf( detail, sizeof( detail ), "slot %d is occupied but occupancy word %d is absent from shard %d's summary", i, word, shard );
            rocketnet_simulator_audit_failed( detail );
        }

        if ( simulator->delivery_time[i] < simulator->shard_min_delivery_time[shard] )
        {
            snprintf( detail, sizeof( detail ), "shard %d claims a minimum delivery time later than slot %d actually holds -- due packets can be skipped", shard, i );
            rocketnet_simulator_audit_failed( detail );
        }
    }
}

void rocketnet_network_simulator_inject_index_fault( struct rocketnet_network_simulator_t * simulator )
{
    rocketnet_assert( simulator );

    // the audit's negative control: remove one occupied slot from the index
    // and leave it occupied. Nothing crashes, nothing logs, the packet simply
    // stops being deliverable -- which is precisely the class of silent
    // mis-measurement an index introduces and the audit exists to catch. If
    // the audit does not go red on this, the audit is not an instrument.

    for ( int i = 0; i < simulator->capacity; i++ )
    {
        if ( simulator->used[i] )
        {
            const struct rocketnet_network_simulator_slot_handle_t handle = { i, simulator->generation[i] };
            const bool removed = rocketnet_simulator_index_remove( simulator, &handle );

            rocketnet_assert( removed );
            (void) removed;

            return;
        }
    }
}

// --------------------------------------------------------------------------

// A packet the slot store cannot hold. The simulator stands in for the network,
// whose queues drop when full, and it is handed the datagram after the sender
// has committed it, so there is nothing to carry it back to: it is counted, and
// the first refusal of a simulator's life is a warning, so a run that outgrows
// its capacity says so once rather than per packet.
static void rocketnet_simulator_store_refused( struct rocketnet_network_simulator_t * simulator, const char * reason )
{
    if ( rocketnet_platform_atomic_add_u64( &simulator->store_refused, 1 ) == 0 )
    {
        rocketnet_warn( "%s (capacity %d); later refusals are counted only", reason, simulator->capacity );
    }
    else
    {
        rocketnet_spam( "%s", reason );
    }
}

static int rocketnet_simulator_insert( struct rocketnet_network_simulator_t * simulator,
                                       const struct rocketnet_address_t * from,
                                       const struct rocketnet_address_t * to,
                                       const uint8_t * packet_data,
                                       int packet_bytes,
                                       rocketnet_time_t delivery_time )
{
    // the lowest free slot. every slot below free_hint is occupied, which is
    // the invariant the audit checks, so starting there finds the same slot
    // the scan from zero found.

    for ( int i = simulator->free_hint; i < simulator->capacity; i++ )
    {
        if ( simulator->used[i] )
        {
            continue;
        }

        if ( simulator->generation[i] == UINT64_MAX )
        {
            rocketnet_simulator_store_refused( simulator, "network simulator slot generation exhausted. packet dropped" );
            return 0;
        }

        simulator->generation[i]++;
        simulator->used[i] = 1;
        simulator->delivery_time[i] = delivery_time;
        simulator->from[i] = *from;
        simulator->to[i] = *to;
        simulator->packet_bytes[i] = packet_bytes;
        memcpy( simulator->packet_data + (size_t) i * ROCKETNET_RECEIVE_CEILING, packet_data, (size_t) packet_bytes );

        rocketnet_simulator_index_add( simulator, i );
        if ( simulator->delivery_time[i] < simulator->min_delivery_time )
        {
            simulator->min_delivery_time = simulator->delivery_time[i];
        }
        if ( i < simulator->receive_any_hint && simulator->delivery_time[i] <= simulator->receive_any_hint_time )
        {
            simulator->receive_any_hint = i;
        }
        simulator->free_hint = i + 1;
        rocketnet_platform_atomic_add_u64( &simulator->held_count, 1 );

        return 1;
    }

    simulator->free_hint = simulator->capacity;
    rocketnet_simulator_store_refused( simulator, "network simulator slot store full. packet dropped" );
    return 0;
}

static void rocketnet_simulator_emit( struct rocketnet_network_simulator_t * simulator,
                                      const struct rocketnet_address_t * from,
                                      const struct rocketnet_address_t * to,
                                      const uint8_t * packet_data,
                                      int packet_bytes,
                                      rocketnet_time_t delivery_time )
{
    if ( simulator->reverse_window < 2 )
    {
        rocketnet_simulator_insert( simulator, from, to, packet_data, packet_bytes, delivery_time );
        return;
    }

    const int idx = simulator->window_count;
    rocketnet_assert( idx >= 0 && idx < simulator->reverse_window && idx < ROCKETNET_SIMULATOR_MAX_REVERSE_WINDOW );

    simulator->window[idx].from = *from;
    simulator->window[idx].to = *to;
    simulator->window[idx].delivery_time = delivery_time;
    simulator->window[idx].packet_bytes = packet_bytes;
    memcpy( simulator->window[idx].packet_data, packet_data, (size_t) packet_bytes );
    simulator->window_count = idx + 1;

    if ( simulator->window_count >= simulator->reverse_window )
    {
        rocketnet_network_simulator_flush_window( simulator );
    }
}

void rocketnet_network_simulator_flush_window( struct rocketnet_network_simulator_t * simulator )
{
    rocketnet_assert( simulator );

    if ( simulator->window_count <= 0 )
    {
        return;
    }

    rocketnet_time_t max_delivery_time = simulator->window[0].delivery_time;
    for ( int i = 1; i < simulator->window_count; i++ )
    {
        if ( simulator->window[i].delivery_time > max_delivery_time )
        {
            max_delivery_time = simulator->window[i].delivery_time;
        }
    }

    for ( int i = simulator->window_count - 1; i >= 0; i-- )
    {
        rocketnet_simulator_insert( simulator,
                                    &simulator->window[i].from,
                                    &simulator->window[i].to,
                                    simulator->window[i].packet_data,
                                    simulator->window[i].packet_bytes,
                                    max_delivery_time );
    }

    simulator->window_count = 0;
}

void rocketnet_network_simulator_send( struct rocketnet_network_simulator_t * simulator,
                                       const struct rocketnet_address_t * from,
                                       const struct rocketnet_address_t * to,
                                       const uint8_t * packet_data,
                                       int packet_bytes,
                                       rocketnet_time_t current_time )
{
    rocketnet_assert( simulator );
    rocketnet_assert( from );
    rocketnet_assert( to );
    rocketnet_assert( packet_data );
    rocketnet_assert( packet_bytes > 0 && packet_bytes <= ROCKETNET_RECEIVE_CEILING );

    simulator->send_count++;
    if ( simulator->drop_every_nth >= 2 && ( simulator->send_count % (uint64_t) simulator->drop_every_nth ) == 0 )
    {
        return;
    }

#if ROCKETNET_FIXED_POINT
    if ( rocketnet_simulator_draw_below_percent( simulator, simulator->packet_loss_percent_q16 ) )
#else // #if ROCKETNET_FIXED_POINT
    if ( rocketnet_simulator_random_float( simulator ) * 100.0 < (double) simulator->packet_loss_percent )
#endif // #if ROCKETNET_FIXED_POINT
    {
        return;
    }

#if ROCKETNET_FIXED_POINT
    rocketnet_time_t delivery_time = current_time + simulator->latency + rocketnet_simulator_jitter_draw( simulator );
#else // #if ROCKETNET_FIXED_POINT
    double delivery_time = current_time + simulator->latency + rocketnet_simulator_random_float( simulator ) * simulator->jitter;
#endif // #if ROCKETNET_FIXED_POINT
    rocketnet_simulator_emit( simulator, from, to, packet_data, packet_bytes, delivery_time );

#if ROCKETNET_FIXED_POINT
    if ( rocketnet_simulator_draw_below_percent( simulator, simulator->duplicate_percent_q16 ) )
    {
        rocketnet_time_t duplicate_time = current_time + simulator->latency + rocketnet_simulator_jitter_draw( simulator );
        rocketnet_simulator_emit( simulator, from, to, packet_data, packet_bytes, duplicate_time );
    }
#else // #if ROCKETNET_FIXED_POINT
    if ( rocketnet_simulator_random_float( simulator ) * 100.0 < (double) simulator->duplicate_percent )
    {
        double duplicate_time = current_time + simulator->latency + rocketnet_simulator_random_float( simulator ) * simulator->jitter;
        rocketnet_simulator_emit( simulator, from, to, packet_data, packet_bytes, duplicate_time );
    }
#endif // #if ROCKETNET_FIXED_POINT
}

int rocketnet_network_simulator_deliver_packets( struct rocketnet_network_simulator_t * simulator,
                                                 const struct rocketnet_address_t * from,
                                                 const struct rocketnet_address_t * to,
                                                 const uint8_t * const * packet_data,
                                                 const int * packet_bytes,
                                                 int packet_count,
                                                 rocketnet_time_t delivery_time )
{
    rocketnet_assert( simulator );
    rocketnet_assert( from );
    rocketnet_assert( to );
    rocketnet_assert( packet_data );
    rocketnet_assert( packet_bytes );
    rocketnet_assert( packet_count >= 0 );

    int accepted = 0;
    for ( int i = 0; i < packet_count; i++ )
    {
        if ( packet_data[i] == NULL || packet_bytes[i] <= 0 || packet_bytes[i] > ROCKETNET_RECEIVE_CEILING )
        {
            continue;
        }
        if ( rocketnet_simulator_insert( simulator, from, to, packet_data[i], packet_bytes[i], delivery_time ) )
        {
            accepted++;
        }
    }
    return accepted;
}

// proofs/tla/RNSimulatorStoreLayout.tla Receive: select_fast, then the chosen slot's handle retired
int rocketnet_network_simulator_receive( struct rocketnet_network_simulator_t * simulator,
                                         const struct rocketnet_address_t * to,
                                         rocketnet_time_t current_time,
                                         struct rocketnet_address_t * out_from,
                                         uint8_t * out_packet )
{
    rocketnet_assert( simulator );
    rocketnet_assert( to );
    rocketnet_assert( out_from );
    rocketnet_assert( out_packet );

    const int slot = rocketnet_simulator_select_fast( simulator, to, current_time );

    if ( simulator->audit )
    {
        const int expected = rocketnet_simulator_select_reference( simulator, to, current_time );
        if ( slot != expected )
        {
            char detail[256];
            snprintf( detail, sizeof( detail ),
#if ROCKETNET_FIXED_POINT
                      "the index chose slot %d where the reference scan chose slot %d at t=" ROCKETNET_TIME_FORMAT " -- the wire is delivering a different packet sequence",
                      slot, expected, ROCKETNET_TIME_PRINT( current_time ) );
#else // #if ROCKETNET_FIXED_POINT
                      "the index chose slot %d where the reference scan chose slot %d at t=%.6f -- the wire is delivering a different packet sequence",
                      slot, expected, current_time );
#endif // #if ROCKETNET_FIXED_POINT
            rocketnet_simulator_audit_failed( detail );
        }

        rocketnet_simulator_audit_index( simulator );
    }

    if ( slot == ROCKETNET_SIMULATOR_NO_SLOT )
    {
        return 0;
    }

    const int packet_bytes = simulator->packet_bytes[slot];
    *out_from = simulator->from[slot];
    memcpy( out_packet, simulator->packet_data + (size_t) slot * ROCKETNET_RECEIVE_CEILING, (size_t) packet_bytes );

    const struct rocketnet_network_simulator_slot_handle_t handle = { slot, simulator->generation[slot] };
    const bool retired = rocketnet_simulator_retire( simulator, &handle );
    rocketnet_assert( retired );
    (void) retired;

    return packet_bytes;
}

bool rocketnet_network_simulator_test_handle_for_slot( const struct rocketnet_network_simulator_t * simulator,
                                                       int slot,
                                                       struct rocketnet_network_simulator_slot_handle_t * handle )
{
    if ( !simulator || !handle || slot < 0 || slot >= simulator->capacity || !simulator->used[slot] )
    {
        return false;
    }

    handle->slot = slot;
    handle->generation = simulator->generation[slot];

    return true;
}

// proofs/tla/RNSimulatorStoreLayout.tla StaleRetire: a caller's handle, refused once its slot's generation changed
bool rocketnet_network_simulator_test_remove_handle( struct rocketnet_network_simulator_t * simulator,
                                                     const struct rocketnet_network_simulator_slot_handle_t * handle )
{
    if ( !simulator )
    {
        return false;
    }
    return rocketnet_simulator_retire( simulator, handle );
}

void rocketnet_network_simulator_test_index_stats( const struct rocketnet_network_simulator_t * simulator,
                                                   struct rocketnet_network_simulator_index_stats_t * stats )
{
    rocketnet_assert( simulator );
    rocketnet_assert( stats );
    *stats = simulator->index_stats;
}

void rocketnet_network_simulator_test_reset_index_stats( struct rocketnet_network_simulator_t * simulator )
{
    rocketnet_assert( simulator );
    memset( &simulator->index_stats, 0, sizeof( simulator->index_stats ) );
}

#endif // #if ROCKETNET_DEV
