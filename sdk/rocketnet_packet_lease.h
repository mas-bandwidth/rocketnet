/* RocketNet. Copyright 2026 Más Bandwidth LLC. AGPL-3.0-or-later or MBSL-1.0. See LICENSE and MBSL.md. */
#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_PACKET_LEASE_H
#define ROCKETNET_SDK_ROCKETNET_PACKET_LEASE_H

#include "rocketnet_internal.h"
#include "rocketnet_fill_phase.h"
#include "rocketnet_platform.h"
#include <atomic>

// Process-wide, non-repeating packet tickets. Zero means exhausted.
uint64_t rocketnet_next_packet_lease_id();

// The attempts of a fill, counted for insert (proofs/tla/RNPacketLease.tla
// IUsed): one more counted, false past limit. This one is for a table one
// thread fills at a time.

struct rocketnet_lease_attempts_t
{
    std::atomic<uint64_t> used{ 0 };

    bool count( uint64_t limit )
    {
        return used.fetch_add( 1, std::memory_order_relaxed ) < limit;
    }

    void reset()
    {
        used.store( 0, std::memory_order_relaxed );
    }
};

// And this one for a table many game threads fill together: each line of
// threads counts a share at a time while there is room to spare, and one at a
// time after that, so a lease writes no counter that every line writes. It never
// lets more than limit through. What a line has left when the fill ends was
// counted and not used.

#if defined( _MSC_VER )
#pragma warning( push )
#pragma warning( disable : 4324 )     // the shares are cache-line aligned; the padding is the point
#endif // #if defined( _MSC_VER )
struct rocketnet_lease_attempts_by_line_t
{
    std::atomic<uint64_t> used{ 0 };
    rocketnet_fill_share_t shares[ROCKETNET_FILL_PHASE_FILL_LINES];

    bool count( uint64_t limit )
    {
        rocketnet_fill_share_t & share = shares[rocketnet_fill_phase_line_of( rocketnet_platform_thread_id() )];
        if ( share.take() >= 0 )
        {
            return true;
        }

        constexpr uint64_t margin = 2 * (uint64_t) ROCKETNET_FILL_SHARE;
        const uint64_t spare = limit > margin ? limit - margin : 0;
        if ( used.load( std::memory_order_relaxed ) < spare )
        {
            const uint64_t first = used.fetch_add( ROCKETNET_FILL_SHARE, std::memory_order_relaxed );
            if ( first + ROCKETNET_FILL_SHARE <= limit )
            {
                (void) share.keep( (uint32_t) first, ROCKETNET_FILL_SHARE );
                return true;
            }
        }

        return used.fetch_add( 1, std::memory_order_relaxed ) < limit;
    }

    // the main thread, with the game threads joined

    void reset()
    {
        used.store( 0, std::memory_order_relaxed );
        for ( rocketnet_fill_share_t & share : shares )
        {
            share.word.store( 0, std::memory_order_relaxed );
        }
    }
};
#if defined( _MSC_VER )
#pragma warning( pop )
#endif // #if defined( _MSC_VER )

