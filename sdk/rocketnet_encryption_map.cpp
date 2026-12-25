/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_memory.h"
#include "rocketnet_encryption_map.h"
#include "rocketnet_internal.h"
#include "rocketnet_platform.h"
#include "rocketnet_test_seams.h"

#include <sodium.h>
#include <string.h>
#include <limits.h>
#include <errno.h>
#include <stdlib.h>

#define ROCKETNET_ENCRYPTION_INDEX_EMPTY UINT32_MAX

struct rocketnet_encryption_map_t
{
    void * context;
    int capacity;
    int num_free;
    uint64_t next_generation;
    uint8_t hash_key[crypto_shorthash_KEYBYTES];

    uint32_t * index;                                        // index_cells: public slot index or empty
    uint32_t * free_indices;                                 // capacity: dense LIFO, no link ownership
    uint64_t * generation;                                   // capacity: full-width live slot generation
    struct rocketnet_address_t * address;                    // hot: full key; NONE is the free state
    struct rocketnet_encryption_mapping_control_t * control; // hot: timeout walk
    struct rocketnet_encryption_mapping_t * mapping;        // cold: same index
    int index_cells;                                         // 2 * capacity: load factor <= 0.5
#if ROCKETNET_DEV
    mutable uint64_t test_hashes;                           // keyed hashes computed, for the unit suite
    mutable uint64_t test_probes;                           // flat index cells inspected by bounded DEV oracles
#endif // #if ROCKETNET_DEV
};

#if ROCKETNET_DEV
static uint64_t rocketnet_dev_session_sequence_start_from_env( void )
{
    char text[64];
    const int found = rocketnet_platform_getenv( "ROCKETNET_DEV_SESSION_SEQUENCE_START", text, sizeof( text ) );
    if ( found == 0 || ( found == 1 && text[0] == '\0' ) )
    {
        return 1;
    }

    char * end = NULL;
    errno = 0;
    const unsigned long long parsed = found == 1 ? strtoull( text, &end, 0 ) : 0;
    if ( found != 1 || end == text || *end != '\0' || errno != 0 || text[0] == '-' ||
         parsed == 0 || parsed > ROCKETNET_DEV_SESSION_SEQUENCE_START_MAX )
    {
        rocketnet_error( "ROCKETNET_DEV_SESSION_SEQUENCE_START=\"%s\" refused: expected 1 .. 2^62; using 1", text );
        return 1;
    }

    return (uint64_t) parsed;
}

uint64_t rocketnet_dev_session_sequence_start( void )
{
    // one read per process, at the first caller; a function-local static is
    // initialized once even when two threads create at once

    static const uint64_t start = rocketnet_dev_session_sequence_start_from_env();
    return start;
}

// the sequence-taken seam (sdk/rocketnet_test_seams.h): per thread, so a
// case that installs it touches no other thread's sends

static thread_local rocketnet_dev_sequence_taken_function_t * rocketnet_dev_sequence_taken_function;
static thread_local void * rocketnet_dev_sequence_taken_context;

void rocketnet_dev_set_sequence_taken_hook( rocketnet_dev_sequence_taken_function_t * function, void * context )
{
    rocketnet_dev_sequence_taken_function = function;
    rocketnet_dev_sequence_taken_context = context;
}

void rocketnet_dev_session_sequence_taken( uint64_t sequence )
{
    if ( rocketnet_dev_sequence_taken_function )
    {
        rocketnet_dev_sequence_taken_function( rocketnet_dev_sequence_taken_context, sequence );
    }
}

// the hash-key seed seam (sdk/rocketnet_test_seams.h): per thread, so a case
// that seeds touches no other thread's tables

static thread_local uint64_t rocketnet_dev_hash_key_seed_value;

void rocketnet_dev_set_hash_key_seed( uint64_t seed )
{
    rocketnet_dev_hash_key_seed_value = seed;
}

uint64_t rocketnet_dev_hash_key_seed( void )
{
    return rocketnet_dev_hash_key_seed_value;
}

