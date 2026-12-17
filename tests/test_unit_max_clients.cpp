/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// ROCKETNET_MAX_CLIENTS is a build setting (-DROCKETNET_MAX_CLIENTS=10000,
// MEMORY.md "Maximum clients"): the most clients a config may ask for. Every
// server buffer that scales with clients is sized from the configured
// max_clients, so these cases hold each sizing to the configured count in
// every build, pin the sizes at 1000 clients to the values they had when the
// build ceiling was a fixed 1000, show a server's plan follows its config and
// not the ceiling, and create a server at the regular limit through
// the public API. They run in every build; the 10000 build runs them at 10000.

#include "unit_shutdown.h"
#include "test_unit_registry.h"
#include "suite_runner.h"

#include "rocketnet.h"
#include "rocketnet_internal.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_constants.h"
#include "rocketnet_memory.h"
#include "rocketnet_driver_loopback.h"
#include "rocketnet_server_iocp.h"
#include "rocketnet_server_rio.h"
#include "rocketnet_server_gso.h"
#include "rocketnet_server_uring.h"
#include "rocketnet_xdp_frame.h"
#include "rocketnet_xdp_limits.h"
#include "rocketnet_xdp_replay_marks.h"
#include "rocketnet_slots.h"
#include "rocketnet_client_slots.h"
#include "rocketnet_test_seams.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "loopback_hub.h"

#if ROCKETNET_DEV

