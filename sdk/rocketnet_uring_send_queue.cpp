/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_uring_send_queue.h"
#include "rocketnet_layers.h"
#include "rocketnet_platform.h"
#include "rocketnet_memory.h"
#include "rocketnet_internal.h"

#include <inttypes.h>
#include <new>
#include <string.h>

// one allocation: the queues struct, the queue array, every bank's slot
// records, then every bank's frames laid end to end, bank b of queue q at
// ( q * ROCKETNET_URING_SEND_BANKS + b ) * slots * ROCKETNET_FRAME_STRIDE
// past the first: the layout proofs/tla/RNUringQueueBankLayout.tla Addr
// checks, where a pointer one byte before a bank is inside its neighbour

struct rocketnet_uring_send_queues_layout_t
{
    uint64_t queue;
    uint64_t slot;
    uint64_t data;
    uint64_t bytes;
};

static bool rocketnet_uring_send_queues_layout( int num_queues, int slots, rocketnet_uring_send_queues_layout_t * layout )
{
    const uint64_t banks = (uint64_t) num_queues * ROCKETNET_URING_SEND_BANKS;
    rocketnet_carve_t carve = { 0, false };
    rocketnet_carve( carve, 1, sizeof( struct rocketnet_uring_send_queues_t ) );
    layout->queue = rocketnet_carve( carve, (uint64_t) num_queues, sizeof( struct rocketnet_uring_send_queue_t ) );
    layout->slot = rocketnet_carve( carve, banks * (uint64_t) slots, sizeof( struct rocketnet_uring_send_slot_t ) );
    layout->data = rocketnet_carve( carve, banks * (uint64_t) slots, (uint64_t) ROCKETNET_FRAME_STRIDE, 16 );
    layout->bytes = carve.bytes;
    return !carve.failed && carve.bytes <= SIZE_MAX;
}

uint64_t rocketnet_uring_send_queues_allocation_bytes( int num_queues, int slots )
{
    if ( num_queues < 1 || num_queues > ROCKETNET_URING_SEND_MAX_QUEUES || slots < 1 || slots > ROCKETNET_URING_SEND_MAX_BANK_SLOTS )
    {
        return 0;
    }
    rocketnet_uring_send_queues_layout_t layout;
    return rocketnet_uring_send_queues_layout( num_queues, slots, &layout ) ? layout.bytes : 0;
}

struct rocketnet_uring_send_queues_t * rocketnet_uring_send_queues_create( void * context, int num_queues, int slots )
{
    if ( num_queues < 1 || num_queues > ROCKETNET_URING_SEND_MAX_QUEUES )
    {
        rocketnet_error( "io_uring send queues: %d queues is outside 1..%d", num_queues, ROCKETNET_URING_SEND_MAX_QUEUES );
        return NULL;
    }

    if ( slots < 1 || slots > ROCKETNET_URING_SEND_MAX_BANK_SLOTS )
    {
        rocketnet_error( "io_uring send queues: %d slots is outside 1..%d", slots, ROCKETNET_URING_SEND_MAX_BANK_SLOTS );
        return NULL;
    }

    rocketnet_uring_send_queues_layout_t layout;
    if ( !rocketnet_uring_send_queues_layout( num_queues, slots, &layout ) )
    {
        rocketnet_error( "io_uring send queues: the layout overflows" );
        return NULL;
    }

    uint8_t * base = (uint8_t *) rocketnet_malloc( context, (size_t) layout.bytes );
    if ( !base )
    {
        rocketnet_error( "io_uring send queues: could not allocate %" PRIu64 " bytes", layout.bytes );
        return NULL;
    }

    memset( base, 0, (size_t) layout.bytes );
    // ASan builds: poison the red zones between the carves, once the zeroing is done (sdk/rocketnet_memory.h)
    ROCKETNET_RED_ZONE_CARVE( base, rocketnet_uring_send_queues_layout( num_queues, slots, &layout ) );

    struct rocketnet_uring_send_queues_t * queues = new ( base ) rocketnet_uring_send_queues_t();
    queues->context = context;
    queues->num_queues = num_queues;
    queues->slots = slots;
    queues->packet_id.store( 0 );
    queues->refused.store( 0 );
    queues->refused_pointer.store( 0 );
    queues->queue = reinterpret_cast<struct rocketnet_uring_send_queue_t *>( base + layout.queue );
    queues->memory = base;

    struct rocketnet_uring_send_slot_t * slot = reinterpret_cast<struct rocketnet_uring_send_slot_t *>( base + layout.slot );
    uint8_t * data = base + layout.data;

    for ( int q = 0; q < num_queues; q++ )
    {
        struct rocketnet_uring_send_queue_t * queue = new ( &queues->queue[q] ) rocketnet_uring_send_queue_t();
        queue->producer = 0;
        queue->turns = 0;
        for ( int b = 0; b < ROCKETNET_URING_SEND_BANKS; b++ )
        {
            const size_t bank = (size_t) q * ROCKETNET_URING_SEND_BANKS + (size_t) b;
            queue->bank[b].num_packets.store( 0 );
            queue->bank[b].slot = slot + bank * (size_t) slots;
            queue->bank[b].data = data + bank * (size_t) slots * (size_t) ROCKETNET_FRAME_STRIDE;
        }
    }