void rocketnet_dev_seed_hash_key( uint8_t * key, size_t key_bytes, int table_kind )
{
    const uint64_t seed = rocketnet_dev_hash_key_seed_value;
    if ( seed == 0 )
    {
        return;
    }

    // BLAKE2b of the seed (little endian) and the table kind: one key per
    // seed and kind, the same on every platform

    uint8_t input[9];
    for ( int i = 0; i < 8; i++ )
    {
        input[i] = (uint8_t) ( seed >> ( 8 * i ) );
    }
    input[8] = (uint8_t) table_kind;
    crypto_generichash( key, key_bytes, input, sizeof( input ), NULL, 0 );
}
#endif // #if ROCKETNET_DEV

uint64_t rocketnet_encryption_map_allocation_bytes( int capacity )
{
    if ( capacity < 1 )
    {
        return 0;
    }

    const uint64_t n = (uint64_t) capacity;
    return rocketnet_memory_allocations( { sizeof( rocketnet_encryption_map_t ),
                                           2 * n * sizeof( uint32_t ), n * sizeof( uint32_t ), n * sizeof( uint64_t ), n * sizeof( rocketnet_address_t ),
                                           n * sizeof( rocketnet_encryption_mapping_control_t ), n * sizeof( rocketnet_encryption_mapping_t ) } );
}

struct rocketnet_encryption_map_t * rocketnet_encryption_map_create( void * context, int capacity )
{
    rocketnet_assert( capacity > 0 );

    // preserve the table family's established capacity bound. Besides keeping
    // allocation products representable, this leaves both reserved uint32_t
    // index sentinels outside the stable public-index domain.

    if ( capacity < 1 || capacity > INT_MAX / 2 )
    {
        return NULL;
    }

    struct rocketnet_encryption_map_t * map = (struct rocketnet_encryption_map_t *) rocketnet_malloc( context, sizeof( struct rocketnet_encryption_map_t ) );
    if ( !map )
    {
        return NULL;
    }

    memset( map, 0, sizeof( struct rocketnet_encryption_map_t ) );

    map->context = context;
    map->capacity = capacity;
    map->index_cells = 2 * capacity;
    map->next_generation = 1;
    randombytes_buf( map->hash_key, sizeof( map->hash_key ) );

#if ROCKETNET_DEV
    rocketnet_dev_seed_hash_key( map->hash_key, sizeof( map->hash_key ), ROCKETNET_DEV_HASH_KEY_ENCRYPTION_MAP );
    (void) rocketnet_dev_session_sequence_start();          // the seam's one read, here at create
#endif // #if ROCKETNET_DEV

    map->index = (uint32_t *) rocketnet_malloc( context, sizeof( uint32_t ) * (size_t) map->index_cells );
    map->free_indices = (uint32_t *) rocketnet_malloc( context, sizeof( uint32_t ) * (size_t) capacity );
    map->generation = (uint64_t *) rocketnet_malloc( context, sizeof( uint64_t ) * (size_t) capacity );
    map->address = (struct rocketnet_address_t *) rocketnet_malloc( context, sizeof( struct rocketnet_address_t ) * (size_t) capacity );
    map->control = (struct rocketnet_encryption_mapping_control_t *) rocketnet_malloc( context, sizeof( struct rocketnet_encryption_mapping_control_t ) * (size_t) capacity );
    map->mapping = (struct rocketnet_encryption_mapping_t *) rocketnet_malloc( context, sizeof( struct rocketnet_encryption_mapping_t ) * (size_t) capacity );

    if ( !map->index || !map->free_indices || !map->generation || !map->address || !map->control || !map->mapping )
    {
        rocketnet_free( context, map->index );
        rocketnet_free( context, map->free_indices );
        rocketnet_free( context, map->generation );
        rocketnet_free( context, map->address );
        rocketnet_free( context, map->control );
        rocketnet_free( context, map->mapping );
        rocketnet_free( context, map );
        return NULL;
    }