// Contexts remain convenient caller-owned views. This table owns the metadata
// used by finish/abort. Slots are immutable during a fill; consuming a copied
// context succeeds once. Only the joined main thread advances the epoch.
// The table is modelled with its own state word, probe arithmetic and epoch limit in
// proofs/tla/RNPacketLease.tla (README-RNPacketLease.md).
template <size_t Capacity, typename Attempts = rocketnet_lease_attempts_t> struct rocketnet_packet_leases_t
{
    static_assert( ( Capacity & ( Capacity - 1 ) ) == 0, "lease table must be a power of two" );

    // The context fields are atomic and accessed relaxed. The state word's
    // release store and acquire load order insert's stores before resolve's
    // loads, but retired() also reads an entry of an earlier epoch that a
    // concurrent insert may claim and rewrite, and only atomic fields keep that
    // overlap free of a data race (Boehm's seqlock reader). Relaxed loads and
    // stores compile to the plain instructions. backend_id stays plain: only
    // resolve reads it, from an entry of the current epoch, which no insert
    // rewrites.
    struct alignas( 64 ) entry_t
    {
        std::atomic<uint64_t> state{ 0 };
        std::atomic<uint8_t *> frame{ NULL };
        std::atomic<uint64_t> packet_id{ 0 };
        std::atomic<uint64_t> sequence{ 0 };
        uint64_t backend_id = 0;
        std::atomic<int> payload_index{ 0 };
        std::atomic<int> payload_capacity{ 0 };
        std::atomic<int> client_index{ 0 };
        // the rest of the cache line, explicit so the compiler adds no padding
        uint8_t padding[64 - 4 * sizeof( std::atomic<uint64_t> ) - sizeof( uint64_t ) - 3 * sizeof( std::atomic<int> )];

        void store( const rocketnet_packet_context_t & context )
        {
            frame.store( context.frame, std::memory_order_relaxed );
            packet_id.store( context.packet_id, std::memory_order_relaxed );
            sequence.store( context.sequence, std::memory_order_relaxed );
            payload_index.store( context.payload_index, std::memory_order_relaxed );
            payload_capacity.store( context.payload_capacity, std::memory_order_relaxed );
            client_index.store( context.client_index, std::memory_order_relaxed );
        }

        rocketnet_packet_context_t load() const
        {
            rocketnet_packet_context_t context{};
            context.frame = frame.load( std::memory_order_relaxed );
            context.packet_id = packet_id.load( std::memory_order_relaxed );
            context.sequence = sequence.load( std::memory_order_relaxed );
            context.payload_index = payload_index.load( std::memory_order_relaxed );
            context.payload_capacity = payload_capacity.load( std::memory_order_relaxed );
            context.client_index = client_index.load( std::memory_order_relaxed );
            return context;
        }
    };

    static_assert( sizeof( std::atomic<uint8_t *> ) == sizeof( std::atomic<uint64_t> ), "the padding counts the frame as eight bytes" );
    static_assert( offsetof( entry_t, padding ) + sizeof( entry_t::padding ) == 64, "the entry's members leave no implicit padding" );
    static_assert( sizeof( entry_t ) == 64 && alignof( entry_t ) == 64, "one lease entry per cache line" );

    entry_t entries[Capacity];
    Attempts attempts;
    uint64_t epoch = 1;

    static size_t hash( const uint8_t * frame )
    {
        uint64_t value = (uintptr_t) frame;
        value ^= value >> 33;
        value *= UINT64_C( 0xff51afd7ed558ccd );
        value ^= value >> 33;

        return (size_t) value & ( Capacity - 1 );
    }

    bool insert( rocketnet_packet_context_t & context )
    {
        // proofs/tla/RNPacketLease.tla StartInsert and IUsed: an attempt is counted in used
        // and refused at Capacity / 2 (MCRNPacketLeaseBrokenUsedOffByOne.cfg is one more).
        // The loop below waits on no other thread: it ends within Capacity probes
        // (MCRNPacketLeaseInsertWaitFree.cfg).

        if ( !epoch || !attempts.count( Capacity / 2 ) )
        {
            return false;
        }

        // proofs/tla/RNPacketLease.tla ITicket: a ticket, then the probe from the frame's hash.

        const uint64_t ticket = rocketnet_next_packet_lease_id();
        if ( !ticket )
        {
            return false;
        }

        const uint64_t writing = ( epoch << 2 ) | 1;
        size_t slot = hash( context.frame );
        for ( size_t probe = 0; probe < Capacity; ++probe, slot = ( slot + 1 ) & ( Capacity - 1 ) )
        {
            auto & entry = entries[slot];

            // proofs/tla/RNPacketLease.tla ILoad: an entry of the current epoch is skipped.

            uint64_t state = entry.state.load( std::memory_order_acquire );
            if ( ( state >> 2 ) == epoch )
            {
                continue;
            }

            // proofs/tla/RNPacketLease.tla ICas: the claim is a compare-and-swap; a lost race
            // continues the probe (MCRNPacketLeaseBrokenNoCas.cfg).

            if ( !entry.state.compare_exchange_strong( state, writing, std::memory_order_acq_rel ) )
            {
                continue;
            }

            // proofs/tla/RNPacketLease.tla IWrite: the fields are written in any order while
            // the state is writing, and IPublish: the release store of active publishes them.
            // Nothing between the claim and the store waits or can fail.

            entry.backend_id = context.packet_id;
            context.packet_id = ticket;
            entry.store( context );
            entry.state.store( ( epoch << 2 ) | 2, std::memory_order_release );

            return true;
        }

        return false;
    }

    bool resolve( const rocketnet_packet_context_t & supplied, rocketnet_packet_context_t & trusted, uint64_t & backend_id, bool consume )
    {
        // proofs/tla/RNPacketLease.tla StartResolve: probe from the supplied frame's hash.

        if ( !epoch || !supplied.frame )
        {
            return false;
        }

        size_t slot = hash( supplied.frame );
        for ( size_t probe = 0; probe < Capacity; ++probe, slot = ( slot + 1 ) & ( Capacity - 1 ) )
        {
            auto & entry = entries[slot];

            // proofs/tla/RNPacketLease.tla RLoad: an entry of another epoch ends the chain.

            uint64_t state = entry.state.load( std::memory_order_acquire );
            if ( ( state >> 2 ) != epoch )
            {
                return false;
            }

            // proofs/tla/RNPacketLease.tla RLoad (OnWriting = "skip"): an entry in the writing
            // phase belongs to an insert that has not returned, so it is never the lease a
            // supplied context names. Continue the probe past it: waiting for its writer
            // is unbounded when that writer is preempted (MCRNPacketLeaseBrokenSpinPausedWriter.cfg,
            // the reversed witness), and the skip waits on no thread
            // (MCRNPacketLeaseSkipWriting.cfg). Reading its fields would be a data race:
            // MCRNPacketLeaseBrokenReadWhileWriting.cfg.

            if ( ( state & 3 ) == 1 )
            {
                continue;
            }

            // proofs/tla/RNPacketLease.tla RCmp: a frame or ticket mismatch continues the
            // probe; any other field mismatch refuses.

            if ( entry.frame.load( std::memory_order_relaxed ) != supplied.frame ||
                 entry.packet_id.load( std::memory_order_relaxed ) != supplied.packet_id )
            {
                continue;
            }

            const rocketnet_packet_context_t owned = entry.load();

            if ( owned.sequence != supplied.sequence ||
                 owned.client_index != supplied.client_index || owned.payload_index != supplied.payload_index ||
                 owned.payload_capacity != supplied.payload_capacity )
            {
                return false;
            }

            // proofs/tla/RNPacketLease.tla RCommit: take swaps active to consumed, so a lease is
            // consumed once (MCRNPacketLeaseBrokenConsumeNoCas.cfg); resolve only tests it.

            uint64_t active = ( epoch << 2 ) | 2;
            if ( consume ? !entry.state.compare_exchange_strong( active, ( epoch << 2 ) | 3, std::memory_order_acq_rel ) : state != active )
            {
                return false;
            }

            trusted = owned;
            backend_id = entry.backend_id;

            return true;
        }

        return false;
    }

    bool take( const rocketnet_packet_context_t & supplied, rocketnet_packet_context_t & trusted, uint64_t & backend_id )
    {
        return resolve( supplied, trusted, backend_id, true );
    }

    // A lease insert placed and a later reset retired, still unmodified.
    // reset bumps the epoch and leaves the entry in place, so finish can tell
    // that miss from a context that was never leased, already consumed, or
    // modified. Does not consume the entry.
    bool retired( const rocketnet_packet_context_t & supplied )
    {
        // proofs/tla/RNPacketLease.tla StartRetired and TLoad: scan from the frame's hash for
        // an entry of an earlier epoch still active. TRead reads that entry's fields, and a
        // concurrent insert may claim and rewrite the same entry (it is of an earlier
        // epoch): the read can overlap that writer's stores. This is Boehm's seqlock
        // reader: the fields are atomic, read relaxed, so the overlap is no data race
        // (MCRNPacketLeaseBrokenRetiredPlainFields.cfg is the plain-field read), and
        // TValidate reads the state again with a read-don't-modify-write (fetch_add of 0,
        // release), whose release keeps the field reads before it: a writer that claimed
        // the entry before the reread is seen in it, and one that claims it after reads
        // this reader's release and so follows the field reads. A changed state (st #
        // seen) means the entry was rewritten, so the fields are dropped and the probe
        // continues. Without the reread a rewritten entry could be read as torn and
        // accepted for a changed copy (MCRNPacketLeaseBrokenRetiredTorn.cfg); with both,
        // MCRNPacketLeaseRetired.cfg holds every invariant. This path is reached only
        // after take refused, which is caller misuse.

        if ( !epoch || !supplied.frame || !supplied.packet_id )
        {
            return false;
        }

        size_t slot = hash( supplied.frame );
        for ( size_t probe = 0; probe < Capacity; ++probe, slot = ( slot + 1 ) & ( Capacity - 1 ) )
        {
            auto & entry = entries[slot];
            const uint64_t state = entry.state.load( std::memory_order_acquire );
            const uint64_t entry_epoch = state >> 2;
            if ( entry_epoch == 0 )
            {
                return false;
            }

            if ( entry_epoch == epoch || ( state & 3 ) != 2 )
            {
                continue;
            }

            const rocketnet_packet_context_t owned = entry.load();
            const bool match = owned.frame == supplied.frame && owned.packet_id == supplied.packet_id &&
                               owned.sequence == supplied.sequence && owned.client_index == supplied.client_index &&
                               owned.payload_index == supplied.payload_index && owned.payload_capacity == supplied.payload_capacity;

            if ( entry.state.fetch_add( 0, std::memory_order_release ) != state )
            {
                continue;
            }

            if ( match )
            {
                return true;
            }
        }

        return false;
    }

    // proofs/tla/RNPacketLease.tla Reset: the joined main thread bumps the epoch, which stops at
    // UINT64_MAX >> 2 and then is 0 so the shifted state word never wraps
    // (MCRNPacketLeaseBrokenEpochUnlimited.cfg, MCRNPacketLeaseBrokenNoEpochBump.cfg).
    void reset()
    {
        epoch = epoch && epoch < ( UINT64_MAX >> 2 ) ? epoch + 1 : 0;
        attempts.reset();
    }
};

#endif // ROCKETNET_SDK_ROCKETNET_PACKET_LEASE_H