// the client slot cases seed the slots' SipHash keys (sdk/rocketnet_test_seams.h);
// a failing check prints the seed its case set, so the layout it failed on is
// reproducible. The condition is evaluated once.
#define check( condition )                                                                               \
do                                                                                                       \
{                                                                                                        \
    bool check_passed = ( condition );                                                                   \
    if ( !check_passed && rocketnet_dev_hash_key_seed() != 0 )                                           \
    {                                                                                                    \
        printf( "hash key seed 0x%016llx\n", (unsigned long long) rocketnet_dev_hash_key_seed() );       \
    }                                                                                                    \
    rocketnet_unit_check( check_passed && #condition );                                                  \
} while ( 0 )

#else // #if ROCKETNET_DEV

#define check rocketnet_unit_check

#endif // #if ROCKETNET_DEV

static void test_max_clients_derived_limits()
{
    const int clients = ROCKETNET_MAX_CLIENTS;

    // the default config asks for 1000, or fewer when the build holds fewer

    rocketnet_server_config_t config;
    check( rocketnet_server_default_config( &config ) == ROCKETNET_STATUS_OK );
    check( config.max_clients == ( clients < 1000 ? clients : 1000 ) );
    check( ROCKETNET_DEFAULT_MAX_CLIENTS == config.max_clients );

    // Local port numbers limit a loopback hub even in a large network build.
    check( rocketnet_loopback_hub_bytes( ROCKETNET_REGULAR_BUILD_MAX_CLIENTS ) > 0 );
    check( rocketnet_loopback_hub_bytes( ROCKETNET_REGULAR_BUILD_MAX_CLIENTS + 1 ) == 0 );
    check( ROCKETNET_XDP_REPLAY_MAX_ENTRIES >= clients );
    check( rocketnet_xdp_replay_entries( clients ) <= ROCKETNET_XDP_REPLAY_MAX_ENTRIES );
    check( rocketnet_xdp_replay_entries( clients + 1 ) == 0 );
    check( ROCKETNET_SERVER_PACKET_LEASES / 2 >= 2 * clients );
    check( ROCKETNET_SERVER_PACKET_LEASES / 2 >= rocketnet_server_send_staging_packets( clients ) );

    // each server-wide sizing follows the configured count itself, never past
    // the build's; the send batch and the receive budget keep their own slot
    // minimums (256 and 512), which no count of 512 or more reaches

    const int counts[] = { 1, 8, 64, 255, 256, 257, 511, 512, ROCKETNET_DEFAULT_MAX_CLIENTS, clients };
    for ( const int n : counts )
    {
        const int sized = n;
        check( rocketnet_server_sized_clients( n ) == sized );
        const int receive = ROCKETNET_RECEIVE_PACKETS_PER_CLIENT * sized;
        check( rocketnet_server_receive_packets_per_update( n ) == ( receive > ROCKETNET_SERVER_MIN_RECEIVE_PACKETS_PER_UPDATE ? receive : ROCKETNET_SERVER_MIN_RECEIVE_PACKETS_PER_UPDATE ) );
        check( rocketnet_server_send_batch_packets( n ) == ( sized > ROCKETNET_SERVER_MIN_SEND_PACKETS ? sized : ROCKETNET_SERVER_MIN_SEND_PACKETS ) );
        if ( n >= 512 )
        {
            check( rocketnet_server_receive_packets_per_update( n ) == ROCKETNET_RECEIVE_PACKETS_PER_CLIENT * n );
            check( rocketnet_server_send_batch_packets( n ) == n );
        }

        // the server-wide send staging holds two packets for every client,
        // and each receive side twice that

        const int staging = rocketnet_server_send_staging_packets( n );
        check( staging >= 2 * sized && staging < 4 * sized && ( staging & ( staging - 1 ) ) == 0 );

        // the iocp send lanes stage ROCKETNET_IOCP_SEND_PACKETS_PER_CLIENT
        // for every sized client in lanes of a power of two: at most
        // ROCKETNET_IOCP_LANE_PACKETS, or the smallest power of two that holds
        // every client slot and the headroom when that is larger (above 3072
        // clients), and every lane's operations within the packet handle's
        // sixteen index bits, which is the other limit on the total

        if ( n <= ROCKETNET_REGULAR_MAX_CLIENTS )
        {
            const int lanes = rocketnet_server_iocp_send_lanes( n );
            const int lane_packets = rocketnet_server_iocp_send_queue_size( n );
            const int floor_packets = (int) rocketnet_power_of_two_at_least( sized + ROCKETNET_IOCP_LANE_HEADROOM );
            const int lane_bound = floor_packets > ROCKETNET_IOCP_LANE_PACKETS ? floor_packets : ROCKETNET_IOCP_LANE_PACKETS;
            const int wanted = ROCKETNET_IOCP_SEND_PACKETS_PER_CLIENT * sized;
            check( lanes >= 1 && lanes <= ROCKETNET_IOCP_MAX_LANES );
            check( lane_packets <= lane_bound && lane_packets >= floor_packets && ( lane_packets & ( lane_packets - 1 ) ) == 0 );
            check( lanes * lane_packets >= ( wanted < ROCKETNET_IOCP_MAX_OPERATIONS ? wanted : ROCKETNET_IOCP_MAX_OPERATIONS ) );
            check( lanes * lane_packets <= UINT16_MAX + 1 );
            check( rocketnet_server_iocp_receive_queue_size( n, 1 ) == rocketnet_server_receive_packets_per_update( n ) );
            // a worker's bank is its share of the budget, never fewer than the
            // receives it posts
            const int share = rocketnet_server_receive_packets_per_update( n ) / ROCKETNET_IOCP_MAX_WORKERS;
            check( rocketnet_server_iocp_receive_queue_size( n, ROCKETNET_IOCP_MAX_WORKERS ) ==
                   ( share > ROCKETNET_IOCP_RECEIVES_PER_WORKER ? share : ROCKETNET_IOCP_RECEIVES_PER_WORKER ) );
        }
        // each RIO lane's phase is the staging with a floor of 16384
        check( rocketnet_server_rio_send_queue_size( n ) == ( staging > ROCKETNET_RIO_MIN_SEND_QUEUE_SIZE ? staging : ROCKETNET_RIO_MIN_SEND_QUEUE_SIZE ) );
        // its posted receives twice the staging, never fewer than the
        // receive budget's minimum
        check( rocketnet_server_rio_receives( n ) ==
               ( 2 * staging > ROCKETNET_SERVER_MIN_RECEIVE_PACKETS_PER_UPDATE ? 2 * staging : ROCKETNET_SERVER_MIN_RECEIVE_PACKETS_PER_UPDATE ) );

        const int macs = rocketnet_xdp_reply_mac_entries( n );
        check( macs >= 4 * sized && macs >= ROCKETNET_XDP_REPLY_MAC_MIN_ENTRIES && ( macs & ( macs - 1 ) ) == 0 );
        check( macs == ( (int) rocketnet_power_of_two_at_least( 4 * sized ) > ROCKETNET_XDP_REPLY_MAC_MIN_ENTRIES ? (int) rocketnet_power_of_two_at_least( 4 * sized ) : ROCKETNET_XDP_REPLY_MAC_MIN_ENTRIES ) );
        check( rocketnet_xdp_replay_entries( n ) >= (uint32_t) n );
        check( rocketnet_server_uring_bank_packets( n ) >= rocketnet_server_receive_packets_per_update( n ) );
    }
    check( rocketnet_server_sized_clients( clients + 1 ) == clients );
    check( ROCKETNET_LOOPBACK_QUEUE_PACKETS == 2 * ROCKETNET_CONNECTION_MAX_PACKETS_PER_UPDATE );

    // the gso producer bank and the io_uring send array are each one
    // server-wide staging whatever the queue count, sized for two packets per
    // client of the default configuration; a larger server spreads its sends
    // across updates as the transport's send room reports

    check( ROCKETNET_GSO_SEND_QUEUE_SIZE >= 2 * ROCKETNET_DEFAULT_MAX_CLIENTS );
    check( ROCKETNET_URING_SEND_QUEUE_SIZE >= 2 * ROCKETNET_DEFAULT_MAX_CLIENTS );

    // a server of 1000 clients is sized as it was when ROCKETNET_MAX_CLIENTS
    // was a fixed 1000, in every build that holds 1000

#if ROCKETNET_MAX_CLIENTS >= 1000
    {
        check( rocketnet_server_receive_packets_per_update( 1000 ) == 16000 );
        check( rocketnet_server_send_batch_packets( 1000 ) == 1000 );
        check( rocketnet_server_send_staging_packets( 1000 ) == 2048 );
        check( rocketnet_server_iocp_send_lanes( 1000 ) == 16 && rocketnet_server_iocp_send_queue_size( 1000 ) == 4096 );
        check( rocketnet_server_iocp_receive_queue_size( 1000, 1 ) == 16000 && rocketnet_server_iocp_receive_queue_size( 1000, 4 ) == 4000 );
        check( rocketnet_server_rio_send_queue_size( 1000 ) == 16384 );
        check( rocketnet_server_rio_send_queue_size( 1000 ) >= 15 * 1000 );
        check( rocketnet_server_rio_receives( 1000 ) == 4096 );
        check( rocketnet_xdp_replay_entries( 1000 ) == 1024 );
        check( rocketnet_xdp_reply_mac_entries( 1000 ) == 4096 );
        check( rocketnet_server_uring_bank_packets( 1000 ) == 16000 );
        check( rocketnet_loopback_server_queue_packets( 1000 ) == 16384 );
    }
#endif // #if ROCKETNET_MAX_CLIENTS >= 1000

    // the default build's fixed tables are unchanged

#if ROCKETNET_MAX_CLIENTS == 1000
    {
        check( ROCKETNET_LOOPBACK_QUEUE_PACKETS == 2048 );
        check( ROCKETNET_XDP_REPLAY_MAX_ENTRIES == 1024 );
        check( ROCKETNET_SERVER_PACKET_LEASES == 131072 );
        check( ROCKETNET_GSO_SEND_QUEUE_SIZE == 16384 );
        check( ROCKETNET_URING_SEND_QUEUE_SIZE == 4096 );
    }
#endif // #if ROCKETNET_MAX_CLIENTS == 1000
}

REGISTER_UNIT_TEST( test_max_clients_derived_limits );

// Every relation the per-server sizes keep holds at every configured count
// from 1 to ROCKETNET_MAX_CLIENTS, not only at the counts above: the receive
// budget twice the portable send batch and twice the server-wide staging, the
// IOCP process view twice a lane, a RIO bank inside the process view and at
// least the receive budget's minimum, an IOCP worker's bank at least the
// receives it posts, the XDP
// view twice its send queue, the reply MAC table wider than four probe
// windows, the io_uring bank at least the budget, and the send capacity
// inside the payload ring. No size at 512 clients or more is raised by any
// minimum.

static void test_max_clients_sizing_relations_hold_at_every_count()
{
    for ( int n = 1; n <= ROCKETNET_MAX_CLIENTS; ++n )
    {
        const int receive = rocketnet_server_receive_packets_per_update( n );
        const int send = rocketnet_server_send_batch_packets( n );
        const int staging = rocketnet_server_send_staging_packets( n );
        check( send >= n && send >= ROCKETNET_SERVER_MIN_SEND_PACKETS );
        check( receive >= ROCKETNET_RECEIVE_PACKETS_PER_CLIENT * n );
        check( receive >= 2 * send );
        check( receive >= 2 * staging );
        check( rocketnet_server_rio_receives( n ) <= receive );
        check( rocketnet_server_iocp_receive_packets_per_update( n ) >= receive );
        check( rocketnet_server_iocp_receive_packets_per_update( n ) >= 2 * rocketnet_server_iocp_send_queue_size( n ) );
#if ROCKETNET_XDP
        check( rocketnet_server_xdp_receive_packets_per_update( n ) >= 2 * ROCKETNET_XDP_SEND_QUEUE_SIZE );
#endif // #if ROCKETNET_XDP
        const int macs = rocketnet_xdp_reply_mac_entries( n );
        check( macs >= 4 * ROCKETNET_XDP_REPLY_MAC_PROBES && ( macs & ( macs - 1 ) ) == 0 );
        check( rocketnet_server_uring_bank_packets( n ) >= receive );
        check( rocketnet_server_rio_receives( n ) >= ROCKETNET_SERVER_MIN_RECEIVE_PACKETS_PER_UPDATE );
        for ( int workers = 1; workers <= ROCKETNET_IOCP_MAX_WORKERS; ++workers )
        {
            check( rocketnet_server_iocp_receive_queue_size( n, workers ) >= ROCKETNET_IOCP_RECEIVES_PER_WORKER );
        }
        const int capacity = n > ROCKETNET_SERVER_MIN_SEND_PACKETS ? n : ROCKETNET_SERVER_MIN_SEND_PACKETS;
        check( capacity <= send );
        if ( n >= 512 )
        {
            check( receive == ROCKETNET_RECEIVE_PACKETS_PER_CLIENT * n );
            check( send == n );
            check( rocketnet_server_iocp_receive_packets_per_update( n ) == receive );
            check( rocketnet_server_rio_receives( n ) == 2 * staging );
            check( rocketnet_server_iocp_receive_queue_size( n, ROCKETNET_IOCP_MAX_WORKERS ) == receive / ROCKETNET_IOCP_MAX_WORKERS );
            check( macs == (int) rocketnet_power_of_two_at_least( 4 * n ) );
        }
    }
}

REGISTER_UNIT_TEST( test_max_clients_sizing_relations_hold_at_every_count );

// The XDP reply MAC table of every small server binds: the transport's
// create binds a table of rocketnet_xdp_reply_mac_entries( max_clients )
// entries, and the bind refuses fewer than four probe windows, so a table
// sized below that minimum (1 to 15 clients without it) would refuse the
// create. One more check: a table one window short is refused.

static void test_max_clients_small_reply_mac_tables_bind()
{
    static struct rocketnet_xdp_reply_mac_entry_t entries[256];
    for ( int n = 1; n <= 64; ++n )
    {
        const int count = rocketnet_xdp_reply_mac_entries( n );
        check( count <= 256 );
        struct rocketnet_xdp_reply_macs_t table;
        check( rocketnet_xdp_reply_macs_bind( &table, entries, count ) );
    }
    struct rocketnet_xdp_reply_macs_t table;
    check( !rocketnet_xdp_reply_macs_bind( &table, entries, ROCKETNET_XDP_REPLY_MAC_MIN_ENTRIES / 2 ) );
}

REGISTER_UNIT_TEST( test_max_clients_small_reply_mac_tables_bind );

// Check both policy boundaries without allocating a full-size server.
static void test_max_clients_low_bandwidth_limits()
{
    rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config( &config );
    check( config.low_bandwidth == 0 );
    config.max_clients = ROCKETNET_REGULAR_BUILD_MAX_CLIENTS;
    check( rocketnet_server_transport_required_memory( &config, "portable" ) > 0 );
    ++config.max_clients;
    check( rocketnet_server_transport_required_memory( &config, "portable" ) == 0 );

    config.low_bandwidth = 1;
#if ROCKETNET_MAX_CLIENTS > ROCKETNET_REGULAR_MAX_CLIENTS
    check( rocketnet_server_transport_required_memory( &config, "portable" ) > 0 );
#endif
    config.max_clients = ROCKETNET_MAX_CLIENTS;
    check( rocketnet_server_transport_required_memory( &config, "portable" ) > 0 );
    ++config.max_clients;
    check( rocketnet_server_transport_required_memory( &config, "portable" ) == 0 );
}

REGISTER_UNIT_TEST( test_max_clients_low_bandwidth_limits );

// A light per-client config, so a server of ROCKETNET_REGULAR_BUILD_MAX_CLIENTS slots stays
// small enough for the unit suite. The slot count is what the case is about,
// not the per-client depth.

static void max_clients_server_config( rocketnet_server_config_t * config )
{
    check( rocketnet_server_default_config( config ) == ROCKETNET_STATUS_OK );
    config->protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( config->server_key, rocketnet_dev_server_key, 32 );
    config->transport = "loopback";
    config->max_clients = ROCKETNET_REGULAR_BUILD_MAX_CLIENTS;
    config->per_client_send_kbps = 256;
    config->num_channels = 1;
    config->reliable_messages_in_flight = 64;
    config->receive_message_buffer_bytes = 4096;
    config->max_message_bytes = 4096;
    config->send_message_buffer_bytes = 16384;
    config->send_queue_messages = 16;
    config->packets_in_flight = 64;                 // at least the window: the sent map holds W entries
    config->packets_per_update = 4;
    config->unreliable_messages_per_update = 16;
    config->max_message_receipts = 16;
    config->message_resend_delay_initial_ms = 100;
}

// A server's memory is its config's choice: its plan follows the configured
// max_clients, not the build's ROCKETNET_MAX_CLIENTS. The portable plan at
// the light config is nearly all buffers that scale with clients (it has no
// fixed transport memory such as XDP's UMEM), so a 1000-client server plans
// close to 1000 / ROCKETNET_REGULAR_BUILD_MAX_CLIENTS of a full one (1.02 GB against
// 10.07 GB in a 10000 build, the same 1.02 GB as in the default build), and
// the check allows a quarter more. Sizing even the receive and send buffers
// alone from the build ceiling plans 1.69 GB, two thirds more than its share.
// In the default build the 1000-client plan is the full one, so that check
// cannot tell the two apart there: a server of half the build's slots holds
// the default build to it too (0.47 GB against 0.92 GB at 1000), planning at
// most five eighths of a full server. The half-server check holds in every
// build, including one below 1000 clients (ROCKETNET_MAX_CLIENTS may be as low
// as 512), where the 1000-client checks have no 1000-client server to plan.

static void test_server_plan_follows_configured_max_clients()
{
    rocketnet_server_config_t config;
    max_clients_server_config( &config );
    config.transport = "portable";

    const uint64_t at_max = (uint64_t) rocketnet_server_required_memory( &config );
    config.max_clients = ROCKETNET_REGULAR_BUILD_MAX_CLIENTS / 2;
    const uint64_t at_half = (uint64_t) rocketnet_server_required_memory( &config );

    check( at_max > 0 && at_half > 0 );
    check( 8 * at_half <= 5 * at_max );

#if ROCKETNET_MAX_CLIENTS >= 1000
    {
        config.max_clients = 1000;
        const uint64_t at_1000 = (uint64_t) rocketnet_server_required_memory( &config );
        config.max_clients = 999;
        const uint64_t at_999 = (uint64_t) rocketnet_server_required_memory( &config );

        check( at_1000 > 0 && at_999 > 0 );
        check( at_999 <= at_1000 && at_1000 <= at_max );
        check( 4 * at_1000 * (uint64_t) ROCKETNET_REGULAR_BUILD_MAX_CLIENTS <= 5 * 1000 * at_max );
    }
#endif // #if ROCKETNET_MAX_CLIENTS >= 1000
}

REGISTER_UNIT_TEST( test_server_plan_follows_configured_max_clients );

// Every transport's plan follows the configured count all the way down: it
// grows strictly over 1, 8, 64, 512 and 1000 clients (no floor holds a small
// server at a larger one's size), and the server transport's own block at
// 8 clients is under a third of the block at 512 (with the floor it was the
// same block). Only the plan is read here;
// tools/check_memory.py and benchmarks/transport_memory hold each plan to
// what create allocates.

static void test_server_plan_grows_with_max_clients_on_every_transport()
{
    const char * transports[] = {
        "portable",
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
        "gso",
#if defined( ROCKETNET_IO_URING ) && ROCKETNET_IO_URING
        "io_uring",
#endif // #if defined( ROCKETNET_IO_URING ) && ROCKETNET_IO_URING
#if ROCKETNET_XDP
        "xdp",
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
        "iocp",
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    };
    const int counts[] = { 1, 8, 64, 512, 1000 };
    for ( const char * transport : transports )
    {
        uint64_t previous_total = 0;
        uint64_t previous_transport = 0;
        uint64_t transport_at_8 = 0;
        for ( const int n : counts )
        {
            if ( n > ROCKETNET_MAX_CLIENTS )
            {
                continue;
            }
            rocketnet_server_transport_config_t config;
            rocketnet_server_transport_default_config( &config );
            config.max_clients = n;
            rocketnet_server_memory_plan_t plan;
            check( rocketnet_server_transport_memory_plan( &config, transport, plan ) );
            check( plan.total_bytes > previous_total );
            check( plan.transport_bytes > previous_transport );
            previous_total = plan.total_bytes;
            previous_transport = plan.transport_bytes;
            if ( n == 8 )
            {
                transport_at_8 = plan.transport_bytes;
            }
            if ( n == 512 )
            {
                // Compare the variable parts. The lease table grows with the build ceiling.
                const uint64_t leases = 64ull * ROCKETNET_SERVER_PACKET_LEASES;
                check( transport_at_8 >= leases );
                check( 3 * ( transport_at_8 - leases ) < plan.transport_bytes - leases );
            }
        }
    }
}

REGISTER_UNIT_TEST( test_server_plan_grows_with_max_clients_on_every_transport );

// the suite reads the bound before any case runs, with no library and no
// hub, so it plans the portable transport (a superset of loopback's plan,
// which allocates nothing) and adds the case's test hub
static long max_clients_server_rss_bound_mb()
{
    rocketnet_server_config_t config;
    max_clients_server_config( &config );
    config.transport = "portable";
    const uint64_t server = (uint64_t) rocketnet_server_required_memory( &config );
    if ( server == 0 )
    {
        return 0;
    }
    return suite_rss_bound_mb( server + rocketnet_loopback_hub_bytes( ROCKETNET_TEST_LOOPBACK_HUB_CLIENTS ) + rocketnet_allocation_overhead(), 32 );
}

SUITE_CASE_RSS_BOUND( test_server_create_at_max_clients, max_clients_server_rss_bound_mb );

// The loopback test uses the full regular capacity. The public API
// plans and allocates one block for ROCKETNET_REGULAR_BUILD_MAX_CLIENTS clients and
// opens no socket (start binds). One more client is refused.

static void test_server_create_at_max_clients()
{
    rocketnet_server_config_t config;
    max_clients_server_config( &config );
    config.loopback_hub = rocketnet_test_loopback_hub();
    check( rocketnet_server_required_memory( &config ) > 0 );

    enum rocketnet_status_t status = ROCKETNET_TEST_STATUS_UNSET;
    rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, &status );
    check( server != NULL );
    check( status == ROCKETNET_STATUS_OK );
    check( rocketnet_server_max_clients( server ) == ROCKETNET_REGULAR_BUILD_MAX_CLIENTS );
    check( rocketnet_server_running( server ) == 0 );
    rn_test_server_stop_and_destroy( server );

    config.max_clients = ROCKETNET_MAX_CLIENTS + 1;
    status = ROCKETNET_TEST_STATUS_UNSET;
    check( rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &config, &status ) == NULL );
    check( status == ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE );
}