    for ( int i = 0; i < map->index_cells; i++ )
    {
        map->index[i] = ROCKETNET_ENCRYPTION_INDEX_EMPTY;
    }

    for ( int i = 0; i < capacity; i++ )
    {
        map->generation[i] = 0;
        map->address[i].type = ROCKETNET_ADDRESS_NONE;

        // pop returns 0, 1, ... initially while subsequent removes remain LIFO

        map->free_indices[capacity - 1 - i] = (uint32_t) i;
    }

    map->num_free = capacity;

    return map;
}

static void rocketnet_encryption_mapping_wipe_secrets( struct rocketnet_encryption_mapping_t * mapping )
{
    // the mapping's secrets, and only those: the session keys, the session
    // nonce they were derived with, and the connect token's user data, which
    // came out of the token's private part and can carry the game's secrets
    // (proofs/tla/RNDestroyWipe.tla: Remove, and Destroy for a live mapping)

    sodium_memzero( &mapping->keys, sizeof( mapping->keys ) );
    sodium_memzero( mapping->session_nonce, sizeof( mapping->session_nonce ) );
    sodium_memzero( mapping->user_data, sizeof( mapping->user_data ) );
}

void rocketnet_encryption_map_destroy( struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );

    // a removed mapping was wiped by its remove; a live one still holds its
    // secrets, and those are the only secrets here

    for ( int i = 0; i < map->capacity; i++ )
    {
        if ( map->address[i].type != ROCKETNET_ADDRESS_NONE )
        {
            rocketnet_encryption_mapping_wipe_secrets( &map->mapping[i] );
        }
    }

    rocketnet_free( map->context, map->index );
    rocketnet_free( map->context, map->free_indices );
    rocketnet_free( map->context, map->generation );
    rocketnet_free( map->context, map->address );
    rocketnet_free( map->context, map->control );
    rocketnet_free( map->context, map->mapping );
    rocketnet_free( map->context, map );
}

static uint64_t rocketnet_encryption_map_hash_value( const struct rocketnet_encryption_map_t * map,
                                                     const struct rocketnet_address_t * address )
{
    uint8_t address_bytes[ROCKETNET_ADDRESS_BYTES_IPV6];
    int address_bytes_length = rocketnet_write_address_bytes( address_bytes, address );
    rocketnet_assert( address_bytes_length > 0 );

    uint8_t hash[crypto_shorthash_BYTES];
    crypto_shorthash( hash, address_bytes, (unsigned long long) address_bytes_length, map->hash_key );

    uint64_t value;
    memcpy( &value, hash, 8 );

    return value;
}

static uint64_t rocketnet_encryption_map_hash( const struct rocketnet_encryption_map_t * map,
                                               const struct rocketnet_address_t * address )
{
    const uint64_t value = rocketnet_encryption_map_hash_value( map, address );

#if ROCKETNET_DEV
    map->test_hashes++;
#endif // #if ROCKETNET_DEV

    return value;
}

static int rocketnet_encryption_map_lookup( const struct rocketnet_encryption_map_t * map,
                                            const struct rocketnet_address_t * address,
                                            uint64_t hash,
                                            int * insertion_position )
{
    // returns the stable public slot index, or -1. insertion_position receives
    // the first empty cell for an absent key. The index has two cells per
    // mapping slot, so even at full capacity at least half its cells are
    // empty (load factor <= 0.5, as the token tables and client slots) and an
    // absent lookup stops at a nearby empty cell; index_cells is only the hard
    // bound on the loop.

    const int home = (int) ( hash % (uint64_t) map->index_cells );
    for ( int probe = 0; probe < map->index_cells; ++probe )
    {
        const int position = (int) ( ( (uint64_t) home + (uint64_t) probe ) % (uint64_t) map->index_cells );
        const uint32_t candidate = map->index[position];

#if ROCKETNET_DEV
        map->test_probes++;
#endif // #if ROCKETNET_DEV

        if ( candidate == ROCKETNET_ENCRYPTION_INDEX_EMPTY )
        {
            if ( insertion_position )
            {
                *insertion_position = position;
            }
            return -1;
        }

        if ( candidate >= (uint32_t) map->capacity )
        {
            continue;
        }

        const int index = (int) candidate;
        if ( map->address[index].type != ROCKETNET_ADDRESS_NONE &&
             rocketnet_address_equal( &map->address[index], address ) )
        {
            if ( insertion_position )
            {
                *insertion_position = position;
            }
            return index;
        }
    }

    if ( insertion_position )
    {
        *insertion_position = -1;
    }

    return -1;
}

