/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// Server transport packet lease reset contract (proofs/tla/RNDriverSendStaging.tla):
// finishing a packet after its lease was reset by send_packets, update or stop
// is caller misuse: rocketnet_server_transport_finish_packet refuses with 0 in
// every build, counts one api_misuse, logs the reason, and does not hit
// rocketnet_assert(false). No real time, sockets or threads.

#include "test_unit_registry.h"
#include "unit_shutdown.h"
#include "../sdk/rocketnet.h"
#include "rocketnet_internal.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_counters.h"
#include "rocketnet_driver.h"
#include "rocketnet_layers.h"
#include "rocketnet_packet_lease.h"
#include <atomic>

#include <stdio.h>
#include <string.h>
#include "rocketnet_config.h"
#include "loopback_hub.h"

#define check rocketnet_unit_check

#define LEASE_TEST_PROTOCOL 0x7A11EA5E5B000001ULL
#define LEASE_TEST_EPOCH    1700000000ULL

static int g_lease_test_asserts = 0;
static void lease_test_assert_hook( const char * condition, const char * function, const char * file, int line )
{
    fprintf( stderr, "assert failed: ( %s ), function %s, file %s, line %d\n", condition, function, file, line );
    fflush( stderr );
    g_lease_test_asserts++;
}

struct lease_assert_scope_t
{
    rocketnet_assert_function_t saved;

    lease_assert_scope_t()
    {
        saved = rn_assert_function;
        g_lease_test_asserts = 0;
        rocketnet_assert_function( lease_test_assert_hook );
    }

    ~lease_assert_scope_t()
    {
        rocketnet_assert_function( saved );
    }
};