REGISTER_UNIT_TEST( test_server_create_at_max_clients );

#if ROCKETNET_DEV

// The flat index is deliberately tested through its development-only probe
// seam. Sixteen distinct full-width IDs start twelve cells before the end of
// the table. Removing the middle entry then shifts survivors across the end
// through zero, and must not hide any later member; a stale generation handle
// must not remove the replacement that reuses its client slot.

static void test_client_slots_hostile_collision_and_stale_generation()
{
    rocketnet_dev_set_hash_key_seed( UINT64_C( 0x5EED0000000000B1 ) );

    const int capacity = 32;
    const int collision_count = 16;
    const uint64_t probe_bound = (uint64_t) capacity * 2;
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, capacity );
    check( slots != NULL );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0xC7, sizeof( user_data ) );

    uint64_t ids[collision_count];
    const uint64_t wanted = probe_bound - 12;
    check( rocketnet_client_slots_test_force_hash_index( slots, (int) wanted ) );

    for ( int i = 0; i < collision_count; ++i )
    {
        ids[i] = UINT64_C( 0x80000000A5A5A5A5 ) | ( (uint64_t) (uint32_t) i << 32 );
        check( rocketnet_client_slots_test_hash_index( slots, ids[i] ) == wanted );
    }

    // Every id homes at the same cell and the cells after it are empty, so
    // the counts are exact: the i-th assign and the i-th find probe the i
    // occupied cells before their own and then the one they stop at (i + 1),
    // and the middle release locates its id (middle + 1) and then shifts each
    // of the collision_count - middle - 1 survivors back, ending on the empty
    // cell after them (collision_count - middle).

    struct rocketnet_client_slot_handle_t handles[collision_count];
    const uint64_t probes_before = rocketnet_client_slots_test_total_probes( slots );
    uint64_t probes_expected = 0;

    for ( int i = 0; i < collision_count; ++i )
    {
        check( rocketnet_client_slots_assign( slots, ids[i], i, ids[i], user_data ) == i );
        check( rocketnet_client_slots_test_last_probes( slots ) == (uint64_t) i + 1 );
        probes_expected += (uint64_t) i + 1;
        check( rocketnet_client_slots_handle( slots, i, &handles[i] ) );
        check( handles[i].client_id == ids[i] );
        check( handles[i].client_index == i );
    }

    for ( int i = 0; i < collision_count; ++i )
    {
        check( rocketnet_client_slots_find( slots, ids[i] ) == i );
        check( rocketnet_client_slots_test_last_probes( slots ) == (uint64_t) i + 1 );
        probes_expected += (uint64_t) i + 1;
    }

    check( rocketnet_client_slots_test_total_probes( slots ) == probes_before + probes_expected );

    const int middle = collision_count / 2;
    const struct rocketnet_client_slot_handle_t stale = handles[middle];
    check( rocketnet_client_slots_release_handle( slots, &handles[middle] ) );
    check( rocketnet_client_slots_test_last_probes( slots ) == (uint64_t) ( middle + 1 ) + (uint64_t) ( collision_count - middle ) );
    check( rocketnet_client_slots_find( slots, ids[middle] ) == -1 );
    for ( int i = middle + 1; i < collision_count; ++i )
    {
        check( rocketnet_client_slots_find( slots, ids[i] ) == i );
    }

    // the replacement reconnects with the released client's own ID under a
    // new generation, so the stale handle differs from its handle only there

    const uint64_t replacement = ids[middle];
    const uint64_t replacement_generation = UINT64_C( 0xF0000010A5A5A5A5 );
    rocketnet_client_slots_publish( slots );        // the server update's end
    check( rocketnet_client_slots_assign( slots, replacement, 99, replacement_generation, user_data ) == middle );
    check( rocketnet_client_slots_handle( slots, middle, &handles[middle] ) );
    check( handles[middle].client_id == stale.client_id );
    check( handles[middle].client_index == stale.client_index );
    check( handles[middle].generation != stale.generation );

    // The stale release names the same full ID and slot and the old
    // generation. It is refused, by the generation alone, without disturbing
    // the replacement or any member behind it.

    check( !rocketnet_client_slots_release_handle( slots, &stale ) );
    check( rocketnet_client_slots_find( slots, replacement ) == middle );
    check( rocketnet_client_slots_mapping_index( slots, middle ) == 99 );
    check( memcmp( rocketnet_client_slots_user_data( slots, middle ), user_data, sizeof( user_data ) ) == 0 );

    for ( int i = 0; i < collision_count; ++i )
    {
        check( rocketnet_client_slots_find( slots, ids[i] ) == i );
    }

    for ( int i = 0; i < collision_count; ++i )
    {
        check( rocketnet_client_slots_release_handle( slots, &handles[i] ) );
    }
    check( rocketnet_client_slots_num_connected( slots ) == 0 );
    check( rocketnet_client_slots_num_free( slots ) == capacity );
    rocketnet_client_slots_destroy( slots );
    rocketnet_dev_set_hash_key_seed( 0 );
}