// proofs/tla/RNOpenAddress.tla EraseStart and EraseStep (ClearLast FALSE): the hole
// clears first, then the scan moves back each entry whose home is not
// cyclically in (hole, scan]; EraseBound: it examines at most index_cells cells
static void rocketnet_encryption_map_erase_index( struct rocketnet_encryption_map_t * map, int hole )
{
    // backward-shift deletion (as in rocketnet_client_slots.cpp): clearing the
    // hole and shifting every later entry whose home is not cyclically in
    // (hole, scan] back into the hole keeps every surviving probe cluster
    // searchable and leaves no tombstone. Each scanned cell counts in the DEV
    // probe counter. The index has two cells per mapping slot, so the scan
    // meets an empty cell at the end of the hole's probe cluster; the hole
    // itself, cleared first, bounds it at index_cells.

    map->index[hole] = ROCKETNET_ENCRYPTION_INDEX_EMPTY;

    int scan = hole;
    for ( int step = 0; step < map->index_cells; ++step )
    {
        scan = scan + 1 == map->index_cells ? 0 : scan + 1;
        const uint32_t candidate = map->index[scan];

#if ROCKETNET_DEV
        map->test_probes++;
#endif // #if ROCKETNET_DEV
        if ( candidate == ROCKETNET_ENCRYPTION_INDEX_EMPTY )
        {
            break;
        }

        if ( candidate >= (uint32_t) map->capacity )
        {
            continue;
        }

        const int slot = (int) candidate;
        const int home = (int) ( rocketnet_encryption_map_hash_value( map, &map->address[slot] ) % (uint64_t) map->index_cells );
        const bool stays = hole <= scan ? ( hole < home && home <= scan )
                                        : ( hole < home || home <= scan );
        if ( stays )
        {
            continue;
        }

        map->index[hole] = candidate;
        map->index[scan] = ROCKETNET_ENCRYPTION_INDEX_EMPTY;
        hole = scan;
    }
}

int rocketnet_encryption_map_find( const struct rocketnet_encryption_map_t * map, const struct rocketnet_address_t * address )
{
    rocketnet_assert( map );
    rocketnet_assert( address );

    const uint64_t hash = rocketnet_encryption_map_hash( map, address );
    return rocketnet_encryption_map_lookup( map, address, hash, NULL );
}

int rocketnet_encryption_map_full( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return map->num_free == 0 || map->next_generation == 0;
}

// a free slot taken for a mapping of address; the caller has checked that the table is not full
static int rocketnet_encryption_map_take_slot( struct rocketnet_encryption_map_t * map, const struct rocketnet_address_t * address, rocketnet_time_t handshake_deadline )
{
    const int index = (int) map->free_indices[--map->num_free];
    rocketnet_assert( index >= 0 && index < map->capacity );

    const uint64_t generation = map->next_generation;
    map->next_generation = map->next_generation == UINT64_MAX ? 0 : map->next_generation + 1;

    map->address[index] = *address;
    map->generation[index] = generation;

    struct rocketnet_encryption_mapping_t * mapping = &map->mapping[index];
    memset( mapping, 0, sizeof( struct rocketnet_encryption_mapping_t ) );
    mapping->control = &map->control[index];
    memset( mapping->control, 0, sizeof( *mapping->control ) );
    mapping->control->client_index = -1;
    mapping->control->handshake_deadline = handshake_deadline;
    mapping->beside = -1;
    mapping->send_sequence_handshake = 1;
#if ROCKETNET_DEV
    mapping->send_sequence_session = rocketnet_dev_session_sequence_start();    // 1 unless the DEV seam moves it
#else // #if ROCKETNET_DEV
    mapping->send_sequence_session = 1;
#endif // #if ROCKETNET_DEV

    return index;
}