    return queues;
}

void rocketnet_uring_send_queues_destroy( struct rocketnet_uring_send_queues_t * queues )
{
    if ( !queues )
    {
        return;
    }

    void * context = queues->context;
    void * memory = queues->memory;

    for ( int q = 0; q < queues->num_queues; q++ )
    {
        queues->queue[q].~rocketnet_uring_send_queue_t();
    }

    queues->~rocketnet_uring_send_queues_t();

    rocketnet_free( context, memory );
}

// The next slot of a transport's bank for the calling thread, or -1 when the
// bank is full. A line of threads claims ROCKETNET_FILL_SHARE slots at once
// while the bank has room to spare, and one at a time after that. A slot that
// is claimed and never used has no bytes, as an aborted one, and the worker
// passes over it. RNUringQueueBankLayout.tla has banks smaller than a share,
// which claim one at a time. Here are the steps of proofs/tla/RNFillShare.tla:
// Take from the line's share; when it is Spent, Look whether there is room to
// spare, Claim on the bank's counter, and Keep the rest for the line, or leave
// the claim and take from the share another thread put there.

static int rocketnet_uring_send_queue_claim( struct rocketnet_uring_send_queues_t * queues, struct rocketnet_uring_send_queue_t * queue, struct rocketnet_uring_send_bank_t * bank )
{
    const uint64_t slots = (uint64_t) queues->slots;
    const uint64_t spare = slots - ROCKETNET_URING_SEND_BANK_SLOTS / 2;

    struct rocketnet_fill_share_t * share = &queue->shares[rocketnet_fill_phase_line_of( rocketnet_platform_thread_id() )];
    for ( ;; )
    {
        const int64_t own = share->take();
        if ( own >= 0 )
        {
            return (int) own;
        }

        const uint64_t count = bank->num_packets.load( std::memory_order_relaxed ) < spare ? ROCKETNET_FILL_SHARE : 1;
        const uint64_t first = bank->num_packets.fetch_add( count );
        if ( first >= slots )
        {
            queues->refused.fetch_add( 1, std::memory_order_relaxed );
            return -1;
        }

        // many threads may pass spare together, so the last share is cut at the bank's end

        const uint64_t end = first + count < slots ? first + count : slots;
        for ( uint64_t i = first; i < end; i++ )
        {
            bank->slot[i].packet_bytes = 0;
        }

        if ( share->keep( (uint32_t) first, (uint32_t) ( end - first ) ) )
        {
            return (int) first;
        }
    }
}

// proofs/tla/RNUringQueueBankLayout.tla Start(t, d, ptr, pid), or
// StartFull(t, d, pid) when it returns NULL: the destination's queue
// (QueueOf), the id gid * Q + q (PidOf, IdRule "mul") and one claim on the
// producer bank's counter (ClaimCmp "ge", CounterWrap 0); a refused claim
// leaves the counter past slots until the bank is reset

uint8_t * rocketnet_uring_send_queues_start( struct rocketnet_uring_send_queues_t * queues, const struct rocketnet_address_t * to, uint64_t * packet_id )
{
    rocketnet_assert( queues );
    rocketnet_assert( to );
    rocketnet_assert( packet_id );

    const int q = rocketnet_send_queue_of( to, queues->num_queues );

    struct rocketnet_uring_send_queue_t * queue = &queues->queue[q];
    struct rocketnet_uring_send_bank_t * bank = &queue->bank[queue->producer];

    int index;
    if ( queues->slots >= ROCKETNET_URING_SEND_BANK_SLOTS )
    {
        // a transport's bank. The id comes from the slot, so no word is written by every line

        index = rocketnet_uring_send_queue_claim( queues, queue, bank );
        *packet_id = rocketnet_send_queue_packet_id( queue->turns * (uint64_t) queues->slots + (uint64_t) ( index < 0 ? 0 : index ), queues->num_queues, q );
    }
    else
    {
        *packet_id = rocketnet_send_queue_packet_id( queues->packet_id.fetch_add( 1, std::memory_order_relaxed ), queues->num_queues, q );
        index = rocketnet_send_queue_claim( bank->num_packets, queues->slots, queues->refused );
    }

    if ( index < 0 )
    {
        rocketnet_spam( "io_uring send queue %d bank full. packet dropped", q );
        return NULL;
    }

    bank->slot[index].to = *to;
    bank->slot[index].packet_bytes = 0;

    return bank->data + (size_t) index * (size_t) ROCKETNET_FRAME_STRIDE;
}

// proofs/tla/RNUringQueueBankLayout.tla Finish(t, k, w), or FinishRefused(t, k)
// when finish or abort returns false: the queue from the id (id mod Q) and
// the slot from the pointer's offset past that queue's producer bank, tested
// before the division (SlotFrom, SlotRule "check"); a pointer that names no
// slot writes nothing