REGISTER_UNIT_TEST( test_client_slots_hostile_collision_and_stale_generation );

// Four IDs with home cells N-1, N-1, 0, 1 fill the last cell and the first
// three. Each release must shift survivors back across the end of the table
// only when that keeps them reachable from their home cell.

static const int erase_wrap_capacity = 4;
static const int erase_wrap_count = 4;

static struct rocketnet_client_slots_t * erase_wrap_create( uint64_t ids[erase_wrap_count] )
{
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, erase_wrap_capacity );
    check( slots != NULL );

    const uint64_t last = (uint64_t) erase_wrap_capacity * 2 - 1;
    const uint64_t homes[erase_wrap_count] = { last, last, 0, 1 };

    uint64_t candidate = UINT64_C( 0x8000000000000000 );
    for ( int i = 0; i < erase_wrap_count; ++i )
    {
        bool found = false;
        for ( int attempt = 0; attempt < 1000000 && !found; ++attempt )
        {
            ++candidate;
            found = rocketnet_client_slots_test_hash_index( slots, candidate ) == homes[i];
        }
        check( found );
        ids[i] = candidate;
    }

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0x3C, sizeof( user_data ) );

    for ( int i = 0; i < erase_wrap_count; ++i )
    {
        check( rocketnet_client_slots_assign( slots, ids[i], i, ids[i], user_data ) == i );
    }

    return slots;
}