// proofs/tla/RNOpenAddress.tla Insert: linear probe from the home cell to the first
// empty one, wrapping at the end of the index
// proofs/tla/RNFreeStackLayout.tla TakeMap: the pop of free_indices[--num_free] and the generation that steps to the exhausted 0
int rocketnet_encryption_map_add( struct rocketnet_encryption_map_t * map,
                                  const struct rocketnet_address_t * address,
                                  rocketnet_time_t handshake_deadline )
{
    // proofs/tla/RNDestroyWipe.tla Add: inserts a live mapping, which then holds that mapping's secrets.

    rocketnet_assert( map );
    rocketnet_assert( address );

    if ( rocketnet_encryption_map_full( map ) )
    {
        return -1;
    }

    const uint64_t hash = rocketnet_encryption_map_hash( map, address );
    int index_position = -1;
    const int found = rocketnet_encryption_map_lookup( map, address, hash, &index_position );
    rocketnet_assert( found == -1 );
    if ( found != -1 || index_position < 0 )
    {
        return -1;
    }

    const int index = rocketnet_encryption_map_take_slot( map, address, handshake_deadline );
    map->index[index_position] = (uint32_t) index;

    return index;
}

int rocketnet_encryption_map_add_beside( struct rocketnet_encryption_map_t * map, int index, rocketnet_time_t handshake_deadline )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    rocketnet_assert( map->mapping[index].beside == -1 );

    if ( rocketnet_encryption_map_full( map ) || map->mapping[index].beside != -1 )
    {
        return -1;
    }

    const struct rocketnet_address_t address = map->address[index];
    const int second = rocketnet_encryption_map_take_slot( map, &address, handshake_deadline );
    map->mapping[index].beside = second;

    return second;
}

int rocketnet_encryption_map_beside( const struct rocketnet_encryption_map_t * map, int index )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    return map->mapping[index].beside;
}

struct rocketnet_encryption_mapping_t * rocketnet_encryption_map_entry( struct rocketnet_encryption_map_t * map, int index )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    return &map->mapping[index];
}

struct rocketnet_encryption_mapping_control_t * rocketnet_encryption_map_control( struct rocketnet_encryption_map_t * map, int index )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    return &map->control[index];
}

const struct rocketnet_address_t * rocketnet_encryption_map_address( const struct rocketnet_encryption_map_t * map, int index )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    return &map->address[index];
}

uint64_t rocketnet_encryption_map_owner_generation( const struct rocketnet_encryption_map_t * map, int index )
{
    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );
    return map->generation[index];
}

uint64_t rocketnet_encryption_map_next_generation( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return map->next_generation;
}

bool rocketnet_encryption_map_find_holds( const struct rocketnet_encryption_map_t * map, int index, uint64_t owner_generation, uint64_t next_generation )
{
    rocketnet_assert( map );
    if ( index < 0 )
    {
        return map->next_generation == next_generation;
    }
    rocketnet_assert( index < map->capacity );
    return map->address[index].type != ROCKETNET_ADDRESS_NONE && map->generation[index] == owner_generation;
}