static struct rocketnet_uring_send_slot_t * rocketnet_uring_send_queues_slot( struct rocketnet_uring_send_queues_t * queues, uint64_t packet_id, const uint8_t * packet_data )
{
    const int q = rocketnet_send_queue_of_packet( packet_id, queues->num_queues );

    struct rocketnet_uring_send_queue_t * queue = &queues->queue[q];
    struct rocketnet_uring_send_bank_t * bank = &queue->bank[queue->producer];

    const int index = rocketnet_send_queue_slot( packet_data - bank->data, ROCKETNET_FRAME_STRIDE, queues->slots );
    if ( index < 0 )
    {
        queues->refused_pointer.fetch_add( 1, std::memory_order_relaxed );
        return NULL;
    }

    return &bank->slot[index];
}

bool rocketnet_uring_send_queues_finish( struct rocketnet_uring_send_queues_t * queues, uint64_t packet_id, uint8_t * packet_data, int packet_bytes )
{
    rocketnet_assert( queues );
    rocketnet_assert( packet_data );
    rocketnet_assert( packet_bytes > 0 );
    rocketnet_assert( packet_bytes <= ROCKETNET_RECEIVE_CEILING );

    struct rocketnet_uring_send_slot_t * slot = rocketnet_uring_send_queues_slot( queues, packet_id, packet_data );
    if ( !slot )
    {
        return false;
    }

    slot->packet_bytes = packet_bytes;
    return true;
}

struct rocketnet_address_t * rocketnet_uring_send_queues_to( struct rocketnet_uring_send_queues_t * queues, uint64_t packet_id, const uint8_t * packet_data )
{
    rocketnet_assert( queues );
    struct rocketnet_uring_send_slot_t * slot = rocketnet_uring_send_queues_slot( queues, packet_id, packet_data );
    return slot ? &slot->to : NULL;
}

bool rocketnet_uring_send_queues_abort( struct rocketnet_uring_send_queues_t * queues, uint64_t packet_id, uint8_t * packet_data )
{
    rocketnet_assert( queues );

    if ( !packet_data )
    {
        return false;
    }

    struct rocketnet_uring_send_slot_t * slot = rocketnet_uring_send_queues_slot( queues, packet_id, packet_data );
    if ( !slot )
    {
        return false;
    }

    slot->packet_bytes = 0;
    return true;
}

// proofs/tla/RNUringQueueBankLayout.tla StagedMatches: the claimed slots of a
// producer bank are exactly the first min(counter, slots)

int rocketnet_uring_send_queues_staged( const struct rocketnet_uring_send_queues_t * queues, int queue )
{
    rocketnet_assert( queues );
    rocketnet_assert( queue >= 0 && queue < queues->num_queues );

    const struct rocketnet_uring_send_queue_t * q = &queues->queue[queue];
    const uint64_t num = q->bank[q->producer].num_packets.load( std::memory_order_acquire );
    return num < (uint64_t) queues->slots ? (int) num : queues->slots;
}

// the one step of Flush: the queue's producer moves to bank next, whose counter
// is reset before any fill sees it. ROCKETNET_URING_SEND_QUEUE_PLANT is the
// trace check's plant (proofs/tla/README-TraceCheck.md): only
// tests/tla_trace_bank.cpp in the plant build defines it, and its traces must
// fail TraceConsistent

void rocketnet_uring_send_queues_turn_to( struct rocketnet_uring_send_queues_t * queues, int queue_index, int next )
{
    rocketnet_assert( queues );
    rocketnet_assert( queue_index >= 0 && queue_index < queues->num_queues );
    rocketnet_assert( next >= 0 && next < ROCKETNET_URING_SEND_BANKS );

    struct rocketnet_uring_send_queue_t * queue = &queues->queue[queue_index];
#if !defined( ROCKETNET_URING_SEND_QUEUE_PLANT )
    queue->bank[next].num_packets.store( 0, std::memory_order_relaxed );
#endif // #if !defined( ROCKETNET_URING_SEND_QUEUE_PLANT )
    for ( struct rocketnet_fill_share_t & share : queue->shares )
    {
        share.word.store( 0, std::memory_order_relaxed );
    }
    queue->turns++;
    queue->producer = next;
}

// proofs/tla/RNUringQueueBankLayout.tla Flush(n), n the queues it returns:
// every queue that staged turns its producer over to its next bank in turn

int rocketnet_uring_send_queues_turn( struct rocketnet_uring_send_queues_t * queues )
{
    rocketnet_assert( queues );

    int turned = 0;
    for ( int q = 0; q < queues->num_queues; q++ )
    {
        struct rocketnet_uring_send_queue_t * queue = &queues->queue[q];
        if ( queue->bank[queue->producer].num_packets.load( std::memory_order_acquire ) == 0 )
        {
            continue;
        }

        rocketnet_uring_send_queues_turn_to( queues, q, ( queue->producer + 1 ) % ROCKETNET_URING_SEND_BANKS );
        turned++;
    }

    return turned;
}