static void test_client_slots_erase_shifts_across_wrap()
{
    uint64_t ids[erase_wrap_count];

    for ( int released = 0; released < erase_wrap_count; ++released )
    {
        struct rocketnet_client_slots_t * slots = erase_wrap_create( ids );
        rocketnet_client_slots_release( slots, released );
        for ( int i = 0; i < erase_wrap_count; ++i )
        {
            check( rocketnet_client_slots_find( slots, ids[i] ) == ( i == released ? -1 : i ) );
        }
        rocketnet_client_slots_destroy( slots );
    }

    struct rocketnet_client_slots_t * slots = erase_wrap_create( ids );
    for ( int released = 0; released < erase_wrap_count; ++released )
    {
        rocketnet_client_slots_release( slots, released );
        for ( int i = 0; i < erase_wrap_count; ++i )
        {
            check( rocketnet_client_slots_find( slots, ids[i] ) == ( i <= released ? -1 : i ) );
        }
    }
    check( rocketnet_client_slots_num_connected( slots ) == 0 );
    rocketnet_client_slots_destroy( slots );
}

REGISTER_UNIT_TEST( test_client_slots_erase_shifts_across_wrap );

#endif // #if ROCKETNET_DEV

// Exercise the runtime maximum rather than a small fixture: initial indices
// remain ascending, identities which share their low 32 bits remain distinct,
// the dense free stack stays LIFO, a full table refuses without mutation, and
// repeated arbitrary reuse leaves every untouched identity reachable.