// proofs/tla/RNFreeStackLayout.tla Release: only a live, generation-matched slot is pushed
static bool rocketnet_encryption_map_remove_generation( struct rocketnet_encryption_map_t * map,
                                                        uint64_t index_value, uint64_t owner_generation )
{
    if ( index_value >= (uint64_t) map->capacity )
    {
        return false;
    }

    const int index = (int) index_value;
    if ( map->address[index].type == ROCKETNET_ADDRESS_NONE || owner_generation != map->generation[index] )
    {
        return false;
    }

    const uint64_t hash = rocketnet_encryption_map_hash( map, &map->address[index] );
    int index_position = -1;
    const int found = rocketnet_encryption_map_lookup( map, &map->address[index], hash, &index_position );
    if ( found < 0 || index_position < 0 )
    {
        return false;
    }

    // of two mappings at one address the index names the first: when that one
    // leaves, its cell names the second; the second leaves without the index

    const int second = map->mapping[found].beside;
    if ( found == index && second != -1 )
    {
        map->index[index_position] = (uint32_t) second;
    }
    else if ( found == index )
    {
        rocketnet_encryption_map_erase_index( map, index_position );
    }
    else if ( second == index )
    {
        map->mapping[found].beside = -1;
    }
    else
    {
        return false;
    }

    // the secrets are wiped; the rest of the entry is unreachable once it is
    // not live, and the next add writes it whole

    rocketnet_encryption_mapping_wipe_secrets( &map->mapping[index] );
    map->address[index].type = ROCKETNET_ADDRESS_NONE;
    map->free_indices[map->num_free++] = (uint32_t) index;

    return true;
}

bool rocketnet_encryption_map_remove_owned( struct rocketnet_encryption_map_t * map,
                                            int index,
                                            uint64_t owner_generation )
{
    rocketnet_assert( map );

    if ( index < 0 || index >= map->capacity || owner_generation == 0 )
    {
        return false;
    }

    return rocketnet_encryption_map_remove_generation( map, (uint64_t) index, owner_generation );
}

void rocketnet_encryption_map_remove_current( struct rocketnet_encryption_map_t * map, int index )
{
    // proofs/tla/RNDestroyWipe.tla Remove: drops the current mapping from live and wipes its secrets.

    rocketnet_assert( map );
    rocketnet_assert( index >= 0 && index < map->capacity );
    rocketnet_assert( map->address[index].type != ROCKETNET_ADDRESS_NONE );

    const bool removed = rocketnet_encryption_map_remove_owned( map, index, map->generation[index] );
    rocketnet_assert( removed );
    (void) removed;
}

int rocketnet_encryption_map_next( const struct rocketnet_encryption_map_t * map, int * iterator )
{
    rocketnet_assert( map );
    rocketnet_assert( iterator );

    for ( int i = *iterator + 1; i < map->capacity; i++ )
    {
        if ( map->address[i].type != ROCKETNET_ADDRESS_NONE )
        {
            *iterator = i;
            return 1;
        }
    }

    return 0;
}

int rocketnet_encryption_map_num_mappings( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return map->capacity - map->num_free;
}

#if ROCKETNET_DEV
uint64_t rocketnet_encryption_map_test_hashes( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return map->test_hashes;
}

uint64_t rocketnet_encryption_map_test_probes( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return map->test_probes;
}

uint64_t rocketnet_encryption_map_test_probe_bound( const struct rocketnet_encryption_map_t * map )
{
    rocketnet_assert( map );
    return (uint64_t) map->index_cells;
}

int rocketnet_encryption_map_test_home( const struct rocketnet_encryption_map_t * map,
                                        const struct rocketnet_address_t * address )
{
    rocketnet_assert( map );
    rocketnet_assert( address );
    return (int) ( rocketnet_encryption_map_hash( map, address ) % (uint64_t) map->index_cells );
}

bool rocketnet_encryption_map_test_handle( const struct rocketnet_encryption_map_t * map, int index,
                                           struct rocketnet_encryption_map_handle_t * handle )
{
    rocketnet_assert( map );

    if ( handle == NULL || index < 0 || index >= map->capacity ||
         map->address[index].type == ROCKETNET_ADDRESS_NONE )
    {
        return false;
    }

    handle->index = (uint64_t) index;
    handle->generation = map->generation[index];

    return true;
}

bool rocketnet_encryption_map_test_remove_handle( struct rocketnet_encryption_map_t * map,
                                                  const struct rocketnet_encryption_map_handle_t * handle )
{
    rocketnet_assert( map );
    return handle != NULL && rocketnet_encryption_map_remove_generation( map, handle->index, handle->generation );
}
#endif // #if ROCKETNET_DEV