struct lease_world_t
{
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    rocketnet_server_transport_t * server;
    rocketnet_client_transport_io_t client_io;
    rocketnet_client_protocol_t client;
    rocketnet_counters_t client_counters;
    uint8_t last_rx_payload[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
    int last_rx_payload_bytes;
    double time;
};

static void lease_world_pump( lease_world_t * world, double dt = 0.01 )
{
    uint8_t pkt[ROCKETNET_RECEIVE_CEILING];
    int pkt_bytes = 0;
    rocketnet_client_protocol_update( &world->client, world->time, pkt, &pkt_bytes );
    if ( pkt_bytes > 0 )
    {
        world->client_io.operations->send( world->client_io.instance, &world->client.server_address, pkt, pkt_bytes );
    }

    rocketnet_server_transport_update( world->server, world->time );
    rocketnet_server_transport_send_packets( world->server );

    rocketnet_address_t from;
    while ( ( pkt_bytes = world->client_io.operations->receive( world->client_io.instance, &from, pkt, sizeof( pkt ) ) ) > 0 )
    {
        uint8_t payload[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int payload_bytes = 0;
        if ( rocketnet_client_protocol_process_packet( &world->client, pkt, pkt_bytes, world->time,
                                                       payload, sizeof( payload ), &payload_bytes ) &&
             payload_bytes > 0 )
        {
            memcpy( world->last_rx_payload, payload, (size_t) payload_bytes );
            world->last_rx_payload_bytes = payload_bytes;
        }
    }

    world->time += dt;
}

static int lease_world_create( lease_world_t * world, uint8_t seed_tag )
{
    memset( world, 0, sizeof( *world ) );
    rocketnet_quiet( 1 );
    world->time = 1000.0;

    uint8_t seed[32];
    for ( int i = 0; i < 32; i++ )
    {
        seed[i] = (uint8_t) ( seed_tag ^ i );
    }
    memcpy( world->server_key, seed, sizeof( world->server_key ) );

    rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_default_config_current( &server_config );
    server_config.protocol_id = LEASE_TEST_PROTOCOL;
    server_config.max_clients = 2;
    server_config.token_epoch_unix_seconds = LEASE_TEST_EPOCH;
    memset( server_config.packet_filter, 0x5A, sizeof( server_config.packet_filter ) );
    memcpy( server_config.server_key, world->server_key, sizeof( server_config.server_key ) );
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", "loopback" );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    int status = ROCKETNET_STATUS_OK;
    world->server = rocketnet_server_transport_create_current_internal( NULL, "127.0.0.1:0", &server_config, world->time, &status );
    check( world->server != NULL );
    check( status == ROCKETNET_STATUS_OK );

    char address[64];
    snprintf( address, sizeof( address ), "127.0.0.1:%d", rocketnet_server_transport_port( world->server ) );
    const char * addresses[] = { address };
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    const uint64_t now_ts = LEASE_TEST_EPOCH + (uint64_t) world->time;
    check( rocketnet_write_production_connect_token( world->server_key,
                                                     LEASE_TEST_PROTOCOL, addresses, 1, 0x1EA5E01ULL,
                                                     now_ts, now_ts + 300, 30, NULL,
                                                     token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    const rocketnet_transport_definition_t * loopback_def = rocketnet_transport_definition( ROCKETNET_TRANSPORT_LOOPBACK );
    check( loopback_def != NULL && loopback_def->backend != NULL && loopback_def->backend->client != NULL );

    rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config_current( &client_config );
    memset( client_config.packet_filter, 0x5A, sizeof( client_config.packet_filter ) );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", "loopback" );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    rocketnet_client_transport_io_config_t io_config = { "loopback", &client_config, NULL };
    rocketnet_address_t client_bind;
    check( rocketnet_address_parse( &client_bind, "127.0.0.1:0" ) );
    check( rocketnet_client_transport_io_open( loopback_def->backend->client, NULL, &io_config, &client_bind, &world->client_io ) );

    rocketnet_client_protocol_init( &world->client, &world->client_counters );
    memcpy( world->client.packet_filter, server_config.packet_filter, ROCKETNET_FILTER_VALUE_BYTES );

    check( rocketnet_client_protocol_connect( &world->client, token, world->time, now_ts ) != 0 );

    for ( int i = 0; i < 400; i++ )
    {
        if ( world->client.state == ROCKETNET_CLIENT_STATE_CONNECTED &&
             world->client.client_index >= 0 &&
             rocketnet_server_transport_is_client_connected( world->server, world->client.client_index ) )
        {
            break;
        }
        lease_world_pump( world );
    }
    check( world->client.state == ROCKETNET_CLIENT_STATE_CONNECTED );
    const int slot = world->client.client_index;
    check( slot >= 0 );
    check( rocketnet_server_transport_is_client_connected( world->server, slot ) != 0 );
    return slot;
}

static void lease_world_destroy( lease_world_t * world )
{
    rocketnet_client_transport_io_close( &world->client_io );
    rn_test_server_transport_stop_and_destroy( world->server );
}

// 1. A packet started before a send flush (send_packets or update) and finished
//    after it is refused as caller misuse: finish returns 0, increments
//    api_misuses, and never triggers rocketnet_assert(false). A subsequent
//    valid start and finish still delivers.
static void test_server_transport_finish_after_flush()
{
    lease_world_t world;
    const int slot = lease_world_create( &world, 0x61 );
    rocketnet_server_transport_t * server = world.server;

    {
        lease_assert_scope_t scope;

        // 1a. Start a packet, flush via send_packets (which resets packet_leases),
        //     then finish the stale context: returns 0, counts api_misuse, no assert.
        rocketnet_packet_context_t ctx_a;
        uint8_t * frame_a = rocketnet_server_transport_start_packet( server, slot, 16, &ctx_a );
        check( frame_a != NULL );
        memset( frame_a, 0xAA, 16 );

        rocketnet_server_transport_send_packets( server );

        const uint64_t misuses_before_a = rocketnet_api_misuse_count();
        check( rocketnet_server_transport_finish_packet( server, &ctx_a, 16 ) == 0 );
        check( g_lease_test_asserts == 0 );
        check( rocketnet_api_misuse_count() == misuses_before_a + 1 );

        // 1b. Start a packet, flush via update (which also resets packet_leases),
        //     then finish the stale context: returns 0, counts api_misuse, no assert.
        rocketnet_packet_context_t ctx_b;
        uint8_t * frame_b = rocketnet_server_transport_start_packet( server, slot, 16, &ctx_b );
        check( frame_b != NULL );
        memset( frame_b, 0xBB, 16 );

        world.time += 0.01;
        rocketnet_server_transport_update( server, world.time );

        const uint64_t misuses_before_b = rocketnet_api_misuse_count();
        check( rocketnet_server_transport_finish_packet( server, &ctx_b, 16 ) == 0 );
        check( g_lease_test_asserts == 0 );
        check( rocketnet_api_misuse_count() == misuses_before_b + 1 );

        // 1c. A subsequent valid start and finish succeeds and delivers.
        world.last_rx_payload_bytes = 0;
        rocketnet_packet_context_t ctx_ok;
        uint8_t * frame_ok = rocketnet_server_transport_start_packet( server, slot, 16, &ctx_ok );
        check( frame_ok != NULL );
        memset( frame_ok, 0xCC, 16 );
        const int wire_bytes = rocketnet_server_transport_finish_packet( server, &ctx_ok, 16 );
        check( wire_bytes > 0 );
        check( g_lease_test_asserts == 0 );
        rocketnet_server_transport_send_packets( server );

        for ( int step = 0; step < 20 && world.last_rx_payload_bytes == 0; step++ )
        {
            lease_world_pump( &world );
        }
        check( world.last_rx_payload_bytes == 16 && world.last_rx_payload[0] == 0xCC && world.last_rx_payload[15] == 0xCC );

        // 1d. A lease already consumed by finish_packet or abort_packet is in
        //     state 3, not an active lease retired by reset: after a later
        //     reset (send_packets or update), finishing a saved copy of that
        //     context must NOT be treated as retired(), counts one api_misuse
        //     like any other misuse, and must assert in assert-enabled builds.
        rocketnet_packet_context_t ctx_fin;
        uint8_t * frame_fin = rocketnet_server_transport_start_packet( server, slot, 16, &ctx_fin );
        check( frame_fin != NULL );
        memset( frame_fin, 0xCE, 16 );
        rocketnet_packet_context_t saved_fin = ctx_fin;
        check( rocketnet_server_transport_finish_packet( server, &ctx_fin, 16 ) > 0 );
        check( g_lease_test_asserts == 0 );
        rocketnet_server_transport_send_packets( server );
        const uint64_t misuses_before_fin = rocketnet_api_misuse_count();
        check( rocketnet_server_transport_finish_packet( server, &saved_fin, 16 ) == 0 );
        check( saved_fin.frame == NULL );
        check( rocketnet_api_misuse_count() == misuses_before_fin + 1 );
#if ROCKETNET_ASSERTS
        check( g_lease_test_asserts == 1 );
#else
        check( g_lease_test_asserts == 0 );
#endif
        g_lease_test_asserts = 0;

        rocketnet_packet_context_t ctx_abt;
        uint8_t * frame_abt = rocketnet_server_transport_start_packet( server, slot, 16, &ctx_abt );
        check( frame_abt != NULL );
        rocketnet_packet_context_t saved_abt = ctx_abt;
        rocketnet_server_transport_abort_packet( server, &ctx_abt );
        check( g_lease_test_asserts == 0 );
        rocketnet_server_transport_send_packets( server );
        const uint64_t misuses_before_abt = rocketnet_api_misuse_count();
        check( rocketnet_server_transport_finish_packet( server, &saved_abt, 16 ) == 0 );
        check( saved_abt.frame == NULL );
        check( rocketnet_api_misuse_count() == misuses_before_abt + 1 );
#if ROCKETNET_ASSERTS
        check( g_lease_test_asserts == 1 );
#else
        check( g_lease_test_asserts == 0 );
#endif
        g_lease_test_asserts = 0;
    }

    lease_world_destroy( &world );
}
REGISTER_UNIT_TEST( test_server_transport_finish_after_flush );

// 2. A packet started before rocketnet_server_transport_stop and finished after
//    it is refused as caller misuse: finish returns 0, increments api_misuses,
//    and never triggers rocketnet_assert(false).
static void test_server_transport_finish_after_stop()
{
    lease_world_t world;
    const int slot = lease_world_create( &world, 0x62 );
    rocketnet_server_transport_t * server = world.server;

    {
        lease_assert_scope_t scope;

        rocketnet_packet_context_t ctx;
        uint8_t * frame = rocketnet_server_transport_start_packet( server, slot, 16, &ctx );
        check( frame != NULL );
        memset( frame, 0xDD, 16 );

        rocketnet_server_transport_stop( server );
        check( rocketnet_server_transport_stopped( server ) );

        const uint64_t misuses_before = rocketnet_api_misuse_count();
        check( rocketnet_server_transport_finish_packet( server, &ctx, 16 ) == 0 );
        check( g_lease_test_asserts == 0 );
        check( rocketnet_api_misuse_count() == misuses_before + 1 );
    }

    lease_world_destroy( &world );
}
REGISTER_UNIT_TEST( test_server_transport_finish_after_stop );

// 3. start_packet returns the payload, not the frame: the pointer is the
//    payload the lease's own view names (frame + payload_index, the same as
//    packet_payload hands back), 16-aligned, with payload_capacity bytes
//    behind it. A payload written there to its full capacity arrives byte for
//    byte; a caller who wrote at the frame instead would overwrite the wire
//    header and the receiver would see neither the bytes nor the length.
static void test_server_transport_start_returns_payload()
{
    lease_world_t world;
    const int slot = lease_world_create( &world, 0x63 );
    rocketnet_server_transport_t * server = world.server;

    {
        lease_assert_scope_t scope;

        rocketnet_packet_context_t ctx;
        uint8_t * payload = rocketnet_server_transport_start_packet( server, slot, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &ctx );
        check( payload != NULL );
        check( payload == ctx.frame + ctx.payload_index );
        check( payload != ctx.frame );
        check( ( (uintptr_t) payload & 15 ) == 0 );
        check( ctx.payload_capacity >= ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );

        int view_capacity = 0;
        check( rocketnet_server_transport_packet_payload( server, &ctx, &view_capacity ) == payload );
        check( view_capacity == ctx.payload_capacity );

        const int bytes = ROCKETNET_MAX_PACKET_PAYLOAD_BYTES;
        for ( int i = 0; i < bytes; i++ )
        {
            payload[i] = (uint8_t) ( i * 7 + 3 );
        }

        world.last_rx_payload_bytes = 0;
        check( rocketnet_server_transport_finish_packet( server, &ctx, bytes ) > 0 );
        rocketnet_server_transport_send_packets( server );
        for ( int step = 0; step < 20 && world.last_rx_payload_bytes == 0; step++ )
        {
            lease_world_pump( &world );
        }

        check( world.last_rx_payload_bytes == bytes );
        bool same = world.last_rx_payload_bytes == bytes;
        for ( int i = 0; same && i < bytes; i++ )
        {
            same = world.last_rx_payload[i] == (uint8_t) ( i * 7 + 3 );
        }
        check( same );
        check( g_lease_test_asserts == 0 );
    }

    lease_world_destroy( &world );
}
REGISTER_UNIT_TEST( test_server_transport_start_returns_payload );

// bug: resolve and take skip an entry in the writing phase instead of waiting on its writer
// (proofs/tla/RNPacketLease.tla RLoad, MCRNPacketLeaseSkipWriting.cfg; the wait is
// MCRNPacketLeaseBrokenSpinPausedWriter.cfg). Two frames share one probe chain, both are
// inserted, and the first entry is put in the writing phase by hand with no writer. The
// pre-fix code hangs on the take of the second lease: it spins on an entry no thread will
// ever finish. The failing form is therefore a hang, not a red check. No threads, no real time.
static void test_packet_lease_resolve_skips_writing_entry()
{
    rocketnet_packet_leases_t<8> leases{};
    uint8_t frames[512]{};

    int second = -1;
    for ( int i = 16; i < 512 && second < 0; i += 16 )
    {
        if ( decltype( leases )::hash( frames + i ) == decltype( leases )::hash( frames ) )
        {
            second = i;
        }
    }

    check( second > 0 );

    rocketnet_packet_context_t first_context{}, second_context{};
    first_context.frame = frames;
    first_context.packet_id = 77;
    first_context.payload_capacity = 64;
    second_context.frame = frames + second;
    second_context.packet_id = 78;
    second_context.payload_capacity = 32;

    check( leases.insert( first_context ) );
    check( leases.insert( second_context ) );

    const size_t home = decltype( leases )::hash( frames );
    const uint64_t active = ( leases.epoch << 2 ) | 2;
    const uint64_t writing = ( leases.epoch << 2 ) | 1;
    check( leases.entries[home].state.load() == active );
    leases.entries[home].state.store( writing, std::memory_order_release );

    rocketnet_packet_context_t trusted{};
    uint64_t backend = 0;
    check( leases.resolve( second_context, trusted, backend, false ) );
    check( trusted.frame == frames + second && trusted.payload_capacity == 32 );
    check( leases.take( second_context, trusted, backend ) );
    check( trusted.frame == frames + second );
    check( !leases.take( second_context, trusted, backend ) );
    check( leases.entries[home].state.load() == writing );

    leases.entries[home].state.store( active, std::memory_order_release );
    check( leases.take( first_context, trusted, backend ) );
    check( trusted.frame == frames && trusted.payload_capacity == 64 );
}
REGISTER_UNIT_TEST( test_packet_lease_resolve_skips_writing_entry );

// bug: retired rereads the state after reading the fields and drops a rewritten entry
// (proofs/tla/RNPacketLease.tla TValidate, MCRNPacketLeaseRetired.cfg; the race is
// MCRNPacketLeaseBrokenRetiredRace.cfg and the torn answer MCRNPacketLeaseBrokenRetiredTorn.cfg). The race
// itself is an interleaving inside one call, which a single thread cannot reach: the model
// case and its reversed witnesses prove the fix, and test_lifecycle.cpp
// check_packet_lease_retired_race drives it on two threads under tsan. This test pins the outcomes a
// single thread can reach: an unconsumed lease is retired by the reset, and the entry once an
// insert has claimed it (state writing of the new epoch, one field changed) answers false for
// the old copy and for a copy changed to match. Not a fail-before test: the old code also
// answers false here, because it sees the new epoch on its first load. No threads, no real time.
static void test_packet_lease_retired_rewritten_entry()
{
    rocketnet_packet_leases_t<8> leases{};
    uint8_t frame[128]{};
    rocketnet_packet_context_t context{};
    context.frame = frame;
    context.packet_id = 77;
    context.sequence = 100;
    context.client_index = 2;
    context.payload_index = 32;
    context.payload_capacity = 64;

    check( leases.insert( context ) );

    rocketnet_packet_context_t original = context;
    check( !leases.retired( original ) );

    leases.reset();
    check( leases.retired( original ) );

    const size_t home = decltype( leases )::hash( frame );
    leases.entries[home].state.store( ( leases.epoch << 2 ) | 1, std::memory_order_release );
    leases.entries[home].sequence.store( 7, std::memory_order_relaxed );

    rocketnet_packet_context_t changed = original;
    changed.sequence = 7;
    check( !leases.retired( original ) );
    check( !leases.retired( changed ) );
}
REGISTER_UNIT_TEST( test_packet_lease_retired_rewritten_entry );

// the count of attempts moves a share at a time while the table has room, still
// refuses at exactly half the table, starts again after a reset, and every
// lease has a ticket of its own (proofs/tla/RNPacketLease.tla IUsed, ITicket)
static void test_packet_lease_counts_in_shares()
{
    typedef rocketnet_packet_leases_t<512, rocketnet_lease_attempts_by_line_t> leases_t;
    static leases_t leases;
    static uint8_t frames[512][16];
    static uint64_t tickets[256];

    for ( int fill = 0; fill < 2; fill++ )
    {
        for ( int i = 0; i < 256; i++ )
        {
            rocketnet_packet_context_t context{};
            context.frame = frames[i];
            check( leases.insert( context ) );
            check( context.packet_id != 0 );
            tickets[i] = context.packet_id;
            if ( i < ROCKETNET_FILL_SHARE )
            {
                check( leases.attempts.used.load() == ROCKETNET_FILL_SHARE );
            }
        }

        rocketnet_packet_context_t context{};
        context.frame = frames[256];
        check( !leases.insert( context ) );

        for ( int i = 0; i < 256; i++ )
        {
            for ( int j = 0; j < i; j++ )
            {
                check( tickets[i] != tickets[j] );
            }
        }

        leases.reset();
        check( leases.attempts.used.load() == 0 );
    }
}
REGISTER_UNIT_TEST( test_packet_lease_counts_in_shares );