static void test_client_slots_full_capacity_reuse_and_full_width_ids()
{
#if ROCKETNET_DEV
    rocketnet_dev_set_hash_key_seed( UINT64_C( 0x5EED0000000000B2 ) );
#endif // #if ROCKETNET_DEV

    const int capacity = ROCKETNET_MAX_CLIENTS;
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, capacity );
    check( slots != NULL );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0x5A, sizeof( user_data ) );

    for ( int i = 0; i < capacity; ++i )
    {
        const uint64_t id = ( (uint64_t) (uint32_t) ( i + 1 ) << 32 ) | UINT64_C( 0xA5A5A5A5 );
        check( rocketnet_client_slots_assign( slots, id, i, id, user_data ) == i );
    }

    check( rocketnet_client_slots_num_connected( slots ) == capacity );
    check( rocketnet_client_slots_num_free( slots ) == 0 );
    check( rocketnet_client_slots_assign( slots, UINT64_MAX, -1, UINT64_MAX, user_data ) == -1 );

    for ( int i = 0; i < capacity; ++i )
    {
        const uint64_t id = ( (uint64_t) (uint32_t) ( i + 1 ) << 32 ) | UINT64_C( 0xA5A5A5A5 );
        check( rocketnet_client_slots_find( slots, id ) == i );
    }

    int released[8];
    const int released_count = capacity < 8 ? capacity : 8;
    for ( int i = 0; i < released_count; ++i )
    {
        released[i] = ( capacity / 3 + i ) % capacity;
        rocketnet_client_slots_release( slots, released[i] );
    }

    check( rocketnet_client_slots_num_free( slots ) == released_count );
    rocketnet_client_slots_publish( slots );        // the server update's end

    int untouched = 0;
    for ( int i = 0; i < capacity; ++i )
    {
        bool was_released = false;
        for ( int j = 0; j < released_count; ++j )
        {
            was_released = was_released || released[j] == i;
        }
        const uint64_t id = ( (uint64_t) (uint32_t) ( i + 1 ) << 32 ) | UINT64_C( 0xA5A5A5A5 );
        check( rocketnet_client_slots_find( slots, id ) == ( was_released ? -1 : i ) );
        untouched += was_released ? 0 : 1;
    }
    check( untouched == capacity - released_count );

    for ( int i = 0; i < released_count; ++i )
    {
        const int expected = released[released_count - 1 - i];
        const uint64_t id = UINT64_C( 0xF000000000000000 ) | (uint64_t) (uint32_t) i;
        check( rocketnet_client_slots_assign( slots, id, 10000 + i, id, user_data ) == expected );
        check( rocketnet_client_slots_find( slots, id ) == expected );
    }

    check( rocketnet_client_slots_num_connected( slots ) == capacity );
    check( rocketnet_client_slots_num_free( slots ) == 0 );
    rocketnet_client_slots_destroy( slots );

