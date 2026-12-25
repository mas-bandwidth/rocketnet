/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// gateway/deps/tlsf for the fuzz build. A connection's memory is one block to the address sanitizer, which sees nothing
// inside it. Here each piece is the system's, within the same limit for each connection, and what is never given back
// is counted.

#include "tlsf.h"

#include <map>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static const size_t Head = 16;              // before each piece: its bytes

struct Heap
{
    size_t limit, used;
    int pieces;
};

static std::map<void *, Heap> heaps;        // by the memory each was given

int fuzz_heap_pieces()
{
    int pieces = 0;
    for ( const auto & one : heaps )
    {
        pieces += one.second.pieces;
    }
    return pieces;
}

tlsf_t tlsf_create_with_pool( void * memory, size_t bytes )
{
    Heap & heap = heaps[memory];
    if ( heap.pieces )
    {
        abort();                            // the connection that had it before kept something
    }
    heap = { bytes - 8192, 0, 0 };          // about what tlsf keeps for itself
    return &heap;
}

void * tlsf_malloc( tlsf_t tlsf, size_t bytes )
{
    Heap * heap = static_cast<Heap *>( tlsf );
    if ( bytes == 0 || bytes > heap->limit || heap->used + bytes + 8 > heap->limit )
    {
        return nullptr;
    }
    uint8_t * piece = static_cast<uint8_t *>( malloc( Head + bytes ) );
    memcpy( piece, &bytes, sizeof( bytes ) );
    heap->used += bytes + 8;
    heap->pieces++;
    return piece + Head;
}

void tlsf_free( tlsf_t tlsf, void * at )
{
    if ( !at )
    {
        return;
    }
    Heap * heap = static_cast<Heap *>( tlsf );
    uint8_t * piece = static_cast<uint8_t *>( at ) - Head;
    size_t bytes;
    memcpy( &bytes, piece, sizeof( bytes ) );
    heap->used -= bytes + 8;
    heap->pieces--;
    free( piece );
}

void * tlsf_realloc( tlsf_t tlsf, void * at, size_t bytes )
{
    if ( !at )
    {
        return tlsf_malloc( tlsf, bytes );
    }
    if ( bytes == 0 )
    {
        tlsf_free( tlsf, at );
        return nullptr;
    }
    void * moved = tlsf_malloc( tlsf, bytes );
    if ( !moved )
    {
        return nullptr;
    }
    size_t before;
    memcpy( &before, static_cast<uint8_t *>( at ) - Head, sizeof( before ) );
    memcpy( moved, at, before < bytes ? before : bytes );
    tlsf_free( tlsf, at );
    return moved;
}