#if ROCKETNET_DEV
    rocketnet_dev_set_hash_key_seed( 0 );
#endif // #if ROCKETNET_DEV
}

REGISTER_UNIT_TEST( test_client_slots_full_capacity_reuse_and_full_width_ids );

// a counting allocator for the client slots: live bytes and calls, and one
// call it refuses (refuse_call, -1 for none). A header in front of each block
// keeps its size.

enum
{
    SLOTS_COUNT_HEADER = 16
};

struct slots_allocator_t
{
    uint64_t live_bytes;
    int calls;
    int refuse_call;
};

static slots_allocator_t slots_allocator;

static void * slots_count_malloc( void * context, size_t bytes )
{
    const int call = slots_allocator.calls++;
    if ( call == slots_allocator.refuse_call )
    {
        return NULL;
    }

    uint8_t * block = (uint8_t *) rocketnet_default_malloc_function( context, bytes + SLOTS_COUNT_HEADER );
    if ( !block )
    {
        return NULL;
    }

    memcpy( block, &bytes, sizeof( bytes ) );
    slots_allocator.live_bytes += bytes;

    return block + SLOTS_COUNT_HEADER;
}

static void slots_count_free( void * context, void * memory )
{
    if ( !memory )
    {
        return;
    }

    uint8_t * block = (uint8_t *) memory - SLOTS_COUNT_HEADER;
    size_t bytes;
    memcpy( &bytes, block, sizeof( bytes ) );
    slots_allocator.live_bytes -= bytes;
    rocketnet_default_free_function( context, block );
}

static void slots_allocator_install()
{
    memset( &slots_allocator, 0, sizeof( slots_allocator ) );
    slots_allocator.refuse_call = -1;

    check( rocketnet_term_internal() == ROCKETNET_STATUS_OK );
    check( rocketnet_init( NULL, slots_count_malloc, slots_count_free ) == ROCKETNET_STATUS_OK );
}

static void slots_allocator_remove()
{
    check( rocketnet_term_internal() == ROCKETNET_STATUS_OK );
    check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
}

static void slots_quiet_assert( const char *, const char *, const char *, int ) {}

// create takes exactly rocketnet_client_slots_allocation_bytes, refuses a
// count outside 1 .. INT_MAX / 2 before any allocation, and frees what it
// took when any one allocation is refused

static void test_client_slots_create_allocates_its_plan()
{
    slots_allocator_install();

    const int counts[] = { 1, 2, 7, ROCKETNET_MAX_CLIENTS };
    for ( int i = 0; i < (int) ( sizeof( counts ) / sizeof( counts[0] ) ); i++ )
    {
        struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, counts[i] );
        check( slots != NULL );
        check( slots_allocator.live_bytes == rocketnet_client_slots_allocation_bytes( counts[i] ) );

        rocketnet_client_slots_destroy( slots );
        check( slots_allocator.live_bytes == 0 );
    }

    const int allocations = slots_allocator.calls / (int) ( sizeof( counts ) / sizeof( counts[0] ) );
    check( allocations > 1 );

    for ( int refuse = 0; refuse < allocations; refuse++ )
    {
        slots_allocator.calls = 0;
        slots_allocator.refuse_call = refuse;
        check( rocketnet_client_slots_create( NULL, 7 ) == NULL );
        check( slots_allocator.live_bytes == 0 );
    }

    slots_allocator.calls = 0;
    slots_allocator.refuse_call = -1;
    rocketnet_assert_function( slots_quiet_assert );

    const int refused[] = { 0, -1, INT_MAX / 2 + 1, INT_MAX };
    for ( int i = 0; i < (int) ( sizeof( refused ) / sizeof( refused[0] ) ); i++ )
    {
        check( rocketnet_client_slots_create( NULL, refused[i] ) == NULL );
        check( slots_allocator.calls == 0 );
    }

    rocketnet_assert_function( NULL );
    check( rocketnet_client_slots_allocation_bytes( 0 ) == 0 );

    slots_allocator_remove();
}

REGISTER_UNIT_TEST( test_client_slots_create_allocates_its_plan );

// assign refuses, with nothing changed, a zero owner generation, a client id
// already connected, and the generation the free list's next slot last held;
// the index checks refuse an index outside the table, and release refuses
// one, with asserts quiet

static void test_client_slots_refusals()
{
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, 2 );
    check( slots != NULL );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0x6B, sizeof( user_data ) );

    // slot 1 is released holding generation 5, so the free list's next slot
    // last held a nonzero generation

    check( rocketnet_client_slots_assign( slots, 100, 0, 7, user_data ) == 0 );
    check( rocketnet_client_slots_assign( slots, 150, 1, 5, user_data ) == 1 );
    rocketnet_client_slots_release( slots, 1 );
    rocketnet_client_slots_publish( slots );        // the server update's end: slot 1 is the next pop

    rocketnet_assert_function( slots_quiet_assert );

    check( rocketnet_client_slots_assign( slots, 200, 1, 0, user_data ) == -1 );
    check( rocketnet_client_slots_assign( slots, 100, 1, 8, user_data ) == -1 );
    check( rocketnet_client_slots_assign( slots, 300, 1, 5, user_data ) == -1 );
    check( rocketnet_client_slots_num_connected( slots ) == 1 );
    check( rocketnet_client_slots_num_free( slots ) == 1 );
    check( rocketnet_client_slots_find( slots, 200 ) == -1 );
    check( rocketnet_client_slots_find( slots, 300 ) == -1 );
    check( rocketnet_client_slots_find( slots, 100 ) == 0 );

    check( rocketnet_client_slots_assign( slots, 300, 1, 9, user_data ) == 1 );

    // indices outside the table, and a slot no longer connected

    const int outside[] = { -1, 2, INT_MAX, INT_MIN };
    for ( int i = 0; i < 4; i++ )
    {
        check( rocketnet_client_slots_connected( slots, outside[i] ) == 0 );
        check( rocketnet_client_slots_client_id( slots, outside[i] ) == 0 );
        rocketnet_client_slots_release( slots, outside[i] );
    }

    rocketnet_client_slots_release( slots, 0 );
    check( rocketnet_client_slots_connected( slots, 0 ) == 0 );
    check( rocketnet_client_slots_client_id( slots, 0 ) == 0 );
    rocketnet_client_slots_release( slots, 0 );

    check( rocketnet_client_slots_num_connected( slots ) == 1 );
    check( rocketnet_client_slots_num_free( slots ) == 1 );
    check( rocketnet_client_slots_find( slots, 300 ) == 1 );

    rocketnet_assert_function( NULL );

    rocketnet_client_slots_destroy( slots );
}

REGISTER_UNIT_TEST( test_client_slots_refusals );

#if ROCKETNET_DEV

// A consistent index is at most half full, so the erase scan always meets an
// empty cell. Corrupt private state can fill every cell; the scan must still
// end after num_buckets steps rather than spin. The seam marks every cell as
// the one connected slot, all homed at a forced bucket near the end of the
// table, and the release erases from that bucket: one locate probe, then
// exactly num_buckets erase probes.

extern void rocketnet_client_slots_fill_index_for_test( struct rocketnet_client_slots_t * slots, int client_index );

static void test_client_slots_erase_index_full_table_terminates()
{
    const int capacity = 4;
    const int num_buckets = capacity * 2;
    struct rocketnet_client_slots_t * slots = rocketnet_client_slots_create( NULL, capacity );
    check( slots != NULL );

    uint8_t user_data[ROCKETNET_USER_DATA_BYTES];
    memset( user_data, 0x3C, sizeof( user_data ) );

    // the seam takes -1 (no forcing) through the last bucket, never one past
    // it or below -1

    check( !rocketnet_client_slots_test_force_hash_index( slots, num_buckets ) );
    check( !rocketnet_client_slots_test_force_hash_index( slots, -2 ) );
    check( rocketnet_client_slots_test_force_hash_index( slots, num_buckets - 1 ) );
    check( rocketnet_client_slots_test_force_hash_index( slots, -1 ) );

    check( rocketnet_client_slots_test_force_hash_index( slots, num_buckets - 3 ) );
    check( rocketnet_client_slots_assign( slots, 1001, 0, 1, user_data ) == 0 );

    struct rocketnet_client_slot_handle_t handle;
    check( rocketnet_client_slots_handle( slots, 0, &handle ) );

    rocketnet_client_slots_fill_index_for_test( slots, 0 );

    check( rocketnet_client_slots_release_handle( slots, &handle ) );
    check( rocketnet_client_slots_test_last_probes( slots ) == (uint64_t) num_buckets + 1 );
    check( rocketnet_client_slots_num_connected( slots ) == 0 );

    rocketnet_client_slots_destroy( slots );
}

REGISTER_UNIT_TEST( test_client_slots_erase_index_full_table_terminates );

#endif // #if ROCKETNET_DEV
