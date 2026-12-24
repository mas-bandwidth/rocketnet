/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    Functional suite: every test here opens a socket or starts a real transport.
    The assertions are the ones the unit suite used to run. A test that cannot
    run without a socket stays here. The unit suite drives the same rules
    through the state machines and the in-memory simulator.
*/

#include "../native_shutdown.h"
#include "../time_scale.h"
#include "rocketnet_internal.h"

// The shared harness carries one call with the retired create-time argument.
// The harness itself is outside this card's paths, so the call is routed to the
// current three-argument entry here, at its only include site: the extra
// argument is dropped and the call reaches the new signature unchanged.

#define rocketnet_server_transport_create( a, b, c, d ) rocketnet_server_transport_create(a, b, c)
#include "harness.inc"
#undef rocketnet_server_transport_create

#include "rocketnet_server_protocol.h"
#include "rocketnet_client_protocol.h"
#include "rocketnet_client_io.h"
#include "rocketnet_base64.h"

#include <math.h>
#include <errno.h>
#include <stdio.h>

#if defined( __APPLE__ )
#include <sys/ioctl.h>
#elif defined( __linux__ )
#include <linux/sock_diag.h>
#endif // #if defined( __APPLE__ )

#include "rocketnet_wire.h"
#include "rocketnet_layers.h"

// the suite's assert hook, installed for every case (rocketnet_functional_prepare)
void rocketnet_functional_restore_assert_function();

#include <unordered_map>
#include <vector>
#include <atomic>
#include <thread>

#if ROCKETNET_DEV
extern std::atomic<unsigned long long> g_client_ack_stats_count;
#endif // #if ROCKETNET_DEV

// every transport a test ends with is balanced before it is destroyed: the
// server's counters and each client's, RECEIVED == the sum of its outcomes.
// A macro, so a failure names the test that ended the transport.

#define ROCKETNET_COUNTERS_CHECK rocketnet_check
#include "../counters_expect.h"
#include "../loopback_hub.h"
#include "../kernel_drops.h"

// The clean-run rule rides along: every refusal reads 0 on a run that injects
// no fault. A test that provokes a refusal on purpose ends with the _EXCEPT
// form and lists the refusals its own scenario explains.

#define ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client )                                                           \
do                                                                                                              \
{                                                                                                               \
    rocketnet_counters_assert_conserved( rocketnet_client_transport_counters( client ) );                       \
    rocketnet_counters_assert_clean( rocketnet_client_transport_counters( client ) );                           \
    rn_native_client_transport_stop_and_destroy( client );                                                               \
} while(0)

#define ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server )                                                           \
do                                                                                                              \
{                                                                                                               \
    rocketnet_counters_assert_conserved( rocketnet_server_transport_counters( server ) );                       \
    rocketnet_counters_assert_clean( rocketnet_server_transport_counters( server ) );                           \
    rn_native_server_transport_stop_and_destroy( server );                                                               \
} while(0)

#define ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ... )                                               \
do                                                                                                              \
{                                                                                                               \
    rocketnet_counters_assert_conserved( rocketnet_client_transport_counters( client ) );                       \
    rocketnet_counters_assert_clean_except( rocketnet_client_transport_counters( client ), __VA_ARGS__ );       \
    rn_native_client_transport_stop_and_destroy( client );                                                               \
} while(0)

#define ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ... )                                               \
do                                                                                                              \
{                                                                                                               \
    rocketnet_counters_assert_conserved( rocketnet_server_transport_counters( server ) );                       \
    rocketnet_counters_assert_clean_except( rocketnet_server_transport_counters( server ), __VA_ARGS__ );       \
    rn_native_server_transport_stop_and_destroy( server );                                                               \
} while(0)

// A client's disconnect over UDP is best effort: its burst of
// ROCKETNET_CLIENT_NUM_DISCONNECT_PACKETS copies (sdk/rocketnet_client_protocol.h)
// can all be lost on a loaded host. What the protocol guarantees is that the
// server frees the slot once it has heard nothing for the connection's timeout
// (sdk/rocketnet_server_protocol.cpp, the silence end in the update's sweep): the
// token's timeout_seconds, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS for a test
// token (sdk/rocketnet_connect_token.h), capped by the server's
// max_timeout_seconds. A wait for an empty slot after a client disconnect is
// bounded by that timeout plus a margin for the update cadence, never by less:
// the delivered disconnect ends the wait at once, a lost one by the timeout.

#define ROCKETNET_FUNCTIONAL_UPDATE_MARGIN_SECONDS 1.0

static double rocketnet_functional_slot_free_seconds( const struct rocketnet_server_transport_config_t * config )
{
    int timeout_seconds = ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS;
    if ( config->max_timeout_seconds > 0 && timeout_seconds > config->max_timeout_seconds )
    {
        timeout_seconds = config->max_timeout_seconds;
    }

    return (double) timeout_seconds + ROCKETNET_FUNCTIONAL_UPDATE_MARGIN_SECONDS;
}

// The same guarantee from the client's side of a server's disconnect: every
// copy of the server's burst can be lost too, and then the client ends on its
// own timeout, which is the token's timeout_seconds as minted (the server's
// max_timeout_seconds caps only the server's side): ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS
// for a test token, plus the same update margin.

static double rocketnet_functional_client_end_seconds()
{
    return (double) ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS + ROCKETNET_FUNCTIONAL_UPDATE_MARGIN_SECONDS;
}

void rocketnet_test_server_refuses_keyless_config()
{
    // the no-default-keys gate: a config with no keys is refused, never
    // silently defaulted -- default keys are how every deployment of a
    // protocol ends up sharing one identity. the dev posture is explicit.

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_default_config( &config );
    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:40888", &config ) == NULL );

    // and out-of-range client counts are refused at the same gate

    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 0;
    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:40888", &config ) == NULL );
    config.max_clients = ROCKETNET_MAX_CLIENTS + 1;
    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:40888", &config ) == NULL );
}

// connects num_clients clients to the server, so slots 0 .. num_clients - 1
// are connected: the concurrent fills below give each job thread a client of
// its own, as the fill-phase contract asks (sdk/rocketnet_fill_phase.h)
static void rocketnet_test_connect_transport_clients( struct rocketnet_server_transport_t * server,
                                                      const struct rocketnet_server_transport_config_t * server_config,
                                                      const struct rocketnet_client_transport_config_t * client_config,
                                                      struct rocketnet_client_transport_t ** clients,
                                                      int num_clients )
{
    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    for ( int c = 0; c < num_clients; c++ )
    {
        uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config->token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );
        clients[c] = rocketnet_client_transport_create( NULL, connect_token, client_config, rocketnet_platform_time() );
        rocketnet_check( clients[c] );
    }

    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        int connected = 0;
        for ( int c = 0; c < num_clients; c++ )
        {
            rocketnet_client_transport_update( clients[c], rocketnet_platform_time() );
            connected += rocketnet_client_transport_state( clients[c] ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED ? 1 : 0;
        }
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( connected == num_clients && rocketnet_server_transport_num_connected_clients( server ) == num_clients )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    for ( int c = 0; c < num_clients; c++ )
    {
        rocketnet_check( rocketnet_client_transport_state( clients[c] ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    }
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == num_clients );
}

struct rocketnet_test_hammer_args_t
{
    struct rocketnet_server_transport_t * server;
    int thread_id;
    int packets;
};

static void rocketnet_test_hammer_send( struct rocketnet_server_transport_t * server, int thread_id, int i )
{
    struct rocketnet_packet_context_t context;
    uint8_t * payload = rocketnet_server_transport_start_packet( server, thread_id, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
    rocketnet_check( payload );

    payload[0] = (uint8_t) thread_id;
    payload[1] = (uint8_t) i;

    for ( int j = 2; j < 16; j++ )
    {
        payload[j] = (uint8_t) ( thread_id * 31 + i * 7 + j );
    }

    rocketnet_server_transport_finish_packet( server, &context, 16 );
}

static void rocketnet_test_hammer_thread( rocketnet_platform_thread_t *, void * data )
{
    struct rocketnet_test_hammer_args_t * args = (struct rocketnet_test_hammer_args_t *) data;
    for ( int i = 0; i < args->packets; i++ )
    {
        rocketnet_test_hammer_send( args->server, args->thread_id, i );
    }
}

struct rocketnet_test_wire_hammer_args_t
{
    struct rocketnet_server_transport_t * server;
    int thread_id;
    int packets;
    uint64_t wire_bytes_sum;
};

static void rocketnet_test_wire_hammer_thread( rocketnet_platform_thread_t *, void * data )
{
    struct rocketnet_test_wire_hammer_args_t * args = (struct rocketnet_test_wire_hammer_args_t *) data;
    uint64_t sum = 0;
    for ( int i = 0; i < args->packets; i++ )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * payload = rocketnet_server_transport_start_packet( args->server, args->thread_id, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
        rocketnet_check( payload );

        payload[0] = (uint8_t) args->thread_id;
        payload[1] = (uint8_t) i;

        for ( int j = 2; j < 16; j++ )
        {
            payload[j] = (uint8_t) ( args->thread_id * 31 + i * 7 + j );
        }

        const int wire_bytes = rocketnet_server_transport_finish_packet( args->server, &context, 16 );
        rocketnet_check( wire_bytes > 0 );
        sum += (uint64_t) wire_bytes;
    }

    args->wire_bytes_sum = sum;
}

void rocketnet_test_transport_disconnect_delivery()
{
    // the disconnect burst through the TRANSPORT, not handed to the client
    // protocol by hand -- the reviewer found the transport's disconnect
    // producer writing at the wrong frame offset while the protocol-level
    // test stayed green, because it never crossed the transport. this one
    // crosses it over real UDP, so it checks what UDP guarantees: the client
    // ends within its timeout plus the update margin, as DISCONNECTED (the
    // burst arrived) or CONNECTION_TIMED_OUT (every copy of it was lost, which
    // UDP allows), and in no other state. that the delivered burst reads
    // exactly DISCONNECTED is checked on the lossless loopback transport
    // (tests/test_unit_client_delivered_on_end.cpp,
    // test_server_transport_disconnect_reads_disconnected).

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    rocketnet_server_transport_disconnect_client( server, 0 );

    const double client_end_seconds = rocketnet_functional_client_end_seconds();
    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < client_end_seconds )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    // TIMED_OUT is allowed only because over UDP every disconnect packet can
    // be lost; any other end state still fails

    const int end_state = rocketnet_client_transport_state( client );
    if ( end_state != ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
    {
        printf( "%s: the client ended in state %d after the server's disconnect\n", __func__, end_state );
    }
    rocketnet_check( end_state == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED ||
                     end_state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );

    // CONNECTION_RESPONSE_NO_MAPPING is this scenario on a slow host, not a
    // fault: the client retransmits its response on the tick until it hears
    // the server (TRANSPORT.md t17), so when a stall delays the answer to the
    // first past one send interval, a second response is still in flight when
    // the client connects. The test then disconnects at once, the mapping goes
    // with the slot, and that duplicate arrives to no mapping. A duplicate
    // that beats the disconnect reads ALREADY_CONNECTED, which is expected;
    // this one only lost the race to the disconnect. Seen once on macOS CI.

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_MAPPING );
}

void rocketnet_test_transport_reconnect_churn()
{
    // player churn over real loopback: with one slot, five clients in turn
    // each connect with a fresh token and leave cleanly. every one connects;
    // a closed connection frees its slot at once, and nothing about the
    // tokens that came before denies the next one (proofs/tla/RNSecurityTables.tla,
    // ChurnNeverDenied; docs/SESSION.md, Token reuse). before the fix the
    // third was denied with the slot free.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;

    // the slot is freed by the delivered disconnect at once, or by the server's
    // timeout when every copy of it was lost (rocketnet_functional_slot_free_seconds):
    // a short cap keeps that worst case to a few seconds a cycle instead of
    // the test token's ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS

    server_config.max_timeout_seconds = 3;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    for ( int cycle = 0; cycle < 5; cycle++ )
    {
        uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

        struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
        rocketnet_check( client );

        double start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 5.0 )
        {
            rocketnet_client_transport_update( client, rocketnet_platform_time() );
            rocketnet_server_transport_update( server, rocketnet_platform_time() );
            rocketnet_server_transport_send_packets( server );
            if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED ||
                 rocketnet_client_transport_state( client ) < ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
            {
                break;
            }
            rocketnet_platform_sleep( 0.001 );
        }

        if ( rocketnet_client_transport_state( client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            printf( "reconnect churn: cycle %d of 5 ended in client state %d\n", cycle + 1, rocketnet_client_transport_state( client ) );
        }

        rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

        rocketnet_client_transport_disconnect( client );

        // the guarantee, not a loosened limit: the slot is free within the
        // server's timeout plus the update margin (rocketnet_functional_slot_free_seconds);
        // a delivered disconnect ends the loop at once

        const double slot_free_seconds = rocketnet_functional_slot_free_seconds( &server_config );
        start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < slot_free_seconds && rocketnet_server_transport_num_connected_clients( server ) != 0 )
        {
            // the client keeps updating while the server waits: a disconnect burst whose
            // hand-off found the other send ring busy is deferred and goes out on
            // the client's next update (sdk/rocketnet_client_transport.cpp
            // rocketnet_client_transport_disconnect and _fill_destination), not before

            rocketnet_client_transport_update( client, rocketnet_platform_time() );
            rocketnet_server_transport_update( server, rocketnet_platform_time() );
            rocketnet_server_transport_send_packets( server );
            rocketnet_platform_sleep( 0.001 );
        }

        rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );

        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

struct rocketnet_test_state_recorder_t
{
    int count;
    int previous_state[16];
    int current_state[16];
};

static void rocketnet_test_state_change_callback( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state )
{
    struct rocketnet_test_state_recorder_t * recorder = (struct rocketnet_test_state_recorder_t *) context;
    if ( recorder->count < 16 )
    {
        recorder->previous_state[recorder->count] = previous_state;
        recorder->current_state[recorder->count] = current_state;
    }

    recorder->count++;
}

void rocketnet_test_client_disconnect_reports_state_change()
{
    // a client-initiated disconnect moves the protocol to DISCONNECTED
    // directly, inside the disconnect call, and never crosses an update.
    // that transition must reach the state-change callback the same way
    // update reports its crossings, or an application that watches for its
    // own disconnect never hears it.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_test_state_recorder_t recorder = { 0, { 0 }, { 0 } };

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    client_config.state_change_callback = rocketnet_test_state_change_callback;

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( &recorder, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    rocketnet_client_transport_disconnect( client );
    rocketnet_client_transport_update( client, rocketnet_platform_time() );

    // the recorded pairs must end with exactly one (CONNECTED -> DISCONNECTED),
    // and that pair must be the last thing the callback heard: the disconnect
    // call reports it, and the update after it adds nothing

    rocketnet_check( recorder.count >= 1 );
    rocketnet_check( recorder.count <= 16 );

    int seen = 0;

    for ( int i = 0; i < recorder.count && i < 16; i++ )
    {
        if ( recorder.previous_state[i] == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             recorder.current_state[i] == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
        {
            seen++;
        }
    }

    rocketnet_check( seen == 1 );

    const int last = recorder.count - 1;
    rocketnet_check( recorder.previous_state[last] == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( recorder.current_state[last] == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

// the hand-off round trip on one client transport; name is the case's name for
// its report line

static void rocketnet_test_client_io_handoff_round_trip( const char * transport, const char * name )
{
    // docs/CLIENT-IO.md Per-platform cards: a client transport on a platform
    // with the wake runs the I/O thread, so the main thread never walks the
    // send ring. A deferred hand-off loses
    // nothing: the committed slots stay in the Filling ring and leave with the
    // next hand-off (RNClientIo HandOff and Defer), so every payload arrives.

    // This fixture exercises the native client's I/O hand-off, including when
    // the surrounding suite selects loopback. Keep its UDP server and native
    // client selection local; the transport-matrix fixtures still honour pins.

    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    snprintf( server_config.transport, sizeof( server_config.transport ), "portable" );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "portable" ) == 0 );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", transport );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), transport ) == 0 );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    // the transport reports the I/O path with its helper (sdk/rocketnet_client_io.h):
    // a PORTABLE client with wait and wake runs the I/O thread, not the BASE
    // receive thread, so the hand-off below is off the main thread.

    rocketnet_check( rocketnet_client_transport_client_io( client ) != NULL );

    const int FRAMES = 200;
    const int PACKETS_PER_FRAME = 32;
    const int PAYLOAD_BYTES = 200;
    const int TOTAL = FRAMES * PACKETS_PER_FRAME;

    static uint8_t seen[TOTAL];
    memset( seen, 0, sizeof( seen ) );

    int received = 0;
    int start_refusals = 0;

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, name );

    for ( int frame = 0; frame < FRAMES; frame++ )
    {
        for ( int i = 0; i < PACKETS_PER_FRAME; i++ )
        {
            const int tag = frame * PACKETS_PER_FRAME + i;
            struct rocketnet_packet_context_t context = {};
            uint8_t * payload = NULL;
            const double fill_deadline = rocketnet_platform_time() + 5.0;
            while ( !payload && rocketnet_platform_time() < fill_deadline )
            {
                payload = rocketnet_client_transport_start_packet( client, PAYLOAD_BYTES, &context );
                if ( !payload )
                {
                    // ring-full backpressure: the Filling ring is full (256
                    // slots) while the I/O thread is behind, so a start is
                    // deferred; update so a handed-off ring is retried with
                    // the same frame tag (RNClientIo Write, Defer). Each
                    // refused start counts SEND_RING_FULL once.

                    start_refusals++;
                    rocketnet_client_transport_update( client, rocketnet_platform_time() );
                    rocketnet_server_transport_update( server, rocketnet_platform_time() );
                    rocketnet_server_transport_send_packets( server );

                    const int bp_payloads = rocketnet_server_transport_num_payloads( server );
                    for ( int k = 0; k < bp_payloads; k++ )
                    {
                        int payload_client_index, payload_bytes;
                        uint8_t * bp = rocketnet_server_transport_payload( server, k, &payload_client_index, &payload_bytes );
                        rocketnet_check( payload_client_index == 0 );
                        rocketnet_check( payload_bytes == PAYLOAD_BYTES );

                        const int bp_tag = bp[0] | ( bp[1] << 8 );
                        rocketnet_check( bp_tag >= 0 && bp_tag < TOTAL );
                        for ( int j = 2; j < PAYLOAD_BYTES; j++ )
                        {
                            rocketnet_check( bp[j] == (uint8_t) ( bp_tag * 31 + j ) );
                        }

                        rocketnet_check( !seen[bp_tag] );
                        seen[bp_tag] = 1;
                        received++;
                    }

                    rocketnet_platform_sleep( 0.001 );
                }
            }

            rocketnet_check( payload );
            payload[0] = (uint8_t) ( tag & 0xFF );
            payload[1] = (uint8_t) ( tag >> 8 );

            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                payload[j] = (uint8_t) ( tag * 31 + j );
            }

            rocketnet_check( rocketnet_client_transport_finish_packet( client, &context, PAYLOAD_BYTES ) > PAYLOAD_BYTES );
        }

        rocketnet_client_transport_send_packets( client );
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == PAYLOAD_BYTES );

            const int tag = payload[0] | ( payload[1] << 8 );
            rocketnet_check( tag >= 0 && tag < TOTAL );
            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                rocketnet_check( payload[j] == (uint8_t) ( tag * 31 + j ) );
            }

            rocketnet_check( !seen[tag] );
            seen[tag] = 1;
            received++;
        }

        static uint8_t drain[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int drain_bytes;
        while ( ( drain_bytes = rocketnet_client_transport_receive_packet( client, drain, (int) sizeof( drain ) ) ) > 0 )
        {
            rocketnet_check( drain_bytes == PAYLOAD_BYTES );
        }

        // the Filling ring holds 256 slots; pace the fill so the I/O thread
        // takes a handed-off ring before the next frames fill past it

        rocketnet_platform_sleep( 0.001 );
    }

    // the last ring leaves while the transports keep updating; a deferred
    // hand-off is retried every update (docs/CLIENT-IO.md Reuse only after sent).
    // Loopback can drop a datagram of this burst (tests/kernel_drops.h): a tag
    // still missing at the deadline is sent again, through the same client
    // transport, only when the kernel counted that many receive drops. A loss
    // the kernel did not count is the library's and fails here; a tag that
    // arrives twice fails at !seen[tag]. The resend goes out a frame of
    // PACKETS_PER_FRAME at a time with the server pumped between frames, as
    // the first send did: a resend of more tags than the send history holds
    // in one burst would overwrite records before the server could ack them.

    double wait = 5.0;
    int resend_next = TOTAL;
    bool resend_started = false;
    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( received == TOTAL )
        {
            break;
        }

        if ( resend_next == TOTAL && rocketnet_platform_time() - start >= wait )
        {
            printf( "%s received %d of %d payloads\n", name, received, TOTAL );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, TOTAL - received ) );
            resend_next = 0;
            resend_started = true;
        }

        if ( resend_next < TOTAL )
        {
            int resent = 0;
            while ( resend_next < TOTAL && resent < PACKETS_PER_FRAME )
            {
                const int tag = resend_next++;
                if ( seen[tag] )
                {
                    continue;
                }
                resent++;

                struct rocketnet_packet_context_t context = {};
                uint8_t * payload = NULL;
                const double fill_deadline = rocketnet_platform_time() + 5.0;
                while ( !payload && rocketnet_platform_time() < fill_deadline )
                {
                    payload = rocketnet_client_transport_start_packet( client, PAYLOAD_BYTES, &context );
                    if ( !payload )
                    {
                        start_refusals++;
                        rocketnet_client_transport_update( client, rocketnet_platform_time() );
                        rocketnet_platform_sleep( 0.001 );
                    }
                }

                rocketnet_check( payload );
                payload[0] = (uint8_t) ( tag & 0xFF );
                payload[1] = (uint8_t) ( tag >> 8 );
                for ( int j = 2; j < PAYLOAD_BYTES; j++ )
                {
                    payload[j] = (uint8_t) ( tag * 31 + j );
                }
                rocketnet_check( rocketnet_client_transport_finish_packet( client, &context, PAYLOAD_BYTES ) > PAYLOAD_BYTES );
            }

            rocketnet_client_transport_send_packets( client );
            if ( resend_next == TOTAL )
            {
                wait = ROCKETNET_LOSS_GATE_WAIT;
                start = rocketnet_platform_time();
            }
        }

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == PAYLOAD_BYTES );

            const int tag = payload[0] | ( payload[1] << 8 );
            rocketnet_check( tag >= 0 && tag < TOTAL );
            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                rocketnet_check( payload[j] == (uint8_t) ( tag * 31 + j ) );
            }

            rocketnet_check( !seen[tag] );
            seen[tag] = 1;
            received++;
        }

        static uint8_t drain[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int drain_bytes;
        while ( ( drain_bytes = rocketnet_client_transport_receive_packet( client, drain, (int) sizeof( drain ) ) ) > 0 )
        {
            rocketnet_check( drain_bytes == PAYLOAD_BYTES );
        }

        if ( received < TOTAL )
        {
            rocketnet_platform_sleep( 0.001 );
        }
    }

    rocketnet_check( received == TOTAL );

    // deferral is the common case, not a failure: a deferred hand-off loses
    // nothing, so the count is reported and every payload above still arrived

    const uint64_t deferred = rocketnet_counter_value( rocketnet_client_transport_counters( client ),
                                                       ROCKETNET_COUNTER_CLIENT_SEND_DEFERRED );
    printf( "%s frames=%d packets_per_frame=%d received=%d/%d deferred=%llu\n",
            name, FRAMES, PACKETS_PER_FRAME, received, TOTAL, (unsigned long long) deferred );

    // disconnect, then destroy while a ring is handed off: the disconnect
    // burst is committed to the Filling ring and handed off (or handed off by
    // destroy), and destroy runs Stop, Join, close, free (docs/CLIENT-IO.md
    // Stop and destroy order). The server must still read the disconnect.

    rocketnet_client_transport_disconnect( client );

    // ring-full backpressure is a counted refusal, not a loss: every refused
    // start above was retried with its tag and every payload arrived. The
    // counter covers at least those refusals; it may also count a protocol
    // packet an update committed while the ring was full, which carries no
    // payload. Every other counter stays clean.

    const uint64_t ring_full = rocketnet_counter_value( rocketnet_client_transport_counters( client ),
                                                        ROCKETNET_COUNTER_SEND_RING_FULL );
    printf( "%s start_refusals=%d send_ring_full=%llu\n", name, start_refusals, (unsigned long long) ring_full );
    rocketnet_check( ring_full >= (uint64_t) start_refusals );

    // A resend means the kernel counted receive drops: the server fell behind
    // reading its socket, so it fell behind acking too, and the client's send
    // history was overwritten before an ACK came (SEND_HISTORY_OVERFLOW 694
    // beside 815 kernel drops in CI 43354859354). That counter is explained
    // only then; a run with no resend still holds it to zero.

    if ( resend_started )
    {
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_SEND_RING_FULL, ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW );
    }
    else
    {
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_SEND_RING_FULL );
    }

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_server_transport_num_connected_clients( server ) == 0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_client_io_linux_handoff_round_trip()
{
    rocketnet_test_client_io_handoff_round_trip( "portable", "test_client_io_linux_handoff_round_trip" );
}

void rocketnet_test_client_io_apple_handoff_round_trip()
{
    // docs/CLIENT-IO.md Per-platform cards, rocketnet-client-io-apple: on
    // macOS and iOS the msgx client has the kqueue wake, so it runs the I/O
    // thread (RNClientIo HandOff, Defer, IoSend, IoReceive, IoWait) with its
    // batches through the sendmsg_x/recvmsg_x pump; the same round trip as
    // the Linux case, every payload byte-exact and none lost to a deferral.

    rocketnet_test_client_io_handoff_round_trip( "msgx", "test_client_io_apple_handoff_round_trip" );
}

void rocketnet_test_client_io_windows_handoff_round_trip()
{
    // docs/CLIENT-IO.md Per-platform cards, rocketnet-client-io-windows: on
    // Windows the portable client has the event wake (WSAEventSelect FD_READ
    // and a manual-reset event), so it runs the I/O thread (RNClientIo
    // HandOff, Defer, IoSend, IoReceive, IoWait); the same round trip as the
    // Linux case, every payload byte-exact and none lost to a deferral.

    rocketnet_test_client_io_handoff_round_trip( "portable", "test_client_io_windows_handoff_round_trip" );
}

static int rocketnet_test_fill_server_ring( rocketnet_server_transport_t * server, int completion_capacity )
{
    // IOCP may still own earlier sends. Keep every successful reservation in
    // this fill, without flushing, while completion workers return the rest.
    // A lost frame still fails the exact-capacity check after a bounded wait.

    const double deadline = rocketnet_platform_time() + 5.0;
    int count = 0;
    while ( count < 20000 )
    {
        rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
        if ( !frame )
        {
            if ( count < completion_capacity && rocketnet_platform_time() < deadline )
            {
                rocketnet_platform_sleep( 0.001 );
                continue;
            }

            break;
        }

        frame[0] = (uint8_t) count;
        rocketnet_check( rocketnet_server_transport_finish_packet( server, &context, 1 ) > 0 );
        count++;
    }

    if ( completion_capacity && count != completion_capacity )
    {
        printf( "ring fill: transport=%s accepted=%d expected=%d\n", rocketnet_server_transport_io_name( server ), count, completion_capacity );
    }

    return count;
}

void rocketnet_test_transport_ring_exhaustion()
{
    // fill past the ring, and the overflow refuses cleanly: starts beyond
    // capacity return NULL, the counter names the reason, and the full
    // capacity returns after flush and any asynchronous send completions.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    // Synchronous transports are measured at their first refusal. IOCP's pool
    // has a known size, but even handshake sends may still be retiring at
    // the first fill. Wait for that whole pool, not an incidental count.

    int completion_capacity = 0;
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    if ( strcmp( rocketnet_server_transport_io_name( server ), "iocp" ) == 0 )
    {
        completion_capacity = rocketnet_server_iocp_send_queue_size( server_config.max_clients );

        // a staged transport keeps its protocol reserve out of the game's
        // packets (RNSendReserve): the handshake and disconnect allowances and
        // a frame a client slot, never more than half the pool. Read from the
        // config, so the figure is the same in every build.
        const int pool = completion_capacity;
        int reserve = server_config.handshakes_per_update + server_config.disconnect_packets_per_update + server_config.max_clients;
        reserve = reserve > pool / 2 ? pool / 2 : reserve;
        completion_capacity -= reserve;
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    const int capacity = rocketnet_test_fill_server_ring( server, completion_capacity );
    rocketnet_check( capacity >= 256 );
    rocketnet_check( capacity < 20000 );
    // msgx's one transmit worker takes a frame's whole peak share: space game's
    // peak is 15 starts a client at 1000 clients, 15,000 a frame, and two
    // workers at 4096 each refused 7,000 of them (ROCKETNET_MSGX_SEND_QUEUE_SIZE)
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "msgx" ) != 0 || capacity >= 15000 );

    // the fill takes exactly the lane's pool less the reserve, in every build
    // (read by value on Windows: development and production both)

    rocketnet_check( completion_capacity == 0 || capacity == completion_capacity );

    // refusal holds until the flush -- 44 more starts all refuse, and the
    // counters attribute every refusal exactly (the game's packets already incurred
    // refusals, so the baseline is read here). A staged transport refuses
    // the game's packets at the protocol reserve (send_reserve_refused) before its
    // staging is full; a buffered one at its full ring (send_ring_full).

    const uint64_t * refusal_counters = rocketnet_server_transport_counters( server )->values;
    const uint64_t refused_before = refusal_counters[ROCKETNET_COUNTER_SEND_RING_FULL] + refusal_counters[ROCKETNET_COUNTER_SEND_RESERVE_REFUSED];

    for ( int i = 0; i < 44; i++ )
    {
        struct rocketnet_packet_context_t context;
        rocketnet_check( rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context ) == NULL );
    }

    refusal_counters = rocketnet_server_transport_counters( server )->values;
    rocketnet_check( refusal_counters[ROCKETNET_COUNTER_SEND_RING_FULL] + refusal_counters[ROCKETNET_COUNTER_SEND_RESERVE_REFUSED] == refused_before + 44 );

    rocketnet_server_transport_send_packets( server );

    // Flush submits IOCP sends; it does not synchronously reclaim them.
    // Accumulate returned frames in this one fill until the same exact
    // capacity is reached. No flush or transport update assists the refill.

    // msgx's banks come back when their transmit workers have sent them:
    // the refill waits for the whole capacity, as IOCP's for its completions
    const int msgx_staged = strcmp( rocketnet_server_transport_io_name( server ), "msgx" ) == 0;
    const int refill = rocketnet_test_fill_server_ring( server, msgx_staged ? capacity : completion_capacity );
    if ( refill != capacity )
    {
        printf( "ring refill: transport=%s first=%d second=%d\n", rocketnet_server_transport_io_name( server ), capacity, refill );
    }

    rocketnet_check( refill == capacity );

    rocketnet_server_transport_send_packets( server );

    // the next frame is whole: fresh starts succeed and one arrives. the
    // payload is unreliable and the flood may have left the client's kernel
    // receive buffer overflowing -- a transport with deep staging floods far
    // past what the buffer holds, and packets lost there are priced as lost
    // on the wire -- so recovery sends a fresh "again" every iteration
    // until one is observed, the transport's own retry idiom.

    rocketnet_server_transport_update( server, rocketnet_platform_time() );

    // likewise a start right after the flush may still refuse on msgx, as
    // IOCP's may before its completions retire
    const int sends_asynchronously = completion_capacity || msgx_staged;

    int recovered = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !recovered )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
        rocketnet_check( frame || sends_asynchronously );
        if ( frame )
        {
            memcpy( frame, "again", 5 );
            rocketnet_check( rocketnet_server_transport_finish_packet( server, &context, 5 ) > 0 );
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        uint8_t * const * payload_data;
        const int * payload_bytes;
        int num_payloads = rocketnet_client_transport_payloads( client, &payload_data, &payload_bytes );
        for ( int i = 0; i < num_payloads; i++ )
        {
            if ( payload_bytes[i] == 5 && memcmp( payload_data[i], "again", 5 ) == 0 )
            {
                recovered = 1;
            }
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( recovered );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_SEND_RING_FULL, ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_SEND_RING_FULL, ROCKETNET_COUNTER_SEND_RESERVE_REFUSED, ROCKETNET_COUNTER_SEND_HISTORY_OVERFLOW );
}

struct rocketnet_test_client_hammer_args_t
{
    struct rocketnet_client_transport_t * client;
    int thread_id;
    int packets;
};

static void rocketnet_test_client_hammer_send( struct rocketnet_client_transport_t * client, int thread_id, int i )
{
    struct rocketnet_packet_context_t context;
    uint8_t * payload = rocketnet_client_transport_start_packet( client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
    rocketnet_check( payload );

    payload[0] = (uint8_t) thread_id;
    payload[1] = (uint8_t) i;
    rocketnet_check( rocketnet_client_transport_finish_packet( client, &context, 2 ) > 0 );
}

static void rocketnet_test_client_hammer_thread( rocketnet_platform_thread_t *, void * data )
{
    struct rocketnet_test_client_hammer_args_t * args = (struct rocketnet_test_client_hammer_args_t *) data;
    for ( int i = 0; i < args->packets; i++ )
    {
        rocketnet_test_client_hammer_send( args->client, args->thread_id, i );
    }
}

void rocketnet_test_transport_client_concurrent_fill()
{
    // the client's fill phase under threads, mirrored from the server's
    // hammer: four fillers, one flush, every packet arrives distinct.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    const int NUM_THREADS = 4;
    const int PACKETS_PER_THREAD = 40;

    struct rocketnet_test_client_hammer_args_t args[NUM_THREADS];
    rocketnet_platform_thread_t * threads[NUM_THREADS];

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_transport_client_concurrent_fill" );

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        args[t].client = client;
        args[t].thread_id = t;
        args[t].packets = PACKETS_PER_THREAD;
        threads[t] = rocketnet_platform_thread_create( NULL, rocketnet_test_client_hammer_thread, &args[t] );
        rocketnet_check( threads[t] );
    }

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        rocketnet_platform_thread_join( threads[t] );
        rocketnet_platform_thread_destroy( threads[t] );
    }

    rocketnet_client_transport_send_packets( client );

    int seen[NUM_THREADS][PACKETS_PER_THREAD];
    memset( seen, 0, sizeof( seen ) );

    int received = 0;

    // loopback can drop a datagram of the flush (tests/kernel_drops.h): one
    // still missing at the deadline is sent again, from this thread through the
    // same client transport, only when the kernel counted that many receive
    // drops; otherwise the loss is the library's and fails here. A packet that
    // arrives twice fails at !seen.

    double wait = 5.0;
    start = rocketnet_platform_time();
    while ( received < NUM_THREADS * PACKETS_PER_THREAD )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "test_transport_client_concurrent_fill received %d of %d\n", received, NUM_THREADS * PACKETS_PER_THREAD );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, NUM_THREADS * PACKETS_PER_THREAD - received ) );
            for ( int t = 0; t < NUM_THREADS; t++ )
            {
                for ( int i = 0; i < PACKETS_PER_THREAD; i++ )
                {
                    if ( !seen[t][i] )
                    {
                        rocketnet_test_client_hammer_send( client, t, i );
                    }
                }
            }
            rocketnet_client_transport_send_packets( client );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        const int * client_index;
        uint8_t * const * payload_data;
        const int * payload_bytes;
        int num_payloads = rocketnet_server_transport_payloads( server, &client_index, &payload_data, &payload_bytes );

        for ( int i = 0; i < num_payloads; i++ )
        {
            rocketnet_check( client_index[i] == 0 );
            rocketnet_check( payload_bytes[i] == 2 );

            const int thread_id = payload_data[i][0];
            const int index = payload_data[i][1];
            rocketnet_check( thread_id >= 0 && thread_id < NUM_THREADS );
            rocketnet_check( index >= 0 && index < PACKETS_PER_THREAD );
            rocketnet_check( !seen[thread_id][index] );
            seen[thread_id][index] = 1;
            received++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == NUM_THREADS * PACKETS_PER_THREAD );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_transport_concurrent_fill()
{
    // the lock-free claim under real threads: four fillers, one client each
    // (the fill-phase contract), acquire, write and seal concurrently in one
    // fill phase through the one payload ring, the main thread flushes, and
    // every packet arrives distinct at its own client -- which also proves
    // every sequence was unique, because the client replay window would eat
    // a duplicate.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    const int NUM_THREADS = 4;
    struct rocketnet_client_transport_t * clients[NUM_THREADS];
    rocketnet_test_connect_transport_clients( server, &server_config, &client_config, clients, NUM_THREADS );

    const int PACKETS_PER_THREAD = 50;

    struct rocketnet_test_hammer_args_t args[NUM_THREADS];
    rocketnet_platform_thread_t * threads[NUM_THREADS];

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_transport_concurrent_fill" );

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        args[t].server = server;
        args[t].thread_id = t;
        args[t].packets = PACKETS_PER_THREAD;
        threads[t] = rocketnet_platform_thread_create( NULL, rocketnet_test_hammer_thread, &args[t] );
        rocketnet_check( threads[t] );
    }

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        rocketnet_platform_thread_join( threads[t] );
        rocketnet_platform_thread_destroy( threads[t] );
    }

    rocketnet_server_transport_send_packets( server );

    // every one of the two hundred distinct packets arrives, each client's
    // from one thread only

    int seen[NUM_THREADS][PACKETS_PER_THREAD];
    memset( seen, 0, sizeof( seen ) );
    int thread_of_client[NUM_THREADS];
    for ( int c = 0; c < NUM_THREADS; c++ )
    {
        thread_of_client[c] = -1;
    }

    int received = 0;

    // loopback can drop a datagram of the flush (tests/kernel_drops.h): one
    // still missing at the deadline is sent again, from this thread through the
    // same server transport, only when the kernel counted that many receive
    // drops; otherwise the loss is the library's and fails here. A packet that
    // arrives twice fails at !seen.

    double wait = 5.0;
    double start = rocketnet_platform_time();
    while ( received < NUM_THREADS * PACKETS_PER_THREAD )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "test_transport_concurrent_fill received %d of %d\n", received, NUM_THREADS * PACKETS_PER_THREAD );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, NUM_THREADS * PACKETS_PER_THREAD - received ) );
            for ( int t = 0; t < NUM_THREADS; t++ )
            {
                for ( int i = 0; i < PACKETS_PER_THREAD; i++ )
                {
                    if ( !seen[t][i] )
                    {
                        rocketnet_test_hammer_send( server, t, i );
                    }
                }
            }
            rocketnet_server_transport_send_packets( server );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        for ( int c = 0; c < NUM_THREADS; c++ )
        {
            rocketnet_client_transport_update( clients[c], rocketnet_platform_time() );
        }
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        for ( int c = 0; c < NUM_THREADS; c++ )
        {
            uint8_t * const * payload_data;
            const int * payload_bytes;
            int num_payloads = rocketnet_client_transport_payloads( clients[c], &payload_data, &payload_bytes );

            for ( int i = 0; i < num_payloads; i++ )
            {
                rocketnet_check( payload_bytes[i] == 16 );

                const int thread_id = payload_data[i][0];
                const int index = payload_data[i][1];
                rocketnet_check( thread_id >= 0 && thread_id < NUM_THREADS );
                rocketnet_check( index >= 0 && index < PACKETS_PER_THREAD );
                rocketnet_check( thread_of_client[c] < 0 || thread_of_client[c] == thread_id );
                thread_of_client[c] = thread_id;

                for ( int j = 2; j < 16; j++ )
                {
                    rocketnet_check( payload_data[i][j] == (uint8_t) ( thread_id * 31 + index * 7 + j ) );
                }

                rocketnet_check( !seen[thread_id][index] );
                seen[thread_id][index] = 1;
                received++;
            }
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == NUM_THREADS * PACKETS_PER_THREAD );

    for ( int c = 0; c < NUM_THREADS; c++ )
    {
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( clients[c] );
    }
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_transport_wire_totals_concurrent_send_exact()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    // the four-thread hammer of test_transport_concurrent_fill (one client
    // per thread), then pin the whole-server and each client's sent wire
    // totals: a lost increment from a non-atomic add to the server's totals
    // fails these exact asserts even without tsan.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", "portable" );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    const int NUM_THREADS = 4;
    struct rocketnet_client_transport_t * clients[NUM_THREADS];
    rocketnet_test_connect_transport_clients( server, &server_config, NULL, clients, NUM_THREADS );

    rocketnet_server_transport_send_packets( server );

    struct rocketnet_server_transport_stats_t base_server;
    memset( &base_server, 0, sizeof( base_server ) );
    rocketnet_server_transport_stats( server, &base_server );

    struct rocketnet_server_transport_client_stats_t base_slot[NUM_THREADS];
    memset( base_slot, 0, sizeof( base_slot ) );
    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        rocketnet_server_transport_client_stats( server, t, &base_slot[t] );
    }

    const int PACKETS_PER_THREAD = 50;
    struct rocketnet_test_wire_hammer_args_t args[NUM_THREADS];
    rocketnet_platform_thread_t * threads[NUM_THREADS];
    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        args[t].server = server;
        args[t].thread_id = t;
        args[t].packets = PACKETS_PER_THREAD;
        args[t].wire_bytes_sum = 0;
        threads[t] = rocketnet_platform_thread_create( NULL, rocketnet_test_wire_hammer_thread, &args[t] );
        rocketnet_check( threads[t] );
    }

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        rocketnet_platform_thread_join( threads[t] );
        rocketnet_platform_thread_destroy( threads[t] );
    }

    uint64_t total_wire = 0;

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        total_wire += args[t].wire_bytes_sum;
    }

    rocketnet_server_transport_send_packets( server );

    const uint64_t expected_packets = (uint64_t) ( NUM_THREADS * PACKETS_PER_THREAD );
    const uint64_t overhead = (uint64_t) ( ROCKETNET_IPV4_HEADER_BYTES + ROCKETNET_UDP_HEADER_BYTES );

    struct rocketnet_server_transport_stats_t sstats;
    memset( &sstats, 0, sizeof( sstats ) );
    rocketnet_server_transport_stats( server, &sstats );
    rocketnet_check( sstats.packets_sent - base_server.packets_sent == expected_packets );
    rocketnet_check( sstats.bytes_sent - base_server.bytes_sent == total_wire + expected_packets * overhead );

    for ( int t = 0; t < NUM_THREADS; t++ )
    {
        struct rocketnet_server_transport_client_stats_t cstats;
        memset( &cstats, 0, sizeof( cstats ) );
        rocketnet_server_transport_client_stats( server, t, &cstats );
        rocketnet_check( cstats.packets_sent - base_slot[t].packets_sent == (uint64_t) PACKETS_PER_THREAD );
        rocketnet_check( cstats.bytes_sent - base_slot[t].bytes_sent == args[t].wire_bytes_sum + (uint64_t) PACKETS_PER_THREAD * overhead );
    }

    for ( int c = 0; c < NUM_THREADS; c++ )
    {
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( clients[c] );
    }
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}

static int rocketnet_test_shape_asserts = 0;

static void rocketnet_test_shape_assert_hook( const char * condition, const char * function, const char * file, int line )
{
    (void) condition;
    (void) function;
    (void) file;
    (void) line;
    rocketnet_test_shape_asserts++;
}

void rocketnet_test_transport_start_finish_shape()
{
    // the acquire/commit surface, proven over loopback: aligned roots, the
    // documented layout, seal in place, oversize refused, aborts harmless.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    // a packet before connect for a bogus slot is refused at start

    struct rocketnet_packet_context_t context;
    rocketnet_check( rocketnet_server_transport_start_packet( server, 3, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context ) == NULL );

    // acquire: the root and the payload pointer are both 16-aligned, the
    // layout is the documented one, and the capacity is qword-clean

    uint8_t * frame = rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
    rocketnet_check( frame );
    rocketnet_check( ( (uintptr_t) frame % 16 ) == 0 );
    rocketnet_check( context.payload_index == ROCKETNET_FRAME_PAYLOAD_OFFSET );
    rocketnet_check( ( (uintptr_t) ( frame ) % 16 ) == 0 );
    rocketnet_check( context.payload_capacity == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
    rocketnet_check( context.payload_capacity % 8 == 0 );
    rocketnet_check( context.sequence == 0 );

    // packet metadata is a view, never authority over native storage

    int checked_capacity = 0;
    rocketnet_check( rocketnet_server_transport_packet_payload( server, &context, &checked_capacity ) == frame );
    rocketnet_check( checked_capacity == context.payload_capacity );
    rocketnet_check( rocketnet_client_transport_packet_payload( client, &context, &checked_capacity ) == NULL && checked_capacity == 0 );

    for ( int field = 0; field < 6; ++field )
    {
        auto changed = context;

        switch ( field )
        {
            case 0: changed.frame++; break;
            case 1: changed.packet_id++; break;
            case 2: changed.sequence++; break;
            case 3: changed.client_index = -1; break;
            case 4: changed.payload_index = -1; break;
            case 5: changed.payload_capacity = INT_MAX; break;
        }

        rocketnet_check( rocketnet_server_transport_packet_payload( server, &changed, &checked_capacity ) == NULL );

        auto aborted = changed;
        rocketnet_test_shape_asserts = 0;
        rocketnet_assert_function( rocketnet_test_shape_assert_hook );
        rocketnet_server_transport_abort_packet( server, &aborted );
        rocketnet_check( aborted.frame == NULL );
        rocketnet_check( rocketnet_server_transport_finish_packet( server, &changed, 1 ) == 0 );
        rocketnet_functional_restore_assert_function();
        rocketnet_check( rocketnet_test_shape_asserts == ( ROCKETNET_ASSERTS ? 2 : 0 ) );
    }

    rocketnet_check( rocketnet_server_transport_packet_payload( server, &context, &checked_capacity ) == frame );

    auto expired = context;

    // oversize is refused at finish and consumes nothing visible

    rocketnet_server_transport_finish_packet( server, &context, context.payload_capacity + 1 );
    rocketnet_check( rocketnet_server_transport_packet_payload( server, &expired, &checked_capacity ) == NULL );
    rocketnet_test_shape_asserts = 0;
    rocketnet_assert_function( rocketnet_test_shape_assert_hook );
    rocketnet_check( rocketnet_server_transport_finish_packet( server, &expired, 1 ) == 0 );
    rocketnet_functional_restore_assert_function();
    rocketnet_check( rocketnet_test_shape_asserts == ( ROCKETNET_ASSERTS ? 1 : 0 ) );

    // an aborted packet is harmless

    frame = rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
    rocketnet_check( frame );
    rocketnet_server_transport_abort_packet( server, &context );

    // commit: write at the payload pointer, finish, flush, and the client
    // receives exactly those bytes. Each way is one datagram over a real
    // socket unless a pin names loopback, and loopback can drop it
    // (tests/kernel_drops.h).
    //
    // Each way runs in rounds. A round is the case's wait, round_seconds of
    // wall clock, and that alone ends it. There is no pass budget: a 5 s
    // round took 3615 to 4199 passes on the studio under the looping suite,
    // so a budget near 5000 would end rounds early wherever the 1 ms sleep
    // is closer to 1 ms. A datagram later than its round is missing, as
    // before. At the end of a round with the datagram missing, the case prints
    // the round's state and fails by name if the client is no longer
    // connected. Otherwise it asks the loss gate, and the datagram is
    // committed and sent again through the same calls only when the gate's
    // count covers it. That count is the kernel's count of lost datagrams
    // since the case began:
    // - macOS: the datagrams this process's own sockets sent that none of them
    //   received, and at most the loopback interface's drops: each alone could
    //   cover a datagram the library lost or misaddressed.
    // - Linux: the drops of this process's own sockets.
    // - Elsewhere: nothing, and the gate refuses every resend.
    //
    // One gate serves both ways and admits at most ROCKETNET_LOSS_GATE_RESENDS
    // resends. The case therefore ends, red by name or green, within
    // (2 + resends) rounds: 25 s, inside the runner's 120 s case limit.

    const double round_seconds = 5.0;

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, __func__ );

    int received = 0;
    int shape_sends = 0;
    int round_pass = 0;
    bool send = true;

    while ( !received )
    {
        if ( send )
        {
            frame = rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
            rocketnet_check( frame );
            rocketnet_check( context.payload_index == ROCKETNET_FRAME_PAYLOAD_OFFSET );
            memcpy( frame, "shape", 5 );
            rocketnet_check( rocketnet_server_transport_finish_packet( server, &context, 5 ) > 0 );
            rocketnet_server_transport_send_packets( server );
            shape_sends++;
            start = rocketnet_platform_time();
            round_pass = 0;
            send = false;
        }
        round_pass++;

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        // exactly those bytes, and no more copies than were sent
        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 5 );
            rocketnet_check( memcmp( packet, "shape", 5 ) == 0 );
            received++;
        }
        rocketnet_check( received <= shape_sends );

        if ( !received && rocketnet_platform_time() - start >= round_seconds )
        {
            const int state = rocketnet_client_transport_state( client );
            printf( "%s: the client has not received the server's packet: round %d ended after %d passes, %.3f s, %d sent, client state %d\n",
                    __func__, shape_sends, round_pass, rocketnet_platform_time() - start, shape_sends, state );
            fflush( stdout );
            rocketnet_check( state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, 1 ) );
            send = true;
            continue;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    // the reply: exactly those bytes, and no more copies than were sent. After
    // a resend the late original and the resend may land in the same update,
    // so the count is held to the number of sends: one before any resend

    bool replied = false;
    int reply_sends = 0;
    send = true;

    while ( !replied )
    {
        if ( send )
        {
            struct rocketnet_packet_context_t reply;
            uint8_t * reply_frame = rocketnet_client_transport_start_packet( client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &reply );
            rocketnet_check( reply_frame );
            rocketnet_check( reply.payload_index == ROCKETNET_FRAME_PAYLOAD_OFFSET );
            memcpy( reply_frame, "reply", 5 );
            rocketnet_check( rocketnet_client_transport_finish_packet( client, &reply, 5 ) > 0 );
            rocketnet_client_transport_send_packets( client );
            reply_sends++;
            start = rocketnet_platform_time();
            round_pass = 0;
            send = false;
        }
        round_pass++;

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        if ( num_payloads )
        {
            for ( int i = 0; i < num_payloads; i++ )
            {
                int index, bytes;
                uint8_t * payload = rocketnet_server_transport_payload( server, i, &index, &bytes );
                rocketnet_check( payload && index == 0 && bytes == 5 && memcmp( payload, "reply", 5 ) == 0 );
            }
            rocketnet_check( num_payloads <= reply_sends );
            replied = true;
        }

        if ( !replied && rocketnet_platform_time() - start >= round_seconds )
        {
            const int state = rocketnet_client_transport_state( client );
            printf( "%s: the server has not received the client's reply: round %d ended after %d passes, %.3f s, %d sent, client state %d\n",
                    __func__, reply_sends, round_pass, rocketnet_platform_time() - start, reply_sends, state );
            fflush( stdout );
            rocketnet_check( state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, 1 ) );
            send = true;
            continue;
        }

        if ( !replied )
        {
            rocketnet_platform_sleep( 0.001 );
        }
    }

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_client_receive_keeps_payloads_on_bad_capacity()
{
    // A capacity below one refuses at once: it consumes nothing, moves no
    // cursor and counts nothing, so all queued payloads stay for the next
    // call with a buffer that can hold them.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    // The server sends two payloads; the client queues them without any call to
    // receive_packet, so the cursor has not been touched. The batch is valid
    // until the next update, and with the client I/O thread the two datagrams
    // can be published in two batches (docs/CLIENT-IO.md "The receive path:
    // the handoff", RNClientIo IoPublish), so the pair is sent again until
    // one batch holds exactly this round's two, in order (read by index, so
    // the cursor stays untouched and a late payload of an earlier round is
    // never taken for this one).

    bool queued = false;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !queued )
    {
        rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "capacity", 8 );
        rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "second", 6 );
        rocketnet_server_transport_send_packets( server );

        const double sent = rocketnet_platform_time();
        while ( rocketnet_platform_time() - sent < 0.25 && !queued )
        {
            rocketnet_client_transport_update( client, rocketnet_platform_time() );
            rocketnet_server_transport_update( server, rocketnet_platform_time() );

            int first_bytes = 0;
            int second_bytes = 0;
            const uint8_t * first = rocketnet_client_transport_num_payloads( client ) == 2 ? rocketnet_client_transport_payload( client, 0, &first_bytes ) : NULL;
            const uint8_t * second = first ? rocketnet_client_transport_payload( client, 1, &second_bytes ) : NULL;
            if ( first && second && first_bytes == 8 && memcmp( first, "capacity", 8 ) == 0 &&
                 second_bytes == 6 && memcmp( second, "second", 6 ) == 0 )
            {
                queued = true;
            }
            else
            {
                rocketnet_platform_sleep( 0.001 );
            }
        }
    }

    rocketnet_check( queued );
    rocketnet_check( rocketnet_client_transport_num_payloads( client ) == 2 );

    const struct rocketnet_counters_t * counters = rocketnet_client_transport_counters( client );
    const uint64_t refused_before = counters->values[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL];

    // A capacity of zero (and a negative one) returns at once without
    // consuming: the payload is still the cursor's next.

    uint8_t tiny[1];
    rocketnet_check( rocketnet_client_transport_receive_packet( client, tiny, 0 ) == 0 );
    rocketnet_check( rocketnet_client_transport_receive_packet( client, tiny, -8 ) == 0 );
    rocketnet_check( rocketnet_client_transport_receive_packet( client, tiny, -1 ) == 0 );
    rocketnet_check( counters->values[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL] == refused_before );

    // both queued payloads drain intact in send order

    const int capacity = rocketnet_client_transport_max_payload_bytes( client );
    rocketnet_check( capacity >= 8 );

    static uint8_t packet[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    int packet_bytes = rocketnet_client_transport_receive_packet( client, packet, capacity );
    rocketnet_check( packet_bytes == 8 );
    rocketnet_check( memcmp( packet, "capacity", 8 ) == 0 );

    // A zero-capacity call between payloads also leaves the remainder queued

    rocketnet_check( rocketnet_client_transport_receive_packet( client, tiny, 0 ) == 0 );
    rocketnet_check( counters->values[ROCKETNET_COUNTER_RECEIVE_CURSOR_TOO_SMALL] == refused_before );

    packet_bytes = rocketnet_client_transport_receive_packet( client, packet, capacity );
    rocketnet_check( packet_bytes == 6 );
    rocketnet_check( memcmp( packet, "second", 6 ) == 0 );

    // the batch is drained, so subsequent calls return zero

    rocketnet_check( rocketnet_client_transport_receive_packet( client, packet, capacity ) == 0 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_transport_udp_loopback()
{
    // the first packets on a real socket: the whole connect over UDP through
    // loopback, on the transports -- the IO carrying the connection
    // protocol, development keys, exactly the out-of-the-box path. real
    // clocks here; the protocol underneath is the one proven on mocked time.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    // the hub is read only when a pin names loopback, as the CI transport
    // matrix's loopback cell does
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1", &server_config, sizeof( server_config ) );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t loopback_connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), loopback_connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_sized( NULL, loopback_connect_token, &client_config, sizeof( client_config ), rocketnet_platform_time() );
    rocketnet_check( client );

    // pump both until connected, bounded by the wall clock

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_client_transport_client_index( client ) == 0 );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );
    rocketnet_check( rocketnet_server_transport_is_client_connected( server, 0 ) );

    // payloads both ways through the transport surfaces

    int server_received = 0;
    int client_received = 0;
    int sent_to_server = 0;
    int sent_to_client = 0;

    // loopback can drop one (tests/kernel_drops.h): what either side is still
    // short of at the deadline is sent again, by the same transports, only when
    // the kernel counted that many receive drops; a count above ten (a late
    // original after a resend, or a duplicate) fails by name

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, __func__ );
    int quota_to_server = 10;
    int quota_to_client = 10;
    double wait = 5.0;

    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: server received %d of 10, client received %d of 10\n", __func__, server_received, client_received );
            const int missing_at_server = 10 - server_received;
            const int missing_at_client = 10 - client_received;
            rocketnet_check( rocketnet_loss_gate_resend( &gate, missing_at_server + missing_at_client ) );
            quota_to_server += missing_at_server;
            quota_to_client += missing_at_client;
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        if ( sent_to_server < quota_to_server )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "hello", 5 );
            sent_to_server++;
        }

        if ( sent_to_client < quota_to_client )
        {
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "world", 5 );
            sent_to_client++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == 5 );
            rocketnet_check( memcmp( payload, "hello", 5 ) == 0 );
            server_received++;
        }

        // out-of-range indices answer safely rather than trusting the caller

        int oob_client_index, oob_payload_bytes;
        rocketnet_check( rocketnet_server_transport_payload( server, num_payloads, &oob_client_index, &oob_payload_bytes ) == NULL );
        rocketnet_check( rocketnet_server_transport_payload( server, -1, &oob_client_index, &oob_payload_bytes ) == NULL );

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 5 );
            rocketnet_check( memcmp( packet, "world", 5 ) == 0 );
            client_received++;
        }

        rocketnet_check( server_received <= 10 );
        rocketnet_check( client_received <= 10 );

        if ( server_received == 10 && client_received == 10 && sent_to_server == quota_to_server && sent_to_client == quota_to_client )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received == 10 );
    rocketnet_check( client_received == 10 );

    // the deliberate disconnect crosses the wire and the server empties: at
    // once when it is delivered, and within the server's timeout plus the
    // update margin when every copy is lost (rocketnet_functional_slot_free_seconds)

    rocketnet_client_transport_disconnect( client );
    const double slot_free_seconds = rocketnet_functional_slot_free_seconds( &server_config );
    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < slot_free_seconds )
    {
        // the client keeps updating while the server waits: a disconnect burst whose
        // hand-off found the other send ring busy is deferred and goes out on
        // the client's next update (sdk/rocketnet_client_transport.cpp
        // rocketnet_client_transport_disconnect and _fill_destination), not before

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_server_transport_num_connected_clients( server ) == 0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );
    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );

    // Stop may need to drain asynchronous I/O. The public contract requires
    // waiting for STOPPED, not a particular number of updates.

    start = rocketnet_platform_time();

    while ( rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED &&
            rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_transport_state( server ) == ROCKETNET_SERVER_TRANSPORT_STOPPED );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_client_ipv4_without_ipv6_stack()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    // a host with no IPv6 stack must still reach an IPv4 server. the seam
    // makes every IPv6 socket create fail as EAFNOSUPPORT does on such a
    // host, so the bind-family choice is exercised on every build platform.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char ipv4_address[64];
    char ipv6_address[64];
    snprintf( ipv4_address, sizeof( ipv4_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );
    snprintf( ipv6_address, sizeof( ipv6_address ), "[::1]:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    const char * token_addresses[] = { ipv4_address, ipv6_address };
    const uint64_t create_timestamp = rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() );

    rocketnet_check( rocketnet_write_production_connect_token( rocketnet_dev_server_key, ROCKETNET_DEV_PROTOCOL_ID, token_addresses, 2,
                                                               rocketnet_random_uint64(), create_timestamp,
                                                               create_timestamp + ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS,
                                                               ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS, NULL,
                                                               connect_token, sizeof( connect_token ) ) == ROCKETNET_STATUS_OK );

    struct rocketnet_connect_token_t parsed_token;
    struct rocketnet_connect_data_t token_fields;
    rocketnet_read_connect_token( &parsed_token, connect_token );
    rocketnet_read_connect_data( &token_fields, parsed_token.connect_data );
    rocketnet_check( token_fields.address_flags == ( ROCKETNET_ADDRESS_FLAG_IPV4 | ROCKETNET_ADDRESS_FLAG_IPV6 ) );

    rocketnet_platform_set_ipv6_socket_available_for_testing( false );

    rocketnet_test_captured_log_reset();

    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();

    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, NULL, rocketnet_platform_time() );

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    rocketnet_check( client );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "client socket is ipv4 because ipv6 is unavailable on this host" ) != NULL );

    // the same connect and payload exchange as the udp loopback, over IPv4
    // while the host reports no IPv6 stack

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_client_transport_client_index( client ) == 0 );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );
    rocketnet_check( rocketnet_server_transport_is_client_connected( server, 0 ) );

    int server_received = 0;
    int client_received = 0;
    int sent_to_server = 0;
    int sent_to_client = 0;

    // loopback can drop one (tests/kernel_drops.h): what either side is still
    // short of at the deadline is sent again, by the same transports, only when
    // the kernel counted that many receive drops; a count above ten (a late
    // original after a resend, or a duplicate) fails by name

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_client_ipv4_without_ipv6_stack" );
    int quota_to_server = 10;
    int quota_to_client = 10;
    double wait = 5.0;

    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "test_client_ipv4_without_ipv6_stack: server received %d of 10, client received %d of 10\n", server_received, client_received );
            const int missing_at_server = 10 - server_received;
            const int missing_at_client = 10 - client_received;
            rocketnet_check( rocketnet_loss_gate_resend( &gate, missing_at_server + missing_at_client ) );
            quota_to_server += missing_at_server;
            quota_to_client += missing_at_client;
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        if ( sent_to_server < quota_to_server )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "hello", 5 );
            sent_to_server++;
        }

        if ( sent_to_client < quota_to_client )
        {
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "world", 5 );
            sent_to_client++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == 5 );
            rocketnet_check( memcmp( payload, "hello", 5 ) == 0 );
            server_received++;
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 5 );
            rocketnet_check( memcmp( packet, "world", 5 ) == 0 );
            client_received++;
        }

        rocketnet_check( server_received <= 10 );
        rocketnet_check( client_received <= 10 );

        if ( server_received == 10 && client_received == 10 && sent_to_server == quota_to_server && sent_to_client == quota_to_client )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( sent_to_server == quota_to_server );
    rocketnet_check( sent_to_client == quota_to_client );
    rocketnet_check( server_received == 10 );
    rocketnet_check( client_received == 10 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    // an IPv6 server is unreachable without IPv6: the create refuses with
    // the existing no-transport-found status and says why once.

    rocketnet_check( rocketnet_write_test_connect_token( "[::1]:9", rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    int create_status = ROCKETNET_STATUS_OK;

    rocketnet_test_captured_log_reset();
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );

    struct rocketnet_client_transport_t * refused = rocketnet_client_transport_create_internal( NULL, connect_token, NULL, rocketnet_platform_time(), &create_status );

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    rocketnet_check( refused == NULL );
    rocketnet_check( create_status == ROCKETNET_STATUS_NO_TRANSPORT_FOUND );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "ipv6 is unavailable on this host" ) != NULL );

    rocketnet_platform_set_ipv6_socket_available_for_testing( true );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}

void rocketnet_test_transport_stats()
{
    // the bucket rings on both transports over UDP loopback, on a synthetic
    // game clock: the published send rates equal an independent recount of
    // the sends this test made under the same trailing-one-second rule, and
    // after a second of idle game time every published rate is zero --
    // stale buckets drop out

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    double game_time = 100.0;

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, game_time ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, game_time );
    rocketnet_check( client );

    // connect on the synthetic clock, bounded by the wall clock

    double wall_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wall_start < 5.0 )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    // two simulated seconds of traffic, one payload each way per frame. the
    // send times and cumulative wire-counter deltas are recorded so rates can be recounted
    // independently; two seconds ages the handshake's packets out of the
    // window. RN-1 t15 standalone acknowledgments are wire packets too;
    // the rate must include them, independently of the payload count.

    const int num_traffic_frames = 120;

    double send_times[num_traffic_frames];
    uint64_t client_sends[num_traffic_frames], server_sends[num_traffic_frames];
    struct rocketnet_client_transport_stats_t client_stats;
    struct rocketnet_server_transport_stats_t server_stats;
    rocketnet_client_transport_stats( client, &client_stats );
    rocketnet_server_transport_stats( server, &server_stats );

    uint64_t client_sent = client_stats.packets_sent;
    uint64_t server_sent = server_stats.packets_sent;

    uint8_t payload_data[100];
    memset( payload_data, 0x5A, sizeof( payload_data ) );

    for ( int i = 0; i < num_traffic_frames; i++ )
    {
        game_time += 1.0 / 60.0;

        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );

        rocketnet_client_transport_send_packet( client, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packet( server, 0, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packets( server );

        send_times[i] = game_time;
        rocketnet_client_transport_stats( client, &client_stats );
        rocketnet_server_transport_stats( server, &server_stats );
        client_sends[i] = client_stats.packets_sent - client_sent;
        server_sends[i] = server_stats.packets_sent - server_sent;
        client_sent = client_stats.packets_sent;
        server_sent = server_stats.packets_sent;

        uint8_t scratch[ROCKETNET_RECEIVE_CEILING];
        while ( rocketnet_client_transport_receive_packet( client, scratch, (int) sizeof( scratch ) ) > 0 )
        {
        }

        rocketnet_platform_sleep( 0.001 );
    }

    // one more update pair at the final time publishes the window sums

    rocketnet_client_transport_update( client, game_time );
    rocketnet_server_transport_update( server, game_time );

    // the independent recount, under the published numbers' own rule: a
    // send contributes while its bucket is younger than one second

    uint64_t expected_client_sends = 0, expected_server_sends = 0;

    for ( int i = 0; i < num_traffic_frames; i++ )
    {
        if ( send_times[i] + 1.0 >= game_time )
        {
            expected_client_sends += client_sends[i];
            expected_server_sends += server_sends[i];
        }
    }

    rocketnet_check( expected_client_sends > 0 && expected_server_sends > 0 );

    rocketnet_client_transport_stats( client, &client_stats );

    rocketnet_check( client_stats.packets_sent_per_second == (int) expected_client_sends );
    rocketnet_check( client_stats.packets_received_per_second > 0 );
    rocketnet_check( client_stats.bandwidth_sent_kbps > 0 );
    rocketnet_check( client_stats.bandwidth_received_kbps > 0 );
    rocketnet_check( client_stats.rtt > 0.0f );
    rocketnet_check( client_stats.rtt < 1000.0f );
    rocketnet_check( client_stats.jitter >= 0.0f );
    rocketnet_check( client_stats.packet_loss == 0.0f );

    rocketnet_server_transport_stats( server, &server_stats );

    rocketnet_check( server_stats.packets_sent_per_second == expected_server_sends );
    rocketnet_check( server_stats.packets_received_per_second > 0 );
    rocketnet_check( server_stats.bandwidth_sent_kbps > 0.0f );
    rocketnet_check( server_stats.bandwidth_received_kbps > 0.0f );

    // stale bucket exclusion: disconnect, then a second and a half of idle
    // game time. nothing is sent or received, the traffic buckets age past
    // the window, and every published rate returns to zero. responses to
    // packets already in flight can arrive after the disconnect, so the
    // idle window starts over whenever either transport receives one.

    rocketnet_client_transport_disconnect( client );

    rocketnet_client_transport_stats( client, &client_stats );
    rocketnet_server_transport_stats( server, &server_stats );

    uint64_t client_received_seen = client_stats.packets_received;
    uint64_t server_received_seen = server_stats.packets_received;

    int idle_frames = 0;
    int total_frames = 0;
    while ( idle_frames < 90 && total_frames < 1800 )
    {
        total_frames++;
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        rocketnet_client_transport_stats( client, &client_stats );
        rocketnet_server_transport_stats( server, &server_stats );

        if ( client_stats.packets_received != client_received_seen ||
             server_stats.packets_received != server_received_seen )
        {
            client_received_seen = client_stats.packets_received;
            server_received_seen = server_stats.packets_received;
            idle_frames = 0;
        }
        else
        {
            idle_frames++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_client_transport_stats( client, &client_stats );
    rocketnet_check( client_stats.packets_sent_per_second == 0 );
    rocketnet_check( client_stats.packets_received_per_second == 0 );
    rocketnet_check( client_stats.bandwidth_sent_kbps == 0 );
    rocketnet_check( client_stats.bandwidth_received_kbps == 0 );
    rocketnet_check( client_stats.packet_loss == 0.0f );

    rocketnet_server_transport_stats( server, &server_stats );
    rocketnet_check( server_stats.packets_sent_per_second == 0 );
    rocketnet_check( server_stats.packets_received_per_second == 0 );
    rocketnet_check( server_stats.bandwidth_sent_kbps == 0.0f );
    rocketnet_check( server_stats.bandwidth_received_kbps == 0.0f );

    // the server heard the disconnect burst: a burst whose hand-off the I/O
    // thread deferred is retried by the next update after the connection
    // reset, and still goes to the server (rocketnet_client_transport_io_hand_off).
    // A burst that never arrives leaves the server sending keep-alives the
    // client counts as received.

    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, game_time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_client_ack_stats_computed_on_read()
{
    // the ack statistics are computed when they are read, not on every
    // update: update must not touch the counter, and one stats getter call
    // advances it by exactly one

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    double game_time = 1000.0;

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, game_time ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, game_time );
    rocketnet_check( client );

    // connect on the synthetic clock, bounded by the wall clock

    double wall_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wall_start < 5.0 )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    // sixty frames of traffic, one payload each way, acks flowing

    uint8_t payload_data[64];
    memset( payload_data, 0x5A, sizeof( payload_data ) );

    for ( int i = 0; i < 60; i++ )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );

        rocketnet_client_transport_send_packet( client, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packet( server, 0, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packets( server );

        uint8_t scratch[ROCKETNET_RECEIVE_CEILING];
        while ( rocketnet_client_transport_receive_packet( client, scratch, (int) sizeof( scratch ) ) > 0 )
        {
        }

        rocketnet_platform_sleep( 0.001 );
    }

    // (a) client-only updates must not recompute the ack statistics

#if ROCKETNET_DEV
    const unsigned long long before = g_client_ack_stats_count.load( std::memory_order_relaxed );
#endif // #if ROCKETNET_DEV

    for ( int i = 0; i < 30; i++ )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
    }

#if ROCKETNET_DEV
    rocketnet_check( g_client_ack_stats_count.load( std::memory_order_relaxed ) == before );
#endif // #if ROCKETNET_DEV

    // (b) one stats read recomputes them exactly once

    struct rocketnet_client_transport_stats_t stats;
    rocketnet_client_transport_stats( client, &stats );
#if ROCKETNET_DEV
    rocketnet_check( g_client_ack_stats_count.load( std::memory_order_relaxed ) == before + 1 );
#endif // #if ROCKETNET_DEV

    // (c) sane rtt and zero loss on the clean loopback

    rocketnet_check( stats.rtt > 0.0f && stats.rtt < 1000.0f );
    rocketnet_check( stats.packet_loss == 0.0f );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, game_time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

// The NaN update is clamped and counted without asserting. A returning hook
// observes any regression without trapping before the count can be checked.

static int rocketnet_test_update_time_clamped_asserts = 0;

static void rocketnet_test_update_time_clamped_assert_hook( const char * condition, const char * function, const char * file, int line )
{
    (void) condition;
    (void) function;
    (void) file;
    (void) line;
    rocketnet_test_update_time_clamped_asserts++;
}

void rocketnet_test_transport_update_time_clamped()
{
    // RULING 9: a NaN update must not freeze a transport. a connected pair, a
    // NaN server update (clamped to the last good time, one counted misuse),
    // then valid updates with the client silent: the server still times the
    // client out at the token's timeout. without the clamp the NaN poisons the
    // clock and the misuse is never counted.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    double game_time = 100.0;

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, game_time ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, game_time );
    rocketnet_check( client );

    // connect on the synthetic clock, bounded by the wall clock

    double wall_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wall_start < 5.0 )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    const uint64_t misuse_before = rocketnet_api_misuse_count();

    // one NaN update, clamped and counted without an assert in any build

    rocketnet_test_update_time_clamped_asserts = 0;
    rocketnet_assert_function( rocketnet_test_update_time_clamped_assert_hook );

    rocketnet_server_transport_update( server, (double) NAN );

    rocketnet_functional_restore_assert_function();

    rocketnet_check( rocketnet_api_misuse_count() == misuse_before + 1 );

    rocketnet_check( rocketnet_test_update_time_clamped_asserts == 0 );

    // the client now goes silent: only the server is updated, and its clock
    // advances past the token's ten second timeout

    double timeout_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - timeout_start < 5.0 )
    {
        game_time += 1.0;
        rocketnet_server_transport_update( server, game_time );
        if ( rocketnet_server_transport_num_connected_clients( server ) == 0 )
        {
            break;
        }
        if ( game_time > 100.0 + 20.0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_transport_packet_loss_stats()
{
    // The client's packet_loss is outbound ACK loss: eligible retained sends
    // not yet acknowledged, and 0 when none are eligible. The server assigns
    // a session sequence only when finish commits the payload, so an aborted
    // start takes none. Clean traffic reads 0, and the aborts stay at 0.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    double game_time = 100.0;

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, game_time ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, game_time );
    rocketnet_check( client );

    // This handshake uses real sockets and a real receive thread. Advancing
    // virtual time by 1/60 per 1 ms wait gives that thread only ~300 ms before
    // a five-second protocol deadline. Use actual elapsed time for connection;
    // the controlled virtual cadence below still drives the statistics case.

    const double connect_time = game_time;
    double wall_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wall_start < 5.0 )
    {
        game_time = connect_time + rocketnet_platform_time() - wall_start;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    if ( rocketnet_client_transport_state( client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        printf( "packet loss test connect failed: %s, server clients %d\n",
                rocketnet_client_transport_state_name( rocketnet_client_transport_state( client ) ),
                rocketnet_server_transport_num_connected_clients( server ) );
    }
    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    uint8_t payload_data[64];
    memset( payload_data, 0xA5, sizeof( payload_data ) );

    // Clean traffic. packet_loss is outbound ACK loss, not a receive-gap
    // count. These updates do not fill the newest half-window, so no send is
    // eligible and the published loss is 0.

    for ( int i = 0; i < 45; i++ )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        rocketnet_server_transport_send_packet( server, 0, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    struct rocketnet_client_transport_stats_t client_stats;
    rocketnet_client_transport_stats( client, &client_stats );
    rocketnet_check( client_stats.packet_loss == 0.0f );

    // Abort ten starts on the server. Each takes no session sequence. The
    // client's packet_loss is outbound ACK loss, and it stays 0: this run
    // still has no eligible retained send. 30 + 20 keeps the old iteration
    // count and is not a live safety margin.

    for ( int i = 0; i < 10; i++ )
    {
        struct rocketnet_packet_context_t context;
        rocketnet_check( rocketnet_server_transport_start_packet( server, 0, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context ) );
        rocketnet_server_transport_abort_packet( server, &context );
    }

    const int outbound_ack_loss_check_packets = 30 + 20;
    for ( int i = 0; i < outbound_ack_loss_check_packets; i++ )
    {
        game_time += 1.0 / 60.0;
        rocketnet_client_transport_update( client, game_time );
        rocketnet_server_transport_update( server, game_time );
        rocketnet_server_transport_send_packet( server, 0, payload_data, sizeof( payload_data ) );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_client_transport_stats( client, &client_stats );
    rocketnet_check( client_stats.packet_loss == 0.0f );

    rocketnet_client_transport_disconnect( client );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, game_time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

static void rocketnet_test_wait_socket_readable( rocketnet_platform_socket_t * socket, const char * phase )
{
    const double deadline = rocketnet_platform_time() + 30.0;

    for ( ;; )
    {
        fd_set readable;
        FD_ZERO( &readable );
        FD_SET( socket->handle, &readable );

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 10000;

        const int ready = select( (int) socket->handle + 1, &readable, NULL, NULL, &tv );
        if ( ready > 0 )
        {
            return;
        }
        if ( ready < 0 && errno == EINTR )
        {
            continue;
        }

        if ( ready < 0 )
        {
            fprintf( stderr, "harness error: %s select failed (errno=%d)\n", phase, errno );
            rocketnet_check( 0 );
            return;
        }

        if ( rocketnet_platform_time() >= deadline )
        {
            fprintf( stderr, "harness timeout: %s did not become readable within the 30 s watchdog; this is a hung harness, not a transport performance failure\n", phase );
            rocketnet_check( 0 );
            return;
        }
    }
}

static void rocketnet_test_platform_socket_exchange( const char * address, int mode, float timeout )
{
    rocketnet_address_t bind_address;
    rocketnet_address_t local_address;
    rocketnet_address_parse( &bind_address, address );
    rocketnet_address_parse( &local_address, address );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, mode, timeout, 64 * 1024, 64 * 1024 );
    rocketnet_check( socket );
    local_address.port = bind_address.port;

    uint8_t sent[256];
    uint8_t received[256];
    for ( int i = 0; i < (int) sizeof( sent ); i++ )
    {
        sent[i] = (uint8_t) ( i * 37 + 11 );
    }

    memset( received, 0, sizeof( received ) );

    // The wrapper's send returns void by design (errors are dropped by
    // the platform layer), so a successful send is proven by the exact
    // receipt asserted below: length, source and byte-exact payload.

    rocketnet_platform_socket_send_packet( socket, &local_address, sent, (int) sizeof( sent ) );

    // The receive first observes readiness under the shared harness
    // watchdog, so a missing datagram fails as a harness timeout instead of
    // a drained receive.

    rocketnet_address_t from;

    rocketnet_test_wait_socket_readable( socket, address );

    const int got = rocketnet_platform_socket_receive_packet( socket, &from, received, (int) sizeof( received ) );
    rocketnet_check( got == (int) sizeof( sent ) );

    rocketnet_check( from.type == bind_address.type );
    rocketnet_check( from.port == local_address.port );
    rocketnet_check( rocketnet_address_equal( &from, &local_address ) );
    rocketnet_check( memcmp( received, sent, sizeof( sent ) ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

void rocketnet_test_platform_socket()
{
    rocketnet_test_platform_socket_exchange( "127.0.0.1", ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f );
    rocketnet_test_platform_socket_exchange( "[::1]", ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

static void rocketnet_test_darwin_oversize_receive( const char * pump )
{
    uint8_t send_data[8192];
    for ( int i = 0; i < (int) sizeof( send_data ); ++i )
    {
        send_data[i] = (uint8_t) i;
    }

    const int sizes[] = { ROCKETNET_RECEIVE_CEILING, ROCKETNET_RECEIVE_CEILING + 1, (int) sizeof( send_data ) };

    for ( int i = 0; i < 3; ++i )
    {
        // a fresh socket per size, so a late copy of one size is never read as the next

        rocketnet_address_t bind_address;
        rocketnet_address_t local_address;
        rocketnet_address_parse( &bind_address, "127.0.0.1" );
        rocketnet_address_parse( &local_address, "127.0.0.1" );

        rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024, pump );
        rocketnet_check( socket != NULL );
        rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );
        local_address.port = bind_address.port;

        struct
        {
            uint8_t before[16];
            uint8_t data[ROCKETNET_RECEIVE_CEILING];
            uint8_t after[16];
        } receive;
        memset( &receive, 0xA5, sizeof( receive ) );

        // Loopback UDP can lose a datagram before it reaches the socket under
        // host memory pressure: a kernel drop, or a sendto ENOBUFS the socket
        // only counts. This leg is about what the receive does with each size,
        // not about one datagram surviving, so the same datagram is resent
        // every 250 ms within the 5 s watchdog, and read once more after it.

        rocketnet_address_t from;
        int packet_bytes = 0;
        int num_received = 0;
        int sends = 0;
        double send_time = 0.0;
        const double start_time = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start_time < 5.0 )
        {
            if ( sends == 0 || rocketnet_platform_time() - send_time >= 0.25 )
            {
                rocketnet_platform_socket_send_packet( socket, &local_address, send_data, sizes[i] );
                send_time = rocketnet_platform_time();
                sends++;
            }
            num_received = rocketnet_platform_socket_receive_packets( socket, &from, receive.data, sizeof( receive.data ), &packet_bytes, 1 );
            if ( num_received > 0 )
            {
                break;
            }
            rocketnet_platform_sleep( 0.001 );
        }

        if ( num_received <= 0 )
        {
            num_received = rocketnet_platform_socket_receive_packets( socket, &from, receive.data, sizeof( receive.data ), &packet_bytes, 1 );
        }

        if ( num_received <= 0 )
        {
            const char * live_pump = rocketnet_platform_socket_pump( socket );
            fprintf( stderr, "harness timeout: darwin oversize datagram (%s, %d bytes) did not arrive within the 5 s watchdog; sender: %d sends, send_failures %llu; receiver: pump %s%s, receive_empties %llu, receive_refused_sources %llu\n",
                     pump, sizes[i], sends, (unsigned long long) rocketnet_platform_socket_send_failures( socket ),
                     live_pump, strcmp( live_pump, pump ) != 0 ? " (msgx paused)" : "",
                     (unsigned long long) rocketnet_platform_receive_empties(), (unsigned long long) rocketnet_platform_receive_refused_sources() );
        }

        rocketnet_check( packet_bytes == sizes[i] );
        rocketnet_check( rocketnet_address_equal( &from, &local_address ) );
        rocketnet_check( memcmp( receive.data, send_data, sizeof( receive.data ) ) == 0 );

        for ( int j = 0; j < 16; ++j )
        {
            rocketnet_check( receive.before[j] == 0xA5 );
            rocketnet_check( receive.after[j] == 0xA5 );
        }

        rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), pump ) == 0 );

        rocketnet_platform_socket_destroy( socket );
    }
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

void rocketnet_test_receive_drops_oversize_datagram()
{
    // The caller provides exactly ROCKETNET_RECEIVE_CEILING bytes, but
    // a larger datagram must retain its original length rather than appear
    // to be a valid packet truncated to the ceiling. Truncation happens in
    // the kernel, so this needs a real socket and lives here rather than over
    // the unit suite's in-memory simulator.

    rocketnet_address_t bind_address;
    rocketnet_address_t local_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );
    rocketnet_address_parse( &local_address, "127.0.0.1" );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024 );
    rocketnet_check( socket != NULL );

    local_address.port = bind_address.port;

    // one byte past the fixed receive ceiling, with a valid prefilter header

    uint8_t send_data[ROCKETNET_RECEIVE_CEILING + 1];
    memset( send_data, 0, sizeof( send_data ) );
    send_data[0] = ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET;

    // Loopback UDP can lose a datagram before it reaches the socket on a
    // loaded host (a kernel drop, or a sendto ENOBUFS the socket only
    // counts). This leg is about the length the receive reports, not about
    // one datagram surviving, so the same datagram is resent every 250 ms
    // within the 5 s watchdog, and read once more after it, as in
    // rocketnet_test_darwin_oversize_receive.

    uint8_t receive_data[ROCKETNET_RECEIVE_CEILING];
    rocketnet_address_t from;
    int packet_bytes = 0;
    int num_received = 0;
    int sends = 0;
    double send_time = 0.0;
    const double start_time = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start_time < 5.0 )
    {
        if ( sends == 0 || rocketnet_platform_time() - send_time >= 0.25 )
        {
            rocketnet_platform_socket_send_packet( socket, &local_address, send_data, sizeof( send_data ) );
            send_time = rocketnet_platform_time();
            sends++;
        }
        num_received = rocketnet_platform_socket_receive_packets( socket, &from, receive_data, ROCKETNET_RECEIVE_CEILING, &packet_bytes, 1 );
        if ( num_received > 0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    if ( num_received <= 0 )
    {
        num_received = rocketnet_platform_socket_receive_packets( socket, &from, receive_data, ROCKETNET_RECEIVE_CEILING, &packet_bytes, 1 );
    }

    if ( num_received <= 0 )
    {
        fprintf( stderr, "harness timeout: oversize datagram did not arrive within the 5 s watchdog; sender: %d sends, send_failures %llu; receiver: receive_empties %llu, receive_refused_sources %llu\n",
                 sends, (unsigned long long) rocketnet_platform_socket_send_failures( socket ),
                 (unsigned long long) rocketnet_platform_receive_empties(), (unsigned long long) rocketnet_platform_receive_refused_sources() );
    }

    // the datagram is reported whole, not truncated to the ceiling

    rocketnet_check( packet_bytes == ROCKETNET_RECEIVE_CEILING + 1 );

#if ROCKETNET_DEV && ( ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC )
    // Live portable server + real token client, public CONNECTED handshake.
    // The private socket registry identifies the sole new client socket; the
    // over-ceiling datagram is sent through that admitted client socket. No
    // OS connect and no new seam. This leg exists only in the DEV functional
    // target; the raw-wrapper production coverage above always runs.

    // this leg is about the portable server's receive, so a pinned suite's
    // transport pins are cleared while it runs and put back after

    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    snprintf( server_config.transport, sizeof( server_config.transport ), "portable" );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "portable" ) == 0 );

    char token_address[64];
    snprintf( token_address, sizeof( token_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( token_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "portable" );

    struct rocketnet_platform_socket_t * before[64];
    const int num_before = rocketnet_platform_sockets_for_testing( before, 64 );
    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    struct rocketnet_platform_socket_t * after[64];
    const int num_after = rocketnet_platform_sockets_for_testing( after, 64 );
    struct rocketnet_platform_socket_t * client_socket = NULL;
    for ( int i = 0; i < num_after; i++ )
    {
        bool old = false;

        for ( int j = 0; j < num_before; j++ )
        {
            old = old || before[j] == after[i];
        }

        if ( !old )
        {
            rocketnet_check( client_socket == NULL );
            client_socket = after[i];
        }
    }

    rocketnet_check( client_socket != NULL );

    rocketnet_address_t server_address;
    rocketnet_address_parse( &server_address, "127.0.0.1" );
    server_address.port = rocketnet_server_transport_port( server );

    const double connect_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - connect_start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    if ( rocketnet_client_transport_state( client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED || rocketnet_server_transport_num_connected_clients( server ) != 1 )
    {
        fprintf( stderr, "harness timeout: live oversize handshake did not connect within the 5 s watchdog; this is a hung harness, not a transport performance failure\n" );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    const struct rocketnet_counters_t * server_counters = rocketnet_server_transport_counters( server );
    const uint64_t before_too_large = server_counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE];

    // resent every 250 ms until counted, for the same loopback loss as above;
    // each datagram that arrives is counted once, so the count rises by at
    // least one and by no more than the datagrams sent

    int live_sends = 0;
    double live_send_time = 0.0;
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        if ( live_sends == 0 || rocketnet_platform_time() - live_send_time >= 0.25 )
        {
            rocketnet_platform_socket_send_packet( client_socket, &server_address, send_data, (int) sizeof( send_data ) );
            live_send_time = rocketnet_platform_time();
            live_sends++;
        }
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( server_counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE] > before_too_large )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    if ( server_counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE] == before_too_large )
    {
        fprintf( stderr, "harness timeout: live server did not count the oversize datagram within the 5 s watchdog; this is a hung harness, not a transport performance failure\n" );
    }

    rocketnet_check( server_counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE] >= before_too_large + 1 );
    rocketnet_check( server_counters->values[ROCKETNET_COUNTER_PREFILTER_TOO_LARGE] <= before_too_large + (uint64_t) live_sends );
    rocketnet_check( rocketnet_server_transport_num_payloads( server ) == 0 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_PREFILTER_TOO_LARGE );

    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
#endif // #if ROCKETNET_DEV && ( ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC )

    rocketnet_platform_socket_destroy( socket );

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    rocketnet_test_darwin_oversize_receive( "msgx" );
    rocketnet_test_darwin_oversize_receive( "portable" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
}

// the batch pump seam: every platform serves it -- portable loops
// underneath on most, darwin's batched syscalls when the runtime probe
// admits them -- and these tests pin the seam contract itself, so they run
// identically over either implementation. packets are verified by content
// (index and pattern), never by arrival order.

#define ROCKETNET_TEST_PUMP_PACKETS 100         // several pump chunks, with a short final chunk
#define ROCKETNET_TEST_PUMP_STRIDE  ROCKETNET_RECEIVE_CEILING        // the transport's own receive ceiling

// the pump each platform must be running when nothing forces portable: on
// macOS the msgx pump, everywhere else the portable loop. asserted inside
// the exchange so a silently-degraded transport can never pass the suite as
// "tested" -- the batch tests would otherwise green over the fallback.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#define ROCKETNET_TEST_EXPECTED_PUMP "msgx"
#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#define ROCKETNET_TEST_EXPECTED_PUMP "portable"
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC


// receive `count` datagrams of sends[] (each carries its index in byte 0)
// into the arrays from slot 0, asking for up to `capacity`. Loopback can drop one
// (tests/kernel_drops.h): what is still missing at the deadline is sent again
// through the batch pump only when the kernel counted that many receive drops;
// otherwise the loss is the pump's and the case fails. Returns the count
// received; a late original after a resend lands twice and fails the caller's
// exactly-once check.

static int rocketnet_test_pump_receive( rocketnet_platform_socket_t * socket, struct rocketnet_loss_gate_t * gate, const struct rocketnet_platform_send_t * sends,
                                        int count, int capacity, rocketnet_address_t * from, uint8_t * receive_data, int * packet_bytes )
{
    int received = 0;
    double wait = 5.0;
    double start_time = rocketnet_platform_time();
    while ( received < count )
    {
        if ( rocketnet_platform_time() - start_time >= wait )
        {
            printf( "%s: received %d of %d\n", gate->name, received, count );
            rocketnet_check( rocketnet_loss_gate_resend( gate, count - received ) );

            bool arrived[ROCKETNET_TEST_PUMP_PACKETS];
            memset( arrived, 0, sizeof( arrived ) );
            for ( int i = 0; i < received; i++ )
            {
                const int index = receive_data[(size_t) i * ROCKETNET_TEST_PUMP_STRIDE];
                if ( index < count )
                {
                    arrived[index] = true;
                }
            }

            struct rocketnet_platform_send_t missing[ROCKETNET_TEST_PUMP_PACKETS];
            int num_missing = 0;
            for ( int i = 0; i < count; i++ )
            {
                if ( !arrived[i] )
                {
                    missing[num_missing++] = sends[i];
                }
            }

            rocketnet_platform_socket_send_packets( socket, missing, num_missing );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start_time = rocketnet_platform_time();
        }

        received += rocketnet_platform_socket_receive_packets( socket,
                                                               from + received,
                                                               receive_data + (size_t) received * ROCKETNET_TEST_PUMP_STRIDE,
                                                               ROCKETNET_TEST_PUMP_STRIDE,
                                                               packet_bytes + received,
                                                               capacity - received );
    }

    return received;
}

static void rocketnet_test_pump_exchange( const char * bind_string, const char * local_string, const char * expected_pump, const char * requested_pump = NULL )
{
    rocketnet_address_t bind_address;
    rocketnet_address_t local_address;
    rocketnet_address_parse( &bind_address, bind_string );
    rocketnet_address_parse( &local_address, local_string );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024, requested_pump );
    rocketnet_check( socket );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), expected_pump ) == 0 );
    local_address.port = bind_address.port;

    // batch send: varied sizes, a content pattern keyed by index

    static uint8_t send_data[ROCKETNET_TEST_PUMP_PACKETS][512];
    struct rocketnet_platform_send_t sends[ROCKETNET_TEST_PUMP_PACKETS];

    for ( int i = 0; i < ROCKETNET_TEST_PUMP_PACKETS; i++ )
    {
        const int bytes = 32 + i * 4;

        send_data[i][0] = (uint8_t) i;
        for ( int j = 1; j < bytes; j++ )
        {
            send_data[i][j] = (uint8_t) ( i + j );
        }

        sends[i].to = &local_address;
        sends[i].packet_data = send_data[i];
        sends[i].packet_bytes = bytes;
    }

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "pump exchange" );

    rocketnet_platform_socket_send_packets( socket, sends, ROCKETNET_TEST_PUMP_PACKETS );

    // batch receive: drain until everything sent has arrived. loopback
    // delivery can trickle, so poll under a deadline rather than assume
    // one call sees the batch whole.

    static rocketnet_address_t from[ROCKETNET_TEST_PUMP_PACKETS];
    static int packet_bytes[ROCKETNET_TEST_PUMP_PACKETS];
    static uint8_t receive_data[ROCKETNET_TEST_PUMP_PACKETS * ROCKETNET_TEST_PUMP_STRIDE];

    int received = rocketnet_test_pump_receive( socket, &gate, sends, ROCKETNET_TEST_PUMP_PACKETS, ROCKETNET_TEST_PUMP_PACKETS, from, receive_data, packet_bytes );

    rocketnet_check( received == ROCKETNET_TEST_PUMP_PACKETS );

    // every packet arrived whole, correctly sized, correctly attributed --
    // and exactly once

    bool seen[ROCKETNET_TEST_PUMP_PACKETS];
    memset( seen, 0, sizeof( seen ) );
    for ( int i = 0; i < ROCKETNET_TEST_PUMP_PACKETS; i++ )
    {
        rocketnet_check( rocketnet_address_equal( &from[i], &local_address ) );

        const uint8_t * packet = receive_data + (size_t) i * ROCKETNET_TEST_PUMP_STRIDE;
        const int index = packet[0];
        rocketnet_check( index < ROCKETNET_TEST_PUMP_PACKETS );
        rocketnet_check( !seen[index] );
        seen[index] = true;
        rocketnet_check( packet_bytes[i] == 32 + index * 4 );
        for ( int j = 1; j < packet_bytes[i]; j++ )
        {
            rocketnet_check( packet[j] == (uint8_t) ( index + j ) );
        }
    }

    // a drained socket returns zero

    rocketnet_check( rocketnet_platform_socket_receive_packets( socket, from, receive_data, ROCKETNET_TEST_PUMP_STRIDE, packet_bytes, ROCKETNET_TEST_PUMP_PACKETS ) == 0 );

    // a partial batch returns short without blocking: send 3, ask for many

    for ( int i = 0; i < 3; i++ )
    {
        rocketnet_platform_socket_send_packet( socket, &local_address, send_data[i], 32 + i * 4 );
    }

    received = rocketnet_test_pump_receive( socket, &gate, sends, 3, ROCKETNET_TEST_PUMP_PACKETS, from, receive_data, packet_bytes );

    rocketnet_check( received == 3 );

    // the pump is still the expected one AFTER the exchange, not merely at
    // create. the create-time assertion pins only the probe (which
    // exercises recvmsg_x alone); a send-half-only breakage -- the
    // realistic ABI-drift regression -- would pause the pump mid-exchange
    // and finish portable, and the review demonstrated the whole suite
    // greening over exactly that. the pause outlives any test by design
    // (60 s), so a mid-exchange degradation cannot hide from this line.

    rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), expected_pump ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

void rocketnet_test_platform_batch_pump()
{
    rocketnet_test_pump_exchange( "127.0.0.1", "127.0.0.1", ROCKETNET_TEST_EXPECTED_PUMP );

    rocketnet_test_pump_exchange( "[::1]", "[::1]", ROCKETNET_TEST_EXPECTED_PUMP );
}

void rocketnet_test_platform_batch_pump_degraded()
{
    // The explicit portable request exercises the same seam and behavior as a
    // runtime degradation without adding another environment spelling.

    rocketnet_test_pump_exchange( "127.0.0.1", "127.0.0.1", "portable", "portable" );
}

#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

// zero-length chaff injection: a zero-length datagram is
// legal UDP, and before this round the portable path treated one as
// "socket drained" -- byte-less chaff capped every drain at one packet, a
// standing DoS lever. both pumps now share skip-and-continue semantics,
// pinned here by injecting chaff between real packets from one raw socket
// (one source socket, so loopback preserves the interleaving) and
// requiring every real packet back, in order, contents intact -- which
// also proves the msgx compaction memmove, since kept packets after a
// mid-chunk skip must move down a slot.

// Completion observation, per injected datagram. Linux SO_MEMINFO and macOS
// FIONREAD both include queue overhead, so neither is a payload byte count.
// Each datagram, including zero-length chaff, increases that accounting.
// Wait for strict growth after each send before sending the next datagram;
// with no concurrent receiver, the growth belongs to that one send. The
// shared 30 s watchdog only ends a hung harness, never proves arrival.
static int rocketnet_test_queue_accounting( rocketnet_platform_socket_t * socket )
{
#if defined( __APPLE__ )
    int queued = 0;
    if ( ioctl( socket->handle, FIONREAD, &queued ) != 0 )
    {
        return -1;
    }
    return queued;
#elif defined( __linux__ )
    uint32_t mem[SK_MEMINFO_VARS];
    socklen_t len = sizeof( mem );
    if ( getsockopt( socket->handle, SOL_SOCKET, SO_MEMINFO, mem, &len ) != 0 )
    {
        return -1;
    }
    return (int) mem[SK_MEMINFO_RMEM_ALLOC];
#else
    (void) socket;
    return -1;
#endif // #if defined( __APPLE__ )
}

struct rocketnet_test_queue_wait_t
{
    int accounting;
    double deadline;
};

static void rocketnet_test_queue_wait_init( rocketnet_platform_socket_t * socket, rocketnet_test_queue_wait_t * wait, const char * phase )
{
    wait->accounting = rocketnet_test_queue_accounting( socket );
    wait->deadline = rocketnet_platform_time() + 30.0;
    if ( wait->accounting < 0 )
    {
        fprintf( stderr, "harness error: %s could not read the queue accounting (errno=%d)\n", phase, errno );
        rocketnet_check( 0 );
    }
}

// At a watchdog timeout: print the accounting and what the queue holds,
// counted by draining it with plain recv (zero-length chaff included). The
// socket is not used again after this.

static void rocketnet_test_queue_report( rocketnet_platform_socket_t * socket, int target_accounting, const char * phase )
{
    const int accounting = rocketnet_test_queue_accounting( socket );
    int datagrams = 0;
    int chaff = 0;
    uint8_t scratch[ROCKETNET_TEST_PUMP_STRIDE];
    for ( ;; )
    {
        const ssize_t bytes = recv( socket->handle, scratch, sizeof( scratch ), MSG_DONTWAIT );
        if ( bytes < 0 )
        {
            break;
        }
        datagrams++;
        if ( bytes == 0 )
        {
            chaff++;
        }
    }
    fprintf( stderr, "harness timeout: %s: queued accounting %d, waiting to exceed %d; %d datagrams in the queue (%d zero-length)\n",
             phase, accounting, target_accounting, datagrams, chaff );
}

// false only at the 30 s watchdog, after the queue state is printed: an
// injected datagram the kernel accepted never reached the queue.

static bool rocketnet_test_queue_wait_datagram( rocketnet_platform_socket_t * socket, rocketnet_test_queue_wait_t * wait, const char * phase )
{
    const int target_accounting = wait->accounting;
    for ( ;; )
    {
        const int queued = rocketnet_test_queue_accounting( socket );
        if ( queued < 0 )
        {
            fprintf( stderr, "harness error: %s could not read the queue accounting (errno=%d)\n", phase, errno );
            rocketnet_check( 0 );
            return false;
        }
        if ( queued > target_accounting )
        {
            wait->accounting = queued;
            return true;
        }
        fd_set readable;
        FD_ZERO( &readable );
        FD_SET( socket->handle, &readable );

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 10000;

        const int ready = select( socket->handle + 1, &readable, NULL, NULL, &tv );
        if ( ready < 0 && errno == EINTR )
        {
            continue;
        }

        if ( ready < 0 )
        {
            fprintf( stderr, "harness error: %s select failed (errno=%d)\n", phase, errno );
            rocketnet_check( 0 );
            return false;
        }

        if ( rocketnet_platform_time() >= wait->deadline )
        {
            fprintf( stderr, "harness timeout: %s did not complete within the 30 s watchdog; this is a hung harness, not a transport performance failure\n", phase );
            rocketnet_test_queue_report( socket, target_accounting, phase );
            return false;
        }
    }
}

// The batch phase's injection: 74 datagrams from one plain socket, each
// observed queued before the next is sent. false when one never arrived.

static bool rocketnet_test_chaff_inject_batch( rocketnet_platform_socket_t * socket, int injector, const struct sockaddr_in * to,
                                               uint8_t * real_packet, int num_real, int * sent_real )
{
    const char * phase = "batch chaff exchange";
    *sent_real = 0;

    rocketnet_test_queue_wait_t batch_wait;
    rocketnet_test_queue_wait_init( socket, &batch_wait, phase );
    rocketnet_check( sendto( injector, real_packet, 0, 0, (const struct sockaddr *) to, sizeof( *to ) ) == 0 );
    if ( !rocketnet_test_queue_wait_datagram( socket, &batch_wait, phase ) )
    {
        return false;
    }

    for ( int i = 0; i < num_real; i++ )
    {
        const int bytes = 24 + i;

        real_packet[0] = (uint8_t) i;
        for ( int j = 1; j < bytes; j++ )
        {
            real_packet[j] = (uint8_t) ( 3 * i + j );
        }

        rocketnet_check( sendto( injector, real_packet, (size_t) bytes, 0, (const struct sockaddr *) to, sizeof( *to ) ) == bytes );
        if ( !rocketnet_test_queue_wait_datagram( socket, &batch_wait, phase ) )
        {
            return false;
        }
        ( *sent_real )++;

        if ( ( i % 2 ) == 1 )
        {
            rocketnet_check( sendto( injector, real_packet, 0, 0, (const struct sockaddr *) to, sizeof( *to ) ) == 0 );
            if ( !rocketnet_test_queue_wait_datagram( socket, &batch_wait, phase ) )
            {
                return false;
            }
        }
    }

    rocketnet_check( sendto( injector, real_packet, 0, 0, (const struct sockaddr *) to, sizeof( *to ) ) == 0 );
    return rocketnet_test_queue_wait_datagram( socket, &batch_wait, phase );
}

static void rocketnet_test_pump_chaff_exchange( const char * requested_pump = NULL )
{
    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024, requested_pump );
    rocketnet_check( socket );

    const char * pump_at_create = rocketnet_platform_socket_pump( socket );

    int injector = ::socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    rocketnet_check( injector >= 0 );

    struct sockaddr_in to;
    memset( &to, 0, sizeof( to ) );
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    to.sin_port = htons( bind_address.port );

    // interleave: chaff leads, trails, and lands between every couple of
    // real packets, crossing msgx chunk boundaries (48 real > one chunk)

    const int num_real = 48;
    uint8_t real_packet[256];
    int sent_real = 0;

    // A datagram the kernel accepted but never queued is the machine, not the
    // library (nothing below the batch receive touches it): the queue state is
    // printed, and the injection runs once more on a fresh pump socket. A
    // second loss fails. The one-call batch oracle below is unchanged.

    if ( !rocketnet_test_chaff_inject_batch( socket, injector, &to, real_packet, num_real, &sent_real ) )
    {
        fprintf( stderr, "batch chaff exchange: an injected datagram never reached the queue; injecting once more on a fresh socket\n" );
        rocketnet_platform_socket_destroy( socket );
        rocketnet_address_parse( &bind_address, "127.0.0.1" );
        socket = rocketnet_platform_socket_create_with_pump( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024, requested_pump );
        rocketnet_check( socket );
        pump_at_create = rocketnet_platform_socket_pump( socket );
        to.sin_port = htons( bind_address.port );
        rocketnet_check( rocketnet_test_chaff_inject_batch( socket, injector, &to, real_packet, num_real, &sent_real ) );
    }

    // drain through the batch pump: every real packet, in order, intact --
    // and in ONE receive_packets call, because a retry loop here greens
    // over the exact bug this test names (the review measured it: an
    // unfixed path consumes chaff between calls, so retries make
    // progress). loopback arrival is asynchronous (also measured: a
    // recvfrom immediately after sendto answers EAGAIN), so each send
    // above is waited on individually before the next by observing
    // queue-accounting growth for that datagram. No settle sleep.

    static rocketnet_address_t from[ROCKETNET_TEST_PUMP_PACKETS];
    static int packet_bytes[ROCKETNET_TEST_PUMP_PACKETS];
    static uint8_t receive_data[ROCKETNET_TEST_PUMP_PACKETS * ROCKETNET_TEST_PUMP_STRIDE];

    const int received = rocketnet_platform_socket_receive_packets( socket, from, receive_data,
                                                                    ROCKETNET_TEST_PUMP_STRIDE, packet_bytes,
                                                                    ROCKETNET_TEST_PUMP_PACKETS );
    rocketnet_check( received == sent_real );

    for ( int i = 0; i < received; i++ )
    {
        const uint8_t * packet = receive_data + (size_t) i * ROCKETNET_TEST_PUMP_STRIDE;
        rocketnet_check( packet[0] == (uint8_t) i );
        rocketnet_check( packet_bytes[i] == 24 + i );
        for ( int j = 1; j < packet_bytes[i]; j++ )
        {
            rocketnet_check( packet[j] == (uint8_t) ( 3 * i + j ) );
        }
    }

    // Drain only trailing zero-length chaff. The 48 real packets are already
    // validated above; this is not a retry of the batch oracle and does not
    // accumulate partial receives. It gives the per-packet phase a clean queue.

    uint8_t cleanup[ROCKETNET_TEST_PUMP_STRIDE];
    rocketnet_address_t cleanup_from;
    while ( rocketnet_platform_socket_receive_packet( socket, &cleanup_from, cleanup, sizeof( cleanup ) ) > 0 )
    {
    }

    // and the per-packet primitive itself skips chaff: one zero-length
    // then one real packet, and the FIRST single-packet call must hand
    // back the real one -- a retry loop here would green over a
    // per-packet path that still reads chaff as drain-end

    rocketnet_test_queue_wait_t single_wait;
    rocketnet_test_queue_wait_init( socket, &single_wait, "single-packet chaff exchange" );
    rocketnet_check( sendto( injector, real_packet, 0, 0, (struct sockaddr *) &to, sizeof( to ) ) == 0 );
    rocketnet_check( rocketnet_test_queue_wait_datagram( socket, &single_wait, "single-packet chaff exchange" ) );

    uint8_t single[64];
    memset( single, 0x5a, sizeof( single ) );
    rocketnet_check( sendto( injector, single, sizeof( single ), 0, (struct sockaddr *) &to, sizeof( to ) ) == (ssize_t) sizeof( single ) );
    rocketnet_check( rocketnet_test_queue_wait_datagram( socket, &single_wait, "single-packet chaff exchange" ) );

    // completion-driven arrival for the per-packet call: each datagram
    // above was observed queued before the next was sent, so the chaff
    // is ahead of the real datagram and the FIRST call below must skip
    // it, not a retry.

    uint8_t single_received[ROCKETNET_TEST_PUMP_STRIDE];
    rocketnet_address_t single_from;
    int single_bytes = rocketnet_platform_socket_receive_packet( socket, &single_from, single_received, sizeof( single_received ) );
    rocketnet_check( single_bytes == (int) sizeof( single ) );
    for ( int j = 0; j < single_bytes; j++ )
    {
        rocketnet_check( single_received[j] == 0x5a );
    }

    // chaff exercised the pump it claims to have exercised: no silent
    // mid-run degradation

    rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), pump_at_create ) == 0 );

    close( injector );
    rocketnet_platform_socket_destroy( socket );
}

// a refused destination mid-batch (a blocker found at review): xnu can
// deliver a prefix of a sendmsg_x batch and still return -1 with no
// count, so the send path's law is one bounded per-packet finish of the
// chunk. this pins the survivable half of that law on the real kernel: a
// batch with a refused destination in the middle must deliver every other
// packet AT LEAST once (duplicates are legal, priced, and eaten by replay
// protection above; spurious loss is not legal).

void rocketnet_test_platform_batch_pump_refused_destination()
{
    rocketnet_address_t bind_address;
    rocketnet_address_t local_address;
    rocketnet_address_t refused_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );
    rocketnet_address_parse( &local_address, "127.0.0.1" );
    rocketnet_address_parse( &refused_address, "0.0.0.0" );        // port 0: the kernel refuses it at send

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 1024 * 1024, 1024 * 1024 );
    rocketnet_check( socket );
    local_address.port = bind_address.port;

    const int num_packets = 8;
    const int refused_index = 5;

    static uint8_t send_data[8][64];
    struct rocketnet_platform_send_t sends[8];

    for ( int i = 0; i < num_packets; i++ )
    {
        memset( send_data[i], i, sizeof( send_data[i] ) );
        sends[i].to = i == refused_index ? &refused_address : &local_address;
        sends[i].packet_data = send_data[i];
        sends[i].packet_bytes = (int) sizeof( send_data[i] );
    }

    rocketnet_platform_socket_send_packets( socket, sends, num_packets );

    bool seen[8];
    memset( seen, 0, sizeof( seen ) );

    int distinct = 0;

    double start_time = rocketnet_platform_time();
    while ( distinct < num_packets - 1 && rocketnet_platform_time() - start_time < 5.0 )
    {
        rocketnet_address_t from[8];
        int packet_bytes[8];
        uint8_t receive_data[8 * ROCKETNET_TEST_PUMP_STRIDE];
        int received = rocketnet_platform_socket_receive_packets( socket, from, receive_data, ROCKETNET_TEST_PUMP_STRIDE, packet_bytes, 8 );
        for ( int i = 0; i < received; i++ )
        {
            const uint8_t * packet = receive_data + (size_t) i * ROCKETNET_TEST_PUMP_STRIDE;
            const int index = packet[0];
            rocketnet_check( index < num_packets );
            rocketnet_check( index != refused_index );
            rocketnet_check( packet_bytes[i] == 64 );

            for ( int j = 0; j < 64; j++ )
            {
                rocketnet_check( packet[j] == (uint8_t) index );
            }

            if ( !seen[index] )
            {
                seen[index] = true;
                distinct++;
            }
        }
    }

    rocketnet_check( distinct == num_packets - 1 );

    // the refused destination is weather, never a pause: the pump must
    // still be the platform's expected one after the error path ran

    rocketnet_check( strcmp( rocketnet_platform_socket_pump( socket ), ROCKETNET_TEST_EXPECTED_PUMP ) == 0 );

    rocketnet_platform_socket_destroy( socket );
}

void rocketnet_test_platform_pump_zero_length_chaff()
{
    // both pumps: whatever the platform runs by default, and the portable
    // pump forced -- identical semantics is the seam law under review

    rocketnet_test_pump_chaff_exchange();

    rocketnet_test_pump_chaff_exchange( "portable" );
}

#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

void rocketnet_test_transport_acks_and_client_stats()
{
    // The transports end to end over UDP loopback: eight clients fill every
    // slot of an eight-slot server, payloads flow on the highest slot, and
    // the delivery notifications surface the packet ids from start_packet on
    // both ends -- the join key, through real sockets. The per-client stats
    // for the HIGH slot must move after traffic: the modulo recompute
    // covers all slots with at most 20 visits per update, which is the test the
    // reference's literal i == update_count % 6 predicate fails --
    // that form never updates any slot past five.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 8;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    struct rocketnet_client_transport_t * clients[8];

    for ( int i = 0; i < 8; i++ )
    {
        uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_test_connect_token( server_address, UINT64_C( 0x77000 ) + (uint64_t) i, rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );
        clients[i] = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
        rocketnet_check( clients[i] );
    }

    double start = rocketnet_platform_time();
    int all_connected = 0;
    while ( rocketnet_platform_time() - start < 10.0 * ROCKETNET_TEST_CASE_TIME_SCALE && !all_connected )
    {
        for ( int i = 0; i < 8; i++ )
        {
            rocketnet_client_transport_update( clients[i], rocketnet_platform_time() );
        }

        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        all_connected = 1;
        for ( int i = 0; i < 8; i++ )
        {
            if ( rocketnet_client_transport_state( clients[i] ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
            {
                all_connected = 0;
            }
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( all_connected );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 8 );

    // the client holding the highest slot -- past every index the broken
    // reference amortization would ever touch

    int high_slot = -1;
    struct rocketnet_client_transport_t * high_client = NULL;

    for ( int i = 0; i < 8; i++ )
    {
        int index = rocketnet_client_transport_client_index( clients[i] );
        if ( index > high_slot )
        {
            high_slot = index;
            high_client = clients[i];
        }
    }

    rocketnet_check( high_slot >= 6 );

    // one payload each way through acquire/commit, keeping the packet ids

    struct rocketnet_packet_context_t up_context;
    uint8_t * frame = rocketnet_client_transport_start_packet( high_client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &up_context );
    rocketnet_check( frame );
    memcpy( frame, "ping", 4 );
    rocketnet_check( rocketnet_client_transport_finish_packet( high_client, &up_context, 4 ) > 0 );
    rocketnet_client_transport_send_packets( high_client );

    struct rocketnet_packet_context_t down_context;
    frame = rocketnet_server_transport_start_packet( server, high_slot, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &down_context );
    rocketnet_check( frame );
    memcpy( frame, "pong", 4 );
    rocketnet_check( rocketnet_server_transport_finish_packet( server, &down_context, 4 ) > 0 );

    // pump until both notifications surface: the server sees its id come
    // back from the high slot, the client sees its own -- each exactly the
    // id start_packet handed out

    int server_saw_ack = 0;
    int client_saw_ack = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 * ROCKETNET_TEST_CASE_TIME_SCALE && !( server_saw_ack && client_saw_ack ) )
    {
        for ( int i = 0; i < 8; i++ )
        {
            rocketnet_client_transport_update( clients[i], rocketnet_platform_time() );
        }

        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        const int * acked_client_index = NULL;
        const uint64_t * acked_ids = NULL;
        int num_acked = rocketnet_server_transport_acked_packets( server, &acked_client_index, &acked_ids );
        for ( int i = 0; i < num_acked; i++ )
        {
            if ( acked_ids[i] == down_context.packet_id )
            {
                rocketnet_check( acked_client_index[i] == high_slot );
                server_saw_ack = 1;
            }
        }

        const uint64_t * client_acked_ids = NULL;
        int client_num_acked = rocketnet_client_transport_acked_packets( high_client, &client_acked_ids );
        for ( int i = 0; i < client_num_acked; i++ )
        {
            if ( client_acked_ids[i] == up_context.packet_id )
            {
                client_saw_ack = 1;
            }
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_saw_ack );
    rocketnet_check( client_saw_ack );

    // keep traffic flowing long enough for every round-robin phase to pass
    // several times, then the high slot's published stats have moved

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 1.0 )
    {
        for ( int i = 0; i < 8; i++ )
        {
            rocketnet_client_transport_update( clients[i], rocketnet_platform_time() );
        }

        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    struct rocketnet_server_transport_client_stats_t stats;
    rocketnet_server_transport_client_stats( server, high_slot, &stats );
    rocketnet_check( stats.bandwidth_received_kbps > 0.0f );
    rocketnet_check( stats.rtt >= 0.0f && stats.rtt < 1000.0f );
    rocketnet_check( stats.packet_loss >= 0.0f && stats.packet_loss <= 100.0f );

    // an out-of-range slot answers zeros, never a crash

    rocketnet_server_transport_client_stats( server, 12345, &stats );
    rocketnet_check( stats.rtt == 0.0f && stats.bandwidth_received_kbps == 0.0f );

    // and the client's rtt is live from the acks: nonzero and sane on a
    // loopback wire

    struct rocketnet_client_transport_stats_t client_stats;
    rocketnet_client_transport_stats( high_client, &client_stats );
    rocketnet_check( client_stats.rtt > 0.0f && client_stats.rtt < 1000.0f );

    for ( int i = 0; i < 8; i++ )
    {
        rocketnet_client_transport_disconnect( clients[i] );
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( clients[i] );
    }

    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_client_stats_of_empty_slot_read_zero()
{
    // A game reading stats for a slot whose client has left must see zeros,
    // exactly as an index out of range reads: a departed client's numbers
    // must not outlive its slot. A client connects and moves its slot's
    // published stats, the server-side disconnect releases the slot, and
    // every field of that now-empty slot then reads zero.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 8;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, 0x99100ULL, rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 && rocketnet_client_transport_state( client ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    const int slot = rocketnet_client_transport_client_index( client );
    rocketnet_check( slot >= 0 );
    rocketnet_check( rocketnet_server_transport_is_client_connected( server, slot ) );

    // one payload each update until the slot's published stats move, running
    // long enough for every round-robin stats phase to pass several times

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 1.0 )
    {
        struct rocketnet_packet_context_t context;
        uint8_t * frame = rocketnet_client_transport_start_packet( client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, &context );
        if ( frame )
        {
            memcpy( frame, "ping", 4 );
            if ( rocketnet_client_transport_finish_packet( client, &context, 4 ) > 0 )
            {
                rocketnet_client_transport_send_packets( client );
            }
        }

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    struct rocketnet_server_transport_client_stats_t stats;
    rocketnet_server_transport_client_stats( server, slot, &stats );
    rocketnet_check( stats.bandwidth_received_kbps > 0.0f );

    // the server disconnects the client, releasing the slot immediately

    rocketnet_server_transport_disconnect_client( server, slot );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    rocketnet_server_transport_send_packets( server );
    rocketnet_check( !rocketnet_server_transport_is_client_connected( server, slot ) );

    // an empty slot reads as zeros, as an index out of range does

    rocketnet_server_transport_client_stats( server, slot, &stats );
    rocketnet_check( stats.rtt == 0.0f );
    rocketnet_check( stats.jitter == 0.0f );
    rocketnet_check( stats.packet_loss == 0.0f );
    rocketnet_check( stats.bandwidth_sent_kbps == 0.0f );
    rocketnet_check( stats.bandwidth_received_kbps == 0.0f );
    rocketnet_check( stats.bandwidth_acked_kbps == 0.0f );

    rocketnet_client_transport_disconnect( client );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_PAYLOAD_NO_MAPPING );
    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_PAYLOAD_NO_MAPPING );
}

// the transport-level ipv6 loopback: the same out-of-the-box connect and
// payload exchange as the udp loopback test, on [::1] -- ipv6 listen is
// REQUIRED of every server transport (the gamelift gateway speaks ipv6 to
// servers), so this runs on every platform and every transport the suite
// builds against, with zero transport ifdefs.

void rocketnet_test_transport_ipv6_loopback()
{
    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    // the hub is read only when a pin names loopback, as the CI transport
    // matrix's loopback cell does
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "[::1]", &server_config, sizeof( server_config ) );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "[::1]:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_sized( NULL, connect_token, &client_config, sizeof( client_config ), rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    int server_received = 0;
    int client_received = 0;
    int sent_to_server = 0;
    int sent_to_client = 0;

    // loopback can drop one (tests/kernel_drops.h): what either side is still
    // short of at the deadline is sent again, by the same transports, only when
    // the kernel counted that many receive drops; a count above ten (a late
    // original after a resend, or a duplicate) fails by name

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, __func__ );
    int quota_to_server = 10;
    int quota_to_client = 10;
    double wait = 5.0;

    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: server received %d of 10, client received %d of 10\n", __func__, server_received, client_received );
            const int missing_at_server = 10 - server_received;
            const int missing_at_client = 10 - client_received;
            rocketnet_check( rocketnet_loss_gate_resend( &gate, missing_at_server + missing_at_client ) );
            quota_to_server += missing_at_server;
            quota_to_client += missing_at_client;
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        if ( sent_to_server < quota_to_server )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "hello6", 6 );
            sent_to_server++;
        }

        if ( sent_to_client < quota_to_client )
        {
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "world6", 6 );
            sent_to_client++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == 6 );
            rocketnet_check( memcmp( payload, "hello6", 6 ) == 0 );
            server_received++;
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 6 );
            rocketnet_check( memcmp( packet, "world6", 6 ) == 0 );
            client_received++;
        }

        rocketnet_check( server_received <= 10 );
        rocketnet_check( client_received <= 10 );

        if ( server_received == 10 && client_received == 10 && sent_to_server == quota_to_server && sent_to_client == quota_to_client )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received == 10 );
    rocketnet_check( client_received == 10 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

// the transport-level dual-stack case: the server listens on the ipv6
// wildcard [::] and an ipv4 client connects to 127.0.0.1 on the granted
// port, with payloads both ways. like the ipv6 loopback above it has no
// transport ifdefs: it runs on whichever transport the suite or the env pin
// selects, so the CI transport matrix runs it per transport.

void rocketnet_test_transport_dual_stack_ipv4_client()
{
    // a server bound to the IPv6 wildcard is dual-stack: it serves IPv4 as
    // well, so a connect token naming the IPv4 loopback it advertises is
    // accepted and the handshake completes over the v4-mapped path, on every
    // transport

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    // the hub is read only when a pin names loopback, as the CI transport
    // matrix's loopback cell does
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    // the server advertises the IPv4 loopback the token names beside the
    // IPv6 wildcard: an IPv6-wildcard server alone advertises the IPv4
    // wildcard, and a token for 127.0.0.1 names an address it does not
    // (t12 rule 6)
    snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "%s", "127.0.0.1" );

    // wildcard bind kept: the case is the ipv6 wildcard listen serving an ipv4 client

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "[::]", &server_config, sizeof( server_config ) );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_sized( NULL, connect_token, &client_config, sizeof( client_config ), rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    int server_received = 0;
    int client_received = 0;
    int sent_to_server = 0;
    int sent_to_client = 0;

    // loopback can drop one (tests/kernel_drops.h): what either side is still
    // short of at the deadline is sent again, by the same transports, only when
    // the kernel counted that many receive drops; a count above ten (a late
    // original after a resend, or a duplicate) fails by name

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, __func__ );
    int quota_to_server = 10;
    int quota_to_client = 10;
    double wait = 5.0;

    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: server received %d of 10, client received %d of 10\n", __func__, server_received, client_received );
            const int missing_at_server = 10 - server_received;
            const int missing_at_client = 10 - client_received;
            rocketnet_check( rocketnet_loss_gate_resend( &gate, missing_at_server + missing_at_client ) );
            quota_to_server += missing_at_server;
            quota_to_client += missing_at_client;
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        if ( sent_to_server < quota_to_server )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "hello4", 6 );
            sent_to_server++;
        }

        if ( sent_to_client < quota_to_client )
        {
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "world4", 6 );
            sent_to_client++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == 6 );
            rocketnet_check( memcmp( payload, "hello4", 6 ) == 0 );
            server_received++;
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 6 );
            rocketnet_check( memcmp( packet, "world4", 6 ) == 0 );
            client_received++;
        }

        rocketnet_check( server_received <= 10 );
        rocketnet_check( client_received <= 10 );

        if ( server_received == 10 && client_received == 10 && sent_to_server == quota_to_server && sent_to_client == quota_to_client )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received == 10 );
    rocketnet_check( client_received == 10 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

void rocketnet_test_server_serves_both_families()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    // One server at a named IPv4 and a named IPv6 loopback on one port.
    // An IPv4 client and an IPv6 client connect in this run, payloads both ways.
    // The runner pins the server transport. This case does not.

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    snprintf( server_config.public_address, sizeof( server_config.public_address ), "127.0.0.1:0" );
    snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "[::1]:0" );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1:0", &server_config, sizeof( server_config ) );
    rocketnet_check( server );

    const int port = rocketnet_server_transport_port( server );
    char ipv4_address[64];
    char ipv6_address[64];
    snprintf( ipv4_address, sizeof( ipv4_address ), "127.0.0.1:%d", port );
    snprintf( ipv6_address, sizeof( ipv6_address ), "[::1]:%d", port );

    uint8_t token4[ROCKETNET_CONNECT_TOKEN_BYTES];
    uint8_t token6[ROCKETNET_CONNECT_TOKEN_BYTES];
    const double now = rocketnet_platform_time();
    rocketnet_check( rocketnet_write_test_connect_token( ipv4_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, now ), token4, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_write_test_connect_token( ipv6_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, now ), token6, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * ipv4 = rocketnet_client_transport_create( NULL, token4, NULL, rocketnet_platform_time() );
    rocketnet_check( ipv4 );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( ipv4, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( ipv4 ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( ipv4 ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    struct rocketnet_client_transport_t * ipv6 = rocketnet_client_transport_create( NULL, token6, NULL, rocketnet_platform_time() );
    rocketnet_check( ipv6 );
    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( ipv4, rocketnet_platform_time() );
        rocketnet_client_transport_update( ipv6, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( ipv6 ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 2 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( ipv6 ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 2 );

    int got_from_4 = 0, got_from_6 = 0, got_to_4 = 0, got_to_6 = 0;
    int sent_4 = 0, sent_6 = 0, sent_to_4 = 0, sent_to_6 = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        if ( sent_4 < 10 )
        {
            rocketnet_client_transport_send_packet( ipv4, (const uint8_t *) "hello4", 6 );
            sent_4++;
        }

        if ( sent_6 < 10 )
        {
            rocketnet_client_transport_send_packet( ipv6, (const uint8_t *) "hello6", 6 );
            sent_6++;
        }

        if ( sent_to_4 < 10 )
        {
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "world4", 6 );
            sent_to_4++;
        }

        if ( sent_to_6 < 10 )
        {
            rocketnet_server_transport_send_packet( server, 1, (const uint8_t *) "world6", 6 );
            sent_to_6++;
        }

        rocketnet_server_transport_send_packets( server );
        rocketnet_client_transport_update( ipv4, rocketnet_platform_time() );
        rocketnet_client_transport_update( ipv6, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_bytes == 6 );
            if ( payload_client_index == 0 )
            {
                rocketnet_check( memcmp( payload, "hello4", 6 ) == 0 );
                got_from_4++;
            }
            else
            {
                rocketnet_check( payload_client_index == 1 );
                rocketnet_check( memcmp( payload, "hello6", 6 ) == 0 );
                got_from_6++;
            }
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( ipv4, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 6 );
            rocketnet_check( memcmp( packet, "world4", 6 ) == 0 );
            got_to_4++;
        }

        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( ipv6, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 6 );
            rocketnet_check( memcmp( packet, "world6", 6 ) == 0 );
            got_to_6++;
        }

        if ( got_from_4 >= 1 && got_from_6 >= 1 && got_to_4 >= 1 && got_to_6 >= 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( got_from_4 >= 1 && got_from_6 >= 1 && got_to_4 >= 1 && got_to_6 >= 1 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( ipv6 );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( ipv4 );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}

void rocketnet_test_server_handshake_deadline_from_config()
{
    struct rocketnet_test_env_guard_t deadline_guard, transport_guard;
    rocketnet_test_env_clear( &deadline_guard, "ROCKETNET_SERVER_HANDSHAKE_DEADLINE_SECONDS" );
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 1; // This case checks one handshake deadline, not server capacity.
    config.handshake_deadline_seconds = 2;
    snprintf( config.transport, sizeof( config.transport ), "portable" );

    const double start_time = 100.0;
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
    rocketnet_check( server );

    char address_string[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    snprintf( address_string, sizeof( address_string ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    const uint64_t timestamp = rocketnet_functional_token_timestamp( config.token_epoch_unix_seconds, start_time );
    rocketnet_check( rocketnet_write_test_connect_token( address_string, rocketnet_random_uint64(), timestamp, token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_protocol_t client;
    struct rocketnet_counters_t client_counters;
    rocketnet_client_protocol_init( &client, &client_counters );
    rocketnet_check( rocketnet_client_protocol_connect( &client, token, start_time - 0.5, timestamp ) );

    struct rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1:0" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    uint8_t packet[ROCKETNET_RECEIVE_PACKET_BYTES], payload[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
    int packet_bytes = 0;
    rocketnet_client_protocol_update( &client, start_time - 0.5, packet, &packet_bytes );
    rocketnet_check( packet_bytes > 0 );
    rocketnet_platform_socket_send_packet( client_socket, &client.server_address, packet, packet_bytes );

    const double delivery_start = rocketnet_platform_time();
    while ( !client.has_cookie && rocketnet_platform_time() - delivery_start < 5.0 )
    {
        rocketnet_server_transport_update( server, start_time );

        struct rocketnet_address_t from;
        const int received = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, sizeof( packet ) );
        if ( received > 0 )
        {
            int payload_bytes = 0;
            rocketnet_client_protocol_process_packet( &client, packet, received, start_time, payload, sizeof( payload ), &payload_bytes );
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( client.has_cookie );

    // Keep the client waiting for its challenge: resend requests but never
    // process the challenge or send a connection response.

    for ( int retry = 0; retry < 4; ++retry )
    {
        const double now = start_time + retry * 0.5;
        rocketnet_client_protocol_update( &client, now, packet, &packet_bytes );
        rocketnet_check( packet_bytes > 0 );
        rocketnet_platform_socket_send_packet( client_socket, &client.server_address, packet, packet_bytes );

        const uint64_t expected = retry == 0 ? 1 : (uint64_t) retry;
        const int counter = retry == 0 ? ROCKETNET_COUNTER_MAPPING_CREATED : ROCKETNET_COUNTER_CONNECTION_REQUEST_CHALLENGE_RESENT;
        const double wait_start = rocketnet_platform_time();
        while ( rocketnet_server_transport_counters( server )->values[counter] < expected && rocketnet_platform_time() - wait_start < 5.0 )
        {
            rocketnet_server_transport_update( server, now );
            rocketnet_platform_sleep( 0.001 );
        }

        rocketnet_check( rocketnet_server_transport_counters( server )->values[counter] == expected );
        rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == 0 );
    }

    rocketnet_server_transport_update( server, start_time + 1.999 );
    rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == 0 );
    rocketnet_server_transport_update( server, start_time + 2.0 );
    rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == 1 );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 0 );
    rocketnet_server_transport_update( server, start_time + 3.0 );
    rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_MAPPING_HANDSHAKE_DEADLINE_EXPIRED] == 1 );
    rocketnet_platform_socket_destroy( client_socket );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    rocketnet_test_env_restore( &transport_guard );
    rocketnet_test_env_restore( &deadline_guard );
}

static uint64_t rocketnet_test_block_sum( const struct rocketnet_counters_t * a, const struct rocketnet_counters_t * b, int counter )
{
    return rocketnet_counter_value( a, counter ) + rocketnet_counter_value( b, counter );
}

static void rocketnet_test_fill_queries_payload( uint8_t payload[16], uint8_t direction_tag, int message_index )
{
    payload[0] = 1;
    payload[1] = 2;
    payload[2] = 3;
    payload[3] = direction_tag;
    payload[4] = (uint8_t) message_index;

    for ( int i = 5; i < 16; i++ )
    {
        payload[i] = (uint8_t) ( ( ( message_index + 1 ) * ( i + 3 ) ) ^ direction_tag );
    }
}

static void rocketnet_test_validate_queries_batch( const struct rocketnet_message_batch_t * batch,
                                                   int expected_client_index,
                                                   uint8_t direction_tag,
                                                   int expected_message_count,
                                                   bool * seen_messages,
                                                   uint64_t * messages_received,
                                                   uint64_t * message_bytes_received )
{
    rocketnet_check( batch != NULL );
    rocketnet_check( batch->num_messages > 0 && batch->num_messages <= ROCKETNET_RECEIVE_BATCH_MESSAGES );
    for ( int i = 0; i < batch->num_messages; i++ )
    {
        rocketnet_check( batch->client_index[i] == expected_client_index );
        rocketnet_check( batch->channel[i] == 0 );

        // Receipt modes arrive at the receiver without the receipt flag (sdk/rocketnet.h)

        rocketnet_check( batch->reliability[i] == ROCKETNET_RELIABILITY_RELIABLE );
        rocketnet_check( batch->bytes[i] == 16 );
        rocketnet_check( batch->data[i] != NULL );

        const int message_index = (int) batch->data[i][4];
        rocketnet_check( message_index >= 0 && message_index < expected_message_count );
        rocketnet_check( !seen_messages[message_index] );

        uint8_t expected_payload[16];
        rocketnet_test_fill_queries_payload( expected_payload, direction_tag, message_index );
        rocketnet_check( memcmp( batch->data[i], expected_payload, sizeof( expected_payload ) ) == 0 );
        seen_messages[message_index] = true;
        ( *messages_received )++;
        ( *message_bytes_received ) += (uint64_t) batch->bytes[i];
    }
}

// The public client and server over the portable transport on 127.0.0.1:
// the server's max_clients override sizes the message server and the
// transport alike, and every stats struct field reads the internal value it
// names -- each counter and stat compared with the transport stats field or
// the counter-block slot it maps to, after real traffic both ways.

void rocketnet_test_public_client_server_queries()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_test_env_guard_t max_clients_guard;
    rocketnet_test_env_save( &max_clients_guard, "ROCKETNET_SERVER_MAX_CLIENTS" );
    setenv( "ROCKETNET_SERVER_MAX_CLIENTS", "3", 1 );

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 5;
    server_config.transport = "portable";

    const uint64_t memory_bytes = rocketnet_server_required_memory( &server_config );
    rocketnet_check( memory_bytes > 0 );

    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    if ( server && rocketnet_server_start( server ) != ROCKETNET_STATUS_OK )
    {
        rn_cli_server_stop_and_destroy( server );
        server = NULL;
    }

    rocketnet_check( server );
    rocketnet_check( rocketnet_server_max_clients( server ) == 3 );
    rocketnet_test_env_restore( &max_clients_guard );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    rocketnet_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ) );


    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    rocketnet_check( rocketnet_create_dev_connect_token( server_address, NULL, ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS, 77, ROCKETNET_DEV_PROTOCOL_ID, rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), NULL, token ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";

    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, NULL );
    if ( client && rocketnet_client_connect( client, token ) != ROCKETNET_STATUS_OK )
    {
        rn_cli_client_stop_and_destroy( client, 1000.0 );
        client = NULL;
    }

    rocketnet_check( client );

    const int expected_message_count = 20;
    const uint8_t client_to_server_tag = 0xC2;
    const uint8_t server_to_client_tag = 0x52;
    bool server_seen[20] = {};
    bool client_seen[20] = {};
    uint64_t client_messages_sent = 0;
    uint64_t client_message_bytes_sent = 0;
    uint64_t server_messages_sent = 0;
    uint64_t server_message_bytes_sent = 0;
    uint64_t server_messages_received = 0;
    uint64_t server_message_bytes_received = 0;
    uint64_t client_messages_received = 0;
    uint64_t client_message_bytes_received = 0;

    const double wall_start = rocketnet_time();
    int exchanged = 0;
    while ( exchanged < expected_message_count && rocketnet_time() - wall_start < 10.0 )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        rocketnet_client_update( client, now );
        if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED )
        {
            uint8_t client_payload[16];
            uint8_t server_payload[16];
            rocketnet_test_fill_queries_payload( client_payload, client_to_server_tag, exchanged );
            rocketnet_test_fill_queries_payload( server_payload, server_to_client_tag, exchanged );

            uint8_t * out = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE_WITH_ACK_RECEIPT, (int) sizeof( client_payload ) );
            rocketnet_check( out != NULL );
            memcpy( out, client_payload, sizeof( client_payload ) );
            rocketnet_check( rocketnet_client_finish_message( client, (int) sizeof( client_payload ) ) != 0 );
            client_messages_sent++;
            client_message_bytes_sent += sizeof( client_payload );
            out = rocketnet_server_start_message( server, (uint64_t) rocketnet_client_index( client ), 0, ROCKETNET_RELIABILITY_RELIABLE_WITH_ACK_RECEIPT, (int) sizeof( server_payload ) );
            rocketnet_check( out != NULL );
            memcpy( out, server_payload, sizeof( server_payload ) );
            rocketnet_check( rocketnet_server_finish_message( server, (int) sizeof( server_payload ) ) != 0 );
            server_messages_sent++;
            server_message_bytes_sent += sizeof( server_payload );
            exchanged++;
        }

        // Validate every delivered batch entry before the next update (standard/MESSAGES.md m1.6)

        const struct rocketnet_message_batch_t * batch = NULL;
        while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
        {
            rocketnet_test_validate_queries_batch( batch, rocketnet_client_index( client ), client_to_server_tag,
                                                   expected_message_count, server_seen,
                                                   &server_messages_received, &server_message_bytes_received );
        }

        const struct rocketnet_message_batch_t * incoming = NULL;
        while ( ( incoming = rocketnet_client_receive_messages( client ) ) != NULL )
        {
            rocketnet_test_validate_queries_batch( incoming, 0, server_to_client_tag,
                                                   expected_message_count, client_seen,
                                                   &client_messages_received, &client_message_bytes_received );
        }

        rocketnet_client_send_packets( client );
        rocketnet_server_send_packets( server );
        rocketnet_sleep( 0.005 );
    }

    rocketnet_check( exchanged == expected_message_count );

    int post_delivery_ticks = 0;
    while ( post_delivery_ticks < 20 && rocketnet_time() - wall_start < 10.0 )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        rocketnet_client_update( client, now );

        // every delivery is received and validated before the next update (standard/MESSAGES.md m1.6)

        const struct rocketnet_message_batch_t * batch = NULL;
        while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
        {
            rocketnet_test_validate_queries_batch( batch, rocketnet_client_index( client ), client_to_server_tag,
                                                   expected_message_count, server_seen,
                                                   &server_messages_received, &server_message_bytes_received );
        }

        const struct rocketnet_message_batch_t * incoming = NULL;
        while ( ( incoming = rocketnet_client_receive_messages( client ) ) != NULL )
        {
            rocketnet_test_validate_queries_batch( incoming, 0, server_to_client_tag,
                                                   expected_message_count, client_seen,
                                                   &client_messages_received, &client_message_bytes_received );
        }

        if ( server_messages_received >= (uint64_t) expected_message_count &&
             client_messages_received >= (uint64_t) expected_message_count &&
             rn_client_stats_of( client ).receipts_acked >= client_messages_sent &&
             rn_server_stats_of( server ).receipts_acked >= server_messages_sent )
        {
            post_delivery_ticks++;
        }

        rocketnet_client_send_packets( client );
        rocketnet_server_send_packets( server );
        rocketnet_sleep( 0.005 );
    }

    // Independent application-message byte and count oracle in each direction

    rocketnet_check( client_messages_sent == (uint64_t) expected_message_count );
    rocketnet_check( server_messages_sent == (uint64_t) expected_message_count );
    rocketnet_check( client_message_bytes_sent == (uint64_t) ( expected_message_count * 16 ) );
    rocketnet_check( server_message_bytes_sent == (uint64_t) ( expected_message_count * 16 ) );
    rocketnet_check( server_messages_received == client_messages_sent );
    rocketnet_check( server_message_bytes_received == client_message_bytes_sent );
    rocketnet_check( client_messages_received == server_messages_sent );
    rocketnet_check( client_message_bytes_received == server_message_bytes_sent );

    for ( int i = 0; i < expected_message_count; i++ )
    {
        rocketnet_check( server_seen[i] );
        rocketnet_check( client_seen[i] );
    }

    // read every value through its stats call and through the layer it names,
    // with no update between, so both see the same numbers

    struct rocketnet_message_client_t * message_client = rocketnet_client_message_client( client );
    struct rocketnet_client_transport_t * client_transport = rocketnet_message_client_transport( message_client );
    const struct rocketnet_counters_t * ct = rocketnet_client_transport_counters( client_transport );
    const struct rocketnet_counters_t * cm = rocketnet_message_client_counters( message_client );
    struct rocketnet_client_transport_stats_t cs;
    rocketnet_client_transport_stats( client_transport, &cs );

    const struct rocketnet_client_stats_t client_public = rn_client_stats_of( client );
    const uint64_t ipv4_udp_header_bytes = (uint64_t) rocketnet_wire_header_bytes( ROCKETNET_ADDRESS_IPV4 );

    // packets_sent, packets_received, bytes_sent, bytes_received count UDP
    // datagrams and wire bytes (including IPv4+UDP headers and handshake/keepalive
    // traffic) across client lifetime, so exact datagram/wire totals match cs while
    // wire bytes strictly exceed delivered application message bytes plus IPv4+UDP headers.

    rocketnet_check( client_public.packets_sent == cs.packets_sent && cs.packets_sent > 0 );
    rocketnet_check( client_public.packets_received == cs.packets_received && cs.packets_received > 0 );
    rocketnet_check( client_public.bytes_sent == cs.bytes_sent && cs.bytes_sent > cs.packets_sent );
    rocketnet_check( client_public.bytes_received == cs.bytes_received && cs.bytes_received > cs.packets_received );
    rocketnet_check( client_public.bytes_sent > server_message_bytes_received + client_public.packets_sent * ipv4_udp_header_bytes );
    rocketnet_check( client_public.bytes_received > client_message_bytes_received + client_public.packets_received * ipv4_udp_header_bytes );

    // payloads_received counts opened transport payload packets delivered to the
    // message layer (carrying the connection's CONFIG control record as well as
    // packed or single application message records), so it is distinct from both
    // client_messages_received and total UDP datagrams in packets_received.

    rocketnet_check( client_public.payloads_received == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_CLIENT_PAYLOAD_DELIVERED ) );
    rocketnet_check( client_public.payloads_received > 0 );
    rocketnet_check( client_public.packets_received > client_public.payloads_received );

    // Resend and duplicate counts depend on runtime UDP scheduling and path loss

    rocketnet_check( client_public.messages_resent == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_RESENT ) );
    rocketnet_check( client_public.messages_duplicated == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_DUPLICATE ) );

    // every client-to-server send used RELIABLE_WITH_ACK_RECEIPT while connected and was delivered

    rocketnet_check( client_public.receipts_acked == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_ACKED ) );
    rocketnet_check( client_public.receipts_acked == client_messages_sent && client_public.receipts_acked == server_messages_received );
    rocketnet_check( client_public.receipts_lost == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_LOSS ) );
    rocketnet_check( client_public.receipts_lost == 0 );
    rocketnet_check( client_public.receipts_dropped == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_RING_FULL ) );
    rocketnet_check( client_public.receipts_dropped == 0 );
    rocketnet_check( client_public.messages_dropped_over_budget == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_UNRELIABLE_OVER_BUDGET ) );
    rocketnet_check( client_public.messages_dropped_over_budget == 0 );
    rocketnet_check( client_public.messages_dropped_not_connected == rocketnet_test_block_sum( ct, cm, ROCKETNET_COUNTER_MESSAGE_SEND_NOT_CONNECTED ) );
    rocketnet_check( client_public.messages_dropped_not_connected == 0 );

    // RTT, jitter, loss estimate, and trailing-second rates depend on OS scheduling
    // and sliding-window frame timing, so they are compared to the transport stats layer.

    rocketnet_check( client_public.rtt_ms == (double) cs.rtt && client_public.rtt_ms >= 0.0 );
    rocketnet_check( client_public.jitter_ms == (double) cs.jitter && client_public.jitter_ms >= 0.0 );
    rocketnet_check( client_public.packet_loss_percent == (double) cs.packet_loss && client_public.packet_loss_percent >= 0.0 );
    rocketnet_check( client_public.packets_sent_per_second == (double) cs.packets_sent_per_second && client_public.packets_sent_per_second >= 0.0 );
    rocketnet_check( client_public.packets_received_per_second == (double) cs.packets_received_per_second && client_public.packets_received_per_second >= 0.0 );
    rocketnet_check( client_public.bandwidth_sent_kbps == (double) cs.bandwidth_sent_kbps && client_public.bandwidth_sent_kbps >= 0.0 );
    rocketnet_check( client_public.bandwidth_received_kbps == (double) cs.bandwidth_received_kbps && client_public.bandwidth_received_kbps >= 0.0 );

    struct rocketnet_message_server_t * message_server = rocketnet_server_message_server( server );
    struct rocketnet_server_transport_t * server_transport = rocketnet_message_server_transport( message_server );
    const struct rocketnet_counters_t * st = rocketnet_server_transport_counters( server_transport );
    const struct rocketnet_counters_t * sm = rocketnet_message_server_counters( message_server );
    struct rocketnet_server_transport_stats_t ss;
    rocketnet_server_transport_stats( server_transport, &ss );

    const struct rocketnet_server_stats_t server_public = rn_server_stats_of( server );

    rocketnet_check( server_public.packets_sent == ss.packets_sent && ss.packets_sent > 0 );
    rocketnet_check( server_public.packets_received == ss.packets_received && ss.packets_received > 0 );
    rocketnet_check( server_public.bytes_sent == ss.bytes_sent && ss.bytes_sent > ss.packets_sent );
    rocketnet_check( server_public.bytes_received == ss.bytes_received && ss.bytes_received > ss.packets_received );
    rocketnet_check( server_public.bytes_sent > client_message_bytes_received + server_public.packets_sent * ipv4_udp_header_bytes );
    rocketnet_check( server_public.bytes_received > server_message_bytes_received + server_public.packets_received * ipv4_udp_header_bytes );
    rocketnet_check( server_public.connections_accepted == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_CLIENT_CONNECTED ) );
    rocketnet_check( server_public.connections_accepted == 1 );
    rocketnet_check( server_public.connections_denied_full == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_SLOTS ) + rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS ) );
    rocketnet_check( server_public.connections_denied_full == 0 );
    rocketnet_check( server_public.handshakes_dropped_over_budget == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED ) );
    rocketnet_check( server_public.handshakes_dropped_over_budget == 0 );
    rocketnet_check( server_public.payloads_received == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_PAYLOAD_DELIVERED ) );
    rocketnet_check( server_public.payloads_received > 0 );
    rocketnet_check( server_public.packets_received > server_public.payloads_received );
    rocketnet_check( server_public.messages_resent == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_RESENT ) );
    rocketnet_check( server_public.messages_duplicated == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_DUPLICATE ) );
    rocketnet_check( server_public.receipts_acked == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_ACKED ) );
    rocketnet_check( server_public.receipts_acked == server_messages_sent && server_public.receipts_acked == client_messages_received );
    rocketnet_check( server_public.receipts_lost == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_LOSS ) );
    rocketnet_check( server_public.receipts_lost == 0 );
    rocketnet_check( server_public.receipts_dropped == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_RECEIPT_RING_FULL ) );
    rocketnet_check( server_public.receipts_dropped == 0 );
    rocketnet_check( server_public.messages_dropped_over_budget == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_UNRELIABLE_OVER_BUDGET ) );
    rocketnet_check( server_public.messages_dropped_over_budget == 0 );
    rocketnet_check( server_public.messages_dropped_not_connected == rocketnet_test_block_sum( st, sm, ROCKETNET_COUNTER_MESSAGE_SEND_NOT_CONNECTED ) );
    rocketnet_check( server_public.messages_dropped_not_connected == 0 );

    rocketnet_check( server_public.packets_sent_per_second == (double) ss.packets_sent_per_second && server_public.packets_sent_per_second >= 0.0 );
    rocketnet_check( server_public.packets_received_per_second == (double) ss.packets_received_per_second && server_public.packets_received_per_second >= 0.0 );
    rocketnet_check( server_public.bandwidth_sent_kbps == (double) ss.bandwidth_sent_kbps && server_public.bandwidth_sent_kbps >= 0.0 );
    rocketnet_check( server_public.bandwidth_received_kbps == (double) ss.bandwidth_received_kbps && server_public.bandwidth_received_kbps >= 0.0 );

    const int slot = (int) rocketnet_client_index( client );
    rocketnet_check( rocketnet_server_client_connected( server, slot ) && rocketnet_server_client_id( server, slot ) == 77 );

    struct rocketnet_server_transport_client_stats_t cls;
    rocketnet_server_transport_client_stats( server_transport, slot, &cls );

    const struct rocketnet_server_client_stats_t slot_public = rn_server_client_stats_of( server, slot );

    // Per-slot wire totals reset when the slot is assigned on connection acceptance,
    // so they exclude pre-slot handshake datagrams counted in whole-server server_public
    // while still covering all connected session traffic and payload deliveries.

    rocketnet_check( slot_public.packets_sent == cls.packets_sent && cls.packets_sent > 0 );
    rocketnet_check( slot_public.packets_received == cls.packets_received && cls.packets_received > 0 );
    rocketnet_check( slot_public.bytes_sent == cls.bytes_sent && cls.bytes_sent > cls.packets_sent );
    rocketnet_check( slot_public.bytes_received == cls.bytes_received && cls.bytes_received > cls.packets_received );
    rocketnet_check( slot_public.packets_sent < server_public.packets_sent );
    rocketnet_check( slot_public.bytes_sent < server_public.bytes_sent );
    rocketnet_check( slot_public.packets_received >= server_public.payloads_received && slot_public.packets_received < server_public.packets_received );
    rocketnet_check( slot_public.bytes_received < server_public.bytes_received );
    rocketnet_check( slot_public.bytes_sent > client_message_bytes_received + slot_public.packets_sent * ipv4_udp_header_bytes );
    rocketnet_check( slot_public.bytes_received > server_message_bytes_received + slot_public.packets_received * ipv4_udp_header_bytes );
    rocketnet_check( slot_public.rtt_ms == (double) cls.rtt && slot_public.rtt_ms >= 0.0 );
    rocketnet_check( slot_public.jitter_ms == (double) cls.jitter && slot_public.jitter_ms >= 0.0 );
    rocketnet_check( slot_public.packet_loss_percent == (double) cls.packet_loss && slot_public.packet_loss_percent >= 0.0 );
    rocketnet_check( slot_public.bandwidth_sent_kbps == (double) cls.bandwidth_sent_kbps && slot_public.bandwidth_sent_kbps >= 0.0 );
    rocketnet_check( slot_public.bandwidth_received_kbps == (double) cls.bandwidth_received_kbps && slot_public.bandwidth_received_kbps >= 0.0 );
    rocketnet_check( slot_public.bandwidth_acked_kbps == (double) cls.bandwidth_acked_kbps && slot_public.bandwidth_acked_kbps >= 0.0 );

    // a free slot, and a slot past max_clients, read 0

    const int free_slot = slot == 0 ? 1 : 0;
    rocketnet_check( !rocketnet_server_client_connected( server, free_slot ) );
    rocketnet_check( rn_server_client_stats_of( server, free_slot ).packets_sent == 0 );
    rocketnet_check( rn_server_client_stats_of( server, free_slot ).rtt_ms == 0.0 );
    rocketnet_check( rn_server_client_stats_of( server, 3 ).packets_sent == 0 );
    rocketnet_check( rocketnet_server_client_id( server, 3 ) == 0 );

    rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - wall_start ) );
    rn_cli_server_stop_and_destroy( server );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}

void rocketnet_test_config_precedence()
{
    // the transport's payload capacity is a constant now, so the removed
    // field's env name is inert: nothing displaces anything

    struct rocketnet_test_env_guard_t payload_guard;
    rocketnet_test_env_clear( &payload_guard, "ROCKETNET_SERVER_MAX_PAYLOAD_BYTES" );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );

    // this selection/configuration fixture needs one connection, not 1000 slots

    config.max_clients = 1;
    config.loopback_hub = rocketnet_test_loopback_hub();

    // default layer

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
    rocketnet_check( server );
    rocketnet_check( rocketnet_server_transport_max_payload_bytes( server ) == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    // the removed field's env name moves nothing: the transport's payload
    // capacity is a constant, not a configured one

    setenv( "ROCKETNET_SERVER_MAX_PAYLOAD_BYTES", "20000", 1 );
    server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
    rocketnet_check( server );
    rocketnet_check( rocketnet_server_transport_max_payload_bytes( server ) == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &payload_guard );
}

// the rung-forcing exchange: pin a transport list on the server, expect the
// named grant, and pass real payloads both ways through it -- the matrix
// doctrine's runtime form. the pin rides the struct, so ROCKETNET_SERVER_TRANSPORT
// is cleared for the duration (env would win, by design). port zero per
// the port-zero law: the kernel grants the port and the token is minted for
// what was granted, so no other process on the box can race this test.

// whether a whole-suite pin (pin_name) leaves this selection check
// meaningful: no pin, or a pin of the expected transport
static bool rocketnet_test_transport_pin_allows( const char * pin_name, const char * expected_transport )
{
    char pin[256];
    return !rocketnet_test_getenv( pin_name, pin, sizeof( pin ) ) || pin[0] == '\0' || ( expected_transport && strcmp( pin, expected_transport ) == 0 );
}

static void rocketnet_test_transport_io_pin_exchange( const char * transport_list, const char * expected_transport )
{
    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );
    // the client must reach this server over a real socket: a cell's client
    // pin (loopback in loopback/loopback) is set aside, as the server's is
    struct rocketnet_test_env_guard_t client_pin_guard;
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );

    // this selection/configuration fixture needs one connection, not 1000 slots

    server_config.max_clients = 1;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", transport_list );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &server_config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), expected_transport ) == 0 );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, NULL, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    int server_received = 0;
    int client_received = 0;
    int sent = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        if ( sent < 5 )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "rung!", 5 );
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "rung!", 5 );
            sent++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload && payload_bytes == 5 && memcmp( payload, "rung!", 5 ) == 0 );
            server_received++;
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 5 && memcmp( packet, "rung!", 5 ) == 0 );
            client_received++;
        }

        if ( server_received >= 5 && client_received >= 5 )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received >= 5 );
    rocketnet_check( client_received >= 5 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &transport_guard );
}

void rocketnet_test_server_transport_io_pin_portable()
{
    // the portable rung carries traffic on every platform -- the floor
    // must never be the untested tier

    rocketnet_test_transport_io_pin_exchange( "portable", "portable" );
}

void rocketnet_test_server_transport_io_pin_loopback()
{
    // the loopback rung is pin-only and carries datagrams in process, with
    // no socket. both ends pin it here: auto never selects it, so a
    // server-only pin would leave the client on a socket path.

    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );

    // Keep a spare slot so the socket-client refusal below cannot pass
    // merely because the loopback client filled the server.

    server_config.max_clients = 2;
    snprintf( server_config.transport, sizeof( server_config.transport ), "loopback" );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_current( NULL, "127.0.0.1:0", &server_config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "loopback" ) == 0 );
    rocketnet_check( rocketnet_server_transport_port( server ) != 0 );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config_current( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "loopback" );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_current( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "loopback" ) == 0 );

    // Built-in loopback must use the same worker-owned send rings as the
    // socket transports even though its backend has no native wait object.
    // A custom BASE backend remains a separate compatibility path.

    rocketnet_check( client_config.step_driven == 0 );
    rocketnet_check( rocketnet_client_transport_client_io( client ) != NULL );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    int server_received = 0;
    int client_received = 0;
    int sent = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        if ( sent < 5 )
        {
            rocketnet_client_transport_send_packet( client, (const uint8_t *) "rung!", 5 );
            rocketnet_server_transport_send_packet( server, 0, (const uint8_t *) "rung!", 5 );
            sent++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload && payload_bytes == 5 && memcmp( payload, "rung!", 5 ) == 0 );
            server_received++;
        }

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == 5 && memcmp( packet, "rung!", 5 ) == 0 );
            client_received++;
        }

        if ( server_received >= 5 && client_received >= 5 )
        {
            break;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received >= 5 );
    rocketnet_check( client_received >= 5 );

    // a second client on a socket transport must never reach the same
    // address: the loopback server holds no socket, so only an in-process
    // endpoint can answer. this is what proves the traffic never left.

    struct rocketnet_client_transport_config_t portable_config;
    rocketnet_client_transport_default_config( &portable_config );
    snprintf( portable_config.transport, sizeof( portable_config.transport ), "portable" );

    struct rocketnet_client_transport_t * portable = rocketnet_client_transport_create( NULL, connect_token, &portable_config, rocketnet_platform_time() );
    rocketnet_check( portable );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( portable ), "portable" ) == 0 );

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 1.0 )
    {
        rocketnet_client_transport_update( portable, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( portable ) != ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( portable );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_transport_env_pins_loopback()
{
    // the per-endpoint env names win over the struct: both configs keep
    // their default "auto" and the environment still selects loopback on
    // both ends, through the hub each config names. the process-wide
    // spelling stays cleared.

    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_save( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_save( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );
    setenv( "ROCKETNET_SERVER_TRANSPORT", "loopback", 1 );
    setenv( "ROCKETNET_CLIENT_TRANSPORT", "loopback", 1 );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );

    // this selection/configuration fixture needs one connection, not 1000 slots

    server_config.max_clients = 1;
    server_config.loopback_hub = rocketnet_test_loopback_hub();
    rocketnet_check( strcmp( server_config.transport, "auto" ) == 0 );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1:0", &server_config, sizeof( server_config ) );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "loopback" ) == 0 );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    rocketnet_check( strcmp( client_config.transport, "auto" ) == 0 );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_sized( NULL, connect_token, &client_config, sizeof( client_config ), rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "loopback" ) == 0 );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void transport_env_pin_is_honoured()
{
    char server_pin[256];
    char client_pin[256];
    const bool has_server_pin = ( rocketnet_test_getenv( "ROCKETNET_SERVER_TRANSPORT", server_pin, sizeof( server_pin ) ) && server_pin[0] != '\0' );
    const bool has_client_pin = ( rocketnet_test_getenv( "ROCKETNET_CLIENT_TRANSPORT", client_pin, sizeof( client_pin ) ) && client_pin[0] != '\0' );

    if ( has_server_pin )
    {
        struct rocketnet_server_transport_config_t server_config;
        rocketnet_server_transport_dev_config( &server_config );
        server_config.max_clients = 1;
        // the hub is read only when a pin names loopback, as the CI transport
        // matrix's loopback cell does
        server_config.loopback_hub = rocketnet_test_loopback_hub();
        rocketnet_check( strcmp( server_config.transport, "auto" ) == 0 );

        struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1:0", &server_config, sizeof( server_config ) );
        rocketnet_check( server );
        rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), server_pin ) == 0 );
        rocketnet_server_transport_stop( server );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    }

    if ( has_client_pin )
    {
        uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_test_connect_token( "127.0.0.1:41040", rocketnet_random_uint64(), rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

        struct rocketnet_client_transport_config_t client_config;
        rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
        client_config.loopback_hub = rocketnet_test_loopback_hub();
        rocketnet_check( strcmp( client_config.transport, "auto" ) == 0 );

        struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_sized( NULL, connect_token, &client_config, sizeof( client_config ), rocketnet_platform_time() );
        rocketnet_check( client );
        rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), client_pin ) == 0 );
        ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    }
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
void rocketnet_test_server_transport_io_pin_iocp()
{
    rocketnet_test_transport_io_pin_exchange( "iocp", "iocp" );
}

void rocketnet_test_server_transport_io_pin_rio()
{
    rocketnet_test_transport_io_pin_exchange( "rio", "rio" );
}

// the rio transport (sdk/rocketnet_server_rio_windows.cpp, proofs/tla/RNRioDriver.tla)
// against a plain UDP client on loopback

#include "rocketnet_server_rio.h"

// The I/O worker returns a posted phase idle only after its completions are
// retired, so start_packet may be refused (and count SEND_FULL) until a later
// flush opens the other phase. Every earlier reservation is finished, so the
// retry may flush. refused counts the refusals for the counter checks.
static uint8_t * rocketnet_test_server_rio_start( rocketnet_server_rio_t * rio, const rocketnet_address_t * to,
                                                  uint64_t * packet_id, uint64_t * refused )
{
    const double start = rocketnet_platform_time();

    for ( ;; )
    {
        uint8_t * frame = rocketnet_server_rio_start_packet( rio, to, packet_id );
        if ( frame || rocketnet_platform_time() - start >= 5.0 )
        {
            return frame;
        }
        ( *refused )++;
        rocketnet_server_rio_send_packets( rio );
        rocketnet_platform_sleep( 0.0005 );
    }
}

// The lanes a RIO server made through rocketnet_server_rio_create with
// default options should have: ROCKETNET_TEST_RIO_LANES (2 .. 32) when the bind
// is not the wildcard, else one. Every direct-create case checks the count the
// server really made against it, so a run meant for lanes cannot quietly run
// one.
static int rocketnet_test_rio_expected_lanes( const rocketnet_address_t * bind_address )
{
    char text[64];
    if ( !rocketnet_test_getenv( "ROCKETNET_TEST_RIO_LANES", text, sizeof( text ) ) )
    {
        return 1;
    }
    const int n = atoi( text );
    bool wildcard = true;
    for ( int i = 0; i < 8; i++ )
    {
        if ( ( bind_address->type == ROCKETNET_ADDRESS_IPV4 && i < 4 && bind_address->data.ipv4[i] != 0 ) ||
             ( bind_address->type == ROCKETNET_ADDRESS_IPV6 && bind_address->data.ipv6[i] != 0 ) )
        {
            wildcard = false;
        }
    }
    return ( n >= 2 && n <= ROCKETNET_RIO_MAX_LANES && !wildcard ) ? n : 1;
}

// every lane keeps its own receives posted
static int rocketnet_test_rio_receives( rocketnet_server_rio_t * rio )
{
    return rocketnet_server_rio_lanes( rio ) * rocketnet_server_rio_receives( ROCKETNET_DEFAULT_MAX_CLIENTS );
}

void rocketnet_test_server_rio_probe()
{
    rocketnet_check( rocketnet_server_rio_available() );

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );
    rocketnet_check( bind_address.port != 0 );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( rio, counters );
    for ( int i = ROCKETNET_SERVER_RIO_FIRST_COUNTER; i < ROCKETNET_SERVER_RIO_FIRST_COUNTER + ROCKETNET_SERVER_RIO_COUNTER_ROWS; i++ )
    {
        rocketnet_check( counters[i] == 0 );
    }

    // nothing but the receive slices is outstanding, and a flush with
    // nothing staged posts nothing and commits nothing

    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );
    rocketnet_server_rio_send_packets( rio );
    rocketnet_server_rio_receive_packets( rio );
    rocketnet_check( rocketnet_server_rio_process_packets( rio )->num_packets == 0 );
    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_COMMITS] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] == 0 );

    // a reserved slot that is aborted is never posted

    rocketnet_address_t to;
    rocketnet_check( rocketnet_address_parse( &to, "127.0.0.1:9" ) );

    uint64_t packet_id = 0;
    uint8_t * frame = rocketnet_server_rio_start_packet( rio, &to, &packet_id );
    rocketnet_check( frame );
    rocketnet_server_rio_abort_packet( rio, packet_id, frame );
    rocketnet_server_rio_send_packets( rio );
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_COMMITS] == 0 );
    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );

    // destroy with nothing but receives outstanding: closesocket completes
    // them, the drain accounts for every one, then the region is freed

    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );

#if ROCKETNET_DEV
    // each development constructor stage refuses cleanly and unwinds what it built

    for ( int stage = 1; stage <= 6; stage++ )
    {
        rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1:0" ) );
        rocketnet_check( rocketnet_server_rio_create( NULL, &address, ROCKETNET_DEFAULT_MAX_CLIENTS, stage ) == NULL );
    }
#endif // #if ROCKETNET_DEV

    // and a create after the refusals still works

    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );
    rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );
    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

// every size the wire allows, each packet tagged by its index in its first
// two bytes, in chunks so neither socket buffer overflows on loopback

#define ROCKETNET_RIO_TEST_PACKETS ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 )
#define ROCKETNET_RIO_TEST_CHUNK 128

static_assert( ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES >= 2, "the tag is two bytes" );

void rocketnet_test_server_rio_wire_ipv4()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1:0" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_check( client_address.port != 0 );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1:0" ) );
    server_address.port = bind_address.port;

    static bool seen[ROCKETNET_RIO_TEST_PACKETS];
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    // client -> transport: each datagram surfaces byte-exact, from the client

    memset( seen, 0, sizeof( seen ) );

    int num_seen = 0;

    for ( int first = 0; first < ROCKETNET_RIO_TEST_PACKETS; first += ROCKETNET_RIO_TEST_CHUNK )
    {
        const int last = first + ROCKETNET_RIO_TEST_CHUNK < ROCKETNET_RIO_TEST_PACKETS ? first + ROCKETNET_RIO_TEST_CHUNK : ROCKETNET_RIO_TEST_PACKETS;
        for ( int i = first; i < last; i++ )
        {
            const int packet_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + i;

            packet[0] = (uint8_t) i;
            packet[1] = (uint8_t) ( i >> 8 );

            for ( int j = 2; j < packet_bytes; j++ )
            {
                packet[j] = (uint8_t) ( i * 31 + j );
            }

            rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, packet_bytes );
        }

        double start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 5.0 && num_seen < last )
        {
            rocketnet_server_rio_receive_packets( rio );

            rocketnet_server_socket_process_packets_t * received = rocketnet_server_rio_process_packets( rio );
            for ( int k = 0; k < received->num_packets; k++ )
            {
                const uint8_t * data = received->packet_data[k];
                const int tag = data[0] | ( data[1] << 8 );
                rocketnet_check( tag >= first && tag < last );
                rocketnet_check( !seen[tag] );
                rocketnet_check( received->packet_bytes[k] == ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + tag );
                rocketnet_check( received->from[k].type == ROCKETNET_ADDRESS_IPV4 );
                rocketnet_check( received->from[k].port == client_address.port );
                rocketnet_check( received->from[k].data.ipv4[0] == 127 && received->from[k].data.ipv4[3] == 1 );
                for ( int j = 2; j < received->packet_bytes[k]; j++ )
                {
                    rocketnet_check( data[j] == (uint8_t) ( tag * 31 + j ) );
                }

                seen[tag] = true;
                num_seen++;
            }

            rocketnet_platform_sleep( 0.0005 );
        }

        rocketnet_check( num_seen == last );
    }

    // transport -> client: one chunk per phase, so the chunks rotate through the
    // three send phases; a flush keeps a phase open while the next is not yet
    // idle, so the wait flushes again, as a frame loop does; each reply
    // arrives byte-exact

    memset( seen, 0, sizeof( seen ) );
    num_seen = 0;

    int flushes_with_packets = 0;
    uint64_t refused = 0;
    bool used_phase[3] = { false, false, false };

    for ( int first = 0; first < ROCKETNET_RIO_TEST_PACKETS; first += ROCKETNET_RIO_TEST_CHUNK )
    {
        const int last = first + ROCKETNET_RIO_TEST_CHUNK < ROCKETNET_RIO_TEST_PACKETS ? first + ROCKETNET_RIO_TEST_CHUNK : ROCKETNET_RIO_TEST_PACKETS;
        for ( int i = first; i < last; i++ )
        {
            uint64_t packet_id = 0;
            uint8_t * frame = rocketnet_test_server_rio_start( rio, &client_address, &packet_id, &refused );
            rocketnet_check( frame );
            int lane = 0;
            int index = 0;
            rocketnet_check( rocketnet_rio_lane_packet_decode( packet_id, rocketnet_server_rio_lanes( rio ),
                                                               3 * rocketnet_server_rio_send_queue_size( ROCKETNET_DEFAULT_MAX_CLIENTS ), &lane, &index ) );
            used_phase[index / rocketnet_server_rio_send_queue_size( ROCKETNET_DEFAULT_MAX_CLIENTS )] = true;

            const int packet_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + i;
            uint8_t * wire = frame + ROCKETNET_FRAME_WIRE_OFFSET;
            wire[0] = (uint8_t) i;
            wire[1] = (uint8_t) ( i >> 8 );

            for ( int j = 2; j < packet_bytes; j++ )
            {
                wire[j] = (uint8_t) ( i * 47 + j );
            }

            rocketnet_server_rio_finish_packet( rio, packet_id, frame, packet_bytes );
        }

        rocketnet_server_rio_send_packets( rio );
        flushes_with_packets++;

        double start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 5.0 && num_seen < last )
        {
            rocketnet_server_rio_send_packets( rio );

            rocketnet_address_t from;
            const int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
            if ( packet_bytes <= 0 )
            {
                rocketnet_platform_sleep( 0.0005 );
                continue;
            }

            rocketnet_check( from.port == bind_address.port );

            const int tag = packet[0] | ( packet[1] << 8 );
            rocketnet_check( tag >= first && tag < last );
            rocketnet_check( !seen[tag] );
            rocketnet_check( packet_bytes == ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + tag );
            for ( int j = 2; j < packet_bytes; j++ )
            {
                rocketnet_check( packet[j] == (uint8_t) ( tag * 47 + j ) );
            }

            seen[tag] = true;
            num_seen++;
        }

        rocketnet_check( num_seen == last );
    }

    rocketnet_check( used_phase[0] && used_phase[1] && used_phase[2] );

    // the last phase's completions retire on the next flushes

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    double start = rocketnet_platform_time();

    do
    {
        rocketnet_server_rio_send_packets( rio );
        rocketnet_server_rio_counters( rio, counters );
        if ( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] >= ROCKETNET_RIO_TEST_PACKETS )
        {
            break;
        }
        rocketnet_platform_sleep( 0.0005 );
    } while ( rocketnet_platform_time() - start < 5.0 );

    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "test_rio_transport_server_wire_ipv4: %d packets each way, %d flushes, COMMITS %llu, SEND_WAITS %llu",
                      ROCKETNET_RIO_TEST_PACKETS, flushes_with_packets,
                      (unsigned long long) counters[ROCKETNET_COUNTER_RIO_COMMITS], (unsigned long long) counters[ROCKETNET_COUNTER_RIO_SEND_WAITS] );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] == ROCKETNET_RIO_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_RECEIVED] == ROCKETNET_RIO_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] == counters[ROCKETNET_COUNTER_RIO_PACKETS_RECEIVED] );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_COMMITS] >= (uint64_t) flushes_with_packets );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FAILED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FULL] == refused );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_RECEIVE_FAILED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_RECEIVE_DROPPED_SIZE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_RECEIVE_REPOST_FAILED] == 0 );

    // the worker counts a completion before it re-posts or retires the request

    start = rocketnet_platform_time();
    while ( rocketnet_server_rio_pending( rio ) != rocketnet_test_rio_receives( rio ) && rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_platform_sleep( 0.0005 );
    }

    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

// one exact packet in each direction, with the client and destination families
// selected by the caller; source normalization stays observable on receive
static void rocketnet_test_server_rio_wire_exchange( rocketnet_server_rio_t * rio,
                                                     struct rocketnet_platform_socket_t * client_socket, const rocketnet_address_t * client_address,
                                                     const rocketnet_address_t * server_address )
{
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    const int packet_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES;
    for ( int i = 0; i < packet_bytes; ++i )
    {
        packet[i] = (uint8_t) ( 0x40 + i );
    }

    rocketnet_platform_socket_send_packet( client_socket, server_address, packet, packet_bytes );

    bool received_from_client = false;
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !received_from_client )
    {
        rocketnet_server_rio_receive_packets( rio );

        rocketnet_server_socket_process_packets_t * received = rocketnet_server_rio_process_packets( rio );
        for ( int i = 0; i < received->num_packets; ++i )
        {
            rocketnet_check( !received_from_client );
            rocketnet_check( received->packet_bytes[i] == packet_bytes );
            rocketnet_check( memcmp( received->packet_data[i], packet, packet_bytes ) == 0 );
            rocketnet_check( rocketnet_address_equal( &received->from[i], client_address ) );
            received_from_client = true;
        }

        if ( !received_from_client )
        {
            rocketnet_platform_sleep( 0.0005 );
        }
    }

    rocketnet_check( received_from_client );

    uint64_t packet_id = 0;
    uint64_t refused = 0;
    uint8_t * frame = rocketnet_test_server_rio_start( rio, client_address, &packet_id, &refused );
    rocketnet_check( frame );

    uint8_t * wire = frame + ROCKETNET_FRAME_WIRE_OFFSET;

    for ( int i = 0; i < packet_bytes; ++i )
    {
        wire[i] = (uint8_t) ( 0x70 + i );
    }

    rocketnet_server_rio_finish_packet( rio, packet_id, frame, packet_bytes );
    rocketnet_server_rio_send_packets( rio );

    bool received_reply = false;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !received_reply )
    {
        rocketnet_server_rio_send_packets( rio ); // a flush may keep the phase open a frame

        rocketnet_address_t from;
        const int bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, sizeof( packet ) );
        if ( bytes > 0 )
        {
            rocketnet_check( bytes == packet_bytes );
            for ( int i = 0; i < packet_bytes; ++i )
            {
                rocketnet_check( packet[i] == (uint8_t) ( 0x70 + i ) );
            }

            rocketnet_check( from.port == server_address->port );
            received_reply = true;
        }
        else
        {
            rocketnet_platform_sleep( 0.0005 );
        }
    }

    rocketnet_check( received_reply );
}

static struct rocketnet_platform_socket_t * rocketnet_test_server_rio_client_socket( const char * address_string,
                                                                                     rocketnet_address_t * client_address )
{
    rocketnet_check( rocketnet_address_parse( client_address, address_string ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, client_address,
                                                                                           ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_check( client_address->port != 0 );

    return client_socket;
}

void rocketnet_test_server_rio_wire_ipv6()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "[::1]:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );

    rocketnet_address_t client_address;
    struct rocketnet_platform_socket_t * client_socket = rocketnet_test_server_rio_client_socket( "[::1]:0", &client_address );
    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "[::1]:0" ) );
    server_address.port = bind_address.port;

    rocketnet_test_server_rio_wire_exchange( rio, client_socket, &client_address, &server_address );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

void rocketnet_test_server_rio_wire_dual_stack()
{
    rocketnet_address_t bind_address;

    // wildcard bind kept: the case is the ipv6 wildcard listen serving ipv4 and ipv6 clients

    rocketnet_check( rocketnet_address_parse( &bind_address, "[::]:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );

    rocketnet_address_t client_address;
    struct rocketnet_platform_socket_t * client_socket = rocketnet_test_server_rio_client_socket( "127.0.0.1:0", &client_address );
    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1:0" ) );
    server_address.port = bind_address.port;
    rocketnet_test_server_rio_wire_exchange( rio, client_socket, &client_address, &server_address );
    rocketnet_platform_socket_destroy( client_socket );

    client_socket = rocketnet_test_server_rio_client_socket( "[::1]:0", &client_address );
    rocketnet_check( rocketnet_address_parse( &server_address, "[::1]:0" ) );
    server_address.port = bind_address.port;
    rocketnet_test_server_rio_wire_exchange( rio, client_socket, &client_address, &server_address );
    rocketnet_platform_socket_destroy( client_socket );

    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

void rocketnet_test_server_rio_send_full()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );
    rocketnet_check( rocketnet_server_rio_lanes( rio ) == rocketnet_test_rio_expected_lanes( &bind_address ) );

    rocketnet_address_t destination;
    rocketnet_check( rocketnet_address_parse( &destination, "127.0.0.1:9" ) );

    uint8_t * frame = NULL;

    for ( int i = 0; i < rocketnet_server_rio_send_queue_size( ROCKETNET_DEFAULT_MAX_CLIENTS ); ++i )
    {
        uint64_t packet_id = 0;
        frame = rocketnet_server_rio_start_packet( rio, &destination, &packet_id );
        rocketnet_check( frame );
        rocketnet_server_rio_abort_packet( rio, packet_id, frame );
    }

    uint64_t packet_id = 0;
    rocketnet_check( rocketnet_server_rio_start_packet( rio, &destination, &packet_id ) == NULL );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FULL] == 1 );

    rocketnet_server_rio_send_packets( rio );
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FAILED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_COMMITS] == 0 );
    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );

    frame = rocketnet_server_rio_start_packet( rio, &destination, &packet_id );
    rocketnet_check( frame );
    rocketnet_server_rio_abort_packet( rio, packet_id, frame );
    rocketnet_server_rio_send_packets( rio );
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FULL] == 1 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_PACKETS_SENT] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FAILED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_COMMITS] == 0 );
    rocketnet_check( rocketnet_server_rio_pending( rio ) == rocketnet_test_rio_receives( rio ) );

    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

// An address the socket cannot carry is refused before the slot reserve: with
// one slot left, an IPv6 destination on the IPv4 socket counts RIO_SEND_FAILED
// once and takes no slot, so the next routable start still gets the last slot
// and only the start after it is a full staging (RIO_SEND_FULL). Before, the
// refused start took the last slot, and the server read the staging as full
// and counted SEND_RING_FULL for it as well as SEND_FAILED.
void rocketnet_test_server_rio_unroutable_takes_no_slot()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_rio_t * rio = rocketnet_server_rio_create( NULL, &bind_address, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rio );

    rocketnet_address_t destination;
    rocketnet_check( rocketnet_address_parse( &destination, "127.0.0.1:9" ) );
    rocketnet_address_t unroutable;
    rocketnet_check( rocketnet_address_parse( &unroutable, "[::1]:9" ) );

    const int slots = rocketnet_server_rio_send_queue_size( ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( slots > 1 );

    uint8_t * frame = NULL;
    uint64_t packet_id = 0;

    for ( int i = 0; i < slots - 1; ++i )
    {
        frame = rocketnet_server_rio_start_packet( rio, &destination, &packet_id );
        rocketnet_check( frame );
        rocketnet_server_rio_abort_packet( rio, packet_id, frame );
    }

    rocketnet_check( rocketnet_server_rio_send_room( rio ) == 1 );
    rocketnet_check( rocketnet_server_rio_start_packet( rio, &unroutable, &packet_id ) == NULL );
    rocketnet_check( rocketnet_server_rio_send_room( rio ) == 1 );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FAILED] == 1 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FULL] == 0 );

    frame = rocketnet_server_rio_start_packet( rio, &destination, &packet_id );
    rocketnet_check( frame );
    rocketnet_server_rio_abort_packet( rio, packet_id, frame );

    rocketnet_check( rocketnet_server_rio_start_packet( rio, &destination, &packet_id ) == NULL );
    rocketnet_server_rio_counters( rio, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FAILED] == 1 );
    rocketnet_check( counters[ROCKETNET_COUNTER_RIO_SEND_FULL] == 1 );

    rn_native_backend_stop_and_destroy( rio, rocketnet_server_rio_stop, rocketnet_server_rio_stopped, rocketnet_server_rio_destroy );
}

#if ROCKETNET_DEV
// The public server on RIO lanes, through the driver: with nothing asked, the
// wildcard runs one lane and a bind address runs the default
// ROCKETNET_RIO_DEFAULT_LANES (ROCKETNET_TEST_RIO_LANES in its place when set,
// as the transport reads it). With num_rio_lanes 4
// and no bind address the server binds the wildcard, so start refuses with
// INVALID_ADDRESS and no lane is made; with bind_ipv4_address set on a port
// another socket holds, start refuses with TRANSPORT_BIND_REFUSED and no lane
// is made; on a free port, start makes exactly four lanes
// (counted as the transport made them, not as asked) and eight clients all
// connect and are served. Which lane each client's sends take is not checked
// here; test_rio_transport_lanes_send_and_receive checks the spread.
void rocketnet_test_server_rio_lanes_through_the_server()
{
    rocketnet_check( rocketnet_server_rio_available() );

    const int num_clients = 8;
    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = num_clients;
    server_config.transport = "rio";

    // nothing asked: one lane on the wildcard (with a warning), the default
    // on a bind address
    {
        const uint64_t before = rocketnet_server_rio_test_lanes_made();
        struct rocketnet_server_t * wildcard = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
        rocketnet_check( wildcard );
        rocketnet_check( rocketnet_server_start( wildcard ) == ROCKETNET_STATUS_OK );
        rocketnet_check( rocketnet_server_rio_test_lanes_made() - before == 1 );
        rn_cli_server_stop_and_destroy( wildcard );

        rocketnet_address_t specific;
        rocketnet_check( rocketnet_address_parse( &specific, "127.0.0.1" ) );
        const int knob = rocketnet_test_rio_expected_lanes( &specific );
        const uint64_t expected = knob > 1 ? (uint64_t) knob : (uint64_t) ROCKETNET_RIO_DEFAULT_LANES;
        server_config.bind_ipv4_address = "127.0.0.1";
        const uint64_t before_specific = rocketnet_server_rio_test_lanes_made();
        struct rocketnet_server_t * by_default = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
        rocketnet_check( by_default );
        rocketnet_check( rocketnet_server_start( by_default ) == ROCKETNET_STATUS_OK );
        rocketnet_check( rocketnet_server_rio_test_lanes_made() - before_specific == expected );
        rn_cli_server_stop_and_destroy( by_default );
        server_config.bind_ipv4_address = NULL;
    }

    server_config.num_rio_lanes = 4;

    {
        const uint64_t before = rocketnet_server_rio_test_lanes_made();
        struct rocketnet_server_t * refused = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
        rocketnet_check( refused );
        rocketnet_check( rocketnet_server_start( refused ) == ROCKETNET_STATUS_INVALID_ADDRESS );
        rocketnet_check( rocketnet_server_rio_test_lanes_made() == before );
        rn_cli_server_stop_and_destroy( refused );
    }

    // the bind address from the environment, as an operator sets it, makes
    // the same four lanes as the config field
    {
        struct rocketnet_test_env_guard_t bind_guard;
        rocketnet_test_env_save( &bind_guard, "ROCKETNET_SERVER_BIND_IPV4_ADDRESS" );
        rocketnet_check( setenv( "ROCKETNET_SERVER_BIND_IPV4_ADDRESS", "127.0.0.1", 1 ) == 0 );
        const uint64_t before = rocketnet_server_rio_test_lanes_made();
        struct rocketnet_server_t * from_env = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
        rocketnet_check( from_env );
        const enum rocketnet_status_t start_status = rocketnet_server_start( from_env );
        const uint64_t made = rocketnet_server_rio_test_lanes_made() - before;
        printf( "    rio lanes from the bind environment: start %s, lanes=%llu\n", rocketnet_status_name( start_status ), (unsigned long long) made );
        rn_cli_server_stop_and_destroy( from_env );
        rocketnet_test_env_restore( &bind_guard );
        rocketnet_check( start_status == ROCKETNET_STATUS_OK );
        rocketnet_check( made == 4 );
    }

    server_config.bind_ipv4_address = "127.0.0.1";
    {
        rocketnet_address_t held_address;
        rocketnet_address_parse( &held_address, "127.0.0.1:0" );
        rocketnet_platform_socket_t * holder = rocketnet_platform_socket_create( NULL, &held_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
        rocketnet_check( holder );
        rocketnet_check( held_address.port != 0 );
        char held[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
        snprintf( held, sizeof( held ), "127.0.0.1:%d", (int) held_address.port );
        const uint64_t before = rocketnet_server_rio_test_lanes_made();
        struct rocketnet_server_t * refused = rocketnet_server_create( NULL, held, NULL, &server_config, NULL );
        rocketnet_check( refused );
        rocketnet_check( rocketnet_server_start( refused ) == ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED );
        rocketnet_check( rocketnet_server_rio_test_lanes_made() == before );
        rn_cli_server_stop_and_destroy( refused );
        rocketnet_platform_socket_destroy( holder );
    }

    const uint64_t before = rocketnet_server_rio_test_lanes_made();
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    rocketnet_check( server );
    rocketnet_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_rio_test_lanes_made() - before == 4 );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    rocketnet_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ) );

    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";

    struct rocketnet_client_t * clients[num_clients] = {};
    for ( int i = 0; i < num_clients; i++ )
    {
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        rocketnet_check( rocketnet_create_dev_connect_token( server_address, NULL, ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS,
                                                             (uint64_t) ( 300 + i ), ROCKETNET_DEV_PROTOCOL_ID, rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), NULL, token ) == ROCKETNET_STATUS_OK );
        clients[i] = rocketnet_client_create( NULL, &client_config, NULL );
        rocketnet_check( clients[i] );
        rocketnet_check( rocketnet_client_connect( clients[i], token ) == ROCKETNET_STATUS_OK );
    }

    const double wall_start = rocketnet_time();
    int connected = 0;
    while ( rocketnet_time() - wall_start < 10.0 && ( connected < num_clients || rocketnet_server_num_connected_clients( server ) < num_clients ) )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        connected = 0;
        for ( int i = 0; i < num_clients; i++ )
        {
            rocketnet_client_update( clients[i], now );
            rocketnet_client_send_packets( clients[i] );
            connected += rocketnet_client_state( clients[i] ) == ROCKETNET_CLIENT_STATE_CONNECTED;
        }
        rocketnet_server_send_packets( server );
        rocketnet_sleep( 0.005 );
    }
    printf( "    rio lanes through the server: lanes=%llu connected=%d\n", (unsigned long long) ( rocketnet_server_rio_test_lanes_made() - before ), connected );
    rocketnet_check( connected == num_clients );
    rocketnet_check( rocketnet_server_num_connected_clients( server ) == num_clients );

    for ( int i = 0; i < num_clients; i++ )
    {
        rn_cli_client_stop_and_destroy( clients[i], 1000.0 + ( rocketnet_time() - wall_start ) );
    }
    rn_cli_server_stop_and_destroy( server );
}
#endif // #if ROCKETNET_DEV


// the iocp transport's USO/URO tier against a plain UDP client on loopback: the
// client sends tagged packets in, the transport must surface each byte-exact from
// the client's address; the transport then sends replies, deliberately in
// equal-size same-destination runs (the shape USO coalesces), and the client
// must receive each as its own datagram, byte-exact and in order

#define ROCKETNET_IOCP_TEST_PACKETS 200

static int rocketnet_test_iocp_reply_bytes( int tag )
{
    return tag < ROCKETNET_IOCP_TEST_PACKETS / 2 ? 400
                                                 : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( tag * 53 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );
}

static void rocketnet_test_iocp_exchange( rocketnet_server_iocp_t * iocp, const rocketnet_address_t * bind_address )
{
    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1:0" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_check( client_address.port != 0 );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1:0" ) );
    server_address.port = bind_address->port;

    // client -> transport: equal-size bursts first (the shape URO may coalesce),
    // then every size the wire allows

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    for ( int i = 0; i < ROCKETNET_IOCP_TEST_PACKETS; i++ )
    {
        const int packet_bytes = rocketnet_test_iocp_reply_bytes( i );

        packet[0] = (uint8_t) i;
        for ( int j = 1; j < packet_bytes; j++ )
        {
            packet[j] = (uint8_t) ( i * 31 + j );
        }

        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, packet_bytes );
    }

    bool seen[ROCKETNET_IOCP_TEST_PACKETS];
    memset( seen, 0, sizeof( seen ) );

    int num_seen = 0;
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < ROCKETNET_IOCP_TEST_PACKETS )
    {
        rocketnet_server_iocp_receive_packets( iocp );

        rocketnet_server_socket_process_packets_t * received = rocketnet_server_iocp_process_packets( iocp );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            const int tag = received->packet_data[i][0];
            rocketnet_check( tag < ROCKETNET_IOCP_TEST_PACKETS );
            rocketnet_check( !seen[tag] );
            rocketnet_check( received->packet_bytes[i] == rocketnet_test_iocp_reply_bytes( tag ) );
            rocketnet_check( received->from[i].type == ROCKETNET_ADDRESS_IPV4 && received->from[i].port == client_address.port );
            for ( int j = 1; j < received->packet_bytes[i]; j++ )
            {
                rocketnet_check( received->packet_data[i][j] == (uint8_t) ( tag * 31 + j ) );
            }

            seen[tag] = true;
            num_seen++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( num_seen == ROCKETNET_IOCP_TEST_PACKETS );

    // transport -> client, in one flush

    for ( int i = 0; i < ROCKETNET_IOCP_TEST_PACKETS; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_iocp_start_packet( iocp, &client_address, &packet_id );
        rocketnet_check( frame );

        const int packet_bytes = rocketnet_test_iocp_reply_bytes( i );
        uint8_t * wire = frame + ROCKETNET_FRAME_WIRE_OFFSET;
        wire[0] = (uint8_t) i;
        for ( int j = 1; j < packet_bytes; j++ )
        {
            wire[j] = (uint8_t) ( i * 47 + j );
        }

        rocketnet_server_iocp_finish_packet( iocp, packet_id, frame, packet_bytes );
    }

    rocketnet_server_iocp_send_packets( iocp );

    int next_tag = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && next_tag < ROCKETNET_IOCP_TEST_PACKETS )
    {
        rocketnet_address_t from;
        const int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
        if ( packet_bytes <= 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        rocketnet_check( from.port == bind_address->port );

        const int tag = packet[0];
        rocketnet_check( tag == next_tag );                 // in order, each its own datagram
        rocketnet_check( packet_bytes == rocketnet_test_iocp_reply_bytes( tag ) );
        for ( int j = 1; j < packet_bytes; j++ )
        {
            rocketnet_check( packet[j] == (uint8_t) ( tag * 47 + j ) );
        }

        next_tag++;
    }

    rocketnet_check( next_tag == ROCKETNET_IOCP_TEST_PACKETS );

    // every frame comes back to the pool once the completions retire

    start = rocketnet_platform_time();

    uint64_t counters[ROCKETNET_NUM_COUNTERS];

    do
    {
        rocketnet_server_iocp_counters( iocp, counters );
        if ( counters[ROCKETNET_COUNTER_IOCP_SEND_COMPLETED] >= ROCKETNET_IOCP_TEST_PACKETS )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    } while ( rocketnet_platform_time() - start < 5.0 );

    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_SEND_COMPLETED] == ROCKETNET_IOCP_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_SEND_FAILED] == 0 );

    rocketnet_platform_socket_destroy( client_socket );
}

void rocketnet_test_server_iocp_uso_uro_probe()
{
    // the features are probes whose result belongs to the host; the disable
    // flags force the per-datagram path, and an exchange works on each

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_iocp_t * iocp = rocketnet_server_iocp_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( iocp );
    rocketnet_check( bind_address.port != 0 );

    const int features = rocketnet_server_iocp_features( iocp );

    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "test_iocp_transport_server_uso_uro_probe: this host reports USO %s, URO %s",
                      ( features & ROCKETNET_IOCP_FEATURE_USO ) ? "yes" : "no",
                      ( features & ROCKETNET_IOCP_FEATURE_URO ) ? "yes" : "no" );
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_iocp_counters( iocp, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_USO_SENDS] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_URO_BATCHES] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_USO_FALLBACKS] == 0 );
    rocketnet_test_iocp_exchange( iocp, &bind_address );
    rn_native_backend_stop_and_destroy( iocp, rocketnet_server_iocp_stop, rocketnet_server_iocp_stopped, rocketnet_server_iocp_destroy );

#if ROCKETNET_DEV
    rocketnet_address_t plain_address;
    rocketnet_check( rocketnet_address_parse( &plain_address, "127.0.0.1:0" ) );
    rocketnet_server_iocp_t * plain = rocketnet_server_iocp_create( NULL, &plain_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, 0,
                                                                    ROCKETNET_IOCP_DISABLE_USO | ROCKETNET_IOCP_DISABLE_URO );
    rocketnet_check( plain );
    rocketnet_check( ( rocketnet_server_iocp_features( plain ) & ROCKETNET_IOCP_FEATURE_USO ) == 0 );
    rocketnet_check( ( rocketnet_server_iocp_features( plain ) & ROCKETNET_IOCP_FEATURE_URO ) == 0 );
    rocketnet_test_iocp_exchange( plain, &plain_address );
    rocketnet_server_iocp_counters( plain, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_USO_SENDS] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_URO_BATCHES] == 0 );
    rn_native_backend_stop_and_destroy( plain, rocketnet_server_iocp_stop, rocketnet_server_iocp_stopped, rocketnet_server_iocp_destroy );
#endif // #if ROCKETNET_DEV
}

void rocketnet_test_server_iocp_uso_wire()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1:0" ) );

    rocketnet_server_iocp_t * iocp = rocketnet_server_iocp_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( iocp );

    const int features = rocketnet_server_iocp_features( iocp );

    rocketnet_test_iocp_exchange( iocp, &bind_address );

    // on the USO tier the equal-size runs must actually have gone out as
    // segmented sends: the counter is the proof the fast path ran

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_iocp_counters( iocp, counters );
    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "test_iocp_transport_server_uso_wire: USO_SENDS %llu, USO_FALLBACKS %llu, URO_BATCHES %llu",
                      (unsigned long long) counters[ROCKETNET_COUNTER_IOCP_USO_SENDS], (unsigned long long) counters[ROCKETNET_COUNTER_IOCP_USO_FALLBACKS],
                      (unsigned long long) counters[ROCKETNET_COUNTER_IOCP_URO_BATCHES] );

    if ( ( features & ROCKETNET_IOCP_FEATURE_USO ) && ( rocketnet_server_iocp_features( iocp ) & ROCKETNET_IOCP_FEATURE_USO ) )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_IOCP_USO_SENDS] > 0 );
    }

    rn_native_backend_stop_and_destroy( iocp, rocketnet_server_iocp_stop, rocketnet_server_iocp_stopped, rocketnet_server_iocp_destroy );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

void rocketnet_test_server_port_zero_transport()
{
    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    int num_available = 0;
    const int * available = rocketnet_server_transport_io_availability( &num_available );

    // THE ACCEPT SIDE FIRST, and it is the load-bearing half: this rule
    // must never cost a port-zero create that a discovering transport can
    // serve. auto on every platform, plus every discovering transport this
    // platform has, pinned one at a time.

    for ( int i = -1; i < num_available; i++ )
    {
        const char * list = "auto";

        if ( i >= 0 )
        {
            if ( !rocketnet_transport_discovers_bound_port( available[i] ) )
            {
                continue;                                   // the refuse side below owns those
            }
            list = rocketnet_transport_name( available[i] );
        }

        struct rocketnet_server_transport_config_t config;
        rocketnet_server_transport_dev_config( &config );

        // this selection/configuration fixture needs one connection, not 1000 slots

        config.max_clients = 1;
        snprintf( config.transport, sizeof( config.transport ), "%s", list );
        config.loopback_hub = rocketnet_test_loopback_hub();

        struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, "127.0.0.1:0", &config, sizeof( config ) );
        rocketnet_check( server );
        rocketnet_check( rocketnet_server_transport_port( server ) != 0 );
        rocketnet_server_transport_stop( server );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    }

    // THE REFUSE SIDE, where this platform actually carries a
    // non-discovering transport. the loop body is the linux legs; elsewhere
    // the accept side above is the whole test, which is the honest state
    // of a rule about a transport that does not exist on this platform.

    for ( int i = 0; i < num_available; i++ )
    {
        if ( rocketnet_transport_discovers_bound_port( available[i] ) )
        {
            continue;
        }

        const char * name = rocketnet_transport_name( available[i] );

        // a PIN on a non-discovering rung refuses the create, and the log
        // names the rule and the transport. that naming IS the fix: without
        // it an operator debugs a cookie gate that never matches.
        //
        // captured at the ERROR level ON PURPOSE, because that is the
        // level a deployed binary and this suite run at:
        // the per-rung warn is invisible there, so if the rule were only a
        // warn a pinned port-zero create would return NULL with nothing
        // anywhere saying why. The no-transport-found path restates it as an
        // error, and this asserts that restatement rather than the warn.

        struct rocketnet_server_transport_config_t config;
        rocketnet_server_transport_dev_config( &config );

        // this selection/configuration fixture needs one connection, not 1000 slots

        config.max_clients = 1;
        snprintf( config.transport, sizeof( config.transport ), "%s", name );

        rocketnet_test_captured_log_reset();

        const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();

        rocketnet_log_function( rocketnet_test_capture_log, NULL );
        rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );

        struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );

        rocketnet_log_level( saved_level );
        rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

        rocketnet_check( server == NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "cannot discover the port it was granted and hand it back" ) != NULL );

        // and at a level that shows warns, the RUNG's own refusal names
        // the rule and the transport together -- matched as one phrase, since
        // the transport name alone also appears in the no-transport-found error
        // and would pass this check without the rule being mentioned

        char expected_rung_refusal[128];
        snprintf( expected_rung_refusal, sizeof( expected_rung_refusal ), "server transport %s refused: a port-zero public address", name );

        rocketnet_test_captured_log_reset();
        rocketnet_log_function( rocketnet_test_capture_log, NULL );
        rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

        server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );

        rocketnet_log_level( saved_level );
        rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

        rocketnet_check( server == NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), expected_rung_refusal ) != NULL );

        // SCOPE, the other half of correct: the rule is about port ZERO
        // and nothing else. the same pin with a real port never meets it
        // and goes on into the transport's own create, whose FIRST act is the
        // commit barrier -- the suite never mutates a host. That refusal
        // is asserted by its message rather than merely tolerated: it is
        // the one path in this test that enters the xdp transport at all, and
        // it is what keeps the BARRIER exercised, since the rule
        // short-circuits the port-zero pins that would otherwise reach it.

        rocketnet_test_captured_log_reset();
        rocketnet_log_function( rocketnet_test_capture_log, NULL );
        rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

        server = rocketnet_test_server_transport_create_on_free_port( &config );

        rocketnet_log_level( saved_level );
        rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

        rocketnet_check( server == NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "port-zero public address" ) == NULL );
#if ROCKETNET_XDP
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "forbids committing an XDP data plane" ) != NULL );
#else
        // a build with XDP compiled out (no BPF-capable clang, libbpf or
        // AF_XDP provider at configure) is supported: the rung refuses
        // cleanly at its own create and never reaches the commit barrier

        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "XDP is compiled out of this build" ) != NULL );
#endif // #if ROCKETNET_XDP

        // and the rung refusal is a RUNG refusal, not a create refusal:
        // put a discovering rung after it and the transport order falls, the port
        // is discovered, and the advertised address is the real one.

        snprintf( config.transport, sizeof( config.transport ), "%s,portable", name );

        server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
        rocketnet_check( server );
        rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "portable" ) == 0 );
        rocketnet_check( rocketnet_server_transport_port( server ) != 0 );
        rocketnet_server_transport_stop( server );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    }

    rocketnet_test_env_restore( &transport_guard );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
void rocketnet_test_server_transport_io_pin_gso()
{
    rocketnet_test_transport_io_pin_exchange( "gso", "gso" );

    // per-transport bounds: a queue count past the gso geometry refuses the
    // pinned rung -- and with nothing left to fall to, the create --
    // loudly, never clamped

    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    snprintf( config.transport, sizeof( config.transport ), "gso" );
    config.num_gso_workers = ROCKETNET_GSO_MAX_QUEUES + 1;

    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config ) == NULL );

    rocketnet_test_env_restore( &transport_guard );
}

#include "rocketnet_driver.h"
#include "rocketnet_server_uring.h"

void rocketnet_test_server_transport_io_pin_io_uring()
{
    // a build without liburing has an io_uring row with no backend: the row
    // is unavailable, and a pin of it is skipped softly by the transport order, so
    // a transport order that names it falls to the next rung

    const rocketnet_transport_definition_t * definition = rocketnet_transport_definition( ROCKETNET_TRANSPORT_IO_URING );
    rocketnet_check( definition );
    if ( !definition->backend )
    {
        rocketnet_test_transport_io_pin_exchange( "io_uring,portable", "portable" );
        return;
    }

    rocketnet_test_transport_io_pin_exchange( "io_uring", "io_uring" );

    // per-transport bounds: a queue count past the io_uring geometry refuses
    // the pinned rung, and with nothing left to fall to, the create, loudly,
    // never clamped

    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    snprintf( config.transport, sizeof( config.transport ), "io_uring" );
    config.num_io_uring_workers = ROCKETNET_URING_MAX_QUEUES + 1;

    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config ) == NULL );

    rocketnet_test_env_restore( &transport_guard );
}

#if ROCKETNET_XDP
bool rocketnet_test_xdp_veth_runs_here();
struct rocketnet_server_transport_t * rocketnet_xdp_veth_start( bool ipv6, const char * case_name, char * server_address, size_t server_address_bytes );
void rocketnet_xdp_veth_pair_down( struct rocketnet_server_transport_t * destroyed );
#endif // #if ROCKETNET_XDP

static enum rocketnet_log_level_t rocketnet_test_xdp_capture_begin()
{
    rocketnet_test_captured_log_reset();

    const enum rocketnet_log_level_t saved = rocketnet_log_level_current();

    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    return saved;
}

static void rocketnet_test_xdp_capture_end( enum rocketnet_log_level_t saved )
{
    rocketnet_log_level( saved );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
}

#if ROCKETNET_XDP
static void rocketnet_test_xdp_server_destroy( struct rocketnet_server_transport_t * server )
{
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
}

// The admitted guest's natural provisioned path: the production create is
// granted the requested xdp backend on the veth pair the guest cases build,
// then the pair and its server are torn down. This is not a preflight call.

static void rocketnet_test_xdp_natural_guest( const char * case_name )
{
    char natural_address[128];

    struct rocketnet_server_transport_t * natural =
        rocketnet_xdp_veth_start( false, case_name, natural_address, sizeof( natural_address ) );
    rocketnet_check( natural );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( natural ), "xdp" ) == 0 );
    rocketnet_xdp_veth_pair_down( natural );
}

// The documented natural provisioned transport order result: a port-zero address has
// the port-zero rule refuse xdp before its create, and the transport order grants gso,
// which discovers the real port. The rule is named in the log.

static void rocketnet_test_xdp_order_port_zero( const struct rocketnet_server_transport_config_t * config )
{
    enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", config );
    rocketnet_test_xdp_capture_end( saved_level );

    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "gso" ) == 0 );
    rocketnet_check( rocketnet_server_transport_port( server ) != 0 );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "a port-zero public address asks the kernel for an ephemeral port" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "server transport gso granted after refusals: xdp" ) != NULL );
    rocketnet_test_xdp_server_destroy( server );
}
#endif // #if ROCKETNET_XDP

void rocketnet_test_server_transport_io_pin_xdp()
{
    // The pin is asserted through the production create in every branch:
    // a natural pre-flight answer, a development-forced unavailable answer,
    // and a development-forced available answer. An available answer is
    // never paired with an allowed commit, so this case cannot attach a
    // data plane on a host it has not been admitted to; the refusal it then
    // proves is the suite's commit barrier, named in the log. On the
    // admitted XDP guest the natural available answer runs the real create
    // on the veth pair the guest cases build, and asserts the granted xdp
    // backend, then tears the pair down.

    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    char real_port_address[64];
    rocketnet_test_free_loopback_address( real_port_address, sizeof( real_port_address ) );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 1;
    snprintf( config.transport, sizeof( config.transport ), "xdp" );

#if ROCKETNET_XDP
#if ROCKETNET_DEV
    rocketnet_server_socket_clear_preflight_test_result();
#endif // #if ROCKETNET_DEV

    // the natural answer, read once; every later branch is either this
    // outcome or an explicitly forced one

    const bool naturally_provisioned = rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS );

#if ROCKETNET_DEV
    // FORCED UNAVAILABLE: the direct pre-flight says no, and the production
    // pin reaches that same pre-flight because the barrier is lifted. The
    // pre-flight is non-mutating and returns before create's first act, so
    // no data plane can be attached.

    rocketnet_server_socket_set_preflight_test_result( 0 );
    rocketnet_check( !rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) );

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
    struct rocketnet_server_transport_t * server = rocketnet_test_server_transport_create_on_free_port( &config );
    rocketnet_test_xdp_capture_end( saved_level );
    rocketnet_server_socket_forbid_commit();

    rocketnet_check( server == NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp pre-flight: development control selects unavailable" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp pre-flight failed: this machine is not provisioned for the XDP data plane" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "refused: xdp" ) != NULL );

    // FORCED AVAILABLE: the direct pre-flight says yes, while the barrier
    // stays installed, so the production pin is refused by the barrier
    // before any pre-flight and cannot attach. The refusal is asserted by
    // its own name, not merely tolerated.

    rocketnet_server_socket_set_preflight_test_result( 1 );
    rocketnet_check( rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) );

    saved_level = rocketnet_test_xdp_capture_begin();
    server = rocketnet_test_server_transport_create_on_free_port( &config );
    rocketnet_test_xdp_capture_end( saved_level );

    rocketnet_check( server == NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "forbids committing an XDP data plane" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "refused: xdp" ) != NULL );

    rocketnet_server_socket_clear_preflight_test_result();
#endif // ROCKETNET_DEV

    if ( rocketnet_test_xdp_veth_runs_here() )
    {
        // THE ADMITTED GUEST LEG: the natural available answer runs the real
        // production create on the guest's veth pair, and the requested xdp
        // backend is the granted one. A guest that is not provisioned fails
        // this leg by name rather than standing down.

        rocketnet_test_xdp_natural_guest( "test_xdp_transport_server_io_pin" );
    }
    else if ( naturally_provisioned )
    {
        // a provisioned host that is not the admitted guest: the production
        // pin still runs and is refused by the barrier

        enum rocketnet_log_level_t natural_saved_level = rocketnet_test_xdp_capture_begin();
        struct rocketnet_server_transport_t * natural_server = rocketnet_test_server_transport_create_on_free_port( &config );
        rocketnet_test_xdp_capture_end( natural_saved_level );

        rocketnet_check( natural_server == NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "forbids committing an XDP data plane" ) != NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "refused: xdp" ) != NULL );
    }
    else
    {
        // the natural unavailable answer drives the production pin, with
        // the barrier lifted so the refusal is the pre-flight's own

#if ROCKETNET_DEV
        rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

        enum rocketnet_log_level_t natural_saved_level = rocketnet_test_xdp_capture_begin();
        struct rocketnet_server_transport_t * natural_server = rocketnet_test_server_transport_create_on_free_port( &config );
        rocketnet_test_xdp_capture_end( natural_saved_level );
        rocketnet_server_socket_forbid_commit();

        rocketnet_check( natural_server == NULL );
        // a production build cannot lift the barrier (allow is DEV only), so
        // there the barrier's refusal is the one named; the pre-flight's own
        // answer is checked directly below
#if ROCKETNET_DEV
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp pre-flight failed: this machine is not provisioned for the XDP data plane" ) != NULL );
#else
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp create refused: this process forbids committing an XDP data plane" ) != NULL );
#endif // #if ROCKETNET_DEV
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "refused: xdp" ) != NULL );
    }

#if ROCKETNET_DEV
    rocketnet_server_socket_clear_preflight_test_result();
#endif // #if ROCKETNET_DEV
    rocketnet_check( rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) == naturally_provisioned );
#else
    enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
    struct rocketnet_server_transport_t * server = rocketnet_test_server_transport_create_on_free_port( &config );
    rocketnet_test_xdp_capture_end( saved_level );

    rocketnet_check( server == NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "XDP is compiled out of this build" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "refused: xdp" ) != NULL );
#endif // #if ROCKETNET_XDP

    rocketnet_test_env_restore( &transport_guard );
}

#if ROCKETNET_XDP && ROCKETNET_DEV

// a server's public address is global: create refuses a link-local address
// of either family by name, before its pre-flight (forced unavailable here,
// so nothing is attached whatever the address)

void rocketnet_test_xdp_create_refuses_link_local()
{
    static const uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES] = { 0 };
    const char * const link_local[] = { "169.254.10.20:40000", "[fe80::1]:40000" };

    rocketnet_server_socket_set_preflight_test_result( 0 );
    rocketnet_server_socket_allow_commit();

    for ( int i = 0; i < 2; i++ )
    {
        enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
        struct rocketnet_server_socket_t * server_socket = rocketnet_server_socket_create( NULL, link_local[i], packet_filter, 1 );
        rocketnet_test_xdp_capture_end( saved_level );

        rocketnet_check( server_socket == NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log, "link-local" ) != NULL );
        rocketnet_check( strstr( rocketnet_test_captured_log, "development control selects unavailable" ) == NULL );
    }

    rocketnet_server_socket_forbid_commit();
    rocketnet_server_socket_clear_preflight_test_result();
}

#endif // #if ROCKETNET_XDP && ROCKETNET_DEV

void rocketnet_test_server_transport_io_fall()
{
    // The fall runs the production transport order in both pre-flight answers, not
    // as a stand-down. With the pre-flight unavailable the xdp rung refuses
    // and the next rung -- gso -- grants; with it available and the commit
    // barrier installed the xdp rung refuses at the barrier and the same
    // fall grants gso. The natural available answer on the admitted guest
    // is the documented port-zero result: the rule refuses xdp before its
    // create and gso discovers the granted port. No branch attaches a data
    // plane outside the committed guest cases.

    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    char real_port_address[64];
    rocketnet_test_free_loopback_address( real_port_address, sizeof( real_port_address ) );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 1;
    snprintf( config.transport, sizeof( config.transport ), "xdp,gso,portable" );

#if ROCKETNET_XDP
#if ROCKETNET_DEV
    rocketnet_server_socket_clear_preflight_test_result();
#endif // #if ROCKETNET_DEV

    const bool naturally_provisioned = rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS );

#if ROCKETNET_DEV
    // FORCED UNAVAILABLE: xdp refuses at its own pre-flight, the transport order
    // falls to gso on a real port, and both the refusal and the grant are
    // named.

    rocketnet_server_socket_set_preflight_test_result( 0 );
    rocketnet_check( !rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) );

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
    struct rocketnet_server_transport_t * server = rocketnet_test_server_transport_create_on_free_port( &config );
    rocketnet_test_xdp_capture_end( saved_level );
    rocketnet_server_socket_forbid_commit();

    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "gso" ) == 0 );
    rocketnet_check( rocketnet_server_transport_port( server ) != 0 );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp pre-flight failed: this machine is not provisioned for the XDP data plane" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "server transport gso granted after refusals: xdp" ) != NULL );
    rocketnet_test_xdp_server_destroy( server );

    // FORCED AVAILABLE: the direct answer is yes, the barrier stays
    // installed, xdp refuses at the barrier, and the transport order still falls to
    // gso rather than portable.

    rocketnet_server_socket_set_preflight_test_result( 1 );
    rocketnet_check( rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) );

    saved_level = rocketnet_test_xdp_capture_begin();
    server = rocketnet_test_server_transport_create_on_free_port( &config );
    rocketnet_test_xdp_capture_end( saved_level );

    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "gso" ) == 0 );
    rocketnet_check( rocketnet_server_transport_port( server ) != 0 );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "forbids committing an XDP data plane" ) != NULL );
    rocketnet_check( strstr( rocketnet_test_captured_log_read(), "server transport gso granted after refusals: xdp" ) != NULL );
    rocketnet_test_xdp_server_destroy( server );

    rocketnet_server_socket_clear_preflight_test_result();
#endif // ROCKETNET_DEV

    if ( rocketnet_test_xdp_veth_runs_here() )
    {
        // THE ADMITTED GUEST LEG: first prove the natural provisioned path
        // grants the requested xdp backend, then the documented port-zero
        // transport order result -- gso, with the port-zero rule naming xdp. A guest
        // that is not provisioned fails the first leg by name, never skips.

        rocketnet_test_xdp_natural_guest( "test_server_transport_io_fall" );
        rocketnet_test_xdp_order_port_zero( &config );
    }
    else if ( naturally_provisioned )
    {
        // the port-zero rule refuses xdp before its create, so the documented
        // result is gso discovering the real port; the rule is named in the
        // log. This is the natural provisioned transport order result.

        rocketnet_test_xdp_order_port_zero( &config );
    }
    else
    {
        // the natural unavailable answer: xdp refuses at its pre-flight on a
        // real port and the transport order falls to gso, with the refusal named

#if ROCKETNET_DEV
        rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

        enum rocketnet_log_level_t natural_saved_level = rocketnet_test_xdp_capture_begin();
        struct rocketnet_server_transport_t * natural_server = rocketnet_test_server_transport_create_on_free_port( &config );
        rocketnet_test_xdp_capture_end( natural_saved_level );
        rocketnet_server_socket_forbid_commit();

        rocketnet_check( natural_server );
        rocketnet_check( strcmp( rocketnet_server_transport_io_name( natural_server ), "gso" ) == 0 );
        rocketnet_check( rocketnet_server_transport_port( natural_server ) != 0 );
        // a production build cannot lift the barrier (allow is DEV only), so
        // there the barrier's refusal is the one named; the pre-flight's own
        // answer is checked directly below
#if ROCKETNET_DEV
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp pre-flight failed: this machine is not provisioned for the XDP data plane" ) != NULL );
#else
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "xdp create refused: this process forbids committing an XDP data plane" ) != NULL );
#endif // #if ROCKETNET_DEV
        rocketnet_check( strstr( rocketnet_test_captured_log_read(), "server transport gso granted after refusals: xdp" ) != NULL );
        rocketnet_test_xdp_server_destroy( natural_server );
    }

#if ROCKETNET_DEV
    rocketnet_server_socket_clear_preflight_test_result();
#endif // #if ROCKETNET_DEV
    rocketnet_check( rocketnet_server_socket_preflight( real_port_address, 7, ROCKETNET_DEFAULT_MAX_CLIENTS ) == naturally_provisioned );
#else
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "gso" ) == 0 );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
#endif // #if ROCKETNET_XDP

    rocketnet_test_env_restore( &transport_guard );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

void rocketnet_test_server_transport_io_pin_msgx()
{
    rocketnet_test_transport_io_pin_exchange( "msgx", "msgx" );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#include "rocketnet_driver.h"
#include "../suite_runner.h"

// test_transport_all_skipped_uses_auto, and on Linux
// test_server_transport_io_fall, create the development config's
// full-capacity server (ROCKETNET_MAX_CLIENTS slots) on "127.0.0.1:0" and
// accept whichever rung the transport order grants, so their footprint is the server
// memory plan, not the suite-wide bound: the per-slot ACK history and the
// transport's owned receive buffers are allocated up front by design. The rungs that can grant a port-zero address
// are the auto-order transports that are not pin-only and that discover
// their bound port (the port-zero rule refuses the rest before create); the
// transport order fall's "xdp,gso,portable" is a subset of them. The bound is the
// largest of their plans plus 32 MiB for the process, as the other
// full-capacity cases state.

static long rocketnet_test_port_zero_order_rss_bound_mb()
{
    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );

    int num_available = 0;
    const int * available = rocketnet_server_transport_io_availability( &num_available );
    uint64_t planned = 0;
    for ( int i = 0; i < num_available; i++ )
    {
        if ( rocketnet_transport_pin_only( available[i] ) || !rocketnet_transport_discovers_bound_port( available[i] ) )
        {
            continue;
        }

        const uint64_t bytes = rocketnet_server_transport_required_memory( &config, rocketnet_transport_name( available[i] ) );
        if ( !bytes )
        {
            return 0; // a grantable rung with no plan keeps the strict suite-wide bound
        }

        if ( bytes > planned )
        {
            planned = bytes;
        }
    }

    const long bound = suite_rss_bound_mb( planned, 32 );
    char verbose[256];
    if ( rocketnet_test_getenv( "ROCKETNET_TEST_VERBOSE", verbose, sizeof( verbose ) ) )
    {
        printf( "port_zero_order rss_budget planned_bytes=%llu margin_mb=32 bound_mb=%ld\n",
                (unsigned long long) planned, bound );
    }
    return bound;
}

SUITE_CASE_RSS_BOUND( test_transport_all_skipped_uses_auto, rocketnet_test_port_zero_order_rss_bound_mb );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
SUITE_CASE_RSS_BOUND( test_server_transport_io_fall, rocketnet_test_port_zero_order_rss_bound_mb );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

void rocketnet_test_transport_all_skipped_uses_auto()
{
    // a list whose every name is a platform- or endpoint-skip names no
    // transport for this endpoint at all -- a fleet-wide line read by an
    // endpoint it was not addressing -- so the endpoint falls to its own
    // auto order, loudly, instead of bricking (ruled on review, inside
    // the ignore rule). a typo is still a typo: loud parse failure,
    // no create. refusal-exhausted lists still fail loudly -- the xdp pin
    // test proves that side.

    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    snprintf( config.transport, sizeof( config.transport ), "msgx" );
#else // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    snprintf( config.transport, sizeof( config.transport ), "gso" );
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config );
    rocketnet_check( server );

    // the grant came from the endpoint's own auto order

    int num_available = 0;
    const int * available = rocketnet_server_transport_io_availability( &num_available );
    bool granted_from_auto = false;
    for ( int i = 0; i < num_available; i++ )
    {
        if ( strcmp( rocketnet_server_transport_io_name( server ), rocketnet_transport_name( available[i] ) ) == 0 )
        {
            granted_from_auto = true;
        }
    }

    rocketnet_check( granted_from_auto );

    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    snprintf( config.transport, sizeof( config.transport ), "protable" );
    rocketnet_check( rocketnet_server_transport_create( NULL, "127.0.0.1:0", &config ) == NULL );

    rocketnet_test_env_restore( &transport_guard );
}

// the transport create takes its address as given. The served address env
// overrides are read at the public create.

void rocketnet_test_config_env_aliases()
{
    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_SERVER_TRANSPORT" );

    struct rocketnet_server_transport_config_t config;

    // the served address is read at the public create
    // (ROCKETNET_SERVER_IPV4_ADDRESS, test_server_address_environment_applies_to_every_server);
    // the transport create takes its address parameter as given

    rocketnet_server_transport_dev_config( &config );
    snprintf( config.transport, sizeof( config.transport ), "portable" );
    rocketnet_check( rocketnet_server_transport_create( NULL, "not.an.address", &config ) == NULL );

    rocketnet_test_env_restore( &transport_guard );
}

void rocketnet_test_client_transport_io()
{
    struct rocketnet_test_env_guard_t transport_guard;
    rocketnet_test_env_clear( &transport_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( "127.0.0.1:41040", rocketnet_random_uint64(), rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    // the portable pin grants everywhere and reports itself

    struct rocketnet_client_transport_config_t config;
    rocketnet_client_transport_default_config( &config );
    rocketnet_check( strcmp( config.transport, "auto" ) == 0 );

    snprintf( config.transport, sizeof( config.transport ), "portable" );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &config, rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "portable" ) == 0 );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

    // the msgx pin grants on macOS and reports itself

    snprintf( config.transport, sizeof( config.transport ), "msgx" );
    client = rocketnet_client_transport_create( NULL, connect_token, &config, rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "msgx" ) == 0 );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

    // the staged linux transports are not client transports: a list naming
    // only them is an all-skipped list for the client endpoint, which
    // falls to the client's auto order rather than bricking every client
    // in a process that shares the fleet's transport list

    snprintf( config.transport, sizeof( config.transport ), "gso" );
    client = rocketnet_client_transport_create( NULL, connect_token, &config, rocketnet_platform_time() );
    rocketnet_check( client );
    {
        int num_available = 0;
        const int * available = rocketnet_client_transport_io_availability( &num_available );
        bool granted_from_auto = false;
        for ( int i = 0; i < num_available; i++ )
        {
            if ( strcmp( rocketnet_client_transport_io_name( client ), rocketnet_transport_name( available[i] ) ) == 0 )
            {
                granted_from_auto = true;
            }
        }

        rocketnet_check( granted_from_auto );
    }
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );

    rocketnet_test_env_restore( &transport_guard );
}

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

// The GSO transport's own tests, linux only, run on every linux build
// whatever transport the transport compiled against -- the transport module is
// always built, so its probe, its wire paths, its degraded tiers and its
// overflow behaviour are covered even when the transport above it is
// portable. Everything here is over-the-wire on loopback through real
// sockets; the client is the portable platform socket, which also proves the
// transport interoperates with a plain UDP endpoint.

#include "rocketnet_server_gso.h"
#include "rocketnet_driver.h"
#include "rocketnet_receive_prefilter.h"

// the builtin gso backend (sdk/rocketnet_driver_builtin.cpp): its
// receive_drop_totals is read on the transports these cases drive
extern const rocketnet_transport_backend_t rocketnet_gso_transport;

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/udp.h>

#ifndef UDP_SEGMENT
#define UDP_SEGMENT 103
#endif // #ifndef UDP_SEGMENT

#ifndef UDP_GRO
#define UDP_GRO 104
#endif // #ifndef UDP_GRO

// does this HOST actually coalesce? the transport's feature bits prove only
// that the setsockopts were ACCEPTED -- with `ethtool -K lo
// tx-udp-segmentation off`, a legitimate configuration, a UDP_SEGMENT
// super-datagram is segmented at transmit and arrives as plain datagrams,
// no UDP_GRO cmsg ever appears, and a counter assertion gated on the
// feature bits alone would encode that host tunable as a protocol fact.
// so probe the host itself, once, with the exact shape the provocation
// phase sends: a scratch socket with UDP_GRO enabled mails itself one
// eight-segment super-datagram over loopback and watches for an arrival
// carrying the UDP_GRO stride cmsg below its length -- the kernel's own
// statement that it delivered coalesced.

static bool rocketnet_test_gso_host_coalesces()
{
    int fd = socket( AF_INET, SOCK_DGRAM, IPPROTO_UDP );
    if ( fd < 0 )
    {
        return false;
    }

    struct sockaddr_in address;
    memset( &address, 0, sizeof( address ) );
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl( INADDR_LOOPBACK );
    address.sin_port = 0;

    socklen_t address_length = sizeof( address );

    if ( bind( fd, (struct sockaddr *) &address, sizeof( address ) ) != 0 ||
         getsockname( fd, (struct sockaddr *) &address, &address_length ) != 0 )
    {
        close( fd );
        return false;
    }

    int one = 1;
    if ( setsockopt( fd, IPPROTO_UDP, UDP_GRO, &one, sizeof( one ) ) != 0 )
    {
        close( fd );
        return false;
    }

    const int probe_segments = 8;
    const int probe_segment_bytes = 100;

    uint8_t super[probe_segments * probe_segment_bytes];
    memset( super, 0xAB, sizeof( super ) );

    struct iovec iov = { super, sizeof( super ) };
    char control[CMSG_SPACE( sizeof( uint16_t ) )];
    memset( control, 0, sizeof( control ) );

    struct msghdr msg;
    memset( &msg, 0, sizeof( msg ) );
    msg.msg_name = &address;
    msg.msg_namelen = sizeof( address );
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof( control );

    struct cmsghdr * cmsg = CMSG_FIRSTHDR( &msg );
    cmsg->cmsg_level = IPPROTO_UDP;
    cmsg->cmsg_type = UDP_SEGMENT;
    cmsg->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );

    uint16_t stride = (uint16_t) probe_segment_bytes;
    memcpy( CMSG_DATA( cmsg ), &stride, sizeof( stride ) );

    if ( sendmsg( fd, &msg, 0 ) != (ssize_t) sizeof( super ) )
    {
        close( fd );
        return false;
    }

    bool coalesced = false;
    int received_bytes = 0;
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 2.0 && received_bytes < (int) sizeof( super ) && !coalesced )
    {
        uint8_t buffer[sizeof( super )];
        struct iovec receive_iov = { buffer, sizeof( buffer ) };
        char receive_control[CMSG_SPACE( sizeof( int ) )];
        struct msghdr receive_msg;
        memset( &receive_msg, 0, sizeof( receive_msg ) );
        receive_msg.msg_iov = &receive_iov;
        receive_msg.msg_iovlen = 1;
        receive_msg.msg_control = receive_control;
        receive_msg.msg_controllen = sizeof( receive_control );

        ssize_t bytes = recvmsg( fd, &receive_msg, MSG_DONTWAIT );
        if ( bytes <= 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        received_bytes += (int) bytes;

        for ( struct cmsghdr * c = CMSG_FIRSTHDR( &receive_msg ); c; c = CMSG_NXTHDR( &receive_msg, c ) )
        {
            if ( c->cmsg_level == IPPROTO_UDP && c->cmsg_type == UDP_GRO )
            {
                int segment_bytes = 0;
                memcpy( &segment_bytes, CMSG_DATA( c ), sizeof( int ) );
                if ( segment_bytes > 0 && segment_bytes < (int) bytes )
                {
                    coalesced = true;
                }
            }
        }
    }

    close( fd );

    return coalesced;
}

void rocketnet_test_server_gso_probe()
{
    // create discovers an ephemeral port and reports it back; the queue
    // count and the reuseport group are facts, the segmentation features
    // are probes whose result belongs to the kernel

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );
    rocketnet_check( bind_address.port == 0 );

    struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
    rocketnet_check( gso );
    rocketnet_check( bind_address.port != 0 );
#if ROCKETNET_DEV
    rocketnet_check( rocketnet_server_gso_num_queues( gso ) == 2 );
#endif // #if ROCKETNET_DEV
    rocketnet_check( rocketnet_server_gso_features( gso ) & ROCKETNET_SERVER_GSO_FEATURE_REUSEPORT );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_gso_counters( gso, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_SENT] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED] == 0 );

    rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );

    // the disable flags force the degraded tiers, so the fallback paths are
    // testable on kernels where the probe would say yes

    rocketnet_address_t plain_address;
    rocketnet_check( rocketnet_address_parse( &plain_address, "127.0.0.1" ) );
    struct rocketnet_server_gso_t * plain = rocketnet_server_gso_create( NULL, &plain_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS,
                                                                         ROCKETNET_SERVER_GSO_DISABLE_SEGMENT | ROCKETNET_SERVER_GSO_DISABLE_GRO );
    rocketnet_check( plain );
    rocketnet_check( ( rocketnet_server_gso_features( plain ) & ROCKETNET_SERVER_GSO_FEATURE_SEGMENT ) == 0 );
    rocketnet_check( ( rocketnet_server_gso_features( plain ) & ROCKETNET_SERVER_GSO_FEATURE_GRO ) == 0 );
    rn_native_backend_stop_and_destroy( plain, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
}

// the wire exchange, shared by the tiers and the families: a plain UDP client
// sends tagged packets of every size the wire allows into the transport, the
// transport's process batch must surface each byte-exact with the right
// source, then the transport sends tagged packets back -- deliberately
// including equal-size same-destination runs, the shape GSO coalesces --
// and the client must receive each byte-exact.

// The GSO transport's transmit worker sends published banks off the caller
// thread and counts them as it goes. A check of the send counters first waits
// for the counter to reach its value; each retry may also publish a producer
// that a contended try retained.
static void rocketnet_test_gso_wait_sends( struct rocketnet_server_gso_t * gso, int counter, uint64_t value )
{
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    const double start = rocketnet_platform_time();

    for ( ;; )
    {
        rocketnet_server_gso_send_packets( gso );
        rocketnet_server_gso_counters( gso, counters );
        if ( counters[counter] >= value || rocketnet_platform_time() - start >= 5.0 )
        {
            return;
        }
        rocketnet_platform_sleep( 0.001 );
    }
}

static void rocketnet_test_gso_wait_sent_or_dropped( struct rocketnet_server_gso_t * gso, uint64_t value )
{
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    const double start = rocketnet_platform_time();

    for ( ;; )
    {
        rocketnet_server_gso_send_packets( gso );
        rocketnet_server_gso_counters( gso, counters );
        if ( counters[ROCKETNET_COUNTER_GSO_PACKETS_SENT] + counters[ROCKETNET_COUNTER_GSO_SEND_DROPPED] >= value ||
             rocketnet_platform_time() - start >= 5.0 )
        {
            return;
        }
        rocketnet_platform_sleep( 0.001 );
    }
}

static void rocketnet_test_server_gso_wire_exchange( const char * test_name, const char * bind_string, const char * client_string, const char * server_host, int flags, int expect_ipv4_from )
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, bind_string ) );

    struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, flags );
    rocketnet_check( gso );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, client_string ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_check( client_address.port != 0 );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, server_host ) );
    server_address.port = bind_address.port;

#define ROCKETNET_GSO_TEST_PACKETS 200

    // client -> transport

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    for ( int i = 0; i < ROCKETNET_GSO_TEST_PACKETS; i++ )
    {
        const int packet_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( i * 37 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );

        packet[0] = (uint8_t) i;
        for ( int j = 1; j < packet_bytes; j++ )
        {
            packet[j] = (uint8_t) ( i * 31 + j );
        }

        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, packet_bytes );
    }

    bool seen[ROCKETNET_GSO_TEST_PACKETS];
    memset( seen, 0, sizeof( seen ) );

    int num_seen = 0;

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < ROCKETNET_GSO_TEST_PACKETS )
    {
        rocketnet_server_gso_receive_packets( gso );

        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_gso_process_packets( gso );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            const int tag = received->packet_data[i][0];
            const int expected_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( tag * 37 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );
            rocketnet_check( tag < ROCKETNET_GSO_TEST_PACKETS );
            rocketnet_check( !seen[tag] );
            rocketnet_check( received->packet_bytes[i] == expected_bytes );
            for ( int j = 1; j < expected_bytes; j++ )
            {
                rocketnet_check( received->packet_data[i][j] == (uint8_t) ( tag * 31 + j ) );
            }

            // the source is the client's real port, and a v4 client arriving on
            // a dual stack listen is native ipv4 -- normalized exactly once
            // at the boundary, per the standard's law

            rocketnet_check( received->from[i].port == client_address.port );

            if ( expect_ipv4_from )
            {
                rocketnet_check( received->from[i].type == ROCKETNET_ADDRESS_IPV4 );
            }

            seen[tag] = true;
            num_seen++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( num_seen == ROCKETNET_GSO_TEST_PACKETS );

    // transport -> client. the first half all one size -- adjacent equal-size
    // same-destination slots, the runs the GSO tier folds into
    // super-datagrams -- the second half cycling sizes

    for ( int i = 0; i < ROCKETNET_GSO_TEST_PACKETS; i++ )
    {
        const int packet_bytes = i < ROCKETNET_GSO_TEST_PACKETS / 2 ? 400
                                                                    : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( i * 53 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );

        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_gso_start_packet( gso, &client_address, &packet_id );
        rocketnet_check( frame );

        uint8_t * wire = frame + ROCKETNET_FRAME_WIRE_OFFSET;
        wire[0] = (uint8_t) i;

        for ( int j = 1; j < packet_bytes; j++ )
        {
            wire[j] = (uint8_t) ( i * 47 + j );
        }

        rocketnet_server_gso_finish_packet( gso, packet_id, frame, packet_bytes );
    }

    rocketnet_server_gso_send_packets( gso );

    memset( seen, 0, sizeof( seen ) );
    num_seen = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < ROCKETNET_GSO_TEST_PACKETS )
    {
        rocketnet_address_t from;
        int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
        if ( packet_bytes == 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        const int tag = packet[0];
        const int expected_bytes = tag < ROCKETNET_GSO_TEST_PACKETS / 2 ? 400
                                                                        : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( tag * 53 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );
        rocketnet_check( tag < ROCKETNET_GSO_TEST_PACKETS );
        rocketnet_check( !seen[tag] );
        rocketnet_check( packet_bytes == expected_bytes );
        for ( int j = 1; j < expected_bytes; j++ )
        {
            rocketnet_check( packet[j] == (uint8_t) ( tag * 47 + j ) );
        }

        seen[tag] = true;
        num_seen++;
    }

    rocketnet_check( num_seen == ROCKETNET_GSO_TEST_PACKETS );

    // on the GSO tier those equal-size runs must actually have coalesced:
    // the counter is the proof the fast path ran, not just that packets
    // arrived

    rocketnet_test_gso_wait_sends( gso, ROCKETNET_COUNTER_GSO_PACKETS_SENT, ROCKETNET_GSO_TEST_PACKETS );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_gso_counters( gso, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_SENT] == ROCKETNET_GSO_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED] >= ROCKETNET_GSO_TEST_PACKETS );

    if ( rocketnet_server_gso_features( gso ) & ROCKETNET_SERVER_GSO_FEATURE_SEGMENT )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_GSO_GSO_SENDS] > 0 );
    }

    // a runt and an oversize packet die at the transport's size pass -- one
    // shorter than a prefilter header, one above the receive ceiling (the
    // bound that guards the staging memcpy), the pair covering both bounds
    // of the size pass -- counted, never surfaced (with no filter set, a
    // datagram that holds a prefilter header but is shorter than a packet is
    // surfaced for main's prefilter to judge, RN-1 t10 rule 2)

    const uint64_t dropped_before = counters[ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SIZE];
    uint8_t runt[ROCKETNET_PREFILTER_BYTES - 1];
    memset( runt, 0xEE, sizeof( runt ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, runt, (int) sizeof( runt ) );

    uint8_t oversize[ROCKETNET_RECEIVE_CEILING + 74];
    memset( oversize, 0xEF, sizeof( oversize ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, oversize, (int) sizeof( oversize ) );

    start = rocketnet_platform_time();

    uint64_t dropped_after = dropped_before;
    while ( rocketnet_platform_time() - start < 5.0 && dropped_after < dropped_before + 2 )
    {
        rocketnet_server_gso_receive_packets( gso );
        rocketnet_check( rocketnet_server_gso_process_packets( gso )->num_packets == 0 );
        rocketnet_server_gso_counters( gso, counters );
        dropped_after = counters[ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SIZE];
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( dropped_after == dropped_before + 2 );

    // provoke GRO for real: the client sends one UDP_SEGMENT super-datagram,
    // which loopback segments and the transport's UDP_GRO socket receives
    // coalesced -- the multi-segment split path runs, proven by the
    // GRO_BATCHES counter, and every segment surfaces byte-exact. the
    // suite's ordinary traffic never repeats a size back to back, so
    // without this phase the split loop would never execute under test.
    // ipv4 clients only (the sockaddr is built inline), which covers every
    // tier this helper runs.

    if ( ( rocketnet_server_gso_features( gso ) & ROCKETNET_SERVER_GSO_FEATURE_GRO ) &&
         ( rocketnet_server_gso_features( gso ) & ROCKETNET_SERVER_GSO_FEATURE_SEGMENT ) &&
         server_address.type == ROCKETNET_ADDRESS_IPV4 )
    {
        const bool host_coalesces = rocketnet_test_gso_host_coalesces();

        const int gro_segments = 8;
        const int gro_segment_bytes = 100;

        uint8_t super[gro_segments * gro_segment_bytes];

        for ( int i = 0; i < gro_segments; i++ )
        {
            super[i * gro_segment_bytes] = (uint8_t) ( 200 + i );
            for ( int j = 1; j < gro_segment_bytes; j++ )
            {
                super[i * gro_segment_bytes + j] = (uint8_t) ( ( 200 + i ) * 13 + j );
            }
        }

        struct sockaddr_in to;
        rocketnet_platform_address_to_sockaddr_in( &server_address, &to );

        struct iovec iov = { super, sizeof( super ) };
        char control[CMSG_SPACE( sizeof( uint16_t ) )];
        memset( control, 0, sizeof( control ) );

        struct msghdr msg;
        memset( &msg, 0, sizeof( msg ) );
        msg.msg_name = &to;
        msg.msg_namelen = sizeof( to );
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof( control );

        struct cmsghdr * cmsg = CMSG_FIRSTHDR( &msg );
        cmsg->cmsg_level = IPPROTO_UDP;
        cmsg->cmsg_type = UDP_SEGMENT;
        cmsg->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );

        uint16_t stride = (uint16_t) gro_segment_bytes;
        memcpy( CMSG_DATA( cmsg ), &stride, sizeof( stride ) );

        rocketnet_check( sendmsg( client_socket->handle, &msg, 0 ) == (ssize_t) sizeof( super ) );

        rocketnet_server_gso_counters( gso, counters );

        const uint64_t gro_before = counters[ROCKETNET_COUNTER_GSO_GRO_BATCHES];

        bool segment_seen[gro_segments];
        memset( segment_seen, 0, sizeof( segment_seen ) );

        int num_segments_seen = 0;

        start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 5.0 && num_segments_seen < gro_segments )
        {
            rocketnet_server_gso_receive_packets( gso );

            struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_gso_process_packets( gso );
            for ( int i = 0; i < received->num_packets; i++ )
            {
                const int tag = received->packet_data[i][0] - 200;
                rocketnet_check( tag >= 0 && tag < gro_segments );
                rocketnet_check( !segment_seen[tag] );
                rocketnet_check( received->packet_bytes[i] == gro_segment_bytes );
                for ( int j = 1; j < gro_segment_bytes; j++ )
                {
                    rocketnet_check( received->packet_data[i][j] == (uint8_t) ( ( 200 + tag ) * 13 + j ) );
                }

                rocketnet_check( received->from[i].port == client_address.port );
                segment_seen[tag] = true;
                num_segments_seen++;
            }

            rocketnet_platform_sleep( 0.001 );
        }

        rocketnet_check( num_segments_seen == gro_segments );

        // the counter is the proof the coalesced path ran -- eight distinct
        // arrivals alone would also be produced by uncoalesced delivery. it
        // is asserted only where the host probe observed real coalescing:
        // the feature bits mean the setsockopts were accepted, and a host
        // with tx-udp-segmentation off on loopback delivers this same send
        // uncoalesced -- legitimate configuration, not a transport failure. on
        // such a host the byte-exact segment coverage above still ran, and
        // the skip says so out loud rather than passing silently.

        if ( host_coalesces )
        {
            rocketnet_server_gso_counters( gso, counters );
            rocketnet_check( counters[ROCKETNET_COUNTER_GSO_GRO_BATCHES] > gro_before );
        }
        else
        {
            printf( "%s: loopback did not coalesce UDP_SEGMENT into GRO batch; skipping GRO_BATCHES check\n",
                    test_name );
            fflush( stdout );
        }
    }

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
}

void rocketnet_test_server_gso_wire_ipv4()
{
    rocketnet_test_server_gso_wire_exchange( "test_gso_transport_server_wire_ipv4", "127.0.0.1", "127.0.0.1", "127.0.0.1", 0, 1 );
}

void rocketnet_test_server_gso_wire_plain()
{
    // the degraded tier over the same wire: no UDP_SEGMENT, no UDP_GRO,
    // plain sendmmsg/recvmmsg batching. the fallback path is never the
    // untested path.

    rocketnet_test_server_gso_wire_exchange( "test_gso_transport_server_wire_plain", "127.0.0.1", "127.0.0.1", "127.0.0.1", ROCKETNET_SERVER_GSO_DISABLE_SEGMENT | ROCKETNET_SERVER_GSO_DISABLE_GRO, 1 );
}

void rocketnet_test_server_gso_wire_ipv6()
{
    rocketnet_test_server_gso_wire_exchange( "test_gso_transport_server_wire_ipv6", "[::1]", "[::1]", "[::1]", 0, 0 );
}

void rocketnet_test_server_gso_wire_dual_stack()
{
    // an ipv6 wildcard listen accepts an ipv4 client, whose source surfaces
    // as native ipv4 -- the v4-mapped normalization the standard makes law

    // wildcard bind kept: the case is the ipv6 wildcard listen serving an ipv4 client

    rocketnet_test_server_gso_wire_exchange( "test_gso_transport_server_wire_dual_stack", "[::]", "127.0.0.1", "127.0.0.1", 0, 1 );
}

// What a Linux transport's pin is granted depends on the host: a cgroup
// cpuset (a container, a systemd slice) may leave out cpus that are online,
// and no thread can widen its mask past it. The placement cases read the cpus
// this process may be placed on (rocketnet_test_placement_host) and expect,
// for each worker, what the library must do there
// (rocketnet_test_placement_expect): pinned where its cpu is eligible;
// refused, counted and (cpu 0 reserved) confined off cpu 0 where it is not.
//
// The library's pin helpers take the online cpu count as the dense ids
// 0 .. online - 1 (rocketnet_gso_pin_check, rocketnet_gso_pin_fallback; the
// roadmap's sparse-cpu-ids): a pin to an id at or past the count is refused
// as offline even where the cpuset allows it. The tests expect what the
// library does, so a pin is eligible only below the count, while what the
// threads may actually run on (the mask read back, any id) is kept apart for
// what does not go through those helpers: the cpu a creating thread pins
// itself to, and the mask an io_uring worker inherits and confines within.
// On a host whose allowed ids sit at or past the online count (online ids
// {0, 4}, a cpuset of {4}) every pin is refused and counted, and the cells
// check that.

struct rocketnet_test_placement_host_t
{
    int online;
    unsigned char mask[CPU_SETSIZE];     // 1: in the calling thread's mask after widening, read back (any id)
    unsigned char eligible[CPU_SETSIZE]; // 1: in mask and below the online count: a pin the library can be granted
    cpu_set_t saved;                     // the calling thread's mask before, put back by restore
    bool restore;
};

// asks for every cpu the library can name (0 .. online - 1) on the calling
// thread (a worker inherits its creator's mask: start them all from the
// widest mask the host allows), then reads back what the thread has: where
// the cpuset allows none of those the request is refused and the thread
// keeps the mask it had, which is read back the same way
static void rocketnet_test_placement_host( struct rocketnet_test_placement_host_t * host )
{
    host->online = (int) sysconf( _SC_NPROCESSORS_ONLN );
    CPU_ZERO( &host->saved );
    host->restore = pthread_getaffinity_np( pthread_self(), sizeof( host->saved ), &host->saved ) == 0;
    cpu_set_t every;
    CPU_ZERO( &every );
    for ( int cpu = 0; cpu < host->online && cpu < CPU_SETSIZE; cpu++ )
    {
        CPU_SET( (size_t) cpu, &every );
    }
    (void) pthread_setaffinity_np( pthread_self(), sizeof( every ), &every ); // what it grants is read back below
    cpu_set_t granted;
    CPU_ZERO( &granted );
    rocketnet_check( pthread_getaffinity_np( pthread_self(), sizeof( granted ), &granted ) == 0 );
    for ( int cpu = 0; cpu < CPU_SETSIZE; cpu++ )
    {
        host->mask[cpu] = CPU_ISSET( (size_t) cpu, &granted ) ? 1 : 0;
        host->eligible[cpu] = host->mask[cpu] && cpu < host->online ? 1 : 0;
    }
}

static void rocketnet_test_placement_host_restore( const struct rocketnet_test_placement_host_t * host )
{
    if ( host->restore )
    {
        (void) pthread_setaffinity_np( pthread_self(), sizeof( host->saved ), &host->saved );
    }
}

// what the library must do for one worker whose cpu is target: pinned there
// when it is eligible; otherwise refused (one refusal) and, with cpu 0
// reserved, confined off cpu 0 where the host allows it. gso and portable
// confine to the fallback cpus (rocketnet_gso_pin_fallback); a confinement
// with no allowed cpu fails and is a second refusal on their rows (the
// fallback names ids below the online count only, so the eligible ones are
// the ones the kernel keeps). io_uring confines within the mask it inherited
// (the creating thread's, host->mask here, rocketnet_uring_pin_confine_words),
// past the OS's cpus or else off cpu 0, and counts refused pins only
struct rocketnet_test_placement_expect_t
{
    int cpu;           // the pinned cpu, or ROCKETNET_GSO_PIN_NONE
    uint64_t refusals; // what this worker adds to its transport's row
    bool off_cpu_0;    // refused and confined: its mask holds no cpu 0
};

static struct rocketnet_test_placement_expect_t rocketnet_test_placement_expect( const struct rocketnet_test_placement_host_t * host, int target, int num_os_cpus,
                                                                                 bool reserved, bool uring )
{
    struct rocketnet_test_placement_expect_t expect = { ROCKETNET_GSO_PIN_NONE, 1, false };
    if ( target >= 0 && target < CPU_SETSIZE && host->eligible[target] )
    {
        expect.cpu = target;
        expect.refusals = 0;
        return expect;
    }
    if ( reserved )
    {
        unsigned char allowed[CPU_SETSIZE];
        (void) rocketnet_gso_pin_fallback( allowed, CPU_SETSIZE, host->online, num_os_cpus );
        bool any = false;
        for ( int cpu = 1; cpu < CPU_SETSIZE; cpu++ )
        {
            any = any || ( uring ? host->mask[cpu] : ( allowed[cpu] && host->eligible[cpu] ) );
        }
        expect.off_cpu_0 = any;
        expect.refusals += !any && !uring ? 1 : 0;
    }
    return expect;
}

#if ROCKETNET_DEV
// a server on the transport config->transport names, for a case that then
// reads the server's instance as that transport's type. The suite's server pin
// (ROCKETNET_SERVER_TRANSPORT, which wins over config.transport) is set aside
// for the create, as every case that names its transport does, and the server
// must be on the named transport before the instance is read as one
static struct rocketnet_server_transport_t * rocketnet_test_create_named_server( const char * address, const struct rocketnet_server_transport_config_t * config )
{
    struct rocketnet_test_env_guard_t server_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_sized( NULL, address, config, sizeof( *config ) );
    rocketnet_test_env_restore( &server_pin_guard );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), config->transport ) == 0 );
    return server;
}
#endif // #if ROCKETNET_DEV

// The gso client over the wire (sdk/rocketnet_client_gso_linux.cpp): the
// client pinned to gso and granted it, a portable server, equal-sized
// payloads both ways so every client send batch is runs that leave as
// UDP_SEGMENT messages (the segmented-message count proves the path ran), and
// every payload byte-exact, none lost, none twice. segment false is the plain
// tier: both probes are skipped, no message is segmented and receive is the
// platform's recvmmsg. server_transport "gso" sends UDP_SEGMENT runs, which
// loopback delivers whole to the client's UDP_GRO socket, so the client's GRO
// batch count proves the receive split ran.

#if ROCKETNET_DEV
#include "rocketnet_client_gso.h"

// the kernel's UDP totals (/proc/net/snmp "Udp:" and /proc/net/snmp6
// "Udp6..."): InDatagrams, NoPorts, InErrors, OutDatagrams, RcvbufErrors,
// SndbufErrors, InCsumErrors. Machine-wide, so a delta over a case counts other
// processes too; a zero delta in the error columns rules the kernel out.

#define GSO_EXCHANGE_UDP_FIELDS 7

static void gso_exchange_udp_snmp( bool ipv6, uint64_t values[GSO_EXCHANGE_UDP_FIELDS] )
{
    static const char * const names4[GSO_EXCHANGE_UDP_FIELDS] = { "InDatagrams", "NoPorts", "InErrors", "OutDatagrams", "RcvbufErrors", "SndbufErrors", "InCsumErrors" };
    static const char * const names6[GSO_EXCHANGE_UDP_FIELDS] = { "Udp6InDatagrams", "Udp6NoPorts", "Udp6InErrors", "Udp6OutDatagrams", "Udp6RcvbufErrors", "Udp6SndbufErrors", "Udp6InCsumErrors" };
    for ( int i = 0; i < GSO_EXCHANGE_UDP_FIELDS; i++ )
    {
        values[i] = 0;
    }

    FILE * file = fopen( ipv6 ? "/proc/net/snmp6" : "/proc/net/snmp", "r" );
    if ( !file )
    {
        return;
    }

    char header[1024] = { 0 };
    char line[1024];
    while ( fgets( line, sizeof( line ), file ) )
    {
        if ( ipv6 )
        {
            char name[128];
            unsigned long long value;
            if ( sscanf( line, "%127s %llu", name, &value ) == 2 )
            {
                for ( int i = 0; i < GSO_EXCHANGE_UDP_FIELDS; i++ )
                {
                    if ( strcmp( name, names6[i] ) == 0 )
                    {
                        values[i] = value;
                    }
                }
            }
            continue;
        }
        if ( strncmp( line, "Udp: ", 5 ) != 0 )
        {
            continue;
        }
        if ( header[0] == 0 )
        {
            snprintf( header, sizeof( header ), "%s", line );
            continue;
        }
        // the second "Udp:" line holds the values, in the header's order
        char * hsave = NULL;
        char * vsave = NULL;
        char * h = strtok_r( header + 5, " \n", &hsave );
        char * v = strtok_r( line + 5, " \n", &vsave );
        while ( h && v )
        {
            for ( int i = 0; i < GSO_EXCHANGE_UDP_FIELDS; i++ )
            {
                if ( strcmp( h, names4[i] ) == 0 )
                {
                    values[i] = strtoull( v, NULL, 10 );
                }
            }
            h = strtok_r( NULL, " \n", &hsave );
            v = strtok_r( NULL, " \n", &vsave );
        }
        break;
    }
    fclose( file );
}

static void gso_exchange_print_counters( const char * side, const struct rocketnet_counters_t * counters )
{
    if ( !counters )
    {
        printf( "gso_client_wire_exchange %s counters: none\n", side );
        return;
    }
    for ( int i = 0; i < ROCKETNET_NUM_COUNTERS; i++ )
    {
        if ( counters->values[i] != 0 )
        {
            printf( "gso_client_wire_exchange %s counter %s=%llu\n", side, rocketnet_counter_name( i ), (unsigned long long) counters->values[i] );
        }
    }
}

// simulated_latency_ms > 0 turns the link simulator on at both ends: the
// client then has no I/O thread and its update reads the socket one datagram
// at a time (the transport's single receive), the path a GRO socket must
// still split
static void rocketnet_test_gso_client_wire_exchange( const char * server_bind, const char * server_host, bool segment, const char * server_transport = "portable",
                                                     int simulated_latency_ms = 0 )
{
    const bool exchange_ipv6 = server_host[0] == '[';
    uint64_t udp_before[GSO_EXCHANGE_UDP_FIELDS];
    gso_exchange_udp_snmp( exchange_ipv6, udp_before );

    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    server_config.simulated_latency_ms = simulated_latency_ms;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", server_transport );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, server_bind, &server_config );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), server_transport ) == 0 );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "%s:%d", server_host, rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "gso" );
    client_config.simulated_latency_ms = simulated_latency_ms;

    rocketnet_client_gso_test_disable_segment.store( !segment );
    rocketnet_client_gso_test_disable_gro.store( !segment );

    const uint64_t segment_messages_before = rocketnet_client_gso_test_segment_messages_sent.load();
    const uint64_t gro_batches_before = rocketnet_client_gso_test_gro_batches.load();

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "gso" ) == 0 );
    rocketnet_check( ( rocketnet_client_transport_client_io( client ) != NULL ) == ( simulated_latency_ms == 0 ) );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    const int FRAMES = 40;
    const int PACKETS_PER_FRAME = 32;
    const int PAYLOAD_BYTES = 300;
    const int TOTAL = FRAMES * PACKETS_PER_FRAME;

    // Each tag is one datagram over a real socket, and a loaded host can lose
    // one on receive, where the kernel counts it. So the exchange runs in
    // rounds of round_seconds. At the end of a round with tags missing, the
    // case prints the round and both transports' counters and fails by name
    // when the client is no longer connected; otherwise it asks the loss gate
    // (tests/kernel_drops.h) with the kernel's receive drops of this process's
    // sockets since the exchange began, and sends the missing tags again only
    // when that count covers them, at most
    // ROCKETNET_LOSS_GATE_RESENDS times: the case ends, red by name or green,
    // within (1 + resends) rounds, 40 s. A tag is received at most as many
    // times as it was sent, every byte of every copy is checked, and every tag
    // is received in the end.
    //
    // The property here is the client's wire exchange: every datagram either
    // side sends arrives, or a counter says why it did not. The server's
    // SEND_FAILED is such a counter. Under load (aws-mut-2, 600 runs at once,
    // 2026-11-14; hetzner2 in the v1.2.0 gates) the portable server's send
    // handoff drops on its no-free-bank path when its thread is starved (the
    // producer bank full and every other bank in flight,
    // sdk/rocketnet_driver_builtin.cpp portable_tx_drop) and counts each drop
    // in SEND_FAILED; that drop is the server's, not the client's, and is
    // docs/roadmap.sexp exact-delivery-asserts. So the gate admits a resend
    // only when the missing datagrams are exactly accounted for: a tag missing
    // at the server by the kernel's receive drops, a tag missing at the
    // client by the kernel's receive drops or by a server SEND_FAILED counted
    // since the exchange began and not yet spent on an earlier round (each
    // counted drop is spent once, as the gate spends the kernel's). A tag
    // missing that no counter accounts for still fails by name.

    static uint8_t server_seen[FRAMES * PACKETS_PER_FRAME];
    static uint8_t client_seen[FRAMES * PACKETS_PER_FRAME];
    static uint8_t server_sends_of[FRAMES * PACKETS_PER_FRAME];
    static uint8_t client_sends_of[FRAMES * PACKETS_PER_FRAME];
    memset( server_seen, 0, sizeof( server_seen ) );
    memset( client_seen, 0, sizeof( client_seen ) );
    memset( server_sends_of, 0, sizeof( server_sends_of ) );
    memset( client_sends_of, 0, sizeof( client_sends_of ) );

    // the tags each side sends next, in order: every tag first, then a
    // round's missing tags after the gate admits them
    std::vector<int> client_queue, server_queue;
    for ( int tag = 0; tag < TOTAL; tag++ )
    {
        client_queue.push_back( tag );
        server_queue.push_back( tag );
    }
    size_t client_next = 0;
    size_t server_next = 0;

    int server_received = 0;
    int client_received = 0;

    int client_sent = 0;
    int server_sent = 0;

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "gso_client_wire_exchange" );
    const uint64_t server_send_failed_at_start =
        rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_FAILED );
    uint64_t server_send_failed_admitted = 0; // spent on tags missing at the client
    const double round_seconds = 10.0;
    int round = 1;

    start = rocketnet_platform_time();
    double round_start = start;
    while ( server_received < TOTAL || client_received < TOTAL )
    {
        if ( rocketnet_platform_time() - round_start >= round_seconds )
        {
            const int missing_at_server = TOTAL - server_received;
            const int missing_at_client = TOTAL - client_received;
            const int state = rocketnet_client_transport_state( client );
            printf( "gso_client_wire_exchange: round %d ended after %.3f s: %d missing at the server, %d at the client (sent %d, %d), client state %d\n",
                    round, rocketnet_platform_time() - round_start, missing_at_server, missing_at_client, client_sent, server_sent, state );
            for ( int t = 0; t < TOTAL; t++ )
            {
                if ( !server_seen[t] )
                {
                    printf( "gso_client_wire_exchange first tag missing at the server: %d\n", t );
                    break;
                }
            }
            for ( int t = 0; t < TOTAL; t++ )
            {
                if ( !client_seen[t] )
                {
                    printf( "gso_client_wire_exchange first tag missing at the client: %d\n", t );
                    break;
                }
            }
            gso_exchange_print_counters( "server", rocketnet_server_transport_counters( server ) );
            gso_exchange_print_counters( "client", rocketnet_client_transport_counters( client ) );
            fflush( stdout );
            rocketnet_check( state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
            rocketnet_check( client_next == client_queue.size() && server_next == server_queue.size() );
            // the server's SEND_FAILED since the exchange began, not yet
            // spent, covers tags missing at the client and nothing else
            const uint64_t server_send_failed =
                rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_FAILED ) - server_send_failed_at_start;
            const uint64_t server_send_failed_unspent =
                server_send_failed > server_send_failed_admitted ? server_send_failed - server_send_failed_admitted : 0;
            const uint64_t admitted_now =
                server_send_failed_unspent < (uint64_t) missing_at_client ? server_send_failed_unspent : (uint64_t) missing_at_client;
            server_send_failed_admitted += admitted_now;
            printf( "gso_client_wire_exchange: server SEND_FAILED %llu since the exchange began, %llu admitted for tags missing at the client this round\n",
                    (unsigned long long) server_send_failed, (unsigned long long) admitted_now );
            fflush( stdout );
            rocketnet_check( rocketnet_loss_gate_resend_counted( &gate, missing_at_server + missing_at_client, server_send_failed_admitted ) );
            for ( int tag = 0; tag < TOTAL; tag++ )
            {
                if ( !server_seen[tag] )
                {
                    client_queue.push_back( tag );
                }
                if ( !client_seen[tag] )
                {
                    server_queue.push_back( tag );
                }
            }
            round++;
            round_start = rocketnet_platform_time();
        }

        // a frame's worth each way, a tag in the first two bytes and a
        // pattern of the tag after it; a refused start (a full ring) leaves
        // the rest of the frame for the next pass, so no tag is skipped or
        // sent twice in one round

        for ( int i = 0; i < PACKETS_PER_FRAME && client_next < client_queue.size(); i++ )
        {
            const int tag = client_queue[client_next];
            struct rocketnet_packet_context_t context = {};
            uint8_t * payload = rocketnet_client_transport_start_packet( client, PAYLOAD_BYTES, &context );
            if ( !payload )
            {
                break;
            }
            payload[0] = (uint8_t) ( tag & 0xFF );
            payload[1] = (uint8_t) ( tag >> 8 );

            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                payload[j] = (uint8_t) ( tag * 31 + j );
            }

            rocketnet_check( rocketnet_client_transport_finish_packet( client, &context, PAYLOAD_BYTES ) > PAYLOAD_BYTES );
            client_sends_of[tag]++;
            client_next++;
            client_sent++;
        }

        for ( int i = 0; i < PACKETS_PER_FRAME && server_next < server_queue.size(); i++ )
        {
            const int tag = server_queue[server_next];
            struct rocketnet_packet_context_t context;
            uint8_t * packet = rocketnet_server_transport_start_packet( server, 0, PAYLOAD_BYTES, &context );
            if ( !packet )
            {
                break;
            }
            packet[0] = (uint8_t) ( tag & 0xFF );
            packet[1] = (uint8_t) ( tag >> 8 );

            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                packet[j] = (uint8_t) ( tag * 17 + j );
            }

            rocketnet_check( rocketnet_server_transport_finish_packet( server, &context, PAYLOAD_BYTES ) > 0 );
            server_sends_of[tag]++;
            server_next++;
            server_sent++;
        }

        rocketnet_client_transport_send_packets( client );
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == PAYLOAD_BYTES );

            const int tag = payload[0] | ( payload[1] << 8 );
            rocketnet_check( tag >= 0 && tag < TOTAL );
            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                rocketnet_check( payload[j] == (uint8_t) ( tag * 31 + j ) );
            }

            // never more copies of a tag than the client sent
            rocketnet_check( server_seen[tag] < client_sends_of[tag] );
            if ( !server_seen[tag] )
            {
                server_received++;
            }
            server_seen[tag]++;
        }

        static uint8_t received[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int received_bytes;
        while ( ( received_bytes = rocketnet_client_transport_receive_packet( client, received, (int) sizeof( received ) ) ) > 0 )
        {
            rocketnet_check( received_bytes == PAYLOAD_BYTES );

            const int tag = received[0] | ( received[1] << 8 );
            rocketnet_check( tag >= 0 && tag < TOTAL );
            for ( int j = 2; j < PAYLOAD_BYTES; j++ )
            {
                rocketnet_check( received[j] == (uint8_t) ( tag * 17 + j ) );
            }

            // never more copies of a tag than the server sent
            rocketnet_check( client_seen[tag] < server_sends_of[tag] );
            if ( !client_seen[tag] )
            {
                client_received++;
            }
            client_seen[tag]++;
        }

        // with the simulator on, a pass every 10 ms keeps the packets it
        // holds for the latency inside the client's 512 simulator slots
        rocketnet_platform_sleep( simulated_latency_ms > 0 ? 0.01 : 0.001 );
    }

    printf( "gso_client_wire_exchange segment=%d server=%s: server received %d of %d, client received %d of %d (sent %d, %d) in %.3f s\n",
            segment ? 1 : 0, server_transport, server_received, TOTAL, client_received, TOTAL, client_sent, server_sent,
            rocketnet_platform_time() - start );
    {
        uint64_t udp_after[GSO_EXCHANGE_UDP_FIELDS];
        gso_exchange_udp_snmp( exchange_ipv6, udp_after );
        printf( "gso_client_wire_exchange kernel udp%s delta (machine-wide): in %llu noports %llu inerrors %llu out %llu rcvbuferrors %llu sndbuferrors %llu incsumerrors %llu; "
                "gso segment messages %llu, gro batches %llu\n",
                exchange_ipv6 ? "6" : "", (unsigned long long) ( udp_after[0] - udp_before[0] ), (unsigned long long) ( udp_after[1] - udp_before[1] ),
                (unsigned long long) ( udp_after[2] - udp_before[2] ), (unsigned long long) ( udp_after[3] - udp_before[3] ),
                (unsigned long long) ( udp_after[4] - udp_before[4] ), (unsigned long long) ( udp_after[5] - udp_before[5] ),
                (unsigned long long) ( udp_after[6] - udp_before[6] ),
                (unsigned long long) ( rocketnet_client_gso_test_segment_messages_sent.load() - segment_messages_before ),
                (unsigned long long) ( rocketnet_client_gso_test_gro_batches.load() - gro_batches_before ) );
    }
    rocketnet_check( server_received == TOTAL );
    rocketnet_check( client_received == TOTAL );

    const uint64_t segment_messages = rocketnet_client_gso_test_segment_messages_sent.load() - segment_messages_before;

    // with the simulator on the client's held packets leave one send each,
    // so only the server's sends are segmented then
    if ( segment && simulated_latency_ms == 0 )
    {
        rocketnet_check( segment_messages > 0 );
    }
    if ( !segment )
    {
        rocketnet_check( segment_messages == 0 );
    }

    const uint64_t gro_batches = rocketnet_client_gso_test_gro_batches.load() - gro_batches_before;

    if ( strcmp( server_transport, "gso" ) == 0 && segment )
    {
        rocketnet_check( gro_batches > 0 );
    }

    if ( !segment )
    {
        rocketnet_check( gro_batches == 0 );
    }

    rocketnet_client_gso_test_disable_segment.store( false );
    rocketnet_client_gso_test_disable_gro.store( false );

    // the client's start refuses at a full ring under load, and the loop
    // above sends that frame's rest on the next pass: an expected refusal.
    // The server's SEND_FAILED is the counted handoff drop the gate above
    // admitted a resend for (exact-delivery-asserts); every tag arrived.

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_SEND_RING_FULL );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_SEND_FAILED );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_gso_client_wire_ipv4()
{
    rocketnet_test_gso_client_wire_exchange( "127.0.0.1", "127.0.0.1", true );
}

void rocketnet_test_gso_client_wire_ipv6()
{
    rocketnet_test_gso_client_wire_exchange( "[::1]", "[::1]", true );
}

void rocketnet_test_gso_client_wire_plain()
{
    // the plain tier over the same wire: no UDP_SEGMENT, one datagram per
    // sendmmsg message. the fallback tier is never the untested tier.

    rocketnet_test_gso_client_wire_exchange( "127.0.0.1", "127.0.0.1", false );
}

// a num_os_cpus (1 .. 256, the config's range) whose cpus num_os_cpus ..
// num_os_cpus + workers - 1 are all outside what this host may pin to, so
// every worker's pin is refused; -1 when the host allows a cpu in every such
// run (a machine past 256 cpus with no cpuset)
static int rocketnet_test_placement_refused_base( const struct rocketnet_test_placement_host_t * host, int workers )
{
    for ( int base = 1; base <= 256; base++ )
    {
        bool refused = true;
        for ( int w = 0; w < workers; w++ )
        {
            refused = refused && !( base + w < CPU_SETSIZE && host->eligible[base + w] );
        }
        if ( refused )
        {
            return base;
        }
    }
    return -1;
}

// the gso transport's refused pins reach the server's public counters: a
// server whose num_os_cpus names cpus this host does not allow
// (rocketnet_test_placement_refused_base) has every queue worker's pin
// refused, and rocketnet_server_transport_counters reads GSO_PIN_REFUSALS as
// exactly what the library must count there (rocketnet_test_placement_expect:
// a refused worker is confined to the cpus from num_os_cpus up, and a
// confinement the host does not allow is a second refusal)
void * rocketnet_server_transport_io_name_for_testing( struct rocketnet_server_transport_t * server_transport );
static bool rocketnet_test_gso_wait_pins( struct rocketnet_server_gso_t * gso, int queues );

void rocketnet_test_server_gso_pin_refusals_reach_server_counters()
{
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );
    const int base = rocketnet_test_placement_refused_base( &host, 2 );
    if ( base < 0 )
    {
        printf( "test_gso_transport_pin_refusals_reach_server_counters: no num_os_cpus in 1 .. 256 has both its cpus outside what this host allows; nothing to refuse\n" );
        fflush( stdout );
        rocketnet_test_placement_host_restore( &host );
        return;
    }
    uint64_t expected = 0;
    for ( int q = 0; q < 2; q++ )
    {
        const struct rocketnet_test_placement_expect_t expect = rocketnet_test_placement_expect( &host, base + q, base, true, false );
        rocketnet_check( expect.cpu == ROCKETNET_GSO_PIN_NONE );
        expected += expect.refusals;
    }

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 16;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", "gso" );
    server_config.num_gso_workers = 2;
    server_config.num_os_cpus = base;

    struct rocketnet_server_transport_t * server = rocketnet_test_create_named_server( "127.0.0.1:0", &server_config );

    // each worker publishes its pin state (release) after every refusal and
    // confinement it counts, so once both report, the row is complete
    rocketnet_check( rocketnet_test_gso_wait_pins( (struct rocketnet_server_gso_t *) rocketnet_server_transport_io_name_for_testing( server ), 2 ) );
    rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_GSO_PIN_REFUSALS] == expected );

    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_GSO_PIN_REFUSALS );
    rocketnet_test_placement_host_restore( &host );
}

// the workers pin themselves (rocketnet_gso_pin.h): with num_os_cpus 0 (read as 1,
// the OS keeps cpu 0) each worker reports cpu 1 + queue; with a
// cpu the machine does not have, every worker reports NONE, the refusal is
// counted for each (twice where no confinement off cpu 0 is allowed), and no
// worker is ever reported on that cpu; with
// num_os_cpus 1 each worker reports cpu 1 + queue (reported only after
// pthread_setaffinity_np succeeded), or, where the host does not allow that
// cpu, the refusal path as above.

static bool rocketnet_test_gso_wait_pins( struct rocketnet_server_gso_t * gso, int queues )
{
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        bool all = true;
        for ( int q = 0; q < queues; q++ )
        {
            if ( rocketnet_server_gso_worker_cpu( gso, q ) == ROCKETNET_GSO_PIN_PENDING )
            {
                all = false;
            }
        }
        if ( all )
        {
            return true;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    return false;
}

void rocketnet_test_server_gso_worker_pin()
{
    const int queues = 2;
    const int online = (int) sysconf( _SC_NPROCESSORS_ONLN );
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );

    // placement: queue q on cpu 1 + q, with num_os_cpus 0 (read as 1 by the
    // transport: the OS keeps cpu 0), 1, and -7 (below 0, read as 1 by the
    // transport itself). Where this host allows that cpu the worker is pinned
    // there, alone, and nothing is refused; where it does not, the pin is
    // refused, counted, and the worker confined off cpu 0
    // (rocketnet_test_placement_expect)
    for ( int num_os_cpus : { 0, 1, -7 } )
    {
        rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
        struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create_pinned( NULL, &address, queues, ROCKETNET_DEFAULT_MAX_CLIENTS, 0, num_os_cpus );
        rocketnet_check( gso );
        rocketnet_check( rocketnet_test_gso_wait_pins( gso, queues ) );
        uint64_t refusals = 0;
        for ( int q = 0; q < queues; q++ )
        {
            const struct rocketnet_test_placement_expect_t expect =
                rocketnet_test_placement_expect( &host, rocketnet_network_thread_cpu( q, num_os_cpus, true ), num_os_cpus, true, false );
            refusals += expect.refusals;
            rocketnet_check( rocketnet_server_gso_worker_cpu( gso, q ) == expect.cpu );
            if ( expect.cpu != ROCKETNET_GSO_PIN_NONE || expect.off_cpu_0 )
            {
                rocketnet_check( rocketnet_server_gso_test_worker_allows_cpu0( gso, q ) == 0 );
            }
        }
        rocketnet_check( (uint64_t) rocketnet_server_gso_pin_refusals( gso ) == refusals );
        rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
    }

    // a cpu the machine does not have: refused by name, counted, never reported pinned
    {
        rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
        struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create_pinned( NULL, &address, queues, ROCKETNET_DEFAULT_MAX_CLIENTS, 0, online + 1000 );
        rocketnet_check( gso );
        rocketnet_check( rocketnet_test_gso_wait_pins( gso, queues ) );
        // where a refused worker runs, read from the worker thread itself:
        // confined away from cpu 0 wherever this host allows another cpu, and
        // a confinement it does not allow counted as a second refusal
        uint64_t refusals = 0;
        for ( int q = 0; q < queues; q++ )
        {
            const struct rocketnet_test_placement_expect_t expect = rocketnet_test_placement_expect( &host, online + 1000 + q, online + 1000, true, false );
            rocketnet_check( expect.cpu == ROCKETNET_GSO_PIN_NONE );
            refusals += expect.refusals;
            rocketnet_check( rocketnet_server_gso_worker_cpu( gso, q ) == ROCKETNET_GSO_PIN_NONE );
            if ( expect.off_cpu_0 )
            {
                rocketnet_check( rocketnet_server_gso_test_worker_allows_cpu0( gso, q ) == 0 );
            }
        }
        rocketnet_check( (uint64_t) rocketnet_server_gso_pin_refusals( gso ) == refusals );
        rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
    }

    rocketnet_test_placement_host_restore( &host );
}

void rocketnet_test_gso_client_wire_gro()
{
    // the gso server sends each frame's equal-sized packets to the one client
    // as UDP_SEGMENT runs: the client receives them coalesced and splits them

    rocketnet_test_gso_client_wire_exchange( "127.0.0.1", "127.0.0.1", true, "gso" );
}

void rocketnet_test_gso_client_wire_gro_simulated()
{
    // the same exchange, gso at both ends, with the link simulator on at both
    // ends: the client reads through the transport's single receive, which
    // must split a GRO-coalesced message as the batch receive does. Every
    // payload arrives once, whole, and no refusal counter moves (no
    // PREFILTER_TOO_LARGE, no PAYLOAD or ACK that did not open).

    rocketnet_test_gso_client_wire_exchange( "127.0.0.1", "127.0.0.1", true, "gso", 30 );
}
#endif // production excludes gso client wire cases that read SEND_ERROR hooks

void rocketnet_test_server_gso_send_overflow()
{
    // fill the send staging past capacity: starts beyond it refuse with
    // NULL, the flush sends what fit, and the next phase is whole -- the
    // transport-level face of the transport's ring exhaustion property

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );

    struct rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
    rocketnet_check( gso );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    for ( int i = 0; i < ROCKETNET_GSO_SEND_QUEUE_SIZE; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_gso_start_packet( gso, &client_address, &packet_id );
        rocketnet_check( frame );
        memset( frame + ROCKETNET_FRAME_WIRE_OFFSET, (uint8_t) i, 64 );
        rocketnet_server_gso_finish_packet( gso, packet_id, frame, 64 );
    }

    uint64_t overflow_id = 0;
    rocketnet_check( rocketnet_server_gso_start_packet( gso, &client_address, &overflow_id ) == NULL );
    rocketnet_check( rocketnet_server_gso_start_packet( gso, &client_address, &overflow_id ) == NULL );

    rocketnet_server_gso_send_packets( gso );

    // every staged packet was either sent or dropped, and nothing vanished
    // uncounted

    rocketnet_test_gso_wait_sent_or_dropped( gso, ROCKETNET_GSO_SEND_QUEUE_SIZE );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_gso_counters( gso, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_SENT] + counters[ROCKETNET_COUNTER_GSO_SEND_DROPPED] == ROCKETNET_GSO_SEND_QUEUE_SIZE );

    // the next phase is whole: a fresh tagged packet flushes and arrives

    uint8_t tag[64];
    memset( tag, 0xAB, sizeof( tag ) );

    uint64_t packet_id = 0;
    uint8_t * frame = rocketnet_server_gso_start_packet( gso, &client_address, &packet_id );
    rocketnet_check( frame );
    memcpy( frame + ROCKETNET_FRAME_WIRE_OFFSET, tag, sizeof( tag ) );
    rocketnet_server_gso_finish_packet( gso, packet_id, frame, (int) sizeof( tag ) );
    rocketnet_server_gso_send_packets( gso );

    bool recovered = false;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !recovered )
    {
        rocketnet_address_t from;
        int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
        if ( packet_bytes == 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        if ( packet_bytes == (int) sizeof( tag ) && memcmp( packet, tag, sizeof( tag ) ) == 0 )
        {
            recovered = true;
        }
    }

    rocketnet_check( recovered );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
}

// The process's IPv4 UDP socket bound to a port, found among its descriptors:
// a transport's own socket, for a test that must look at it from outside.

static int rocketnet_test_udp_socket_bound_to( uint16_t port )
{
    for ( int fd = 3; fd < 4096; fd++ )
    {
        int type = 0;
        socklen_t type_bytes = sizeof( type );
        if ( getsockopt( fd, SOL_SOCKET, SO_TYPE, &type, &type_bytes ) != 0 || type != SOCK_DGRAM )
        {
            continue;
        }
        struct sockaddr_in bound;
        socklen_t bound_bytes = sizeof( bound );
        memset( &bound, 0, sizeof( bound ) );
        if ( getsockname( fd, (struct sockaddr *) &bound, &bound_bytes ) == 0 && bound.sin_family == AF_INET &&
             ntohs( bound.sin_port ) == port )
        {
            return fd;
        }
    }
    return -1;
}

#if ROCKETNET_DEV
void rocketnet_test_server_gso_shutdown_send_interruptions()
{
    rocketnet_address_t bind, to;
    rocketnet_check( rocketnet_address_parse( &bind, "127.0.0.1" ) );
    rocketnet_check( rocketnet_address_parse( &to, "127.0.0.1:40000" ) );

    rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind, 1, ROCKETNET_DEFAULT_MAX_CLIENTS, ROCKETNET_SERVER_GSO_DISABLE_SEGMENT );
    rocketnet_check( gso );

    uint64_t id = 0;
    uint8_t * frame = rocketnet_server_gso_start_packet( gso, &to, &id );
    rocketnet_check( frame );
    memset( frame + ROCKETNET_FRAME_WIRE_OFFSET, 0x55, 64 );
    rocketnet_server_gso_finish_packet( gso, id, frame, 64 );
    // interrupted sends keep the packet: stop's drain retries without main's
    // updates, and the packet goes out once the interruptions end

    const int interruptions = 64;
    rocketnet_server_gso_test_fail_sends( gso, interruptions, EINTR );
    rocketnet_server_gso_send_packets( gso );
    rocketnet_server_gso_stop( gso );

    const double deadline = rocketnet_time() + 5.0;
    while ( !rocketnet_server_gso_stopped( gso ) && rocketnet_time() < deadline )
    {
        rocketnet_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_gso_stopped( gso ) );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_gso_counters( gso, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_SEND_SYSCALLS] == (uint64_t) interruptions + 1 );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_SEND_DROPPED] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_SENT] == 1 );
    rocketnet_server_gso_destroy( gso );
}

void rocketnet_test_server_gso_held_receive_view()
{
    rocketnet_address_t bind, client_address;
    rocketnet_check( rocketnet_address_parse( &bind, "127.0.0.1" ) );
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind, 1, ROCKETNET_DEFAULT_MAX_CLIENTS,
                                                                ROCKETNET_SERVER_GSO_DISABLE_SEGMENT | ROCKETNET_SERVER_GSO_DISABLE_GRO );
    rocketnet_check( gso );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address,
                                                                                           ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, ROCKETNET_SOCKET_SEND_BUFFER_SIZE,
                                                                                           ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = bind.port;

    uint8_t first[ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES];
    uint8_t second[ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES];
    memset( first, 0xA5, sizeof( first ) );
    memset( second, 0x5A, sizeof( second ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, first, sizeof( first ) );

    uint8_t * held_view = NULL;
    const double first_deadline = rocketnet_time() + 5.0;
    while ( !held_view && rocketnet_time() < first_deadline )
    {
        rocketnet_server_gso_receive_packets( gso );

        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_gso_process_packets( gso );
        if ( received->num_packets )
        {
            rocketnet_check( received->num_packets == 1 );
            rocketnet_check( received->packet_bytes[0] == (int) sizeof( first ) );
            held_view = received->packet_data[0];
            rocketnet_check( memcmp( held_view, first, sizeof( first ) ) == 0 );
        }
        else
        {
            rocketnet_platform_sleep( 0.001 );
        }
    }

    rocketnet_check( held_view );

    // The worker must publish a second packet without touching the main-held
    // first view. This condition poll observes ownership, not elapsed sleep.

    rocketnet_platform_socket_send_packet( client_socket, &server_address, second, sizeof( second ) );

    const double ready_deadline = rocketnet_time() + 5.0;
    while ( !rocketnet_server_gso_test_receive_ready( gso, 0 ) && rocketnet_time() < ready_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_gso_test_receive_ready( gso, 0 ) );
    rocketnet_check( memcmp( held_view, first, sizeof( first ) ) == 0 );

    rocketnet_server_gso_receive_packets( gso );

    struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_gso_process_packets( gso );
    rocketnet_check( received->num_packets == 1 );
    rocketnet_check( received->packet_bytes[0] == (int) sizeof( second ) );
    rocketnet_check( memcmp( received->packet_data[0], second, sizeof( second ) ) == 0 );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop,
                                        rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
}

// RECEIVE_DROPPED_OVERFLOW (sdk/rocketnet_server_gso_linux.cpp, the drain's
// split): the drain asks for as many GRO messages as the worker buffer has
// room for at ROCKETNET_GSO_RECV_MAX_SEGMENTS (64) segments each, while a
// local UDP_SEGMENT sender can coalesce 128 on a recent kernel. With the main
// thread not claiming, one ready buffer is published and the next fills: it
// holds one plain datagram, then sends of 128 segments arrive until they
// total ROCKETNET_GSO_RECV_QUEUE_SIZE segments (one more than the free
// slots), the send count derived from the constant. Every message is read, since the room never
// falls below one message's 64 before the last; the last segment has no
// slot and is the one RECEIVE_DROPPED_OVERFLOW. Then every staged datagram
// surfaces: 2 plain and QUEUE_SIZE - 1 segments, one GRO batch a send, no
// other drop.
// Needs GRO and a loopback that coalesces UDP_SEGMENT, and a kernel taking
// 128 segments a send; without them the case says so and checks nothing.

void rocketnet_test_server_gso_receive_overflow_counted()
{
    const int segments = 128;
    const int segment_bytes = 200;
    const int sends = ROCKETNET_GSO_RECV_QUEUE_SIZE / segments;
    rocketnet_check( segments > ROCKETNET_GSO_RECV_MAX_SEGMENTS );
    rocketnet_check( sends * segments == ROCKETNET_GSO_RECV_QUEUE_SIZE );

    rocketnet_address_t bind, client_address;
    rocketnet_check( rocketnet_address_parse( &bind, "127.0.0.1" ) );
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    rocketnet_server_gso_t * gso = rocketnet_server_gso_create( NULL, &bind, 1, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
    rocketnet_check( gso );

    if ( !( rocketnet_server_gso_features( gso ) & ROCKETNET_SERVER_GSO_FEATURE_GRO ) || !rocketnet_test_gso_host_coalesces() )
    {
        printf( "test_gso_transport_receive_overflow_counted: no GRO or loopback does not coalesce UDP_SEGMENT; nothing checked\n" );
        fflush( stdout );
        rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
        return;
    }

    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address,
                                                                                           ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f, ROCKETNET_SOCKET_SEND_BUFFER_SIZE,
                                                                                           ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = bind.port;

    // the first datagram is published and left unclaimed: no buffer is free
    // after it, so the worker's next buffer keeps everything that follows

    uint8_t plain[ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES];
    memset( plain, 0xA5, sizeof( plain ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, plain, sizeof( plain ) );

    const double ready_deadline = rocketnet_time() + 5.0;
    while ( !rocketnet_server_gso_test_receive_ready( gso, 0 ) && rocketnet_time() < ready_deadline )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( rocketnet_server_gso_test_receive_ready( gso, 0 ) );

    rocketnet_platform_socket_send_packet( client_socket, &server_address, plain, sizeof( plain ) );

    static uint8_t super[128 * 200];
    for ( int i = 0; i < segments * segment_bytes; i++ )
    {
        super[i] = (uint8_t) ( i / segment_bytes );
    }

    struct sockaddr_in to;
    rocketnet_platform_address_to_sockaddr_in( &server_address, &to );

    for ( int s = 0; s < sends; s++ )
    {
        struct iovec iov = { super, sizeof( super ) };
        char control[CMSG_SPACE( sizeof( uint16_t ) )];
        memset( control, 0, sizeof( control ) );

        struct msghdr msg;
        memset( &msg, 0, sizeof( msg ) );
        msg.msg_name = &to;
        msg.msg_namelen = sizeof( to );
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof( control );

        struct cmsghdr * cmsg = CMSG_FIRSTHDR( &msg );
        cmsg->cmsg_level = IPPROTO_UDP;
        cmsg->cmsg_type = UDP_SEGMENT;
        cmsg->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );
        uint16_t stride = (uint16_t) segment_bytes;
        memcpy( CMSG_DATA( cmsg ), &stride, sizeof( stride ) );

        ssize_t sent = sendmsg( client_socket->handle, &msg, 0 );
        const double send_deadline = rocketnet_time() + 5.0;
        while ( sent < 0 && ( errno == EAGAIN || errno == EWOULDBLOCK ) && rocketnet_time() < send_deadline )
        {
            rocketnet_platform_sleep( 0.001 );
            sent = sendmsg( client_socket->handle, &msg, 0 );
        }
        if ( s == 0 && sent < 0 && errno == EINVAL )
        {
            printf( "test_gso_transport_receive_overflow_counted: this kernel refuses %d segments a send; nothing checked\n", segments );
            fflush( stdout );
            rocketnet_platform_socket_destroy( client_socket );
            rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
            return;
        }
        rocketnet_check( sent == (ssize_t) sizeof( super ) );
    }

    // the worker has read every message once the transport's socket holds
    // none (FIONREAD is the next datagram's size, 0 when the queue is empty);
    // a claim before then would free a buffer for the worker to publish into
    // and take the last messages, so nothing would overflow

    const int server_fd = rocketnet_test_udp_socket_bound_to( bind.port );
    rocketnet_check( server_fd >= 0 );
    int queued = 1;
    const double drained_deadline = rocketnet_time() + 5.0;
    while ( rocketnet_time() < drained_deadline )
    {
        rocketnet_check( ioctl( server_fd, FIONREAD, &queued ) == 0 );
        if ( queued == 0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( queued == 0 );

    // an empty socket is not yet a full buffer: on a loaded host the kernel
    // can still hold sends before the socket (a deferred softirq). The worker
    // has staged them all once its buffer's committed count is the queue size

    int committed = -1;
    const double full_deadline = rocketnet_time() + 5.0;
    while ( rocketnet_time() < full_deadline )
    {
        committed = rocketnet_server_gso_test_receive_committed( gso, 0 );
        if ( committed == ROCKETNET_GSO_RECV_QUEUE_SIZE )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( committed == ROCKETNET_GSO_RECV_QUEUE_SIZE );

    // read everything: the buffer main shares with the worker, then the full
    // one. A buffer's tallies (its GRO batches and its overflow) reach the
    // counters only when the worker has left it and main's next call makes it
    // the tail (rocketnet_receive_handoff_begin); the worker leaves the full
    // buffer at its next pass after main has started on it, so on a loaded
    // host the last datagram can surface a call or two before the tallies
    // do. The reads go on until
    // the full buffer's GRO batches are counted, which folds its overflow
    // with them.

    const uint64_t expected_received = 2 + (uint64_t) ( sends * segments - 1 );
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    uint64_t surfaced = 0;
    const double claim_deadline = rocketnet_time() + 10.0;
    for ( ;; )
    {
        rocketnet_server_gso_receive_packets( gso );
        surfaced += (uint64_t) rocketnet_server_gso_process_packets( gso )->num_packets;
        rocketnet_server_gso_counters( gso, counters );
        const bool folded = counters[ROCKETNET_COUNTER_GSO_GRO_BATCHES] >= (uint64_t) sends;
        if ( ( surfaced >= expected_received && folded ) || rocketnet_time() >= claim_deadline )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_OVERFLOW] == 1 );
    rocketnet_check( surfaced == expected_received );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_PACKETS_RECEIVED] == expected_received );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_GRO_BATCHES] == (uint64_t) sends );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SIZE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SOURCE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_GSO_RECEIVE_ERRORS] == 0 );

    // the backend's receive_drop_totals reads the same site: the one
    // datagram the full queue dropped is the server's RECEIVE_DROPPED_FULL,
    // and nothing failed

    uint64_t drops[ROCKETNET_RECEIVE_NUM_DROPS];
    rocketnet_gso_transport.server->receive_drop_totals( gso, drops );
    rocketnet_check( drops[ROCKETNET_RECEIVE_DROP_BANK_FULL] == 1 );
    rocketnet_check( drops[ROCKETNET_RECEIVE_DROP_RECEIVE_FAILED] == 0 );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( gso, rocketnet_server_gso_stop, rocketnet_server_gso_stopped, rocketnet_server_gso_destroy );
}
#endif // production excludes gso shutdown and held-view cases that read SEND_ERROR hooks

// The io_uring transport's own tests, linux only, in the gso section's shape:
// over the wire on loopback through real sockets and a real io_uring, the
// client the portable platform socket. They are in the suite only where the
// transport is available (rocketnet_server_uring_available).

#include "rocketnet_server_uring.h"
#include "rocketnet_uring_receive_queue.h" // ROCKETNET_URING_SETUP_ENOMEM_RETRIES
#include "reserved_port.h"

#include <pthread.h>
#include <sched.h>

#include <dirent.h>
#include <linux/filter.h>
#include <netinet/in.h>
#include <sys/socket.h>

#if ROCKETNET_DEV
#if defined( __GNUC__ ) || defined( __clang__ )
__attribute__( ( noinline ) )
#endif // #if defined( __GNUC__ ) || defined( __clang__ )
static struct rocketnet_server_uring_t *
rocketnet_test_server_uring_create_stalled( rocketnet_address_t * address )
{
    return rocketnet_server_uring_create( NULL, address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
}
#endif // production excludes the stall helper that feeds SEND_ERROR hooks

// the workers send asynchronously: wait, up to 5 seconds, until the send is
// idle and its completions account for at least expected packets (sent or
// dropped), then read the counters

static void rocketnet_test_server_uring_wait_sent( struct rocketnet_server_uring_t * uring, uint64_t expected, uint64_t * counters )
{
    const double start = rocketnet_platform_time();
    for ( ;; )
    {
        rocketnet_server_uring_counters( uring, counters );
        const uint64_t done = counters[ROCKETNET_COUNTER_URING_PACKETS_SENT] + counters[ROCKETNET_COUNTER_URING_SEND_DROPPED];
        if ( ( done >= expected && rocketnet_server_uring_send_idle( uring ) ) || rocketnet_platform_time() - start > 5.0 )
        {
            return;
        }
        rocketnet_platform_sleep( 0.001 );
    }
}

void rocketnet_test_server_uring_probe_needs_multishot()
{
    // a kernel with the opcodes and provided buffer rings but no multishot
    // receive (Linux 5.19: buffer rings came in 5.19, multishot receive in
    // 6.0) refuses the multishot RECVMSG with -EINVAL. The probe arms one, so
    // the transport is not available there and create refuses; auto takes
    // the next transport instead of a server that receives nothing. The seam
    // gives the probe's receive that answer; 0 gives the kernel's back

#if ROCKETNET_DEV
    rocketnet_check( rocketnet_server_uring_available() );

    rocketnet_server_uring_test_probe_multishot( -EINVAL );
    rocketnet_check( !rocketnet_server_uring_available() );
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );
    rocketnet_check( rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS ) == NULL );

    rocketnet_server_uring_test_probe_multishot( 0 );
    rocketnet_check( rocketnet_server_uring_available() );
#endif // #if ROCKETNET_DEV
}

#if ROCKETNET_DEV

// the descriptors this process holds, from /proc/self/fd (less the one the
// count itself opens)

static int rocketnet_test_open_fds()
{
    DIR * dir = opendir( "/proc/self/fd" );
    rocketnet_check( dir );
    int count = 0;
    struct dirent * entry;
    while ( ( entry = readdir( dir ) ) != NULL )
    {
        if ( entry->d_name[0] >= '0' && entry->d_name[0] <= '9' && (int) strtol( entry->d_name, NULL, 10 ) != dirfd( dir ) )
        {
            count++;
        }
    }
    closedir( dir );
    return count;
}

// the level the io_uring refusal was logged at, -1 for not logged
static std::atomic<int> rocketnet_test_uring_refusal_level{ -1 };

static void rocketnet_test_capture_uring_refusal_level( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    if ( strstr( message, "io_uring transport refused" ) != NULL )
    {
        rocketnet_test_uring_refusal_level.store( (int) level );
    }
    rocketnet_test_capture_log( context, level, message, length );
}

void rocketnet_test_server_auto_uring_refused_grants_gso()
{
    // the Linux server order is xdp, io_uring, gso, portable: where io_uring
    // refuses (a kernel without multishot receive, a seccomp profile that
    // refuses io_uring_setup) auto must fall to gso, carry traffic both ways
    // and leave nothing behind. The seam makes the probe's multishot receive
    // end -EINVAL, the answer a Linux 5.19 kernel gives; xdp refuses here at
    // the suite's commit barrier. The refusal is a warning naming the step
    // and its errno, never an error: the order handles it.

    rocketnet_check( rocketnet_server_uring_available() );
    const int fds_before = rocketnet_test_open_fds();

    rocketnet_server_uring_test_probe_multishot( -EINVAL );

    rocketnet_test_uring_refusal_level.store( -1 );
    enum rocketnet_log_level_t saved_level = rocketnet_test_xdp_capture_begin();
    rocketnet_log_function( rocketnet_test_capture_uring_refusal_level, NULL );
    rocketnet_test_transport_io_pin_exchange( "auto", "gso" );
    rocketnet_test_xdp_capture_end( saved_level );

    rocketnet_server_uring_test_probe_multishot( 0 );

    const char * log = rocketnet_test_captured_log_read();
    rocketnet_check( rocketnet_test_uring_refusal_level.load() == (int) ROCKETNET_LOG_LEVEL_WARN );
    rocketnet_check( strstr( log, "io_uring transport refused: this kernel does not accept the io_uring ring" ) != NULL );
    rocketnet_check( strstr( log, "the multishot receive failed, errno 22 EINVAL" ) != NULL );
    rocketnet_check( strstr( log, "server transport io_uring refused. trying the next candidate" ) != NULL );
    rocketnet_check( strstr( log, "server transport gso granted after refusals: " ) != NULL );

    rocketnet_check( rocketnet_test_open_fds() == fds_before );
    rocketnet_check( rocketnet_server_uring_available() );
}

void rocketnet_test_server_uring_create_retries_enomem()
{
    // functional: real rings and a loopback socket. A release gate on a
    // saturated host saw ring setup refused with ENOMEM on the second of 1000
    // create and destroy cycles, so create tries a ring setup or buffer ring
    // registration refused so again, out of one budget of
    // ROCKETNET_URING_SETUP_ENOMEM_RETRIES for the whole create. The seam
    // plants refusals on the first attempts of each step of every queue
    // (2 queues here): a single one, on either step, succeeds; refusals that
    // fit the budget succeed; refusals past it fail the create once the
    // budget is spent, never after more retries than it holds, and leave
    // nothing open

    struct uring_enomem_plan_t
    {
        int rings;
        int buf_rings;
        bool created;
        int spent;
    };
    const uring_enomem_plan_t plans[] = {
        { 1, 0, true, 2 },                          // one refusal at each queue's ring setup
        { 0, 1, true, 2 },                          // one refusal at each queue's buffer ring
        { 3, 2, true, 10 },                         // 2 queues x (3 + 2): the whole budget, then success
        { 3, 3, false, ROCKETNET_URING_SETUP_ENOMEM_RETRIES }, // 12 refusals: the 11th fails the create
        { ROCKETNET_URING_SETUP_ENOMEM_RETRIES + 1, 0, false, ROCKETNET_URING_SETUP_ENOMEM_RETRIES },
        { 0, ROCKETNET_URING_SETUP_ENOMEM_RETRIES + 1, false, ROCKETNET_URING_SETUP_ENOMEM_RETRIES },
    };

    rocketnet_check( rocketnet_server_uring_available() );
    const int fds_before = rocketnet_test_open_fds();

    for ( size_t i = 0; i < sizeof( plans ) / sizeof( plans[0] ); i++ )
    {
        const uring_enomem_plan_t * plan = &plans[i];
        rocketnet_address_t bind_address;
        rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );
        rocketnet_server_uring_test_setup_enomem( plan->rings, plan->buf_rings );
        struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
        const int spent = rocketnet_server_uring_test_setup_retries_spent();
        if ( ( uring != NULL ) != plan->created || spent != plan->spent )
        {
            printf( "io_uring server create, 2 queues, %d planted ENOMEM ring setups and %d buffer ring registrations per queue: %s after %d retries, expected %s after %d (budget %d)\n",
                    plan->rings, plan->buf_rings, uring ? "created" : "failed", spent, plan->created ? "created" : "failed", plan->spent, ROCKETNET_URING_SETUP_ENOMEM_RETRIES );
        }
        rocketnet_check( ( uring != NULL ) == plan->created );
        rocketnet_check( spent == plan->spent );
        if ( uring )
        {
            rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
        }
    }

    rocketnet_server_uring_test_setup_enomem( 0, 0 );
    rocketnet_check( rocketnet_test_open_fds() == fds_before );
}

#endif // #if ROCKETNET_DEV

void rocketnet_test_server_uring_probe()
{
    // create discovers an ephemeral port and reports it back; the queue
    // count is a fact and every counter starts at zero

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );
    rocketnet_check( bind_address.port == 0 );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );
    rocketnet_check( bind_address.port != 0 );
    rocketnet_check( rocketnet_server_uring_num_queues( uring ) == 2 );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( uring, counters );
    for ( int i = ROCKETNET_SERVER_URING_FIRST_COUNTER; i < ROCKETNET_SERVER_URING_FIRST_COUNTER + ROCKETNET_SERVER_URING_COUNTER_ROWS; i++ )
    {
        if ( i == ROCKETNET_COUNTER_URING_SUBMIT_SYSCALLS )
        {
            continue;                               // create submits the multishot receives
        }
        rocketnet_check( counters[i] == 0 );
    }

    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );

    // destroy cancels the multishots and drains: a second transport binds the
    // same port afterwards, so the sockets are gone. The first queue binds
    // without SO_REUSEPORT, so any socket still on the port refuses it. The
    // port is a reserved one (reserved_port.h), not the one discovered above:
    // between the destroy and the second bind, a case running in parallel
    // that binds port 0 could be given a discovered port, never this one.

    const uint16_t port = rocketnet_test_reserved_port( ROCKETNET_TEST_PORT_URING_PROBE );
    rocketnet_check( port != 0 );

    rocketnet_address_t first_address;
    rocketnet_check( rocketnet_address_parse( &first_address, "127.0.0.1" ) );
    first_address.port = port;

    struct rocketnet_server_uring_t * first = rocketnet_server_uring_create( NULL, &first_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( first );
    rocketnet_check( first_address.port == port );
    rocketnet_check( rocketnet_server_uring_num_queues( first ) == 2 );

    rn_native_backend_stop_and_destroy( first, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );

    rocketnet_address_t again_address;
    rocketnet_check( rocketnet_address_parse( &again_address, "127.0.0.1" ) );
    again_address.port = port;

    struct rocketnet_server_uring_t * again = rocketnet_server_uring_create( NULL, &again_address, 0, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( again );
    rocketnet_check( again_address.port == port );
    rocketnet_check( rocketnet_server_uring_num_queues( again ) == ROCKETNET_URING_DEFAULT_QUEUES );
    rn_native_backend_stop_and_destroy( again, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );

    // a queue count past the geometry refuses, never clamps

    rocketnet_address_t over_address;
    rocketnet_check( rocketnet_address_parse( &over_address, "127.0.0.1" ) );
    rocketnet_check( rocketnet_server_uring_create( NULL, &over_address, ROCKETNET_URING_MAX_QUEUES + 1, ROCKETNET_DEFAULT_MAX_CLIENTS ) == NULL );

#if ROCKETNET_DEV
    // A stalled completion leaves the caller-owned transport pending. It
    // never turns a deadline into permission to abandon or free its storage.
    // The stall and resume calls are SEND_ERROR test hooks, absent from the
    // production library, so this tail is not in functional_production.

    // the stalled transport binds a reserved port too: it is bound again
    // below, after the destroy (reserved_port.h)

    const uint16_t stall_port = rocketnet_test_reserved_port( ROCKETNET_TEST_PORT_URING_STALL );
    rocketnet_check( stall_port != 0 );

    rocketnet_address_t stall_address;
    rocketnet_check( rocketnet_address_parse( &stall_address, "127.0.0.1" ) );
    stall_address.port = stall_port;

    struct rocketnet_server_uring_t * stalled = rocketnet_test_server_uring_create_stalled( &stall_address );
    rocketnet_check( stalled );
    rocketnet_check( stall_address.port == stall_port );

    rocketnet_server_uring_test_stall_destroy( stalled );
    rocketnet_server_uring_stop( stalled );

    for ( int poll = 0; poll < 1024; ++poll )
    {
        rocketnet_check( !rocketnet_server_uring_stopped( stalled ) );
    }

    rocketnet_check( rocketnet_server_uring_num_queues( stalled ) == 2 );
    rocketnet_server_uring_test_resume_stop( stalled );

    const double stop_deadline = rocketnet_time() + 5.0;
    while ( !rocketnet_server_uring_stopped( stalled ) && rocketnet_time() < stop_deadline )
    {
        rocketnet_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_uring_stopped( stalled ) );
    rocketnet_server_uring_destroy( stalled );

    rocketnet_address_t rebind_address;
    rocketnet_check( rocketnet_address_parse( &rebind_address, "127.0.0.1" ) );
    rebind_address.port = stall_port;

    struct rocketnet_server_uring_t * rebound = rocketnet_server_uring_create( NULL, &rebind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( rebound );
    rocketnet_server_uring_stop( rebound );

    const double rebound_deadline = rocketnet_time() + 5.0;
    while ( !rocketnet_server_uring_stopped( rebound ) && rocketnet_time() < rebound_deadline )
    {
        rocketnet_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_server_uring_stopped( rebound ) );
    rocketnet_server_uring_destroy( rebound );
#endif // production excludes the uring stall-destroy tail
}

// the wire exchange, the gso exchange's shape for this transport: a plain UDP
// client sends tagged packets of every size the wire allows into the transport,
// each must surface byte-exact with the right source; then the transport sends
// tagged packets back, including equal-size same-destination runs, and the
// client must receive each byte-exact

// expect_segment: 1, the transport must use UDP_SEGMENT and send at least
// one segmented SENDMSG; 0, it must send none (created with
// ROCKETNET_SERVER_URING_DISABLE_SEGMENT); -1, whatever this kernel's probe
// says

static void rocketnet_test_server_uring_wire_exchange_flags( const char * bind_string, const char * client_string, const char * server_host, int expect_ipv4_from,
                                                             int create_flags, int expect_segment )
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, bind_string ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create_flags( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, create_flags );
    rocketnet_check( uring );

    if ( expect_segment == 1 )
    {
        rocketnet_check( ( rocketnet_server_uring_features( uring ) & ROCKETNET_SERVER_URING_FEATURE_SEGMENT ) != 0 );
    }

    if ( expect_segment == 0 )
    {
        rocketnet_check( ( rocketnet_server_uring_features( uring ) & ROCKETNET_SERVER_URING_FEATURE_SEGMENT ) == 0 );
    }

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, client_string ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_check( client_address.port != 0 );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, server_host ) );
    server_address.port = bind_address.port;

#define ROCKETNET_URING_TEST_PACKETS 200

    // client -> transport

    uint8_t packet[ROCKETNET_RECEIVE_CEILING];

    for ( int i = 0; i < ROCKETNET_URING_TEST_PACKETS; i++ )
    {
        const int packet_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( i * 37 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );

        packet[0] = (uint8_t) i;
        for ( int j = 1; j < packet_bytes; j++ )
        {
            packet[j] = (uint8_t) ( i * 31 + j );
        }

        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, packet_bytes );
    }

    bool seen[ROCKETNET_URING_TEST_PACKETS];
    memset( seen, 0, sizeof( seen ) );

    int num_seen = 0;

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < ROCKETNET_URING_TEST_PACKETS )
    {
        rocketnet_server_uring_receive_packets( uring );

        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_uring_process_packets( uring );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            const int tag = received->packet_data[i][0];
            const int expected_bytes = ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( tag * 37 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );
            rocketnet_check( tag < ROCKETNET_URING_TEST_PACKETS );
            rocketnet_check( !seen[tag] );
            rocketnet_check( received->packet_bytes[i] == expected_bytes );
            for ( int j = 1; j < expected_bytes; j++ )
            {
                rocketnet_check( received->packet_data[i][j] == (uint8_t) ( tag * 31 + j ) );
            }

            if ( expect_ipv4_from )
            {
                rocketnet_check( received->from[i].type == ROCKETNET_ADDRESS_IPV4 );
            }
            else
            {
                rocketnet_check( received->from[i].type == ROCKETNET_ADDRESS_IPV6 );
            }

            rocketnet_check( received->from[i].port == client_address.port );
            seen[tag] = true;
            num_seen++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( num_seen == ROCKETNET_URING_TEST_PACKETS );

    // transport -> client: the first half all one size (adjacent equal-size
    // same-destination slots), the second half cycling sizes, with one
    // aborted slot in the middle that must never reach the wire

    int num_staged = 0;

    for ( int i = 0; i < ROCKETNET_URING_TEST_PACKETS; i++ )
    {
        const int packet_bytes = i < ROCKETNET_URING_TEST_PACKETS / 2 ? 400
                                                                      : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( i * 53 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );

        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_uring_start_packet( uring, &client_address, &packet_id );
        rocketnet_check( frame );

        uint8_t * wire = frame + ROCKETNET_FRAME_WIRE_OFFSET;
        wire[0] = (uint8_t) i;

        for ( int j = 1; j < packet_bytes; j++ )
        {
            wire[j] = (uint8_t) ( i * 47 + j );
        }

        rocketnet_server_uring_finish_packet( uring, packet_id, frame, packet_bytes );
        num_staged++;

        if ( i == ROCKETNET_URING_TEST_PACKETS / 2 )
        {
            uint64_t aborted_id = 0;
            uint8_t * aborted = rocketnet_server_uring_start_packet( uring, &client_address, &aborted_id );
            rocketnet_check( aborted );
            aborted[ROCKETNET_FRAME_WIRE_OFFSET] = 0xFF;
            rocketnet_server_uring_abort_packet( uring, aborted_id, aborted );
        }
    }

    rocketnet_check( num_staged == ROCKETNET_URING_TEST_PACKETS );

    rocketnet_server_uring_send_packets( uring );

    // send_packets hands the staged packets to the destination queue's
    // worker and returns; the worker sends them and counts each completion,
    // so the counters are read once the send is idle

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_test_server_uring_wait_sent( uring, ROCKETNET_URING_TEST_PACKETS, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_SENT] == ROCKETNET_URING_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_SEND_DROPPED] == 0 );

    memset( seen, 0, sizeof( seen ) );
    num_seen = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < ROCKETNET_URING_TEST_PACKETS )
    {
        rocketnet_address_t from;
        int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
        if ( packet_bytes == 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        const int tag = packet[0];
        const int expected_bytes = tag < ROCKETNET_URING_TEST_PACKETS / 2 ? 400
                                                                          : ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + ( tag * 53 ) % ( ROCKETNET_RECEIVE_CEILING - ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 1 );
        rocketnet_check( tag < ROCKETNET_URING_TEST_PACKETS );
        rocketnet_check( !seen[tag] );
        rocketnet_check( packet_bytes == expected_bytes );
        for ( int j = 1; j < expected_bytes; j++ )
        {
            rocketnet_check( packet[j] == (uint8_t) ( tag * 47 + j ) );
        }

        rocketnet_check( from.port == server_address.port );
        seen[tag] = true;
        num_seen++;
    }

    rocketnet_check( num_seen == ROCKETNET_URING_TEST_PACKETS );

    rocketnet_server_uring_counters( uring, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_SENT] == ROCKETNET_URING_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] == ROCKETNET_URING_TEST_PACKETS );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_SUBMIT_SYSCALLS] > 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_GSO_FALLBACKS] == 0 );

    if ( expect_segment == 1 )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_URING_GSO_SENDS] > 0 );
    }

    if ( expect_segment == 0 )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_URING_GSO_SENDS] == 0 );
    }

    // a runt and an oversize packet die at the transport's size pass, counted,
    // never surfaced

    const uint64_t dropped_before = counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SIZE];
    uint8_t runt[ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES - 1];
    memset( runt, 0xEE, sizeof( runt ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, runt, (int) sizeof( runt ) );

    uint8_t oversize[ROCKETNET_RECEIVE_CEILING + 74];
    memset( oversize, 0xEF, sizeof( oversize ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, oversize, (int) sizeof( oversize ) );

    start = rocketnet_platform_time();

    uint64_t dropped_after = dropped_before;
    while ( rocketnet_platform_time() - start < 5.0 && dropped_after < dropped_before + 2 )
    {
        rocketnet_server_uring_receive_packets( uring );
        rocketnet_check( rocketnet_server_uring_process_packets( uring )->num_packets == 0 );
        rocketnet_server_uring_counters( uring, counters );
        dropped_after = counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SIZE];
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( dropped_after == dropped_before + 2 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] == ROCKETNET_URING_TEST_PACKETS );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

static void rocketnet_test_server_uring_wire_exchange( const char * bind_string, const char * client_string, const char * server_host, int expect_ipv4_from )
{
    rocketnet_test_server_uring_wire_exchange_flags( bind_string, client_string, server_host, expect_ipv4_from, 0, -1 );
}

void rocketnet_test_server_uring_wire_ipv4()
{
    rocketnet_test_server_uring_wire_exchange( "127.0.0.1", "127.0.0.1", "127.0.0.1", 1 );
}

// the send runs as segmented SENDMSGs (UDP_SEGMENT): the 400-byte half of the
// exchange is consecutive equal-size slots to one destination, so the
// transport must send it in segmented sends, and the far socket must still
// receive every packet byte-exact, one datagram each

void rocketnet_test_server_uring_wire_gso_ipv4()
{
    rocketnet_test_server_uring_wire_exchange_flags( "127.0.0.1", "127.0.0.1", "127.0.0.1", 1, 0, 1 );
}

void rocketnet_test_server_uring_wire_gso_ipv6()
{
    rocketnet_test_server_uring_wire_exchange_flags( "[::1]", "[::1]", "[::1]", 0, 0, 1 );
}

// the plain tier, forced: the same exchange with segmentation disabled at
// create sends one SENDMSG per packet and no segmented send

void rocketnet_test_server_uring_wire_plain()
{
    rocketnet_test_server_uring_wire_exchange_flags( "127.0.0.1", "127.0.0.1", "127.0.0.1", 1, ROCKETNET_SERVER_URING_DISABLE_SEGMENT, 0 );
}

// UDP_GRO on the io_uring receive: the client sends a burst of UDP_SEGMENT
// super-datagrams, which loopback keeps whole and the transport's UDP_GRO
// sockets receive coalesced, one provided buffer and one CQE each: the
// receive splits each buffer by its stride (rocketnet_coalesce_split) into
// the bank, so every datagram surfaces byte-exact, in arrival order, and the
// GRO_BATCHES counter proves the split ran. the bursts are a short-tail run,
// an exact multiple and one near the 64 KiB a buffer holds. the counter is
// asserted where the host probe observed real coalescing (the gso
// transport's rule: tx-udp-segmentation off on loopback is a legitimate
// host, delivering the same bytes uncoalesced)

static void rocketnet_test_server_uring_wire_gro( const char * address_string, bool ipv6 )
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, address_string ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create_flags( NULL, &bind_address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS, 0 );
    rocketnet_check( uring );
    rocketnet_check( ( rocketnet_server_uring_features( uring ) & ROCKETNET_SERVER_URING_FEATURE_GRO ) != 0 );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, address_string ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    struct sockaddr_storage to;
    memset( &to, 0, sizeof( to ) );

    socklen_t to_bytes = 0;

    if ( ipv6 )
    {
        struct sockaddr_in6 * to6 = (struct sockaddr_in6 *) &to;
        to6->sin6_family = AF_INET6;
        to6->sin6_port = htons( bind_address.port );
        to6->sin6_addr = in6addr_loopback;
        to_bytes = sizeof( struct sockaddr_in6 );
    }
    else
    {
        struct sockaddr_in * to4 = (struct sockaddr_in *) &to;
        to4->sin_family = AF_INET;
        to4->sin_port = htons( bind_address.port );
        to4->sin_addr.s_addr = htonl( INADDR_LOOPBACK );
        to_bytes = sizeof( struct sockaddr_in );
    }

    // the bursts: { segments, stride, tail } with tail 0 for an exact multiple

    const int bursts[3][3] = { { 8, 100, 0 }, { 5, 300, 150 }, { 50, 1200, 600 } };
    const int num_bursts = 3;

    int expected_bytes[128];
    int burst_first[3];
    int num_expected = 0;

    for ( int b = 0; b < num_bursts; b++ )
    {
        const int segments = bursts[b][0] + ( bursts[b][2] > 0 ? 1 : 0 );
        burst_first[b] = num_expected;
        for ( int i = 0; i < segments; i++ )
        {
            expected_bytes[num_expected++] = i < bursts[b][0] ? bursts[b][1] : bursts[b][2];
        }
    }

    // Each burst is one UDP_SEGMENT send over a real socket, and a loaded host
    // can drop it on receive (the clang-18 nightly saw a tag skipped here). So
    // the receive runs in rounds of the case's 5 s. At the end of a round with datagrams missing, the
    // missing bursts are sent again, whole, only when the loss gate
    // (tests/kernel_drops.h: the drops of this process's sockets) counts the
    // loss: a coalesced burst is one datagram to the kernel, so the gate is
    // asked for the missing bursts there, else for the missing datagrams; at
    // most ROCKETNET_LOSS_GATE_RESENDS times, so the case ends red by name or
    // green within 20 s.
    //
    // The order stays exact: the datagrams arrive as a subsequence of what was
    // sent, in send order, each sent copy at most once, and where the host
    // coalesces a burst's datagrams arrive all or none (the split never loses a
    // segment). The bytes, sizes and source of every datagram are checked.

    std::vector<int> sent_tags;     // every datagram sent, in send order
    std::vector<int> sent_burst_at; // the send each entry belongs to
    std::vector<int> send_burst;    // the burst of each send
    std::vector<int> send_arrived;  // the datagrams of each send that arrived

    static uint8_t super[65000];

    auto send_burst_once = [&]( int b )
    {
        const int segments = bursts[b][0] + ( bursts[b][2] > 0 ? 1 : 0 );
        const int send = (int) send_burst.size();
        send_burst.push_back( b );
        send_arrived.push_back( 0 );
        int bytes = 0;
        for ( int i = 0; i < segments; i++ )
        {
            const int tag = burst_first[b] + i;
            const int segment_bytes = expected_bytes[tag];
            super[bytes] = (uint8_t) tag;
            for ( int j = 1; j < segment_bytes; j++ )
            {
                super[bytes + j] = (uint8_t) ( tag * 13 + j );
            }

            sent_tags.push_back( tag );
            sent_burst_at.push_back( send );
            bytes += segment_bytes;
        }

        rocketnet_check( bytes <= (int) sizeof( super ) );

        struct iovec iov = { super, (size_t) bytes };

        alignas( 8 ) char control[CMSG_SPACE( sizeof( uint16_t ) )];
        memset( control, 0, sizeof( control ) );

        struct msghdr msg;
        memset( &msg, 0, sizeof( msg ) );
        msg.msg_name = &to;
        msg.msg_namelen = to_bytes;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof( control );

        struct cmsghdr * cmsg = CMSG_FIRSTHDR( &msg );
        cmsg->cmsg_level = IPPROTO_UDP;
        cmsg->cmsg_type = UDP_SEGMENT;
        cmsg->cmsg_len = CMSG_LEN( sizeof( uint16_t ) );

        const uint16_t stride = (uint16_t) bursts[b][1];
        memcpy( CMSG_DATA( cmsg ), &stride, sizeof( stride ) );
        rocketnet_check( sendmsg( client_socket->handle, &msg, 0 ) == (ssize_t) bytes );
    };

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, __func__ );

    for ( int b = 0; b < num_bursts; b++ )
    {
        send_burst_once( b );
    }

    // every datagram byte-exact and in send order: the bursts are one flow
    // into one queue, so the bank holds them in the order they were sent

    const bool coalesces = rocketnet_test_gso_host_coalesces();
    std::vector<int> tag_arrivals( (size_t) num_expected, 0 );
    int num_seen = 0;     // datagrams received, every copy
    int num_distinct = 0; // tags received at least once
    size_t cursor = 0;    // the next sent entry an arrival may match
    int round = 1;
    double start = rocketnet_platform_time();
    while ( num_distinct < num_expected )
    {
        if ( rocketnet_platform_time() - start >= 5.0 )
        {
            // a coalesced burst arrives whole or not at all
            if ( coalesces )
            {
                for ( size_t s = 0; s < send_burst.size(); s++ )
                {
                    const int b = send_burst[s];
                    const int segments = bursts[b][0] + ( bursts[b][2] > 0 ? 1 : 0 );
                    if ( send_arrived[s] != 0 && send_arrived[s] != segments )
                    {
                        printf( "%s: send %d (burst %d) arrived %d of its %d coalesced datagrams\n", __func__, (int) s, b, send_arrived[s], segments );
                        fflush( stdout );
                    }
                    rocketnet_check( send_arrived[s] == 0 || send_arrived[s] == segments );
                }
            }

            int missing_bursts = 0;
            int missing_datagrams = 0;
            std::vector<int> resend;
            for ( int b = 0; b < num_bursts; b++ )
            {
                const int segments = bursts[b][0] + ( bursts[b][2] > 0 ? 1 : 0 );
                int missing = 0;
                for ( int i = 0; i < segments; i++ )
                {
                    missing += tag_arrivals[(size_t) ( burst_first[b] + i )] == 0 ? 1 : 0;
                }
                if ( missing )
                {
                    missing_bursts++;
                    missing_datagrams += missing;
                    resend.push_back( b );
                }
            }
            printf( "%s: round %d ended after %.3f s: %d of %d datagrams received, %d missing in %d bursts (host coalesces: %d)\n", __func__, round,
                    rocketnet_platform_time() - start, num_distinct, num_expected, missing_datagrams, missing_bursts, coalesces ? 1 : 0 );
            fflush( stdout );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, coalesces ? missing_bursts : missing_datagrams ) );
            for ( size_t r = 0; r < resend.size(); r++ )
            {
                send_burst_once( resend[r] );
            }
            round++;
            start = rocketnet_platform_time();
        }

        rocketnet_server_uring_receive_packets( uring );

        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_uring_process_packets( uring );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            const int tag = received->packet_data[i][0];
            rocketnet_check( tag >= 0 && tag < num_expected );

            // the next sent copy of this tag at or after the cursor: arrivals
            // keep the send order, and no copy arrives twice
            size_t match = cursor;
            while ( match < sent_tags.size() && sent_tags[match] != tag )
            {
                match++;
            }
            if ( match == sent_tags.size() )
            {
                printf( "%s: tag %d arrived out of send order (cursor %d of %d sent)\n", __func__, tag, (int) cursor, (int) sent_tags.size() );
                fflush( stdout );
            }
            rocketnet_check( match < sent_tags.size() );
            cursor = match + 1;
            send_arrived[(size_t) sent_burst_at[match]]++;

            rocketnet_check( received->packet_bytes[i] == expected_bytes[tag] );
            for ( int j = 1; j < expected_bytes[tag]; j++ )
            {
                rocketnet_check( received->packet_data[i][j] == (uint8_t) ( tag * 13 + j ) );
            }

            rocketnet_check( received->from[i].type == ( ipv6 ? ROCKETNET_ADDRESS_IPV6 : ROCKETNET_ADDRESS_IPV4 ) );
            rocketnet_check( received->from[i].port == client_address.port );
            if ( tag_arrivals[(size_t) tag]++ == 0 )
            {
                num_distinct++;
            }
            num_seen++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    // the counter counts every datagram the transport received, every copy
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( uring, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] == (uint64_t) num_seen );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SIZE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_OVERFLOW] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_GRO_CMSG_FAULTS] == 0 );

    if ( rocketnet_test_gso_host_coalesces() )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_URING_GRO_BATCHES] > 0 );
    }

    // the plain tier on the same kernel: DISABLE_GRO reserves no control
    // area and reports no GRO

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );

    rocketnet_address_t plain_address;
    rocketnet_check( rocketnet_address_parse( &plain_address, address_string ) );

    struct rocketnet_server_uring_t * plain = rocketnet_server_uring_create_flags( NULL, &plain_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS, ROCKETNET_SERVER_URING_DISABLE_GRO );
    rocketnet_check( plain );
    rocketnet_check( ( rocketnet_server_uring_features( plain ) & ROCKETNET_SERVER_URING_FEATURE_GRO ) == 0 );
    rn_native_backend_stop_and_destroy( plain, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

void rocketnet_test_server_uring_wire_gro_ipv4()
{
    rocketnet_test_server_uring_wire_gro( "127.0.0.1", false );
}

void rocketnet_test_server_uring_wire_gro_ipv6()
{
    rocketnet_test_server_uring_wire_gro( "[::1]", true );
}

void rocketnet_test_server_uring_wire_ipv6()
{
    rocketnet_test_server_uring_wire_exchange( "[::1]", "[::1]", "[::1]", 0 );
}

void rocketnet_test_server_uring_wire_dual_stack()
{
    // an ipv6 wildcard listen accepts an ipv4 client, whose source surfaces
    // as native ipv4 -- the v4-mapped normalization the standard makes law

    // wildcard bind kept: the case is the ipv6 wildcard listen serving an ipv4 client

    rocketnet_test_server_uring_wire_exchange( "[::]", "127.0.0.1", "127.0.0.1", 1 );
}

// GRO_CMSG_FAULTS (rocketnet_uring_recvmsg_gro_stride, counted from the receive
// CQE): the multishot recvmsg's control area holds exactly a UDP_GRO and a
// SO_RXQ_OVFL cmsg. Another party in the process turns SO_TIMESTAMPNS and
// IP_PKTINFO on for the transport's socket, so the kernel's two cmsgs no
// longer fit and every datagram arrives with MSG_CTRUNC: each is one fault, and is still delivered whole as
// one datagram. The socket is found among the process's descriptors by its
// bound port (rocketnet_test_udp_socket_bound_to).

void rocketnet_test_server_uring_gro_cmsg_faults_counted()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );
    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );

    if ( !( rocketnet_server_uring_features( uring ) & ROCKETNET_SERVER_URING_FEATURE_GRO ) )
    {
        printf( "test_io_uring_transport_gro_cmsg_faults_counted: no GRO, no control area; nothing checked\n" );
        fflush( stdout );
        rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
        return;
    }

    const int fd = rocketnet_test_udp_socket_bound_to( bind_address.port );
    rocketnet_check( fd >= 0 );
    int one = 1;
    rocketnet_check( setsockopt( fd, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof( one ) ) == 0 );
    rocketnet_check( setsockopt( fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof( one ) ) == 0 );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = bind_address.port;

    const int datagrams = 5;
    for ( int i = 0; i < datagrams; i++ )
    {
        uint8_t packet[100];
        memset( packet, i + 1, sizeof( packet ) );
        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    }

    int num_seen = 0;
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_seen < datagrams )
    {
        rocketnet_server_uring_receive_packets( uring );
        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_uring_process_packets( uring );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            rocketnet_check( received->packet_bytes[i] == 100 );
            rocketnet_check( received->packet_data[i][0] == (uint8_t) ( num_seen + 1 ) );
            num_seen++;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( num_seen == datagrams );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( uring, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_GRO_CMSG_FAULTS] == (uint64_t) datagrams );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] == (uint64_t) datagrams );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_GRO_BATCHES] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SIZE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SOURCE] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_OVERFLOW] == 0 );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

void rocketnet_test_server_uring_send_overflow()
{
    // fill the send staging past capacity: starts beyond it refuse with
    // NULL, the flush sends what fit, and the next phase is whole -- the
    // transport-level face of the transport's ring exhaustion property

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );
    const int send_slots = rocketnet_server_uring_send_queue_size( uring );
    rocketnet_check( send_slots == rocketnet_server_uring_send_slots( ROCKETNET_DEFAULT_MAX_CLIENTS, 1 ) );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    for ( int i = 0; i < send_slots; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_uring_start_packet( uring, &client_address, &packet_id );
        rocketnet_check( frame );
        memset( frame + ROCKETNET_FRAME_WIRE_OFFSET, (uint8_t) i, 64 );
        rocketnet_server_uring_finish_packet( uring, packet_id, frame, 64 );
    }

    uint64_t overflow_id = 0;
    rocketnet_check( rocketnet_server_uring_start_packet( uring, &client_address, &overflow_id ) == NULL );
    rocketnet_check( rocketnet_server_uring_start_packet( uring, &client_address, &overflow_id ) == NULL );

    rocketnet_server_uring_send_packets( uring );

    // every staged packet was either sent or dropped, and nothing vanished
    // uncounted, once the worker has taken every completion

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_test_server_uring_wait_sent( uring, (uint64_t) send_slots, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_SENT] + counters[ROCKETNET_COUNTER_URING_SEND_DROPPED] == (uint64_t) send_slots );

    // the next phase is whole: a fresh tagged packet flushes and arrives

    uint8_t tag[64];
    memset( tag, 0xAB, sizeof( tag ) );

    uint64_t packet_id = 0;
    uint8_t * frame = rocketnet_server_uring_start_packet( uring, &client_address, &packet_id );
    rocketnet_check( frame );
    memcpy( frame + ROCKETNET_FRAME_WIRE_OFFSET, tag, sizeof( tag ) );
    rocketnet_server_uring_finish_packet( uring, packet_id, frame, (int) sizeof( tag ) );
    rocketnet_server_uring_send_packets( uring );

    bool recovered = false;
    uint8_t packet[ROCKETNET_RECEIVE_CEILING];
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !recovered )
    {
        rocketnet_address_t from;
        int packet_bytes = rocketnet_platform_socket_receive_packet( client_socket, &from, packet, (int) sizeof( packet ) );
        if ( packet_bytes == 0 )
        {
            rocketnet_platform_sleep( 0.001 );
            continue;
        }

        if ( packet_bytes == (int) sizeof( tag ) && memcmp( packet, tag, sizeof( tag ) ) == 0 )
        {
            recovered = true;
        }
    }

    rocketnet_check( recovered );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

// the workers pin themselves (rocketnet_uring_pin.h): num_os_cpus 0 (the
// transport driven directly) reads as 1, so each worker pins to cpu 1 + queue;
// with a cpu the machine does not have, every worker reports NONE, the refusal
// is counted once for each, no worker is ever reported on that cpu, and the
// mask the system reports for it holds no cpu 0 (the confine); with
// num_os_cpus 1 each worker reports cpu 1 + queue (reported only after
// pthread_setaffinity_np succeeded), or, on a machine without the cpus, the
// refusal path as above.

// the pin refusals, read from the public row the transport writes
// (ROCKETNET_COUNTER_URING_PIN_REFUSALS), and the same count the accessor gives

static uint64_t rocketnet_test_uring_pin_refusals( struct rocketnet_server_uring_t * uring )
{
    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( uring, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PIN_REFUSALS] == (uint64_t) rocketnet_server_uring_pin_refusals( uring ) );
    return counters[ROCKETNET_COUNTER_URING_PIN_REFUSALS];
}

static bool rocketnet_test_uring_wait_pins( struct rocketnet_server_uring_t * uring, int queues )
{
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        bool all = true;
        for ( int q = 0; q < queues; q++ )
        {
            if ( rocketnet_server_uring_worker_cpu( uring, q ) == ROCKETNET_URING_PIN_PENDING )
            {
                all = false;
            }
        }
        if ( all )
        {
            return true;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    return false;
}

void rocketnet_test_server_uring_worker_pin()
{
    const int queues = 2;
    const int online = (int) sysconf( _SC_NPROCESSORS_ONLN );

    // the workers inherit this thread's mask, widened to every cpu the host
    // allows of 0 .. online - 1 (host.mask; cpu 0 among them unless the
    // cpuset leaves it out), so the confine is what keeps a refused worker
    // off cpu 0; put back after
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );

    // placement: queue q on cpu 1 + q, with num_os_cpus 0 (read as 1: cpu 0
    // is the OS's) and 1. Where this host allows that cpu the worker is pinned
    // there and nothing is refused; where it does not, the pin is refused,
    // counted, and the worker confined off cpu 0 where the host allows another
    // cpu (rocketnet_test_placement_expect)
    for ( int num_os_cpus : { 0, 1 } )
    {
        rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
        struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create_pinned( NULL, &address, queues, ROCKETNET_DEFAULT_MAX_CLIENTS, 0, num_os_cpus );
        rocketnet_check( uring );
        rocketnet_check( rocketnet_test_uring_wait_pins( uring, queues ) );
        uint64_t refusals = 0;
        for ( int q = 0; q < queues; q++ )
        {
            const struct rocketnet_test_placement_expect_t expect =
                rocketnet_test_placement_expect( &host, rocketnet_network_thread_cpu( q, num_os_cpus, true ), num_os_cpus, true, true );
            refusals += expect.refusals;
            rocketnet_check( rocketnet_server_uring_worker_cpu( uring, q ) == ( expect.cpu == ROCKETNET_GSO_PIN_NONE ? ROCKETNET_URING_PIN_NONE : expect.cpu ) );
            if ( expect.cpu != ROCKETNET_GSO_PIN_NONE )
            {
                rocketnet_check( rocketnet_server_uring_worker_lowest_cpu( uring, q ) == expect.cpu );
            }
            else if ( expect.off_cpu_0 )
            {
                rocketnet_check( rocketnet_server_uring_worker_lowest_cpu( uring, q ) >= 1 );
            }
        }
        rocketnet_check( rocketnet_test_uring_pin_refusals( uring ) == refusals );
        rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
    }

    // a cpu the machine does not have: refused by name, counted, never reported pinned
    {
        rocketnet_address_t address;
        rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
        struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create_pinned( NULL, &address, queues, ROCKETNET_DEFAULT_MAX_CLIENTS, 0, online + 1000 );
        rocketnet_check( uring );
        rocketnet_check( rocketnet_test_uring_wait_pins( uring, queues ) );
        for ( int q = 0; q < queues; q++ )
        {
            const struct rocketnet_test_placement_expect_t expect = rocketnet_test_placement_expect( &host, online + 1000 + q, online + 1000, true, true );
            rocketnet_check( expect.cpu == ROCKETNET_GSO_PIN_NONE );
            rocketnet_check( rocketnet_server_uring_worker_cpu( uring, q ) == ROCKETNET_URING_PIN_NONE );

            // what the refused worker may run on, read back from the system:
            // never cpu 0 where the inherited mask holds another cpu (the
            // confine to the cpus past the OS's, within that mask)
            const int lowest = rocketnet_server_uring_worker_lowest_cpu( uring, q );
            rocketnet_check( lowest != ROCKETNET_URING_PIN_NONE && lowest != ROCKETNET_URING_PIN_PENDING );
            if ( expect.off_cpu_0 )
            {
                rocketnet_check( lowest >= 1 );
            }
        }
        rocketnet_check( rocketnet_test_uring_pin_refusals( uring ) == (uint64_t) queues );
        rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
    }

    rocketnet_test_placement_host_restore( &host );
}

#if ROCKETNET_DEV
// The Linux transports' placement through the whole server transport, read
// from the worker threads themselves: the config's num_os_cpus and each
// transport's *_reserve_cpu_0 reach the workers (sdk/rocketnet_gso_pin.h,
// rocketnet_network_thread_cpu). Reserved (the default): network thread q on
// cpu num_os_cpus + q, never cpu 0. Not reserved: thread q on cpu q, an
// explicit num_os_cpus not applied. A refused pin is counted in the
// transport's *_PIN_REFUSALS row and asks for no real-time scheduling.
//
// Every case expects, for each worker, what the library must do on this host
// (rocketnet_test_placement_host, rocketnet_test_placement_expect): pinned
// where its cpu is eligible, refused, counted and (cpu 0 reserved) confined
// off cpu 0 where it is not. Each cell checks one of the two outcomes. The
// forced-refusal cells (rocketnet_test_placement_refused_base) need a
// num_os_cpus whose cpus the host does not allow; only a host allowing a cpu
// in every pair from 1 to 257 has none, and says so in a line.

void * rocketnet_server_transport_io_name_for_testing( struct rocketnet_server_transport_t * server_transport );
int rocketnet_portable_server_test_worker_cpu( void * transport, int worker );
int rocketnet_portable_server_test_worker_affinity( void * transport, int worker, unsigned char * allowed, int count );

static struct rocketnet_server_transport_t * rocketnet_test_placement_server( const char * transport, int num_os_cpus, int reserve_cpu_0 )
{
    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 16;
    snprintf( config.transport, sizeof( config.transport ), "%s", transport );
    config.num_gso_workers = 2;
    config.num_io_uring_workers = 2;
    config.num_os_cpus = num_os_cpus;
    config.gso_reserve_cpu_0 = reserve_cpu_0;
    config.io_uring_reserve_cpu_0 = reserve_cpu_0;
    config.portable_reserve_cpu_0 = reserve_cpu_0;
    return rocketnet_test_create_named_server( "127.0.0.1:0", &config );
}

static bool rocketnet_test_portable_wait_pins( void * portable )
{
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        if ( rocketnet_portable_server_test_worker_cpu( portable, 0 ) != ROCKETNET_GSO_PIN_PENDING &&
             rocketnet_portable_server_test_worker_cpu( portable, 1 ) != ROCKETNET_GSO_PIN_PENDING )
        {
            return true;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    return false;
}

// one portable server's two workers against what this host must give them,
// each read back from the worker thread's own mask
static void rocketnet_test_portable_placement_cell( const struct rocketnet_test_placement_host_t * host, int num_os_cpus, int reserve_cpu_0 )
{
    const bool reserved = reserve_cpu_0 != ROCKETNET_CPU_0_NOT_RESERVED;
    struct rocketnet_server_transport_t * server = rocketnet_test_placement_server( "portable", num_os_cpus, reserve_cpu_0 );
    void * portable = rocketnet_server_transport_io_name_for_testing( server );
    rocketnet_check( rocketnet_test_portable_wait_pins( portable ) );
    uint64_t refusals = 0;
    for ( int worker = 0; worker < 2; worker++ )
    {
        const struct rocketnet_test_placement_expect_t expect =
            rocketnet_test_placement_expect( host, rocketnet_network_thread_cpu( worker, num_os_cpus, reserved ), num_os_cpus, reserved, false );
        refusals += expect.refusals;
        rocketnet_check( rocketnet_portable_server_test_worker_cpu( portable, worker ) == expect.cpu );
        unsigned char allowed[CPU_SETSIZE];
        const int count = rocketnet_portable_server_test_worker_affinity( portable, worker, allowed, CPU_SETSIZE );
        rocketnet_check( count >= 1 );
        if ( expect.cpu != ROCKETNET_GSO_PIN_NONE )
        {
            rocketnet_check( count == 1 && allowed[expect.cpu] == 1 ); // alone on its cpu
        }
        else if ( expect.off_cpu_0 )
        {
            rocketnet_check( allowed[0] == 0 );
        }
    }
    rocketnet_check( rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_PORTABLE_PIN_REFUSALS] == refusals );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_PORTABLE_PIN_REFUSALS );
}

// the portable server's two workers on Linux: the
// send worker on cpu num_os_cpus, the receive worker on num_os_cpus + 1, each
// alone on its cpu, whatever mask the creating thread had; not reserved, on
// cpus 0 and 1; where the host does not allow a worker's cpu, that worker is
// refused, counted in PORTABLE_PIN_REFUSALS and confined off cpu 0
void rocketnet_test_server_portable_worker_placement()
{
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );

    // reserved, the default: cpus 1 and 2 where the host allows them
    rocketnet_test_portable_placement_cell( &host, 0, 0 );

    // the creating thread pinned to one cpu (a game that pins its main thread
    // first, here the highest it may use that is not a worker's cpu 1 or 2,
    // where there is one): the workers still take their own cpus, not its cpu.
    // It is chosen from what this thread may run on (host.mask, any id), never
    // empty, since the thread is running
    int main_cpu = -1;
    for ( int cpu = 0; cpu < CPU_SETSIZE; cpu++ )
    {
        main_cpu = host.mask[cpu] && ( main_cpu < 0 || ( cpu != 1 && cpu != 2 ) ) ? cpu : main_cpu;
    }
    rocketnet_check( main_cpu >= 0 );
    cpu_set_t one;
    CPU_ZERO( &one );
    CPU_SET( (size_t) main_cpu, &one );
    rocketnet_check( pthread_setaffinity_np( pthread_self(), sizeof( one ), &one ) == 0 );
    rocketnet_test_portable_placement_cell( &host, 1, ROCKETNET_CPU_0_RESERVED );
    rocketnet_test_placement_host_restore( &host );
    rocketnet_test_placement_host( &host );

    // not reserved: cpus 0 and 1, the explicit num_os_cpus 2 not applied
    rocketnet_test_portable_placement_cell( &host, 2, ROCKETNET_CPU_0_NOT_RESERVED );

    // refused: a num_os_cpus whose two cpus this host does not allow. Both
    // pins are refused and counted, read from the public row, and neither
    // worker is left on cpu 0 where the host allows another
    const int base = rocketnet_test_placement_refused_base( &host, 2 );
    if ( base > 0 )
    {
        rocketnet_test_portable_placement_cell( &host, base, 0 );
    }
    else
    {
        printf( "test_portable_transport_worker_placement: no num_os_cpus in 1 .. 256 has both its cpus outside what this host allows; no refused cell\n" );
        fflush( stdout );
    }

    rocketnet_test_placement_host_restore( &host );
}

// gso and io_uring through the whole server transport: reserved (the
// default), worker q on cpu 1 + q; not reserved, on cpu q with the explicit
// num_os_cpus 2 not applied; where the host does not allow a worker's cpu,
// refused and counted (a failed confinement counted on gso only)
static void rocketnet_test_placement_gso_or_uring( bool gso )
{
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );
    const int row = gso ? ROCKETNET_COUNTER_GSO_PIN_REFUSALS : ROCKETNET_COUNTER_URING_PIN_REFUSALS;
    for ( int reserve : { 0, ROCKETNET_CPU_0_NOT_RESERVED } )
    {
        const bool reserved = reserve == 0;
        const int num_os_cpus = reserved ? 0 : 2;
        struct rocketnet_server_transport_t * server = rocketnet_test_placement_server( gso ? "gso" : "io_uring", num_os_cpus, reserve );
        void * instance = rocketnet_server_transport_io_name_for_testing( server );
        if ( gso )
        {
            rocketnet_check( rocketnet_test_gso_wait_pins( (struct rocketnet_server_gso_t *) instance, 2 ) );
        }
        else
        {
            rocketnet_check( rocketnet_test_uring_wait_pins( (struct rocketnet_server_uring_t *) instance, 2 ) );
        }
        uint64_t refusals = 0;
        for ( int q = 0; q < 2; q++ )
        {
            const struct rocketnet_test_placement_expect_t expect =
                rocketnet_test_placement_expect( &host, rocketnet_network_thread_cpu( q, num_os_cpus, reserved ), num_os_cpus, reserved, !gso );
            refusals += expect.refusals;
            if ( gso )
            {
                struct rocketnet_server_gso_t * transport = (struct rocketnet_server_gso_t *) instance;
                rocketnet_check( rocketnet_server_gso_worker_cpu( transport, q ) == expect.cpu );
                if ( expect.cpu != ROCKETNET_GSO_PIN_NONE || expect.off_cpu_0 )
                {
                    rocketnet_check( rocketnet_server_gso_test_worker_allows_cpu0( transport, q ) == ( expect.cpu == 0 ? 1 : 0 ) );
                }
            }
            else
            {
                struct rocketnet_server_uring_t * transport = (struct rocketnet_server_uring_t *) instance;
                rocketnet_check( rocketnet_server_uring_worker_cpu( transport, q ) == ( expect.cpu == ROCKETNET_GSO_PIN_NONE ? ROCKETNET_URING_PIN_NONE : expect.cpu ) );
                if ( expect.cpu != ROCKETNET_GSO_PIN_NONE )
                {
                    rocketnet_check( rocketnet_server_uring_worker_lowest_cpu( transport, q ) == expect.cpu );
                }
                else if ( expect.off_cpu_0 )
                {
                    rocketnet_check( rocketnet_server_uring_worker_lowest_cpu( transport, q ) >= 1 );
                }
            }
        }
        rocketnet_check( rocketnet_server_transport_counters( server )->values[row] == refusals );
        ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, row );
    }
    rocketnet_test_placement_host_restore( &host );
}

void rocketnet_test_server_gso_cpu_0_reserved_and_not()
{
    rocketnet_test_placement_gso_or_uring( true );
}

void rocketnet_test_server_uring_cpu_0_reserved_and_not()
{
    rocketnet_test_placement_gso_or_uring( false );
}

// a gso or io_uring worker whose pin was refused asks for no real-time
// scheduling: with the priority setting on and every pin refused (a
// num_os_cpus whose cpus this host does not allow), the process's thread
// priority refusals do not move. This is supplemental: a request the system
// grants is not counted there, so on a host that grants SCHED_RR it reads 0
// whether or not a request was made. The decisive coverage is the unit
// seams' real-time request counts with faked affinity calls
// (test_server_transport_counts_gso_pin_refusals,
// test_server_transport_counts_uring_pin_refusals)
static void rocketnet_test_refused_pin_no_priority( bool gso )
{
    struct rocketnet_test_placement_host_t host;
    rocketnet_test_placement_host( &host );
    const int base = rocketnet_test_placement_refused_base( &host, 2 );
    if ( base < 0 )
    {
        printf( "%s refused pin: no num_os_cpus in 1 .. 256 has both its cpus outside what this host allows; nothing to refuse\n", gso ? "gso" : "io_uring" );
        fflush( stdout );
        rocketnet_test_placement_host_restore( &host );
        return;
    }

    const bool enabled = rocketnet_platform_thread_priority_enabled();
    rocketnet_platform_set_thread_priority_enabled( true );
    const uint64_t before = rocketnet_get_thread_priority_refusals();

    struct rocketnet_server_transport_t * server = rocketnet_test_placement_server( gso ? "gso" : "io_uring", base, 0 );
    void * instance = rocketnet_server_transport_io_name_for_testing( server );
    if ( gso )
    {
        rocketnet_check( rocketnet_test_gso_wait_pins( (struct rocketnet_server_gso_t *) instance, 2 ) );
    }
    else
    {
        rocketnet_check( rocketnet_test_uring_wait_pins( (struct rocketnet_server_uring_t *) instance, 2 ) );
    }
    // the request, were there one, follows the pin's report: give it time
    rocketnet_platform_sleep( 0.05 );
    const int row = gso ? ROCKETNET_COUNTER_GSO_PIN_REFUSALS : ROCKETNET_COUNTER_URING_PIN_REFUSALS;
    uint64_t refusals = 0;
    for ( int q = 0; q < 2; q++ )
    {
        const struct rocketnet_test_placement_expect_t expect = rocketnet_test_placement_expect( &host, base + q, base, true, !gso );
        rocketnet_check( expect.cpu == ROCKETNET_GSO_PIN_NONE );
        refusals += expect.refusals;
    }
    rocketnet_check( rocketnet_server_transport_counters( server )->values[row] == refusals );
    rocketnet_check( rocketnet_get_thread_priority_refusals() == before );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, row );

    rocketnet_platform_set_thread_priority_enabled( enabled );
    rocketnet_test_placement_host_restore( &host );
}

void rocketnet_test_server_gso_refused_pin_no_priority()
{
    rocketnet_test_refused_pin_no_priority( true );
}

void rocketnet_test_server_uring_refused_pin_no_priority()
{
    rocketnet_test_refused_pin_no_priority( false );
}
#endif // #if ROCKETNET_DEV

// a datagram the workers banked and main never took is counted when the
// transport stops: the drop total ROCKETNET_RECEIVE_DROP_STOPPED, which the
// server adds to RECEIVE_DROPPED_STOPPED alone (rocketnet_receive_drop_counters)

void rocketnet_test_server_uring_receive_left_at_stop_counted()
{
    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = bind_address.port;

    const int datagrams = 20;
    uint8_t packet[ROCKETNET_WIRE_SERVER_MIN_PACKET_BYTES + 16];
    memset( packet, 0x5A, sizeof( packet ) );
    for ( int i = 0; i < datagrams; i++ )
    {
        packet[0] = (uint8_t) i;
        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    }

    // the workers bank every datagram; main takes none

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    const double start = rocketnet_platform_time();
    for ( ;; )
    {
        rocketnet_server_uring_counters( uring, counters );
        if ( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] >= (uint64_t) datagrams || rocketnet_platform_time() - start > 5.0 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_RECEIVED] == (uint64_t) datagrams );

    uint64_t drops[ROCKETNET_RECEIVE_NUM_DROPS];
    rocketnet_server_uring_receive_drop_totals( uring, drops );
    rocketnet_check( drops[ROCKETNET_RECEIVE_DROP_STOPPED] == 0 );

    rocketnet_server_uring_stop( uring );
    const double stop_start = rocketnet_platform_time();
    while ( !rocketnet_server_uring_stopped( uring ) && rocketnet_platform_time() - stop_start < 5.0 )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( rocketnet_server_uring_stopped( uring ) );

    rocketnet_server_uring_receive_drop_totals( uring, drops );
    int named[ROCKETNET_RECEIVE_DROP_MAX_COUNTERS];
    rocketnet_check( rocketnet_receive_drop_counters( ROCKETNET_RECEIVE_DROP_STOPPED, named ) == 1 );
    rocketnet_check( named[0] == ROCKETNET_COUNTER_RECEIVE_DROPPED_STOPPED );
    rocketnet_check( drops[ROCKETNET_RECEIVE_DROP_STOPPED] == (uint64_t) datagrams );

    rocketnet_platform_socket_destroy( client_socket );
    rocketnet_server_uring_destroy( uring );
}

// this process's UDP sockets bound to port (the server's queue sockets), from
// /proc/self/fd

static int rocketnet_test_uring_port_sockets( uint16_t port, int * fds, int capacity )
{
    DIR * dir = opendir( "/proc/self/fd" );
    rocketnet_check( dir );
    int count = 0;
    struct dirent * entry;
    while ( ( entry = readdir( dir ) ) != NULL && count < capacity )
    {
        if ( entry->d_name[0] < '0' || entry->d_name[0] > '9' )
        {
            continue;
        }
        const int fd = (int) strtol( entry->d_name, NULL, 10 );
        if ( fd == dirfd( dir ) )
        {
            continue;
        }
        int type = 0;
        socklen_t type_bytes = sizeof( type );
        if ( getsockopt( fd, SOL_SOCKET, SO_TYPE, &type, &type_bytes ) != 0 || type != SOCK_DGRAM )
        {
            continue;
        }
        struct sockaddr_storage name;
        memset( &name, 0, sizeof( name ) );
        socklen_t name_bytes = sizeof( name );
        if ( getsockname( fd, (struct sockaddr *) &name, &name_bytes ) != 0 )
        {
            continue;
        }
        uint16_t bound = 0;
        if ( name.ss_family == AF_INET )
        {
            struct sockaddr_in inet;
            memcpy( &inet, &name, sizeof( inet ) );
            bound = ntohs( inet.sin_port );
        }
        else if ( name.ss_family == AF_INET6 )
        {
            struct sockaddr_in6 inet6;
            memcpy( &inet6, &name, sizeof( inet6 ) );
            bound = ntohs( inet6.sin6_port );
        }
        if ( bound == port )
        {
            fds[count++] = fd;
        }
    }
    closedir( dir );
    return count;
}

// the kernel's own drop count of the sockets (SO_MEMINFO, SK_MEMINFO_DROPS)

static uint64_t rocketnet_test_uring_socket_drops( const int * fds, int count )
{
    uint64_t drops = 0;
    for ( int i = 0; i < count; i++ )
    {
        uint32_t meminfo[SK_MEMINFO_VARS];
        memset( meminfo, 0, sizeof( meminfo ) );
        socklen_t meminfo_bytes = sizeof( meminfo );
        rocketnet_check( getsockopt( fds[i], SOL_SOCKET, SO_MEMINFO, meminfo, &meminfo_bytes ) == 0 );
        drops += meminfo[SK_MEMINFO_DROPS];
    }
    return drops;
}

// the transport's rows reach the SERVER's public counters
// (rocketnet_server_transport_counters copies them from the transport): a
// server on io_uring with the OS keeping more cpus than the machine has, so
// every worker's pin is refused (URING_PIN_REFUSALS, exactly one a queue);
// datagrams that pass the prefilter, banked and never taken by main, counted
// RECEIVE_DROPPED_STOPPED once the transport stops; and datagrams the kernel
// dropped at a queue socket (a socket filter that drops everything, attached
// by the test for a burst and then removed: the kernel counts each in the
// socket's drops, and the next datagram's SO_RXQ_OVFL carries the count),
// URING_RECEIVE_DROPPED_SOCKET

void rocketnet_test_server_uring_rows_reach_the_server()
{
    const int queues = 2;
    const int datagrams = 8;
    const int filtered = 5;

    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 4;
    config.num_io_uring_workers = queues;
    config.num_os_cpus = 200;
    snprintf( config.transport, sizeof( config.transport ), "io_uring" );

    // the suite's server pin, which wins over config.transport, set aside for
    // the create: this case is about io_uring's rows
    struct rocketnet_test_env_guard_t server_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &config );
    rocketnet_test_env_restore( &server_pin_guard );
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "io_uring" ) == 0 );

    // every worker asks to pin and is refused: the row reads one a queue
    uint64_t refusals = 0;
    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        refusals = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_URING_PIN_REFUSALS );
        if ( refusals >= (uint64_t) queues )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( refusals == (uint64_t) queues );

    // datagrams that pass the prefilter (a connection request's size and
    // header) are banked by the workers; the server takes none of them
    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );
    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = rocketnet_server_transport_port( server );

    uint8_t packet[ROCKETNET_CONNECTION_REQUEST_WIRE_BYTES];
    memset( packet, 0x37, sizeof( packet ) );
    uint8_t * at = packet;
    rocketnet_write_prefilter_header( &at, ROCKETNET_CONNECTION_REQUEST_PACKET, config.packet_filter );
    for ( int i = 0; i < datagrams; i++ )
    {
        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    }

    uint64_t received = 0;
    const double wait_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wait_start < 5.0 )
    {
        received = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_URING_PACKETS_RECEIVED );
        if ( received >= (uint64_t) datagrams )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( received == (uint64_t) datagrams );
    rocketnet_check( rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SOCKET ) == 0 );

    // the kernel drops a burst at the queue sockets: a filter that keeps
    // nothing, on every queue socket, until the kernel has counted the whole
    // burst in the sockets' own drops; then removed
    int fds[ROCKETNET_URING_MAX_QUEUES];
    const int num_fds = rocketnet_test_uring_port_sockets( server_address.port, fds, ROCKETNET_URING_MAX_QUEUES );
    rocketnet_check( num_fds == queues );
    const uint64_t drops_before = rocketnet_test_uring_socket_drops( fds, num_fds );

    struct sock_filter keep_nothing = BPF_STMT( BPF_RET | BPF_K, 0 );
    struct sock_fprog program;
    memset( &program, 0, sizeof( program ) );
    program.len = 1;
    program.filter = &keep_nothing;
    for ( int i = 0; i < num_fds; i++ )
    {
        rocketnet_check( setsockopt( fds[i], SOL_SOCKET, SO_ATTACH_FILTER, &program, sizeof( program ) ) == 0 );
    }
    for ( int i = 0; i < filtered; i++ )
    {
        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    }
    const double drop_start = rocketnet_platform_time();
    while ( rocketnet_test_uring_socket_drops( fds, num_fds ) - drops_before < (uint64_t) filtered && rocketnet_platform_time() - drop_start < 5.0 )
    {
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( rocketnet_test_uring_socket_drops( fds, num_fds ) - drops_before == (uint64_t) filtered );
    for ( int i = 0; i < num_fds; i++ )
    {
        int unused = 0;
        rocketnet_check( setsockopt( fds[i], SOL_SOCKET, SO_DETACH_FILTER, &unused, sizeof( unused ) ) == 0 );
    }

    // the next datagram (the same source, so the same queue socket) carries
    // the socket's drop count; the transport counts what is new in it
    rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    uint64_t dropped_socket = 0;
    const double socket_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - socket_start < 5.0 )
    {
        const struct rocketnet_counters_t * now = rocketnet_server_transport_counters( server );
        received = rocketnet_counter_value( now, ROCKETNET_COUNTER_URING_PACKETS_RECEIVED );
        dropped_socket = rocketnet_counter_value( now, ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SOCKET );
        if ( received >= (uint64_t) datagrams + 1 && dropped_socket >= (uint64_t) filtered )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( received == (uint64_t) datagrams + 1 );
    rocketnet_check( dropped_socket == (uint64_t) filtered );

    rocketnet_platform_socket_destroy( client_socket );

    // stopped without an update that takes them: left in the banks, counted
    rocketnet_server_transport_stop( server );
    const double stop_start = rocketnet_platform_time();
    while ( rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED && rocketnet_platform_time() - stop_start < 5.0 )
    {
        rocketnet_platform_sleep( 0.001 );
    }

    const struct rocketnet_counters_t * counters = rocketnet_server_transport_counters( server );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_RECEIVE_DROPPED_STOPPED ) == (uint64_t) datagrams + 1 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_URING_PIN_REFUSALS ) == (uint64_t) queues );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_SOCKET ) == (uint64_t) filtered );
    rn_native_server_transport_stop_and_destroy( server );
}

// the io_uring transport's own buffer step after the shared open
// (rocketnet_socket_buffer_request, then rocketnet_socket_buffer_log): its
// line names the transport and the grant at create, whether the host granted
// the request or not

static std::atomic<int> uring_buffer_lines( 0 );

static void rocketnet_test_uring_buffer_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) level;
    (void) length;
    if ( strstr( message, "io_uring transport: socket receive buffer asked" ) != NULL )
    {
        uring_buffer_lines++;
    }
}

void rocketnet_test_server_uring_buffer_step()
{
    uring_buffer_lines.store( 0 );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );
    rocketnet_log_function( rocketnet_test_uring_buffer_log, NULL );

    rocketnet_address_t address;
    rocketnet_check( rocketnet_address_parse( &address, "127.0.0.1" ) );
    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &address, 2, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );

    rocketnet_log_function( NULL, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );

    // named once for the group (queue 0's grant)
    rocketnet_check( uring_buffer_lines.load() == 1 );

    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

void rocketnet_test_server_uring_send_wrong_family()
{
    // an ipv4 server staged packets to an ipv6 destination its socket cannot
    // name: the worker drops the run without a send, and each packet is one
    // send drop -- counted once, not by both the send module and the worker

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );

    rocketnet_address_t to;
    rocketnet_check( rocketnet_address_parse( &to, "[::1]:40000" ) );

    const int staged = 3;
    for ( int i = 0; i < staged; i++ )
    {
        uint64_t packet_id = 0;
        uint8_t * frame = rocketnet_server_uring_start_packet( uring, &to, &packet_id );
        rocketnet_check( frame );
        memset( frame + ROCKETNET_FRAME_WIRE_OFFSET, (uint8_t) i, 64 );
        rocketnet_server_uring_finish_packet( uring, packet_id, frame, 64 );
    }

    rocketnet_server_uring_send_packets( uring );

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_test_server_uring_wait_sent( uring, (uint64_t) staged, counters );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_PACKETS_SENT] == 0 );
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_SEND_DROPPED] == (uint64_t) staged );

    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

void rocketnet_test_server_uring_receive_rearms_after_no_buffers()
{
    // with one queue, send more datagrams than its provided buffer ring
    // holds at once. The queue's worker banks each and returns its buffer,
    // so the ring runs dry only when the burst outruns the worker; when it
    // does, the multishot ends ENOBUFS and the worker must re-arm it. Every
    // datagram is banked or counted either way, and the wire works after

    rocketnet_address_t bind_address;
    rocketnet_check( rocketnet_address_parse( &bind_address, "127.0.0.1" ) );

    struct rocketnet_server_uring_t * uring = rocketnet_server_uring_create( NULL, &bind_address, 1, ROCKETNET_DEFAULT_MAX_CLIENTS );
    rocketnet_check( uring );

    rocketnet_address_t client_address;
    rocketnet_check( rocketnet_address_parse( &client_address, "127.0.0.1" ) );
    struct rocketnet_platform_socket_t * client_socket = rocketnet_platform_socket_create( NULL, &client_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0.0f,
                                                                                           ROCKETNET_SOCKET_SEND_BUFFER_SIZE, ROCKETNET_SOCKET_RECEIVE_BUFFER_SIZE );
    rocketnet_check( client_socket );

    rocketnet_address_t server_address;
    rocketnet_check( rocketnet_address_parse( &server_address, "127.0.0.1" ) );
    server_address.port = bind_address.port;

    uint64_t counters[ROCKETNET_NUM_COUNTERS];
    rocketnet_server_uring_counters( uring, counters );

    const uint64_t no_buffers_before = counters[ROCKETNET_COUNTER_URING_RECEIVE_NO_BUFFERS];
    const uint64_t overflow_before = counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_OVERFLOW];
    const uint64_t rearms_before = counters[ROCKETNET_COUNTER_URING_RECEIVE_REARMS];

    uint8_t packet[64];

    for ( int i = 0; i < ROCKETNET_URING_RECV_BUFFERS + 64; i++ )
    {
        packet[0] = (uint8_t) i;
        for ( int j = 1; j < (int) sizeof( packet ); j++ )
        {
            packet[j] = (uint8_t) ( i * 7 + j );
        }

        rocketnet_platform_socket_send_packet( client_socket, &server_address, packet, (int) sizeof( packet ) );
    }

    int num_received = 0;
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && num_received < ROCKETNET_URING_RECV_BUFFERS )
    {
        rocketnet_server_uring_receive_packets( uring );
        num_received += rocketnet_server_uring_process_packets( uring )->num_packets;
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( num_received >= ROCKETNET_URING_RECV_BUFFERS );

    // a ring that ran dry ended the multishot ENOBUFS (RECEIVE_NO_BUFFERS)
    // and the worker armed it again (RECEIVE_REARMS); neither is required,
    // since the worker may keep up with the burst

    rocketnet_server_uring_counters( uring, counters );
    if ( counters[ROCKETNET_COUNTER_URING_RECEIVE_NO_BUFFERS] > no_buffers_before )
    {
        rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_REARMS] > rearms_before );
    }
    rocketnet_check( counters[ROCKETNET_COUNTER_URING_RECEIVE_DROPPED_OVERFLOW] >= overflow_before );

    // the re-armed multishot receives the next datagram byte-exact

    uint8_t tag[64];
    memset( tag, 0xCD, sizeof( tag ) );
    rocketnet_platform_socket_send_packet( client_socket, &server_address, tag, (int) sizeof( tag ) );

    bool recovered = false;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 && !recovered )
    {
        rocketnet_server_uring_receive_packets( uring );

        struct rocketnet_server_socket_process_packets_t * received = rocketnet_server_uring_process_packets( uring );
        for ( int i = 0; i < received->num_packets; i++ )
        {
            if ( received->packet_bytes[i] == (int) sizeof( tag ) && memcmp( received->packet_data[i], tag, sizeof( tag ) ) == 0 )
            {
                recovered = true;
            }
        }

        if ( !recovered )
        {
            rocketnet_platform_sleep( 0.001 );
        }
    }

    rocketnet_check( recovered );

    rocketnet_platform_socket_destroy( client_socket );
    rn_native_backend_stop_and_destroy( uring, rocketnet_server_uring_stop, rocketnet_server_uring_stopped, rocketnet_server_uring_destroy );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

void rocketnet_test_transport_acked_unfragmented_was_in_exactly_one_batch()
{
    // P2 (standard/MESSAGES.md m1.4) over real loopback: for a payload
    // (type 5), an acked packet id means the payload
    // was in exactly one delivered batch at the receiver. Both directions, ten
    // thousand payloads each way. The payload body carries its sender
    // sequence, the acked id is joined back to that sequence, and every
    // acked id's payload must have been delivered exactly once -- with an id
    // whose payload never arrived never acked. Mutation that must bite:
    // ack a payload id without it entering the batch (or enter it twice);
    // the acked-implies-delivered-exactly-once check below goes red.

    const int total = 10000;

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, 0xA2A2ULL, rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_client_transport_send_packets( client );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    const int client_index = rocketnet_client_transport_client_index( client );

    uint8_t * client_delivered = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * client_acked = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * server_delivered = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    uint8_t * server_acked = (uint8_t *) rocketnet_malloc( NULL, (size_t) ( total + 1 ) );
    rocketnet_check( client_delivered && client_acked && server_delivered && server_acked );
    memset( client_delivered, 0, (size_t) ( total + 1 ) );
    memset( client_acked, 0, (size_t) ( total + 1 ) );
    memset( server_delivered, 0, (size_t) ( total + 1 ) );
    memset( server_acked, 0, (size_t) ( total + 1 ) );

    std::unordered_map<uint64_t, int> client_id_to_sequence;
    std::unordered_map<uint64_t, int> server_id_to_sequence;
    client_id_to_sequence.reserve( total * 2 );
    server_id_to_sequence.reserve( total * 2 );

    int sent_client = 0, sent_server = 0, acked_client = 0, acked_server = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 90.0 && ( sent_client < total || sent_server < total ) )
    {
        if ( sent_client < total )
        {
            struct rocketnet_packet_context_t ctx;
            uint8_t * frame = rocketnet_client_transport_start_packet( client, 32, &ctx );
            if ( frame )
            {
                const int sequence = sent_client + 1;
                memcpy( frame, &sequence, sizeof( sequence ) );
                if ( rocketnet_client_transport_finish_packet( client, &ctx, sizeof( sequence ) ) > 0 )
                {
                    client_id_to_sequence[ctx.packet_id] = sequence;
                    sent_client++;
                }
            }
        }

        if ( sent_server < total )
        {
            struct rocketnet_packet_context_t ctx;
            uint8_t * frame = rocketnet_server_transport_start_packet( server, client_index, 32, &ctx );
            if ( frame )
            {
                const int sequence = sent_server + 1;
                memcpy( frame, &sequence, sizeof( sequence ) );
                if ( rocketnet_server_transport_finish_packet( server, &ctx, sizeof( sequence ) ) > 0 )
                {
                    server_id_to_sequence[ctx.packet_id] = sequence;
                    sent_server++;
                }
            }
        }

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_client_transport_send_packets( client );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );

        for ( int i = 0; i < rocketnet_client_transport_num_payloads( client ); i++ )
        {
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_client_transport_payload( client, i, &payload_bytes );
            if ( payload && payload_bytes == (int) sizeof( int ) )
            {
                int sequence = 0;
                memcpy( &sequence, payload, sizeof( sequence ) );
                if ( sequence >= 1 && sequence <= total )
                {
                    server_delivered[sequence]++;
                }
            }
        }

        for ( int i = 0; i < rocketnet_server_transport_num_payloads( server ); i++ )
        {
            int payload_client_index = -1;
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            if ( payload && payload_bytes == (int) sizeof( int ) && payload_client_index == client_index )
            {
                int sequence = 0;
                memcpy( &sequence, payload, sizeof( sequence ) );
                if ( sequence >= 1 && sequence <= total )
                {
                    client_delivered[sequence]++;
                }
            }
        }

        {
            const uint64_t * ids = NULL;
            const int num_acked = rocketnet_client_transport_acked_packets( client, &ids );
            for ( int i = 0; i < num_acked; i++ )
            {
                std::unordered_map<uint64_t, int>::const_iterator it = client_id_to_sequence.find( ids[i] );
                if ( it != client_id_to_sequence.end() && !client_acked[it->second] )
                {
                    client_acked[it->second] = 1;
                    acked_client++;
                }
            }
        }

        {
            const int * client_indices = NULL;
            const uint64_t * ids = NULL;
            const int num_acked = rocketnet_server_transport_acked_packets( server, &client_indices, &ids );
            for ( int i = 0; i < num_acked; i++ )
            {
                if ( client_indices[i] != client_index )
                {
                    continue;
                }
                std::unordered_map<uint64_t, int>::const_iterator it = server_id_to_sequence.find( ids[i] );
                if ( it != server_id_to_sequence.end() && !server_acked[it->second] )
                {
                    server_acked[it->second] = 1;
                    acked_server++;
                }
            }
        }

        rocketnet_platform_sleep( 0.0005 );
    }

    for ( int sequence = 1; sequence <= total; sequence++ )
    {
        if ( client_acked[sequence] )
        {
            rocketnet_check( client_delivered[sequence] == 1 );
        }

        if ( server_acked[sequence] )
        {
            rocketnet_check( server_delivered[sequence] == 1 );
        }

        if ( client_delivered[sequence] == 0 )
        {
            rocketnet_check( !client_acked[sequence] );
        }

        if ( server_delivered[sequence] == 0 )
        {
            rocketnet_check( !server_acked[sequence] );
        }
    }

    rocketnet_check( acked_client > 0 );
    rocketnet_check( acked_server > 0 );

    rocketnet_free( NULL, client_delivered );
    rocketnet_free( NULL, client_acked );
    rocketnet_free( NULL, server_delivered );
    rocketnet_free( NULL, server_acked );
    // the send loop retries a start the full ring refused, so SEND_RING_FULL
    // is the loop's own back-pressure, not a fault
    rocketnet_client_transport_disconnect( client );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( client, ROCKETNET_COUNTER_SEND_RING_FULL );
    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER_EXCEPT( server, ROCKETNET_COUNTER_SEND_RING_FULL );
}

// P6 (standard/MESSAGES.md m1.4): a reply to a packet this end opened in
// update j is first opened by this end in update j+1 or later. Each pass is
// one update and mirrors the transport's phase order: the client's update
// swaps receive buffers and takes the batch fixed at the start of the update,
// then the update opens its request, then the server's update takes its batch
// and answers. The pass in which the client first opens the answer must be
// strictly later than the pass that opened the request.
//
// Two cases run this body. test_transport_reply_opens_a_later_update runs it
// over the transport the suite selects (real sockets unless a pin names
// loopback): it shows that every request and its answer get through the real
// path, with the loss gate, and that no answer is seen before the update after
// its request. It does NOT prove the phase order: over a socket the answer
// almost never reaches the client before its next update in any order, so the
// mutation below passed 50 of 50 runs there (studio, 2026-11-14).
//
// test_transport_reply_opens_a_later_update_in_process is the proof. Both ends
// pin the loopback transport (in memory, no socket) and the client is step
// driven, so a pass's sends are in the other end's queue before the next call
// on it: the request reaches the server in the pass that opened it, and the
// answer is waiting for the client's next update. The single mutation that
// must bite (applied to the bench copy, never committed): move the client's
// update + payload-drain block below to after the server's answer block. The
// answer then lands in the same pass, reply_seen equals request_opened, and
// the strictly-later check at the bottom goes red on every run. The
// transport-side rule this pins is the client receive handoff
// (sdk/rocketnet_client_transport.cpp (rocketnet_client_legacy_commit), and
// rocketnet_client_update_expose_legacy_receive).

static void rocketnet_test_reply_opens( const char * name, bool in_process )
{
    const int rounds = 200;

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    // the in-process case pins both ends itself, so a suite pin must not reach it
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_save( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_save( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );
    if ( in_process )
    {
        unsetenv( "ROCKETNET_SERVER_TRANSPORT" );
        unsetenv( "ROCKETNET_CLIENT_TRANSPORT" );
        snprintf( server_config.transport, sizeof( server_config.transport ), "loopback" );
        snprintf( client_config.transport, sizeof( client_config.transport ), "loopback" );
        client_config.step_driven = true;
    }

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, "127.0.0.1", &server_config );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( server ) );

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, 0xB6B6ULL, rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, token, &client_config, rocketnet_platform_time() );
    rocketnet_check( client );

    if ( in_process )
    {
        rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "loopback" ) == 0 );
        rocketnet_check( strcmp( rocketnet_client_transport_io_name( client ), "loopback" ) == 0 );
    }

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_client_transport_send_packets( client );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );

    const int client_index = rocketnet_client_transport_client_index( client );

    std::unordered_map<int, int> request_opened_update;
    std::unordered_map<int, int> reply_seen_update;

    int sent = 0;
    int observed = 0;

    // Each request and each answer is one datagram over a real socket unless
    // a pin names loopback, and loopback can drop one (tests/kernel_drops.h).
    //
    // The passes run in rounds. Each round has the budget the case always had,
    // rounds * 60 passes, and also at most round_seconds of wall clock: the
    // slowest whole 12000-pass run recorded on a loaded macOS runner took
    // 9.8 s (PR #1124's CI, 2026-11-13). The 1.5x headroom over that is a
    // guess. A reply later than its round's budget is missing, as before:
    // progress does not extend a round.
    //
    // At the end of a round with requests missing, the case fails by name
    // when the client is no longer connected, or when requests the gate
    // already admitted could not all be opened again. Otherwise it asks the
    // loss gate, and the missing requests are opened again, one per pass like
    // the first sends, only when the gate's count covers them. That count is
    // the kernel's count of lost datagrams since the case began:
    // - macOS: the datagrams this process's own sockets sent that none of them
    //   received, and at most the loopback interface's drops: each alone could
    //   cover a datagram the library lost or misaddressed.
    // - Linux: the drops of this process's own sockets.
    // - Elsewhere: nothing, and the gate refuses every resend.
    //
    // The gate admits at most ROCKETNET_LOSS_GATE_RESENDS resends. The case
    // therefore ends, red by name or green, within (1 + resends) rounds:
    // 48000 passes and 60 s, inside the runner's 120 s case limit. A request
    // opened again records its new update, so the strictly-later check holds
    // the answer against the open it answers.

    const int round_passes = rounds * 60;
    const double round_seconds = 15.0;

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, name );
    std::vector<int> reopen;
    int round_start_update = 1;
    double round_start_time = rocketnet_platform_time();

    for ( int update = 1; observed < rounds; update++ )
    {
        if ( update - round_start_update >= round_passes || rocketnet_platform_time() - round_start_time >= round_seconds )
        {
            const int state = rocketnet_client_transport_state( client );
            printf( "%s: round %d ended (%s) after %d passes, %.3f s: %d sent, %d answered, %d admitted still unopened, client state %d\n", name,
                    gate.resends + 1, update - round_start_update >= round_passes ? "pass budget" : "time budget", update - round_start_update,
                    rocketnet_platform_time() - round_start_time, sent, observed, (int) reopen.size(), state );
            fflush( stdout );
            rocketnet_check( state == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
            rocketnet_check( sent == rounds );
            rocketnet_check( reopen.empty() );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, rounds - observed ) );
            for ( int request = 1; request <= rounds; request++ )
            {
                if ( reply_seen_update.find( request ) == reply_seen_update.end() )
                {
                    reopen.push_back( request );
                }
            }
            round_start_update = update;
            round_start_time = rocketnet_platform_time();
        }

        // the client's update for this pass: swap the receive buffers and take
        // the batch fixed at the start of the update, before this update opens
        // anything. the client records the update each reply is first opened
        // in. THIS BLOCK is the phase-P6 boundary; the mutation moves it after
        // the server's answer block below.

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_client_transport_send_packets( client );
        for ( int i = 0; i < rocketnet_client_transport_num_payloads( client ); i++ )
        {
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_client_transport_payload( client, i, &payload_bytes );
            if ( payload && payload_bytes == (int) sizeof( int ) )
            {
                int request = 0;
                memcpy( &request, payload, sizeof( request ) );
                if ( request >= 1 && request <= rounds && reply_seen_update.find( request ) == reply_seen_update.end() )
                {
                    reply_seen_update[request] = update;
                    observed++;
                }
            }
        }

        // now this pass's send: the client opens the next request, in this
        // update. the server answers it in the server phase below, and that
        // answer cannot reach this pass's batch (already drained above).

        if ( sent < rounds )
        {
            struct rocketnet_packet_context_t ctx;
            uint8_t * frame = rocketnet_client_transport_start_packet( client, 32, &ctx );
            if ( frame )
            {
                const int request = sent + 1;
                memcpy( frame, &request, sizeof( request ) );
                if ( rocketnet_client_transport_finish_packet( client, &ctx, sizeof( request ) ) > 0 )
                {
                    request_opened_update[request] = update;
                    sent++;
                    rocketnet_client_transport_send_packets( client );
                }
            }
        }
        else
        {
            // a request answered since it was queued again is not opened again

            while ( !reopen.empty() && reply_seen_update.find( reopen.back() ) != reply_seen_update.end() )
            {
                reopen.pop_back();
            }

            if ( !reopen.empty() )
            {
                struct rocketnet_packet_context_t ctx;
                uint8_t * frame = rocketnet_client_transport_start_packet( client, 32, &ctx );
                if ( frame )
                {
                    const int request = reopen.back();
                    memcpy( frame, &request, sizeof( request ) );
                    if ( rocketnet_client_transport_finish_packet( client, &ctx, sizeof( request ) ) > 0 )
                    {
                        request_opened_update[request] = update;
                        reopen.pop_back();
                        rocketnet_client_transport_send_packets( client );
                    }
                }
            }
        }

        // the server's update for this pass: take its batch and answer. the
        // request opened above has arrived, so the server answers it here; the
        // client's batched pass above cannot see the answer, which reaches the
        // client for a later update.

        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        for ( int i = 0; i < rocketnet_server_transport_num_payloads( server ); i++ )
        {
            int payload_client_index = -1;
            int payload_bytes = 0;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            if ( payload && payload_bytes == (int) sizeof( int ) && payload_client_index == client_index )
            {
                int request = 0;
                memcpy( &request, payload, sizeof( request ) );
                if ( request >= 1 && request <= rounds )
                {
                    struct rocketnet_packet_context_t ctx;
                    uint8_t * frame = rocketnet_server_transport_start_packet( server, client_index, 32, &ctx );
                    if ( frame )
                    {
                        memcpy( frame, &request, sizeof( request ) );
                        if ( rocketnet_server_transport_finish_packet( server, &ctx, sizeof( request ) ) > 0 )
                        {
                            rocketnet_server_transport_send_packets( server );
                        }
                    }
                }
            }
        }

        if ( !in_process )
        {
            rocketnet_platform_sleep( 0.0002 );
        }
    }

    for ( int request = 1; request <= rounds; request++ )
    {
        rocketnet_check( reply_seen_update.find( request ) != reply_seen_update.end() );
        rocketnet_check( reply_seen_update[request] > request_opened_update[request] );
        if ( in_process )
        {
            // in memory and step driven the boundary is exact: the answer is
            // opened in the very next update, never later
            rocketnet_check( reply_seen_update[request] == request_opened_update[request] + 1 );
        }
    }

    rocketnet_client_transport_disconnect( client );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_transport_reply_opens_a_later_update()
{
    rocketnet_test_reply_opens( __func__, false );
}

#if ROCKETNET_DEV
void rocketnet_test_transport_reply_opens_a_later_update_in_process()
{
    rocketnet_test_reply_opens( __func__, true );
}
#endif // #if ROCKETNET_DEV

// The message objects over real sockets: a message server and a message
// client through loopback, through the C API alone. The game clock starts at
// T=1000.0, never 0.0, and the first update of each object is at exactly
// 1000.0: a time field left at a zero seed shows up as a handshake timeout or
// an expired token here instead of passing by accident. Real clocks and a real
// socket, so this case lives in the functional tier.

void rocketnet_test_message_objects_loopback_from_t1000()
{
    const double game_start = 1000.0;

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 2;
    rocketnet_test_loopback_hub_clients( server_config.max_clients );
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_message_server_t * server = rocketnet_message_server_create( NULL, "127.0.0.1", &server_config, NULL, NULL, 0, 0 );
    rocketnet_check( server );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "127.0.0.1:%d", rocketnet_server_transport_port( rocketnet_message_server_transport( server ) ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_message_client_t * client = rocketnet_message_client_create( NULL, connect_token, &client_config, NULL, NULL, 0, 0 );
    rocketnet_check( client );

    // the game's clock: 1000.0 at the first update, then real seconds on top

    const double wall_start = rocketnet_platform_time();
    double now = game_start;

    // the first updates, both at exactly T=1000.0

    rocketnet_check( rocketnet_message_server_update( server, now ) == ROCKETNET_UPDATE_OK );
    rocketnet_check( rocketnet_message_client_update( client, now ) == ROCKETNET_UPDATE_OK );
    rocketnet_check( rocketnet_message_client_state( client ) > ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED );
    rocketnet_message_client_send_packets( client );
    rocketnet_message_server_send_packets( server );

    // connect, bounded by the wall clock

    while ( rocketnet_platform_time() - wall_start < 5.0 )
    {
        rocketnet_platform_sleep( 0.001 );
        now = game_start + ( rocketnet_platform_time() - wall_start );
        rocketnet_check( rocketnet_message_client_update( client, now ) == ROCKETNET_UPDATE_OK );
        rocketnet_check( rocketnet_message_server_update( server, now ) == ROCKETNET_UPDATE_OK );
        rocketnet_message_client_send_packets( client );
        rocketnet_message_server_send_packets( server );
        if ( rocketnet_message_client_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_message_server_client_connected( server, 0 ) )
        {
            break;
        }
        if ( rocketnet_message_client_state( client ) <= ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED )
        {
            break;
        }
    }

    rocketnet_check( rocketnet_message_client_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_message_server_client_connected( server, 0 ) );
    rocketnet_check( now >= game_start );

    // reliable ordered both ways, written in place through start and finish,
    // and one unreliable message each way per round until one lands

    const int num_reliable = 20;
    int client_sent = 0;
    int server_sent = 0;
    int server_got = 0;
    int client_got = 0;
    int server_got_unreliable = 0;
    int client_got_unreliable = 0;

    const double send_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - send_start < 5.0 )
    {
        if ( client_sent < num_reliable )
        {
            uint8_t * p = rocketnet_message_client_start( client, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 8 );
            rocketnet_check( p );

            for ( int i = 0; i < 8; i++ )
            {
                p[i] = (uint8_t) ( client_sent + i );
            }

            rocketnet_check( rocketnet_message_client_finish( client, 8 ) != 0 );
            client_sent++;
        }

        if ( server_sent < num_reliable )
        {
            uint8_t * p = rocketnet_message_server_start( server, 0, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 8 );
            rocketnet_check( p );

            for ( int i = 0; i < 8; i++ )
            {
                p[i] = (uint8_t) ( 100 + server_sent + i );
            }

            rocketnet_check( rocketnet_message_server_finish( server, 0, 8 ) != 0 );
            server_sent++;
        }

        if ( server_got_unreliable == 0 )
        {
            const uint8_t ping[4] = { 'p', 'i', 'n', 'g' };
            rocketnet_check( rocketnet_message_client_send( client, 0, ROCKETNET_RELIABILITY_UNRELIABLE, ping, 4 ) != 0 );
        }

        if ( client_got_unreliable == 0 )
        {
            const uint8_t pong[4] = { 'p', 'o', 'n', 'g' };
            rocketnet_check( rocketnet_message_server_send( server, 0, 0, ROCKETNET_RELIABILITY_UNRELIABLE, pong, 4 ) != 0 );
        }

        rocketnet_message_client_send_packets( client );
        rocketnet_message_server_send_packets( server );

        rocketnet_platform_sleep( 0.001 );
        now = game_start + ( rocketnet_platform_time() - wall_start );
        rocketnet_check( rocketnet_message_client_update( client, now ) == ROCKETNET_UPDATE_OK );
        rocketnet_check( rocketnet_message_server_update( server, now ) == ROCKETNET_UPDATE_OK );

        const uint8_t * data = NULL;
        int bytes = 0;
        while ( rocketnet_message_server_receive( server, NULL, NULL, &data, &bytes ) )
        {
            if ( bytes == 4 )
            {
                rocketnet_check( memcmp( data, "ping", 4 ) == 0 );
                server_got_unreliable++;
            }
            else
            {
                rocketnet_check( bytes == 8 );
                for ( int i = 0; i < 8; i++ )
                {
                    rocketnet_check( data[i] == (uint8_t) ( server_got + i ) );          // in order, intact
                }
                server_got++;
            }

            rocketnet_message_server_release( server, data );
        }

        while ( rocketnet_message_client_receive( client, NULL, &data, &bytes ) )
        {
            if ( bytes == 4 )
            {
                rocketnet_check( memcmp( data, "pong", 4 ) == 0 );
                client_got_unreliable++;
            }
            else
            {
                rocketnet_check( bytes == 8 );

                for ( int i = 0; i < 8; i++ )
                {
                    rocketnet_check( data[i] == (uint8_t) ( 100 + client_got + i ) );
                }

                client_got++;
            }

            rocketnet_message_client_release( client, data );
        }

        if ( server_got == num_reliable && client_got == num_reliable && server_got_unreliable > 0 && client_got_unreliable > 0 )
        {
            break;
        }
    }

    rocketnet_check( server_got == num_reliable );
    rocketnet_check( client_got == num_reliable );
    rocketnet_check( server_got_unreliable > 0 );
    rocketnet_check( client_got_unreliable > 0 );
    rocketnet_check( rocketnet_message_client_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_message_client_disconnect_reason( client ) == ROCKETNET_DISCONNECT_REASON_NONE );
    rocketnet_check( rocketnet_message_server_disconnect_reason( server, 0 ) == ROCKETNET_DISCONNECT_REASON_NONE );

    // the deliberate disconnect crosses the wire and the server's slot empties:
    // at once when the burst arrives, and by the server's timeout plus the
    // update margin when every copy of it is lost, which UDP allows
    // (rocketnet_functional_slot_free_seconds)

    rocketnet_client_transport_disconnect( rocketnet_message_client_transport( client ) );

    const double slot_free_seconds = rocketnet_functional_slot_free_seconds( &server_config );
    const double disconnect_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - disconnect_start < slot_free_seconds )
    {
        rocketnet_platform_sleep( 0.001 );
        now = game_start + ( rocketnet_platform_time() - wall_start );

        // the client keeps updating while the server waits: a disconnect burst whose
        // hand-off found the other send ring busy is deferred and goes out on
        // the client's next update (sdk/rocketnet_client_transport.cpp
        // rocketnet_client_transport_disconnect and _fill_destination), not before

        rocketnet_client_transport_update( rocketnet_message_client_transport( client ), now );

        // a message still in flight when the send loop ended (an unreliable
        // ping sent in the round whose first copy already landed) can be
        // delivered here; the message server requires every delivered
        // message to be received before its next update, so drain them

        const uint8_t * late = NULL;
        int late_bytes = 0;
        while ( rocketnet_message_server_receive( server, NULL, NULL, &late, &late_bytes ) )
        {
            rocketnet_message_server_release( server, late );
        }

        rocketnet_check( rocketnet_message_server_update( server, now ) == ROCKETNET_UPDATE_OK );
        if ( !rocketnet_message_server_client_connected( server, 0 ) )
        {
            break;
        }
    }

    rocketnet_check( !rocketnet_message_server_client_connected( server, 0 ) );

    // CLIENT_DISCONNECTED when the burst arrived; TIMED_OUT is allowed only
    // because over UDP every disconnect packet can be lost. Any other reason
    // still fails. The exact CLIENT_DISCONNECTED is checked on the lossless
    // loopback transport (tests/test_unit_connection_reset.cpp,
    // test_message_server_reads_client_disconnected).

    const int end_reason = rocketnet_message_server_disconnect_reason( server, 0 );
    if ( end_reason != ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED )
    {
        printf( "%s: the server's slot ended with reason %d after the client's disconnect\n", __func__, end_reason );
    }
    rocketnet_check( end_reason == ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED ||
                     end_reason == ROCKETNET_DISCONNECT_REASON_TIMED_OUT );

    rn_native_message_client_stop_and_destroy( client );

    struct rocketnet_server_transport_t * server_transport = rocketnet_message_server_transport( server );
    rocketnet_server_transport_stop( server_transport );

    const double stop_start = rocketnet_platform_time();

    while ( rocketnet_server_transport_state( server_transport ) != ROCKETNET_SERVER_TRANSPORT_STOPPED &&
            rocketnet_platform_time() - stop_start < 5.0 )
    {
        rocketnet_platform_sleep( 0.001 );
        now = game_start + ( rocketnet_platform_time() - wall_start );
        rocketnet_message_server_update( server, now );
    }

    rocketnet_check( rocketnet_server_transport_state( server_transport ) == ROCKETNET_SERVER_TRANSPORT_STOPPED );
    rn_native_message_server_stop_and_destroy( server );
}

// The same event-only wake contract on each native implementation: an unset
// wake times out, set-before-wait is retained and consumed once, a second set
// after consumption wakes again, and invalid socket-read waits neither block
// nor consume the pending signal.

#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
static void rocketnet_test_platform_wake_event_only_set_thread( rocketnet_platform_thread_t *, void * arg )
{
    rocketnet_platform_sleep( 0.01 );
    rocketnet_platform_wake_set( (rocketnet_platform_wake_t *) arg );
}

void rocketnet_test_platform_wake_event_only()
{
    rocketnet_platform_wake_t * wake = rocketnet_platform_wake_create( NULL, NULL );
    rocketnet_check( wake );
    rocketnet_check( rocketnet_platform_wake_allocation_bytes() > 0 );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.01 ) );

    rocketnet_platform_wake_set( wake );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.01 ) );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    rocketnet_platform_wake_set( wake );
    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    rocketnet_platform_thread_t * thread = rocketnet_platform_thread_create( NULL, rocketnet_test_platform_wake_event_only_set_thread, wake );
    rocketnet_check( thread );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 2.0 ) );
    rocketnet_platform_thread_join( thread );
    rocketnet_platform_thread_destroy( thread );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_platform_wake_destroy( wake );
}
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )

// The level-triggered wake beside a real socket on Linux: the eventfd is set
// and consumed, a socket's readiness is seen only when readable is true, and
// with readable false a full receive buffer waits on the wake alone
// (docs/CLIENT-IO.md "The wake"; proofs/tla/RNClientIo.tla's IoWait and IoWake). A
// real socket and a real eventfd, so this case lives in the functional tier.

void rocketnet_test_platform_wake_linux_wakes_and_reads()
{
    // a non-blocking socket on 127.0.0.1 port 0

    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( socket );

    // socket-backed wake creation still succeeds

    rocketnet_platform_wake_t * wake = rocketnet_platform_wake_create( NULL, socket );
    rocketnet_check( wake );

    // wait(true, 0) is false: no wake set and nothing readable

    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // set, then wait(true, 1.0) is true and the next wait(true, 0) is false

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 1.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // set twice, one wait(true, 0) true then false

    rocketnet_platform_wake_set( wake );
    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // send a datagram from a second socket to the first

    rocketnet_address_t sender_bind;
    rocketnet_address_parse( &sender_bind, "127.0.0.1" );

    rocketnet_platform_socket_t * sender = rocketnet_platform_socket_create( NULL, &sender_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( sender );

    uint8_t packet[8];
    memset( packet, 0xAB, sizeof( packet ) );
    rocketnet_platform_socket_send_packet( sender, &bind_address, packet, sizeof( packet ) );

    // the socket is readable now, so wait(true, 1.0) is true

    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 1.0 ) );

    // with that datagram still unread, wait(false, 0) is false (socket ignored)

    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    // then set and wait(false, 0) is true

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    rocketnet_platform_wake_destroy( wake );
    rocketnet_platform_socket_destroy( socket );
    rocketnet_platform_socket_destroy( sender );
}

// The Linux client's mmsg batch send/receive (#client-io-linux-mmsg): two
// rocketnet_sleep sleeps the whole interval when signals arrive during it:
// a SIGALRM handler installed without SA_RESTART, fired every 5 ms by a
// repeating timer, cuts each underlying sleep call short, and the platform
// sleep goes back to sleep for the rest. Real time and real signals, so this
// case lives in the functional tier.

#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

#include <signal.h>
#include <sys/time.h>

static volatile sig_atomic_t rocketnet_test_sleep_signals = 0;

static void rocketnet_test_sleep_signal_handler( int )
{
    rocketnet_test_sleep_signals = rocketnet_test_sleep_signals + 1;
}

static double rocketnet_test_sleep_monotonic()
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (double) ts.tv_sec + (double) ts.tv_nsec / 1000000000.0;
}

void rocketnet_test_sleep_resumes_after_signal()
{
    struct sigaction action;
    memset( &action, 0, sizeof( action ) );
    action.sa_handler = rocketnet_test_sleep_signal_handler;
    sigemptyset( &action.sa_mask );
    action.sa_flags = 0;
    rocketnet_check( sigaction( SIGALRM, &action, NULL ) == 0 );

    struct itimerval timer;
    timer.it_interval.tv_sec = 0;
    timer.it_interval.tv_usec = 5000;
    timer.it_value.tv_sec = 0;
    timer.it_value.tv_usec = 5000;
    rocketnet_test_sleep_signals = 0;
    rocketnet_check( setitimer( ITIMER_REAL, &timer, NULL ) == 0 );

    const double start = rocketnet_test_sleep_monotonic();
    rocketnet_sleep( 0.2 );
    const double elapsed = rocketnet_test_sleep_monotonic() - start;

    // SIGALRM is ignored before the timer goes off and stays ignored for the
    // rest of the process, never restored. On macOS a timer expiry can still
    // raise SIGALRM after setitimer( off ) returns (for any thread, the
    // suite's watchdog included). Under the default action that ends the
    // process: "signal 14" in CI 43349573416, 12 of 800 runs on the studio;
    // ignoring and then restoring still left 4 of 800. Left caught, a late one
    // cuts the next case's kevent wait short (EINTR): CI 43353232146,
    // test_platform_wake_apple_wakes_and_reads. Ignoring discards one already
    // pending and drops any raised later, so it interrupts no call. Nothing
    // else in the suite uses SIGALRM.

    struct sigaction ignore;
    memset( &ignore, 0, sizeof( ignore ) );
    ignore.sa_handler = SIG_IGN;
    sigemptyset( &ignore.sa_mask );
    ignore.sa_flags = 0;
    rocketnet_check( sigaction( SIGALRM, &ignore, NULL ) == 0 );

    struct itimerval off;
    memset( &off, 0, sizeof( off ) );
    rocketnet_check( setitimer( ITIMER_REAL, &off, NULL ) == 0 );

    printf( "  slept %.3f seconds through %d signals\n", elapsed, (int) rocketnet_test_sleep_signals );
    fflush( stdout );

    rocketnet_check( rocketnet_test_sleep_signals > 0 );
    rocketnet_check( elapsed >= 0.2 );
}

#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

// loopback sockets, 100 datagrams of distinct sizes 20..119 in one
// send_packets_mmsg call, receive_packets_mmsg with max 64 returning them
// in order over two calls byte-exact with the sender's address, and an
// empty socket returning 0. A real socket pair, so this case lives in the
// functional tier.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

void rocketnet_test_client_io_linux_mmsg_batch_round_trip()
{
    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );

    rocketnet_platform_socket_t * receiver = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( receiver );

    rocketnet_address_t sender_bind;
    rocketnet_address_parse( &sender_bind, "127.0.0.1" );

    rocketnet_platform_socket_t * sender = rocketnet_platform_socket_create( NULL, &sender_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( sender );

    const int num_packets = 100;
    const int stride = 256;
    static uint8_t send_data[100][128];
    static uint8_t receive_data[100][stride];
    static rocketnet_address_t from[100];
    static int packet_bytes[100];

    struct rocketnet_platform_send_t sends[100];

    for ( int i = 0; i < num_packets; i++ )
    {
        const int bytes = 20 + i;
        for ( int j = 0; j < bytes; j++ )
        {
            send_data[i][j] = (uint8_t) ( i + j );
        }

        sends[i].to = &bind_address;
        sends[i].packet_data = send_data[i];
        sends[i].packet_bytes = bytes;
    }

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "test_client_io_linux_mmsg_batch_round_trip" );

    rocketnet_platform_socket_send_packets_mmsg( sender, sends, num_packets );

    // loopback can drop one of the hundred (tests/kernel_drops.h): what is
    // still missing at the deadline is sent again through the mmsg send only
    // when the kernel counted that many receive drops; otherwise the loss is
    // the mmsg path's and fails here. Each datagram is known by its length
    // (20 + index) and its bytes, and must arrive exactly once.

    bool seen[100] = {};
    int received = 0;
    double wait = 5.0;
    double start_time = rocketnet_platform_time();
    while ( received < num_packets )
    {
        if ( rocketnet_platform_time() - start_time >= wait )
        {
            printf( "test_client_io_linux_mmsg_batch_round_trip: received %d of %d\n", received, num_packets );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, num_packets - received ) );
            struct rocketnet_platform_send_t missing[100];
            int num_missing = 0;
            for ( int i = 0; i < num_packets; i++ )
            {
                if ( !seen[i] )
                {
                    missing[num_missing++] = sends[i];
                }
            }
            rocketnet_platform_socket_send_packets_mmsg( sender, missing, num_missing );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start_time = rocketnet_platform_time();
        }

        const int capacity = num_packets - received < 64 ? num_packets - received : 64;
        const int got = rocketnet_platform_socket_receive_packets_mmsg( receiver, from + received, receive_data[received], stride, packet_bytes + received, capacity );
        if ( got == 0 )
        {
            rocketnet_platform_sleep( 0.001 );
        }

        for ( int k = received; k < received + got; k++ )
        {
            rocketnet_check( rocketnet_address_equal( &from[k], &sender_bind ) );

            const int index = packet_bytes[k] - 20;
            rocketnet_check( index >= 0 && index < num_packets );
            rocketnet_check( !seen[index] );
            seen[index] = true;
            for ( int j = 0; j < packet_bytes[k]; j++ )
            {
                rocketnet_check( receive_data[k][j] == (uint8_t) ( index + j ) );
            }
        }

        received += got;
    }

    rocketnet_check( received == num_packets );

    rocketnet_check( rocketnet_platform_socket_receive_packets_mmsg( receiver, from, receive_data[0], stride, packet_bytes, 64 ) == 0 );

    // One recvmmsg result with a truncated datagram, a zero-length one and a
    // kept one exercises chunk indexing, the oversize report (true size, the
    // stored prefix) and rejection compaction. The zero-length datagram goes
    // by a raw sendto: the mmsg send path carries positive-size payloads only.

    uint8_t truncated_data[16];
    memset( truncated_data, 'T', sizeof( truncated_data ) );

    uint8_t kept_data[2] = { 0xA1, 0xB2 };

    sockaddr_in zero_length_to;
    rocketnet_platform_address_to_sockaddr_in( &bind_address, &zero_length_to );

    const char zero_length_byte = 0;
    rocketnet_check( sendto( sender->handle, &zero_length_byte, 0, 0, (sockaddr *) &zero_length_to, sizeof( zero_length_to ) ) == 0 );

    struct rocketnet_platform_send_t compact_sends[2];
    compact_sends[0].to = &bind_address;
    compact_sends[0].packet_data = truncated_data;
    compact_sends[0].packet_bytes = sizeof( truncated_data );
    compact_sends[1].to = &bind_address;
    compact_sends[1].packet_data = &kept_data[1];
    compact_sends[1].packet_bytes = 1;
    rocketnet_platform_socket_send_packets_mmsg( sender, compact_sends, 2 );
    rocketnet_platform_sleep( 0.01 );

    uint8_t compact_receive_data[3][8];
    rocketnet_address_t compact_from[3];
    int compact_bytes[3];
    const int compact_received = rocketnet_platform_socket_receive_packets_mmsg( receiver, compact_from, compact_receive_data[0], sizeof( compact_receive_data[0] ), compact_bytes, 3 );
    rocketnet_check( compact_received == 2 );
    rocketnet_check( rocketnet_address_equal( &compact_from[0], &sender_bind ) && compact_bytes[0] == (int) sizeof( truncated_data ) );
    for ( int j = 0; j < (int) sizeof( compact_receive_data[0] ); j++ )
    {
        rocketnet_check( compact_receive_data[0][j] == 'T' );
    }

    rocketnet_check( rocketnet_address_equal( &compact_from[1], &sender_bind ) && compact_bytes[1] == 1 && compact_receive_data[1][0] == kept_data[1] );

    // A kernel-refused entry drops by itself and the unsent suffix is retried

    uint8_t retry_byte = 0x5A;
    struct rocketnet_platform_send_t retry_sends[2];
    retry_sends[0].to = &bind_address;
    retry_sends[0].packet_data = &retry_byte;
    retry_sends[0].packet_bytes = 0x7fffffff;
    retry_sends[1].to = &bind_address;
    retry_sends[1].packet_data = &retry_byte;
    retry_sends[1].packet_bytes = 1;
    rocketnet_platform_socket_send_packets_mmsg( sender, retry_sends, 2 );

    static uint8_t retry_data[64][stride];
    rocketnet_address_t retry_from[64];
    int retry_bytes[64];
    const int retry_received = rocketnet_platform_socket_receive_packets_mmsg( receiver, retry_from, retry_data[0], stride, retry_bytes, 64 );
    rocketnet_check( retry_received == 1 );
    rocketnet_check( rocketnet_address_equal( &retry_from[0], &sender_bind ) );
    rocketnet_check( retry_bytes[0] == 1 && retry_data[0][0] == retry_byte );

    rocketnet_platform_socket_destroy( sender );
    rocketnet_platform_socket_destroy( receiver );
}

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

// The kqueue wake beside a real socket on macOS and iOS: the EVFILT_USER
// trigger is set and consumed, the socket's EVFILT_READ is seen only when
// readable is true (the filter is disabled and enabled in the wait's own
// kevent call), and with readable false an unread datagram waits on the
// trigger alone (docs/CLIENT-IO.md "The wake"; proofs/tla/RNClientIo.tla's IoWait and
// IoWake). A real socket and a real kqueue, so this case lives in the
// functional tier.

void rocketnet_test_platform_wake_apple_wakes_and_reads()
{
    // a non-blocking socket on 127.0.0.1 port 0

    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( socket );

    // socket-backed wake creation still succeeds

    rocketnet_platform_wake_t * wake = rocketnet_platform_wake_create( NULL, socket );
    rocketnet_check( wake );

    // wait(true, 0) is false: no wake set and nothing readable

    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // a wait with a 0.01 s timeout and nothing pending returns false, after
    // waiting (not at once)

    const double wait_start = rocketnet_platform_time();

    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.01 ) );
    rocketnet_check( rocketnet_platform_time() - wait_start >= 0.005 );

    // set, then wait(true, 0) is true and the next wait(true, 0) is false

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // set twice, one wait(true, 0) true then false

    rocketnet_platform_wake_set( wake );
    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // send a datagram from a second socket to the first

    rocketnet_address_t sender_bind;
    rocketnet_address_parse( &sender_bind, "127.0.0.1" );

    rocketnet_platform_socket_t * sender = rocketnet_platform_socket_create( NULL, &sender_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( sender );

    uint8_t packet[8];
    memset( packet, 0xAB, sizeof( packet ) );
    rocketnet_platform_socket_send_packet( sender, &bind_address, packet, sizeof( packet ) );

    // the socket is readable now: wait(true, 1.0) returns true once the
    // datagram lands, and with it still unread wait(true, 0) stays true

    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 1.0 ) );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // with that datagram still unread, wait(false, 0) is false (the read
    // filter is disabled), and stays false

    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    // then set and wait(false, 0) is true, and the set is consumed

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    // a following wait(true, 0) re-enables the read filter and sees the datagram

    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // reading the datagram leaves nothing pending: wait(true, 0) is false

    rocketnet_address_t from;
    uint8_t received[64];
    rocketnet_check( rocketnet_platform_socket_receive_packet( socket, &from, received, sizeof( received ) ) == (int) sizeof( packet ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    rocketnet_platform_wake_destroy( wake );
    rocketnet_platform_socket_destroy( socket );
    rocketnet_platform_socket_destroy( sender );
}

// The level-triggered wake beside a real socket on Windows: the manual-reset
// wake event is set and consumed, the socket's FD_READ event is seen only when
// readable is true, and with readable false an unread datagram waits on the
// wake alone (docs/CLIENT-IO.md "The wake" and rocketnet-client-io-windows;
// proofs/tla/RNClientIo.tla's IoWait and IoWake). A real socket and real events, so
// this case lives in the functional tier.

void rocketnet_test_platform_wake_windows_wakes_and_reads()
{
    // a non-blocking socket on 127.0.0.1 port 0

    rocketnet_address_t bind_address;
    rocketnet_address_parse( &bind_address, "127.0.0.1" );

    rocketnet_platform_socket_t * socket = rocketnet_platform_socket_create( NULL, &bind_address, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( socket );

    // socket-backed wake creation still succeeds

    rocketnet_platform_wake_t * wake = rocketnet_platform_wake_create( NULL, socket );
    rocketnet_check( wake );

    // wait(true, 0) is false: no wake set and nothing readable

    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // a wait with a 0.01 s timeout and nothing pending returns false (no
    // elapsed-time check: a Windows wait deadline rounds to the clock tick)

    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.01 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.01 ) );

    // set, then wait(true, 0) is true and the next wait(true, 0) is false

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // set twice, one wait(true, 0) true then false

    rocketnet_platform_wake_set( wake );
    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // send a datagram from a second socket to the first

    rocketnet_address_t sender_bind;
    rocketnet_address_parse( &sender_bind, "127.0.0.1" );

    rocketnet_platform_socket_t * sender = rocketnet_platform_socket_create( NULL, &sender_bind, ROCKETNET_PLATFORM_SOCKET_NON_BLOCKING, 0, 64 * 1024, 64 * 1024 );
    rocketnet_check( sender );

    uint8_t packet[8];
    memset( packet, 0xAB, sizeof( packet ) );
    rocketnet_platform_socket_send_packet( sender, &bind_address, packet, sizeof( packet ) );

    // the datagram makes the socket readable: wait(true, 1.0) is true, and
    // returns as soon as it lands

    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 1.0 ) );

    // the drain to a would-block re-arms FD_READ

    uint8_t received[64];
    rocketnet_address_t from;
    rocketnet_check( rocketnet_platform_socket_receive_packet( socket, &from, received, sizeof( received ) ) == (int) sizeof( packet ) );
    rocketnet_check( rocketnet_platform_socket_receive_packet( socket, &from, received, sizeof( received ) ) == 0 );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, true, 0.0 ) );

    // a second datagram, left unread: wait(false, 0) is false (socket ignored)

    rocketnet_platform_socket_send_packet( sender, &bind_address, packet, sizeof( packet ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.0 ) );
    rocketnet_check( !rocketnet_platform_wake_wait( wake, false, 0.01 ) );

    // then set and wait(false, 0) is true

    rocketnet_platform_wake_set( wake );
    rocketnet_check( rocketnet_platform_wake_wait( wake, false, 0.0 ) );

    // and the following wait(true) sees the datagram (a 1.0 s bound, as the
    // first datagram above: loopback delivery and the FD_READ post are not
    // synchronous with the send; the wait returns as soon as it lands)

    rocketnet_check( rocketnet_platform_wake_wait( wake, true, 1.0 ) );
    rocketnet_check( rocketnet_platform_socket_receive_packet( socket, &from, received, sizeof( received ) ) == (int) sizeof( packet ) );

    rocketnet_platform_wake_destroy( wake );
    rocketnet_platform_socket_destroy( socket );
    rocketnet_platform_socket_destroy( sender );
}

extern void rocketnet_test_lifecycle_transport();

// A maximum-size packet crosses a 1500-MTU link, whole and unfragmented, on
// each address family: the wire is the judge. The client and the server
// exchange payloads of ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, sealed into datagrams at
// the send budget (the IPv6 UDP payload of a 1500-byte MTU), and each side
// receives every one byte-exact.
//
// On a bench the link is a veth pair at MTU 1500 between two network
// namespaces: ROCKETNET_TEST_MTU_SERVER_NETNS names the server end's
// namespace (a /proc/<pid>/ns/net path), and ROCKETNET_TEST_MTU_SERVER_IPV4
// and ROCKETNET_TEST_MTU_SERVER_IPV6 its addresses. The server's sockets are
// opened inside that namespace, the client's in this one, so every datagram
// crosses the veth. With none of them set the case runs on loopback.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#include <sched.h>
#include <fcntl.h>
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

static void rocketnet_test_max_size_packet_crosses( const char * host_env, const char * loopback_host, bool ipv6 )
{
    // An in-process transport has no IP MTU. Keep this wire fixture on
    // sockets even inside the loopback-pinned suite; preserve other pins.
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_save( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_save( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );
    if ( server_guard.was_set && strcmp( server_guard.saved, "loopback" ) == 0 )
    {
        rocketnet_check( setenv( server_guard.name, "portable", 1 ) == 0 );
    }
    if ( client_guard.was_set && strcmp( client_guard.saved, "loopback" ) == 0 )
    {
        rocketnet_check( setenv( client_guard.name, "portable", 1 ) == 0 );
    }

    char host_value[256];
    const char * host = host_value;
    if ( !rocketnet_test_getenv( host_env, host_value, sizeof( host_value ) ) || host_value[0] == '\0' )
    {
        host = loopback_host;
    }

    char bind_host[sizeof( host_value ) + 2];

    if ( ipv6 && host[0] != '[' )
    {
        snprintf( bind_host, sizeof( bind_host ), "[%s]", host );
    }
    else
    {
        snprintf( bind_host, sizeof( bind_host ), "%s", host );
    }

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    char netns[4096];
    int self_ns = -1;
    if ( rocketnet_test_getenv( "ROCKETNET_TEST_MTU_SERVER_NETNS", netns, sizeof( netns ) ) && netns[0] != '\0' )
    {
        self_ns = open( "/proc/self/ns/net", O_RDONLY );

        const int server_ns = open( netns, O_RDONLY );
        rocketnet_check( self_ns >= 0 && server_ns >= 0 );
        rocketnet_check( setns( server_ns, CLONE_NEWNET ) == 0 );
        close( server_ns );
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, bind_host, &server_config );

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    if ( self_ns >= 0 )
    {
        rocketnet_check( setns( self_ns, CLONE_NEWNET ) == 0 );
        close( self_ns );
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

    rocketnet_check( server );

    char server_address[sizeof( bind_host ) + 8];
    snprintf( server_address, sizeof( server_address ), "%s:%d", bind_host, rocketnet_server_transport_port( server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, NULL, rocketnet_platform_time() );
    rocketnet_check( client );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    static uint8_t to_server[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    static uint8_t to_client[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];

    for ( int i = 0; i < ROCKETNET_MAX_PACKET_PAYLOAD_BYTES; i++ )
    {
        to_server[i] = (uint8_t) ( i * 7 + 1 );
        to_client[i] = (uint8_t) ( i * 11 + 3 );
    }

    const int count = 8;
    int server_received = 0, client_received = 0, sent_to_server = 0, sent_to_client = 0;

    // the link can drop one (tests/kernel_drops.h): what either side is still
    // short of at the deadline is sent again, by the same transports, only when
    // the kernel counted that many receive drops; a count above `count` fails
    // at once

    struct rocketnet_loss_gate_t gate;
    rocketnet_loss_gate_begin( &gate, "max size packet crosses" );
    int quota_to_server = count;
    int quota_to_client = count;
    double wait = 5.0;

    start = rocketnet_platform_time();
    for ( ;; )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "max size packet crosses: server received %d of %d, client received %d of %d\n", server_received, count, client_received, count );
            rocketnet_check( rocketnet_loss_gate_resend( &gate, ( count - server_received ) + ( count - client_received ) ) );
            quota_to_server += count - server_received;
            quota_to_client += count - client_received;
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        if ( sent_to_server < quota_to_server )
        {
            rocketnet_client_transport_send_packet( client, to_server, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            sent_to_server++;
        }

        if ( sent_to_client < quota_to_client )
        {
            rocketnet_server_transport_send_packet( server, 0, to_client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            sent_to_client++;
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            rocketnet_check( memcmp( payload, to_server, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ) == 0 );
            server_received++;
        }

        static uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            rocketnet_check( memcmp( packet, to_client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ) == 0 );
            client_received++;
        }

        rocketnet_check( server_received <= count );
        rocketnet_check( client_received <= count );

        if ( server_received == count && client_received == count && sent_to_server == quota_to_server && sent_to_client == quota_to_client )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( server_received == count );
    rocketnet_check( client_received == count );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );
    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_max_size_packet_crosses_a_1500_mtu_link_ipv4()
{
    rocketnet_test_max_size_packet_crosses( "ROCKETNET_TEST_MTU_SERVER_IPV4", "127.0.0.1", false );
}

void rocketnet_test_max_size_packet_crosses_a_1500_mtu_link_ipv6()
{
    rocketnet_test_max_size_packet_crosses( "ROCKETNET_TEST_MTU_SERVER_IPV6", "[::1]", true );
}

// The AF_XDP transport carries both address families end to end, and the
// wire is the judge. A veth pair at MTU 1500: the near end in this network
// namespace, where the server runs pinned to the xdp transport (a fall to gso or
// portable fails the case by name), and the far end in its own namespace,
// where the client runs on the portable transport. One case per family: the
// largest payload the transport sends crosses ROCKETNET_XDP_VETH_COUNT times
// each way, each one byte-exact on the far side. A capture on the far end
// counts every datagram the client sent to the server, and the kernel
// filter's REDIRECTED counter must equal it, with every refusal counter zero;
// the transport's PACKETS_RECEIVED must equal it too, so userspace dropped
// nothing the program redirected. The case prints one tcpdump -vv line per
// direction and the counters; for IPv6, tcpdump must find the server's UDP
// checksum correct on every server datagram.
//
// The case attaches an XDP program and makes namespaces and a veth pair, so it
// runs only as root inside a virtme-ng guest (DRIVERS.md has the vng line),
// or as root on a machine whose operator opts in with
// ROCKETNET_TEST_XDP_VETH=1 (rocketnet_test_xdp_veth_runs_here); anywhere else
// it is not in the suite. Everything it
// creates is removed on every exit path, a failed check included.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

#include "rocketnet_server_socket.h"
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/vfs.h>
#include <string>
#include <vector>

#include "xdp_test_net.h"

// The namespace, the pair's names, its addresses and the gateway routes are
// one per kernel and the suite runs cases in parallel, so each case takes its
// own (tests/functional/xdp_test_net.h); the server binds the same port on
// each case's own near address.
#define ROCKETNET_XDP_VETH_PORT         40411
#define ROCKETNET_XDP_VETH_COUNT        20

static struct rocketnet_xdp_test_net_t rocketnet_xdp_veth_net;
static pid_t rocketnet_xdp_veth_capture_pid = -1;
static struct rocketnet_server_transport_t * rocketnet_xdp_veth_server = NULL;
static bool rocketnet_xdp_veth_made = false;
static char rocketnet_xdp_veth_pcap[64] = "";
static int rocketnet_xdp_veth_mtu = 1500;     // both ends; a case may lower it before rocketnet_xdp_veth_start

// 802.1Q: a case sets rocketnet_xdp_veth_vlan before rocketnet_xdp_veth_start
// to put both addresses on VLAN devices of that ID, one on each end of the
// pair (the server's on <tag>v, whose parent, the near end, the xdp transport
// attaches to; the client's on <tag>w). The VLAN devices are named from the
// case network's tag, not "<end>.<ID>": the tag carries the pid, and with a
// 7-digit pid "<end>.4094" would pass IFNAMSIZ's 15 characters. rocketnet_xdp_veth_vlan_tag_in_data picks how the
// client's frames reach the server: true, the far end's tx VLAN offload is
// off and the tag is in the frame's bytes, as a NIC without rx VLAN offload
// delivers it; false, the offload is on, the tag travels beside the frame and
// the program sees it untagged, as ixgbe and i40e deliver it by default. A
// veth never puts a tag that travels beside the frame back into it, whatever
// the near end's rx VLAN offload (which the case turns off, as the pre-flight
// requires), so false is the sender a veth parent's flag cannot show.
// The capture then takes only frames tagged with the ID. Teardown resets
// both.

static int rocketnet_xdp_veth_vlan = 0;
static bool rocketnet_xdp_veth_vlan_tag_in_data = true;

// a VLAN device of the case's network: <tag><suffix>, at most 11 characters
static void rocketnet_xdp_veth_vlan_device( char suffix, char * name, size_t name_bytes )
{
    snprintf( name, name_bytes, "%.12s%c", rocketnet_xdp_veth_net.tag, suffix );
}

static void rocketnet_xdp_veth_teardown()
{
    if ( rocketnet_xdp_veth_capture_pid > 0 )
    {
        kill( rocketnet_xdp_veth_capture_pid, SIGINT );
        waitpid( rocketnet_xdp_veth_capture_pid, NULL, 0 );
        rocketnet_xdp_veth_capture_pid = -1;
    }

    if ( rocketnet_xdp_veth_server )
    {
        rn_native_server_transport_stop_and_destroy( rocketnet_xdp_veth_server );
        rocketnet_xdp_veth_server = NULL;
    }

    if ( rocketnet_xdp_veth_made )
    {
        // deleting the namespace takes the far end, and with it the pair

        char command[256];
        snprintf( command, sizeof( command ), "ip netns del %s 2>/dev/null; ip link del %s 2>/dev/null", rocketnet_xdp_veth_net.netns, rocketnet_xdp_veth_net.near_name );
        if ( system( command ) != 0 )
        {
            // already gone
        }

        rocketnet_xdp_veth_made = false;
    }

    if ( rocketnet_xdp_veth_pcap[0] != '\0' )
    {
        unlink( rocketnet_xdp_veth_pcap );
        rocketnet_xdp_veth_pcap[0] = '\0';
    }

    rocketnet_server_socket_forbid_commit();

    rocketnet_xdp_veth_vlan = 0;
    rocketnet_xdp_veth_vlan_tag_in_data = true;
}

static void rocketnet_xdp_veth_run( const char * command )
{
    const int result = system( command );
    if ( result != 0 )
    {
        printf( "command failed (%d): %s\n", result, command );
    }

    rocketnet_check( result == 0 );
}

// a command's output, one string per packet: tcpdump -vv continues a packet
// on indented lines, which are joined to the line before

static std::vector<std::string> rocketnet_xdp_veth_lines( const char * command )
{
    std::vector<std::string> lines;
    FILE * file = popen( command, "r" );
    rocketnet_check( file );

    char buffer[2048];
    while ( fgets( buffer, sizeof( buffer ), file ) )
    {
        buffer[strcspn( buffer, "\r\n" )] = '\0';
        if ( ( buffer[0] == ' ' || buffer[0] == '\t' ) && !lines.empty() )
        {
            const char * text = buffer;
            while ( *text == ' ' || *text == '\t' )
            {
                text++;
            }

            lines.back() += " ";
            lines.back() += text;
        }
        else
        {
            lines.push_back( buffer );
        }
    }

    // a command that fails is loud: tcpdump -r refused its file (AppArmor's
    // tcpdump profile on Ubuntu reads and writes only *.pcap, *.pcapng and
    // *.cap) prints nothing on stdout, which read as an empty capture

    const int status = pclose( file );
    if ( status != 0 )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "FAILED: \"%s\" exited with status %d", command, WIFEXITED( status ) ? WEXITSTATUS( status ) : status );
    }
    rocketnet_check( status == 0 );

    return lines;
}

static bool rocketnet_xdp_veth_inside_virtme()
{
    FILE * file = fopen( "/proc/cmdline", "r" );
    if ( !file )
    {
        return false;
    }

    char line[4096];
    const bool read = fgets( line, sizeof( line ), file ) != NULL;

    fclose( file );

    return read && strstr( line, "virtme" ) != NULL;
}

// the cases make a namespace and a veth pair and attach XDP, so they run
// only as root inside a virtme-ng guest, or as root with
// ROCKETNET_TEST_XDP_VETH=1
bool rocketnet_test_xdp_veth_runs_here()
{
    char opt_in[256];
    const bool opted_in = rocketnet_test_getenv( "ROCKETNET_TEST_XDP_VETH", opt_in, sizeof( opt_in ) ) && strcmp( opt_in, "1" ) == 0;
    return geteuid() == 0 && ( opted_in || rocketnet_xdp_veth_inside_virtme() );
}

static bool rocketnet_xdp_veth_capture_present = false;

// the case's own names, addresses and metric; a case that cannot take them
// (its names held by another live case, or every slot taken) fails, naming why
static void rocketnet_xdp_veth_take_net( const char * case_name )
{
    char reason[512];
    if ( !rocketnet_xdp_test_net_take( case_name, &rocketnet_xdp_veth_net, reason, sizeof( reason ) ) )
    {
        printf( "%s\n", reason );
        fflush( stdout );
        const bool test_network_taken = false;
        rocketnet_check( test_network_taken );
    }
}

// set by the both-families case: both ends carry both families' addresses,
// and the server's second_public_address names the other family
static bool rocketnet_xdp_veth_both = false;

// the pair, the capture and the xdp server on its near end, shared by the
// veth cases; server_address receives the address the client dials
void rocketnet_functional_require_xdp_case( const char * fixture );

struct rocketnet_server_transport_t * rocketnet_xdp_veth_start( bool ipv6, const char * case_name, char * server_address, size_t server_address_bytes )
{
    rocketnet_xdp_veth_take_net( case_name );
    rocketnet_functional_require_xdp_case( rocketnet_xdp_veth_net.netns );
    atexit( rocketnet_xdp_veth_teardown );

    const struct rocketnet_xdp_test_net_t & net = rocketnet_xdp_veth_net;

    // the boot tier the xdp pre-flight verifies; a guest boots with an empty
    // bpffs mount point

    struct statfs bpffs;
    if ( statfs( "/sys/fs/bpf", &bpffs ) != 0 || (uint64_t) bpffs.f_type != (uint64_t) 0xcafe4a11 )
    {
        rocketnet_xdp_veth_run( "mount -t bpf bpf /sys/fs/bpf" );
    }

    char command[1024];
    snprintf( command, sizeof( command ), "ip netns del %s 2>/dev/null; ip link del %s 2>/dev/null", net.netns, net.near_name );
    if ( system( command ) != 0 )
    {
        // nothing left from an earlier run
    }

    // the pair: MTU 1500 both ends, unless the case lowered
    // rocketnet_xdp_veth_mtu. Only the family under test is addressed.
    // IPv6 takes no link-local address and no duplicate address detection,
    // so neighbor discovery runs between the two global addresses and the
    // case starts at once.

    rocketnet_xdp_veth_made = true;
    snprintf( command, sizeof( command ), "ip netns add %s", net.netns );
    rocketnet_xdp_veth_run( command );

    int veth_queues = 1;

    {
        char text[32];
        if ( rocketnet_test_getenv( "ROCKETNET_TEST_XDP_VETH_QUEUES", text, sizeof( text ) ) && atoi( text ) > 1 )
        {
            veth_queues = atoi( text );
        }
    }

    snprintf( command, sizeof( command ), "ip link add %s mtu %d numtxqueues %d numrxqueues %d type veth peer name %s mtu %d numtxqueues %d numrxqueues %d", net.near_name,
              rocketnet_xdp_veth_mtu, veth_queues, veth_queues, net.far_name, rocketnet_xdp_veth_mtu, veth_queues, veth_queues );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip link set %s netns %s", net.far_name, net.netns );
    rocketnet_xdp_veth_run( command );

    // the devices that carry the addresses: the pair's ends, or a VLAN
    // device on each

    const char * near_device = net.near_name;
    const char * far_device = net.far_name;
    char near_vlan_device[16];
    char far_vlan_device[16];
    if ( rocketnet_xdp_veth_vlan != 0 )
    {
        rocketnet_xdp_veth_vlan_device( 'v', near_vlan_device, sizeof( near_vlan_device ) );
        rocketnet_xdp_veth_vlan_device( 'w', far_vlan_device, sizeof( far_vlan_device ) );
        near_device = near_vlan_device;
        far_device = far_vlan_device;

        snprintf( command, sizeof( command ), "ip link add link %s name %s type vlan id %d", net.near_name, near_device, rocketnet_xdp_veth_vlan );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip -n %s link add link %s name %s type vlan id %d", net.netns, net.far_name, far_device, rocketnet_xdp_veth_vlan );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip netns exec %s ethtool -K %s txvlan %s >/dev/null", net.netns, net.far_name, rocketnet_xdp_veth_vlan_tag_in_data ? "off" : "on" );
        rocketnet_xdp_veth_run( command );

        // the near end's rx VLAN offload off, as a provisioned parent carries
        // it: the pre-flight refuses a VLAN server whose parent has it on (R2)

        snprintf( command, sizeof( command ), "ethtool -K %s rxvlan off >/dev/null", net.near_name );
        rocketnet_xdp_veth_run( command );
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: addresses on 802.1Q VLAN %d (%s, %s); the client's tag %s", case_name, rocketnet_xdp_veth_vlan, near_device, far_device,
                          rocketnet_xdp_veth_vlan_tag_in_data ? "is in the frame data" : "travels beside the frame (tx VLAN offload on)" );
    }

    // the family under test, or both families for the both-families case.
    // The sysctl paths use slashes, which hold any device name.

    if ( ipv6 || rocketnet_xdp_veth_both )
    {
        snprintf( command, sizeof( command ), "sysctl -qw net/ipv6/conf/%s/addr_gen_mode=1", near_device );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip netns exec %s sysctl -qw net/ipv6/conf/%s/addr_gen_mode=1", net.netns, far_device );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip addr add %s/64 dev %s nodad", net.near6, near_device );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip -n %s addr add %s/64 dev %s nodad", net.netns, net.far6, far_device );
        rocketnet_xdp_veth_run( command );
    }
    if ( !ipv6 || rocketnet_xdp_veth_both )
    {
        snprintf( command, sizeof( command ), "ip addr add %s/24 dev %s", net.near4, near_device );
        rocketnet_xdp_veth_run( command );
        snprintf( command, sizeof( command ), "ip -n %s addr add %s/24 dev %s", net.netns, net.far4, far_device );
        rocketnet_xdp_veth_run( command );
    }

    snprintf( command, sizeof( command ), "ip link set %s up", net.near_name );
    rocketnet_xdp_veth_run( command );
    if ( rocketnet_xdp_veth_vlan != 0 )
    {
        snprintf( command, sizeof( command ), "ip link set %s up", near_device );
        rocketnet_xdp_veth_run( command );
    }

    // the busy-poll pair the pre-flight verifies (R5), as a provisioned
    // interface carries it

    snprintf( command, sizeof( command ), "echo 2 > /sys/class/net/%s/napi_defer_hard_irqs", net.near_name );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "echo 200000 > /sys/class/net/%s/gro_flush_timeout", net.near_name );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip -n %s link set lo up", net.netns );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip -n %s link set %s up", net.netns, net.far_name );
    rocketnet_xdp_veth_run( command );
    if ( rocketnet_xdp_veth_vlan != 0 )
    {
        snprintf( command, sizeof( command ), "ip -n %s link set %s up", net.netns, far_device );
        rocketnet_xdp_veth_run( command );
    }

    // the client's checksums are filled in software, so the capture on the
    // far end judges both directions' checksums rather than reading a
    // checksum the offload would fill later

    if ( system( "command -v ethtool >/dev/null 2>&1" ) == 0 )
    {
        snprintf( command, sizeof( command ), "ip netns exec %s ethtool -K %s tx off >/dev/null", net.netns, net.far_name );
        rocketnet_xdp_veth_run( command );
        if ( rocketnet_xdp_veth_vlan != 0 )
        {
            snprintf( command, sizeof( command ), "ip netns exec %s ethtool -K %s tx off >/dev/null", net.netns, far_device );
            rocketnet_xdp_veth_run( command );
        }
    }

    // the far end's receive in a NAPI thread, off the worker's cpu. Without
    // NAPI, veth hands each frame the server transmits to the far end's
    // backlog on the transmitting cpu, the worker's isolated one, and only a
    // NET_RX softirq on that cpu delivers it (RPS too queues its IPIs from
    // there). The worker spins at SCHED_RR with the real-time throttle off
    // (R8), so once that softirq runs past its budget and is handed to
    // ksoftirqd it never runs again, and every later frame to the client
    // waits in that backlog for good: on 5.15, where a pending ksoftirqd
    // takes every softirq of its cpu, 5 in 100 runs of
    // test_xdp_transport_over_mtu_frame_refused_ipv4 stopped there. On a NIC
    // the receive is another machine's. GRO on the far end gives it a NAPI
    // instance, threaded runs that in a kernel thread, which nohz_full keeps
    // off the isolated cpus, and the near end's TSO off lets veth hand the
    // server's frames to it (veth_skb_is_eligible_for_gro).

    snprintf( command, sizeof( command ), "ethtool -K %s tso off >/dev/null", net.near_name );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip netns exec %s ethtool -K %s gro on >/dev/null", net.netns, net.far_name );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip netns exec %s sh -c 'echo 1 > /sys/class/net/%s/threaded'", net.netns, net.far_name );
    rocketnet_xdp_veth_run( command );

    const char * server_host = ipv6 ? net.near6 : net.near4;

    if ( ipv6 )
    {
        snprintf( server_address, server_address_bytes, "[%s]:%d", server_host, ROCKETNET_XDP_VETH_PORT );
    }
    else
    {
        snprintf( server_address, server_address_bytes, "%s:%d", server_host, ROCKETNET_XDP_VETH_PORT );
    }

    // the capture: every UDP datagram on the server's port, written to a file
    // and read back when the case ends

    const bool capture_tool_present = system( "command -v tcpdump >/dev/null 2>&1" ) == 0;
    rocketnet_xdp_veth_capture_present = capture_tool_present;
    if ( capture_tool_present )
    {
        // the .pcap suffix is load-bearing: Ubuntu's AppArmor profile for
        // tcpdump (/etc/apparmor.d/usr.bin.tcpdump) lets it read and write
        // only files named *.pcap, *.pcapng or *.cap (or under root's home)

        snprintf( rocketnet_xdp_veth_pcap, sizeof( rocketnet_xdp_veth_pcap ), "/tmp/rocketnet_xdp_veth_XXXXXX.pcap" );

        const int pcap_fd = mkstemps( rocketnet_xdp_veth_pcap, 5 );
        rocketnet_check( pcap_fd >= 0 );
        close( pcap_fd );

        const pid_t pid = fork();
        rocketnet_check( pid >= 0 );
        if ( pid == 0 )
        {
            const int null_fd = open( "/dev/null", O_WRONLY );
            if ( null_fd >= 0 )
            {
                dup2( null_fd, 1 );
                dup2( null_fd, 2 );
            }

            // on a VLAN, the port's frames tagged or not (a filter after
            // "vlan" reads past a tag, one before it does not): the case
            // reads each frame's tag back and requires the VLAN's on every one

            char filter[96];
            if ( rocketnet_xdp_veth_vlan != 0 )
            {
                snprintf( filter, sizeof( filter ), "udp port %d or (vlan and udp port %d)", ROCKETNET_XDP_VETH_PORT, ROCKETNET_XDP_VETH_PORT );
            }
            else
            {
                snprintf( filter, sizeof( filter ), "udp port %d", ROCKETNET_XDP_VETH_PORT );
            }

            // --immediate-mode: each packet reaches the file as it arrives.
            // Without it, libpcap's TPACKET_V3 ring holds packets in a block
            // until the block's timeout retires it, and the packets of a block
            // not yet retired when SIGINT stops tcpdump never reach the file.

            execlp( "ip", "ip", "netns", "exec", net.netns, "tcpdump", "--immediate-mode", "-i", net.far_name, "-n", "-U", "-s", "0", "-w", rocketnet_xdp_veth_pcap, filter, (char *) NULL );
            _exit( 127 );
        }

        rocketnet_xdp_veth_capture_pid = pid;

        // tcpdump -U -w writes the 24-byte pcap global header once its packet
        // socket is open and filtered, so the exchange starts only after the
        // file holds it, and a capture that never opens fails by name.

        const double capture_wait_start = rocketnet_platform_time();
        bool capture_ready = false;
        bool capture_exited = false;
        while ( rocketnet_platform_time() - capture_wait_start < 10.0 )
        {
            struct stat pcap_stat;
            if ( stat( rocketnet_xdp_veth_pcap, &pcap_stat ) == 0 && pcap_stat.st_size >= 24 )
            {
                capture_ready = true;
                break;
            }

            if ( waitpid( pid, NULL, WNOHANG ) == pid )
            {
                rocketnet_xdp_veth_capture_pid = -1;
                capture_exited = true;
                break;
            }

            rocketnet_platform_sleep( 0.01 );
        }

        if ( !capture_ready )
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: the capture never became ready: tcpdump %s before it wrote the pcap header", case_name, capture_exited ? "exited" : "took more than 10 seconds" );
        }
        else
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: capture ready after %.3f seconds", case_name, rocketnet_platform_time() - capture_wait_start );
        }

        rocketnet_check( capture_ready );
    }
    else
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: tcpdump is not installed: no capture; the traffic and the counters run, then the case fails by name", case_name );
    }

    // the server: pinned to xdp, one queue, on the near end

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    server_config.num_xdp_threads = veth_queues;
    server_config.num_os_cpus = 1;
    snprintf( server_config.transport, sizeof( server_config.transport ), "xdp" );
    if ( rocketnet_xdp_veth_both )
    {
        // the other family's address on the same interface and port
        if ( ipv6 )
        {
            snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "%s:%d", net.near4, ROCKETNET_XDP_VETH_PORT );
        }
        else
        {
            snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "[%s]:%d", net.near6, ROCKETNET_XDP_VETH_PORT );
        }
    }

    // the create at info level, so every pre-flight line is in the output

    const enum rocketnet_log_level_t log_level = rocketnet_log_level_current();

    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, server_address, &server_config );

    rocketnet_log_level( log_level );
    if ( !server || strcmp( rocketnet_server_transport_io_name( server ), "xdp" ) != 0 )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: the server did not start on the xdp transport (%s)", case_name, server ? rocketnet_server_transport_io_name( server ) : "create refused" );
    }

    rocketnet_xdp_veth_server = server;
    rocketnet_check( server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( server ), "xdp" ) == 0 );

    return server;
}

void rocketnet_xdp_veth_note_server( struct rocketnet_server_transport_t * server )
{
    rocketnet_xdp_veth_server = server;
}

// If destroyed is the recorded server, drop that record first. Then remove
// the pair, and free a recorded server that is still set. The hard-killed
// cell records NULL before it frees its own server and passes NULL here.
void rocketnet_xdp_veth_pair_down( struct rocketnet_server_transport_t * destroyed )
{
    if ( rocketnet_xdp_veth_server == destroyed )
    {
        rocketnet_xdp_veth_server = NULL;
    }

    rocketnet_xdp_veth_teardown();
}

const char * rocketnet_xdp_veth_netns_path()
{
    return rocketnet_xdp_veth_net.netns_path;
}

// the case's near (server) or far (client) host, bare: 10.79.<slot>.1 or
// 2001:db8:79:<slot + 1>::2
const char * rocketnet_xdp_veth_host( bool ipv6, bool far )
{
    if ( ipv6 )
    {
        return far ? rocketnet_xdp_veth_net.far6 : rocketnet_xdp_veth_net.near6;
    }

    return far ? rocketnet_xdp_veth_net.far4 : rocketnet_xdp_veth_net.near4;
}

void rocketnet_xdp_veth_copy_far_mac( uint8_t * mac )
{
    // setns does not switch the mounted sysfs, so the far end's address file
    // is not visible that way. ip netns exec mounts a sysfs for that namespace.

    char command[256];
    snprintf( command, sizeof( command ), "ip netns exec %s cat /sys/class/net/%s/address", rocketnet_xdp_veth_net.netns, rocketnet_xdp_veth_net.far_name );
    const std::vector<std::string> lines = rocketnet_xdp_veth_lines( command );
    rocketnet_check( lines.size() == 1 );

    unsigned int octet[6] = { 0, 0, 0, 0, 0, 0 };
    const int got = sscanf( lines[0].c_str(), "%x:%x:%x:%x:%x:%x", &octet[0], &octet[1], &octet[2], &octet[3], &octet[4], &octet[5] );
    rocketnet_check( got == 6 );
    for ( int i = 0; i < 6; i++ )
    {
        rocketnet_check( octet[i] <= 0xffu );
        mac[i] = (uint8_t) octet[i];
    }
}

// the portable client, its socket opened inside the far end's namespace
static struct rocketnet_client_transport_t * rocketnet_xdp_veth_client( const char * server_address )
{
    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "portable" );

    const int self_ns = open( "/proc/self/ns/net", O_RDONLY );
    const int far_ns = open( rocketnet_xdp_veth_net.netns_path, O_RDONLY );
    rocketnet_check( self_ns >= 0 && far_ns >= 0 );
    rocketnet_check( setns( far_ns, CLONE_NEWNET ) == 0 );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );

    rocketnet_check( setns( self_ns, CLONE_NEWNET ) == 0 );
    close( self_ns );
    close( far_ns );
    rocketnet_check( client );
    return client;
}

static void rocketnet_xdp_max_size_both_ways( bool ipv6, const char * case_name )
{
    char server_address[128];
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( ipv6, case_name, server_address, sizeof( server_address ) );
    struct rocketnet_client_transport_t * client = rocketnet_xdp_veth_client( server_address );
    const bool capture_tool_present = rocketnet_xdp_veth_capture_present;
    const char * server_host = rocketnet_xdp_veth_host( ipv6, false );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    static uint8_t to_server[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    static uint8_t to_client[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];

    for ( int i = 0; i < ROCKETNET_MAX_PACKET_PAYLOAD_BYTES; i++ )
    {
        to_server[i] = (uint8_t) ( i * 7 + 1 );
        to_client[i] = (uint8_t) ( i * 11 + 3 );
    }

    // a send the server refuses for want of staging is counted in
    // ROCKETNET_COUNTER_SEND_RING_FULL and never reaches the wire: the xdp
    // transport has ROCKETNET_XDP_NUM_BUFFERS staging generations
    // (sdk/rocketnet_constants.h (ROCKETNET_XDP_NUM_BUFFERS)), each flush publishes one
    // (sdk/rocketnet_server_socket_linux.cpp), and while its send
    // thread has retired neither, a start is refused
    // (sdk/rocketnet_server_socket_linux.cpp) and counted
    // (sdk/rocketnet_server_transport.cpp). This loop flushes every
    // iteration, so a send thread that falls two flushes behind refuses the
    // next send. A send counts as taken when the counter did not move, and
    // a refused send is sent again, so a send dropped without a count fails
    // the client check below. ring_full_during also counts frames that the
    // server update refused.

    const struct rocketnet_counters_t * send_counters = rocketnet_server_transport_counters( server );
    const uint64_t ring_full_before = rocketnet_counter_value( send_counters, ROCKETNET_COUNTER_SEND_RING_FULL );
    const int count = ROCKETNET_XDP_VETH_COUNT;
    int server_received = 0, client_received = 0, sent_to_server = 0, sent_to_client = 0, refused_to_client = 0;

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        if ( sent_to_server < count )
        {
            rocketnet_client_transport_send_packet( client, to_server, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            sent_to_server++;
        }

        if ( sent_to_client < count )
        {
            const uint64_t ring_full = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL );

            rocketnet_server_transport_send_packet( server, 0, to_client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            if ( rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL ) == ring_full )
            {
                sent_to_client++;
            }
            else
            {
                refused_to_client++;
            }
        }

        rocketnet_server_transport_send_packets( server );

        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );
            rocketnet_check( payload_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            rocketnet_check( memcmp( payload, to_server, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ) == 0 );
            server_received++;
        }

        static uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES );
            rocketnet_check( memcmp( packet, to_client, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES ) == 0 );
            client_received++;
        }

        if ( server_received >= count && client_received >= count )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    const uint64_t ring_full_during = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL ) - ring_full_before;
    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: server opened %d of %d, client opened %d of %d, server sends refused for staging %d (send ring full counted %llu)", case_name, server_received, count, client_received, count, refused_to_client, (unsigned long long) ring_full_during );
    rocketnet_check( server_received == count );
    rocketnet_check( client_received == count );

    // the client goes first; the server then drains what was in flight, so
    // every frame the program redirected has reached the transport before
    // the counters are read

    rn_native_client_transport_stop_and_destroy( client );
    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 0.5 )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    if ( rocketnet_xdp_veth_capture_pid > 0 )
    {
        rocketnet_platform_sleep( 0.25 );
        kill( rocketnet_xdp_veth_capture_pid, SIGINT );
        waitpid( rocketnet_xdp_veth_capture_pid, NULL, 0 );
        rocketnet_xdp_veth_capture_pid = -1;
    }

    // the counters: the kernel filter's, surfaced on the transport, and the
    // transport's own receive count

    const struct rocketnet_counters_t * counters = rocketnet_server_transport_counters( server );

    struct counter_row_t
    {
        int index;
        const char * name;
    };
    static const counter_row_t rows[] = {
        { ROCKETNET_COUNTER_XDP_KERNEL_REDIRECTED, "xdp redirected" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_SMALL, "xdp dropped_too_small" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_LARGE, "xdp dropped_too_large" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_FILTER, "xdp dropped_wrong_filter" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_INVALID_TYPE, "xdp dropped_invalid_type" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_EPOCH, "xdp dropped_wrong_epoch" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_REPLAYED, "xdp dropped_replayed" },
        { ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_NO_SESSION, "xdp dropped_no_session" },
        { ROCKETNET_COUNTER_XDP_KERNEL_PASSED_IPV6_EXTENSION, "xdp passed_ipv6_extension" },
        { ROCKETNET_COUNTER_PACKETS_RECEIVED, "transport packets_received" },
    };

    for ( const counter_row_t & row : rows )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: %s = %llu", case_name, row.name, (unsigned long long) rocketnet_counter_value( counters, row.index ) );
    }

    const uint64_t redirected = rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_REDIRECTED );
    const uint64_t packets_received = rocketnet_counter_value( counters, ROCKETNET_COUNTER_PACKETS_RECEIVED );
    rocketnet_check( redirected >= (uint64_t) count );
    rocketnet_check( redirected == packets_received );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_SMALL ) == 0 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_TOO_LARGE ) == 0 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_FILTER ) == 0 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_INVALID_TYPE ) == 0 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_WRONG_EPOCH ) == 0 );
    rocketnet_check( rocketnet_counter_value( counters, ROCKETNET_COUNTER_XDP_KERNEL_DROPPED_REPLAYED ) == 0 );

    // the wire: every datagram on the server's port, by direction

    if ( capture_tool_present )
    {
        // on a VLAN, -e prints each frame's tag ("vlan ID, p 0")

        const int vlan = rocketnet_xdp_veth_vlan;
        char command[256];
        snprintf( command, sizeof( command ), "tcpdump -vv -n %s -r %s 2>/dev/null", vlan != 0 ? "-e" : "", rocketnet_xdp_veth_pcap );

        const std::vector<std::string> lines = rocketnet_xdp_veth_lines( command );
        char from_server[96], to_server_text[96], vlan_text[32];
        snprintf( from_server, sizeof( from_server ), " %s.%d > ", server_host, ROCKETNET_XDP_VETH_PORT );
        snprintf( to_server_text, sizeof( to_server_text ), " > %s.%d: ", server_host, ROCKETNET_XDP_VETH_PORT );
        snprintf( vlan_text, sizeof( vlan_text ), ": vlan %d, ", vlan );

        const std::string * server_to_client = NULL;
        const std::string * client_to_server = NULL;
        int client_sent = 0;
        int server_sent = 0;
        int bad_checksums = 0;
        int server_checksums_ok = 0;
        int untagged_from_server = 0, untagged_to_server = 0;
        size_t largest_from_server = 0, largest_to_server = 0;

        for ( const std::string & line : lines )
        {
            const size_t length_at = line.rfind( "length " );
            const size_t length = length_at == std::string::npos ? 0 : (size_t) atoi( line.c_str() + length_at + 7 );
            const bool tagged = vlan != 0 && line.find( vlan_text ) != std::string::npos;

            if ( line.find( "bad udp cksum" ) != std::string::npos )
            {
                bad_checksums++;
            }

            if ( line.find( from_server ) != std::string::npos )
            {
                server_sent++;
                untagged_from_server += vlan != 0 && !tagged ? 1 : 0;

                if ( line.find( "udp sum ok" ) != std::string::npos )
                {
                    server_checksums_ok++;
                }

                if ( length >= largest_from_server )
                {
                    largest_from_server = length;
                    server_to_client = &line;
                }
            }
            else if ( line.find( to_server_text ) != std::string::npos )
            {
                client_sent++;
                untagged_to_server += vlan != 0 && !tagged ? 1 : 0;

                if ( length >= largest_to_server )
                {
                    largest_to_server = length;
                    client_to_server = &line;
                }
            }
        }

        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: capture: client sent %d datagrams to the server, the server sent %d, largest UDP payload %d to the server and %d from it", case_name, client_sent, server_sent, (int) largest_to_server, (int) largest_from_server );
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: client to server: %s", case_name, client_to_server ? client_to_server->c_str() : "(none captured)" );
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: server to client: %s", case_name, server_to_client ? server_to_client->c_str() : "(none captured)" );
        if ( vlan != 0 )
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: capture: %d of the server's frames and %d of the client's carried no tag of VLAN %d", case_name, untagged_from_server, untagged_to_server, vlan );
        }
        rocketnet_check( client_to_server && server_to_client );
        rocketnet_check( bad_checksums == 0 );
        if ( redirected != (uint64_t) client_sent || untagged_from_server != 0 || untagged_to_server != 0 )
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: the filter redirected %llu datagrams and the capture holds %d from the client; every captured line:", case_name, (unsigned long long) redirected, client_sent );
            for ( const std::string & line : lines )
            {
                rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s:   %s", case_name, line.c_str() );
            }
        }
        rocketnet_check( redirected == (uint64_t) client_sent );
        rocketnet_check( untagged_from_server == 0 );
        rocketnet_check( untagged_to_server == 0 );

        if ( ipv6 )
        {
            rocketnet_check( server_checksums_ok == server_sent );
        }
    }

    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_platform_sleep( 0.001 );
    }

    rn_native_server_transport_stop_and_destroy( server );
    rocketnet_xdp_veth_server = NULL;

    rocketnet_xdp_veth_teardown();

    if ( !capture_tool_present )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: tcpdump is not installed, so no capture judges the wire", case_name );
        rocketnet_check( capture_tool_present && "tcpdump is not installed" );
    }
}

// The keep-alive that connects a client leaves ahead of the payloads the
// server sends it in the same update. The pair has no gateway, so this is the
// end-to-end guard; the hulk inversion (the reply reserved before the
// client's MAC was learned took the gateway's hairpin) is pinned by test_xdp's
// test_xdp_transport_reply_mac_refreshed_at_finish. The application sends its first
// messages to a client the update just connected; the client processes
// payloads only once connected (TRANSPORT.md t11.3), so a payload that
// beat the keep-alive is refused WRONG_STATE and lost. On hulk the xdp
// server sent CONFIG and ARM, then the keep-alive ~200 us later, in every
// trace; the gso server sent the keep-alive first.
static void rocketnet_xdp_keep_alive_before_first_payloads( bool ipv6, const char * case_name )
{
    char server_address[128];
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( ipv6, case_name, server_address, sizeof( server_address ) );
    struct rocketnet_client_transport_t * client = rocketnet_xdp_veth_client( server_address );

    static const uint8_t first[2][16] = { { 0xC0, 0x4F, 0x16 }, { 0xA4, 0x40 } };
    bool sent = false;
    int received = 0;
    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        // the application's first messages, the update that connects the client

        if ( !sent && rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            rocketnet_server_transport_send_packet( server, 0, first[0], (int) sizeof( first[0] ) );
            rocketnet_server_transport_send_packet( server, 0, first[1], (int) sizeof( first[1] ) );
            sent = true;
        }

        rocketnet_server_transport_send_packets( server );

        static uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            rocketnet_check( packet_bytes == (int) sizeof( first[0] ) );
            rocketnet_check( memcmp( packet, first[received < 2 ? received : 1], sizeof( first[0] ) ) == 0 );
            received++;
        }

        if ( received == 2 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    const struct rocketnet_counters_t * counters = rocketnet_client_transport_counters( client );
    const uint64_t early = rocketnet_counter_value( counters, ROCKETNET_COUNTER_CLIENT_PAYLOAD_WRONG_STATE );
    if ( !sent || received != 2 || early != 0 )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: sent %d, client received %d of 2, payloads ahead of the keep-alive %llu", case_name, sent ? 1 : 0, received, (unsigned long long) early );
    }

    rocketnet_check( sent );
    rocketnet_check( early == 0 );
    rocketnet_check( received == 2 );

    rn_native_client_transport_stop_and_destroy( client );
    rocketnet_xdp_veth_teardown();
}

// The gateway refresh runs inside the server's receive call on non-blocking
// netlink sockets, so it takes the kernel's answers only if they are queued
// when it reads them. Against a real kernel: the server starts with no
// default route on its interface; a default route through the far end
// appears, with a permanent neighbour entry; then that entry's MAC
// changes; then the default route moves to another gateway IP while the old
// gateway's entry stays usable. The server takes each gateway within three
// refresh periods (ROCKETNET_XDP_GATEWAY_REFRESH_SECONDS, five seconds),
// which its log says. The case passes on a blocking refresh too: it shows the
// refresh still follows the gateway, not that it never blocks (the unit case
// test_xdp_transport_gateway_netlink_refresh_never_blocks shows that). The
// longest server update across the changes is printed, not checked. The
// route takes a metric of its own (the case's slot's, so two cases in one
// kernel never hold the same default route), so it adds to a default route
// the host may have rather than replacing it, and both go with the pair.

static void rocketnet_xdp_gateway_change_while_serving( const char * case_name )
{
    char server_address[128];
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( false, case_name, server_address, sizeof( server_address ) );
    const struct rocketnet_xdp_test_net_t & net = rocketnet_xdp_veth_net;

    char commands[3][1024];
    snprintf( commands[0], sizeof( commands[0] ), "ip route add default via %s dev %s metric %d && ip neigh replace %s lladdr 02:00:00:00:77:a1 dev %s nud permanent",
              net.far4, net.near_name, net.metric, net.far4, net.near_name );
    snprintf( commands[1], sizeof( commands[1] ), "ip neigh replace %s lladdr 02:00:00:00:77:a2 dev %s nud permanent", net.far4, net.near_name );
    snprintf( commands[2], sizeof( commands[2] ), "ip neigh replace %s lladdr 02:00:00:00:77:a3 dev %s nud permanent && ip route replace default via %s dev %s metric %d",
              net.third4, net.near_name, net.third4, net.near_name, net.metric );

    const char * const changes[3][2] = {
        { commands[0], "ipv4 gateway ethernet address is now 02.00.00.00.77.a1" },
        { commands[1], "ipv4 gateway ethernet address changed from 02.00.00.00.77.a1 to 02.00.00.00.77.a2" },
        { commands[2], "ipv4 gateway ethernet address changed from 02.00.00.00.77.a2 to 02.00.00.00.77.a3" },
    };

    rocketnet_test_captured_log_reset();
    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    double longest = 0.0;
    int updates = 0;
    bool taken[3] = { false, false, false };
    for ( int change = 0; change < 3; change++ )
    {
        rocketnet_xdp_veth_run( changes[change][0] );

        const double start = rocketnet_platform_time();
        while ( !taken[change] && rocketnet_platform_time() - start < 15.0 )
        {
            const double before = rocketnet_platform_time();
            rocketnet_server_transport_update( server, before );
            const double took = rocketnet_platform_time() - before;
            longest = took > longest ? took : longest;
            updates++;
            taken[change] = strstr( rocketnet_test_captured_log_read(), changes[change][1] ) != NULL;
            rocketnet_platform_sleep( 0.001 );
        }
    }

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    printf( "%s: longest server update %.6f seconds over %d updates\n", case_name, longest, updates );
    if ( !taken[0] || !taken[1] || !taken[2] )
    {
        printf( "%s: FAILED: the server took the new default route's gateway %s, the changed neighbour MAC %s, the new gateway IP %s\n", case_name,
                taken[0] ? "yes" : "no", taken[1] ? "yes" : "no", taken[2] ? "yes" : "no" );
    }

    rocketnet_check( taken[0] );
    rocketnet_check( taken[1] );
    rocketnet_check( taken[2] );

    rocketnet_xdp_veth_teardown();
}

// A link below MTU 1500 (GCP's 1460, PPPoE's 1492, an overlay): the kernel's
// AF_XDP transmit does not check the MTU, so a maximum-size frame is handed
// to the device. veth drops it (its tx_dropped) and the copy-mode transmit
// answers EBUSY, unless the transmit ran inside the worker's poll, whose
// answer is lost, so the server's count of those drops falls short. The
// server refuses a frame over the interface MTU before its TX ring and counts
// each in SEND_FAILED: none reaches the device. The queue keeps sending, so
// small packets sent after the large ones all arrive. The pair is at MTU
// 1400; the server sends ROCKETNET_XDP_VETH_COUNT maximum-size packets, then
// as many small ones.

static uint64_t rocketnet_xdp_veth_near_tx_dropped()
{
    char path[96];
    snprintf( path, sizeof( path ), "/sys/class/net/%s/statistics/tx_dropped", rocketnet_xdp_veth_net.near_name );
    FILE * file = fopen( path, "r" );
    rocketnet_check( file );
    unsigned long long value = 0;
    rocketnet_check( fscanf( file, "%llu", &value ) == 1 );
    fclose( file );
    return (uint64_t) value;
}

static void rocketnet_xdp_over_mtu_refused( const char * case_name )
{
    rocketnet_xdp_veth_mtu = 1400;
    char server_address[128];
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( false, case_name, server_address, sizeof( server_address ) );
    rocketnet_xdp_veth_mtu = 1500;
    struct rocketnet_client_transport_t * client = rocketnet_xdp_veth_client( server_address );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    static uint8_t large[ROCKETNET_MAX_PACKET_PAYLOAD_BYTES];
    uint8_t small[100];
    memset( large, 0x5a, sizeof( large ) );
    memset( small, 0xa5, sizeof( small ) );

    const int count = ROCKETNET_XDP_VETH_COUNT;
    const uint64_t failed_before = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_FAILED );
    const uint64_t device_dropped_before = rocketnet_xdp_veth_near_tx_dropped();

    // one packet a flush, each counted taken when the staging did not refuse it

    int sent_large = 0, sent_small = 0, received_large = 0, received_small = 0;
    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        if ( sent_small < count )
        {
            const uint64_t ring_full = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL );
            const bool is_large = sent_large < count;
            rocketnet_server_transport_send_packet( server, 0, is_large ? large : small, is_large ? (int) sizeof( large ) : (int) sizeof( small ) );
            if ( rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL ) == ring_full )
            {
                sent_large += is_large ? 1 : 0;
                sent_small += is_large ? 0 : 1;
            }
        }

        rocketnet_server_transport_send_packets( server );
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        static uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            received_large += packet_bytes == (int) sizeof( large ) ? 1 : 0;
            received_small += packet_bytes == (int) sizeof( small ) && memcmp( packet, small, sizeof( small ) ) == 0 ? 1 : 0;
        }

        if ( sent_small == count && received_small >= count )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    // the worker counts a refusal after it takes the frame from the staging:
    // let the last flush reach it

    start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 0.5 &&
            rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_FAILED ) - failed_before < (uint64_t) count )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        rocketnet_platform_sleep( 0.001 );
    }

    const uint64_t failed = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_FAILED ) - failed_before;
    const uint64_t device_dropped = rocketnet_xdp_veth_near_tx_dropped() - device_dropped_before;
    printf( "%s: large sent %d received %d, small sent %d received %d, send failed counted %llu, device dropped %llu\n", case_name, sent_large, received_large,
            sent_small, received_small, (unsigned long long) failed, (unsigned long long) device_dropped );
    rocketnet_check( sent_large == count && sent_small == count );
    rocketnet_check( received_large == 0 );
    rocketnet_check( received_small == count );
    rocketnet_check( failed == (uint64_t) count );
    rocketnet_check( device_dropped == 0 );

    rn_native_client_transport_stop_and_destroy( client );
    rocketnet_xdp_veth_teardown();
}

// One xdp server serves both families on one interface (second_public_address,
// ServedFamilies): an IPv4 client and an IPv6 client connect to the one
// server, each one's payloads reach the server under its own client index,
// and the server's payloads to each reach that client and only that client.
// Then the create's refusals, with the pair still up and no server on it:
// addresses the transport layer's own checks pass on but the xdp create
// refuses (a link-local public or second address, the families on different
// interfaces), each refused with nothing attached.
static void rocketnet_xdp_serves_both_families( const char * case_name )
{
    char server_address[128];
    rocketnet_xdp_veth_both = true;
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( false, case_name, server_address, sizeof( server_address ) );
    rocketnet_xdp_veth_both = false;
    const struct rocketnet_xdp_test_net_t & net = rocketnet_xdp_veth_net;

    char server_address_ipv6[128];
    snprintf( server_address_ipv6, sizeof( server_address_ipv6 ), "[%s]:%d", net.near6, ROCKETNET_XDP_VETH_PORT );

    struct rocketnet_client_transport_t * clients[2];
    clients[0] = rocketnet_xdp_veth_client( server_address );
    clients[1] = rocketnet_xdp_veth_client( server_address_ipv6 );

    // connect both, one after the other, so the IPv4 client takes index 0
    for ( int c = 0; c < 2; c++ )
    {
        const double start = rocketnet_platform_time();
        while ( rocketnet_platform_time() - start < 10.0 )
        {
            for ( int k = 0; k <= c; k++ )
            {
                rocketnet_client_transport_update( clients[k], rocketnet_platform_time() );
            }
            rocketnet_server_transport_update( server, rocketnet_platform_time() );
            rocketnet_server_transport_send_packets( server );
            if ( rocketnet_client_transport_state( clients[c] ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
                 rocketnet_server_transport_num_connected_clients( server ) == c + 1 )
            {
                break;
            }
            rocketnet_platform_sleep( 0.001 );
        }
        if ( rocketnet_server_transport_num_connected_clients( server ) != c + 1 )
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: the %s client did not connect (server has %d connected)", case_name, c == 0 ? "IPv4" : "IPv6", rocketnet_server_transport_num_connected_clients( server ) );
        }
        rocketnet_check( rocketnet_client_transport_state( clients[c] ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
        rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == c + 1 );
    }

    // each payload's first byte names who sent it and to whom: 0x40 + client
    // index to the server, 0x80 + client index from it

    const int count = 32;
    int server_received[2] = { 0, 0 };
    int client_received[2] = { 0, 0 };
    int sent_to_server[2] = { 0, 0 };
    int sent_to_client[2] = { 0, 0 };

    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        for ( int c = 0; c < 2; c++ )
        {
            uint8_t payload[64];
            if ( sent_to_server[c] < count )
            {
                memset( payload, 0x40 + c, sizeof( payload ) );
                rocketnet_client_transport_send_packet( clients[c], payload, (int) sizeof( payload ) );
                sent_to_server[c]++;
            }
            if ( sent_to_client[c] < count )
            {
                const uint64_t ring_full = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL );
                memset( payload, 0x80 + c, sizeof( payload ) );
                rocketnet_server_transport_send_packet( server, c, payload, (int) sizeof( payload ) );
                if ( rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_SEND_RING_FULL ) == ring_full )
                {
                    sent_to_client[c]++;
                }
            }
        }

        rocketnet_server_transport_send_packets( server );
        for ( int c = 0; c < 2; c++ )
        {
            rocketnet_client_transport_update( clients[c], rocketnet_platform_time() );
        }
        rocketnet_server_transport_update( server, rocketnet_platform_time() );

        const int num_payloads = rocketnet_server_transport_num_payloads( server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 || payload_client_index == 1 );
            rocketnet_check( payload_bytes == 64 );
            rocketnet_check( payload[0] == 0x40 + payload_client_index && payload[63] == 0x40 + payload_client_index );
            server_received[payload_client_index]++;
        }

        for ( int c = 0; c < 2; c++ )
        {
            uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
            int packet_bytes;
            while ( ( packet_bytes = rocketnet_client_transport_receive_packet( clients[c], packet, (int) sizeof( packet ) ) ) > 0 )
            {
                rocketnet_check( packet_bytes == 64 );
                rocketnet_check( packet[0] == 0x80 + c && packet[63] == 0x80 + c );
                client_received[c]++;
            }
        }

        if ( server_received[0] >= count && server_received[1] >= count && client_received[0] >= count && client_received[1] >= count )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: server opened %d from IPv4 and %d from IPv6, the IPv4 client opened %d and the IPv6 client %d, of %d each", case_name,
                      server_received[0], server_received[1], client_received[0], client_received[1], count );
    rocketnet_check( server_received[0] == count && server_received[1] == count );
    rocketnet_check( client_received[0] == count && client_received[1] == count );

    for ( int c = 0; c < 2; c++ )
    {
        rn_native_client_transport_stop_and_destroy( clients[c] );
    }

    rocketnet_server_transport_stop( server );
    for ( int i = 0; i < 100 && rocketnet_server_transport_state( server ) != ROCKETNET_SERVER_TRANSPORT_STOPPED; i++ )
    {
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_platform_sleep( 0.001 );
    }
    rn_native_server_transport_stop_and_destroy( server );
    rocketnet_xdp_veth_server = NULL;

    // the refusals: the xdp create itself, called with the pair up and no
    // server on it, so no refusal is the pre-flight's for a program still
    // attached. each returns NULL before it binds or attaches anything.

    struct rocketnet_server_transport_config_t refusal_config;
    rocketnet_server_transport_dev_config( &refusal_config );

    char ipv4_address[256];
    snprintf( ipv4_address, sizeof( ipv4_address ), "%s:%d", net.near4, ROCKETNET_XDP_VETH_PORT );
    char link_local[256];
    snprintf( link_local, sizeof( link_local ), "[fe80::77]:%d", ROCKETNET_XDP_VETH_PORT );
    // the lo address is the case's own, from its slot, as lo is shared by
    // every case in the kernel (tests/functional/xdp_test_net.h)
    char lo_address[64];
    snprintf( lo_address, sizeof( lo_address ), "2001:db8:78:%x::1", (unsigned) ( net.slot + 1 ) );
    char other_interface[256];
    snprintf( other_interface, sizeof( other_interface ), "[%s]:%d", lo_address, ROCKETNET_XDP_VETH_PORT );
    char wrong_port[256];
    snprintf( wrong_port, sizeof( wrong_port ), "[%s]:%d", net.near6, ROCKETNET_XDP_VETH_PORT + 1 );
    char same_family[256];
    snprintf( same_family, sizeof( same_family ), "%s:%d", net.far4, ROCKETNET_XDP_VETH_PORT );

    // port 0: a second address that does not parse reads as port 0, so only
    // the parse check refuses it with INVALID_ADDRESS here
    char ipv4_port_zero[256];
    snprintf( ipv4_port_zero, sizeof( ipv4_port_zero ), "%s:0", net.near4 );

    // the families on two interfaces: the IPv6 address on lo. the link-local
    // address is on the near end, so only the link-local checks refuse it
    // (an address on no interface the later lookup would refuse anyway)
    char command[1024];
    snprintf( command, sizeof( command ), "ip addr replace %s/128 dev lo nodad", lo_address );
    rocketnet_xdp_veth_run( command );
    snprintf( command, sizeof( command ), "ip addr add fe80::77/64 dev %s nodad", net.near_name );
    rocketnet_xdp_veth_run( command );

    struct refusal_t
    {
        const char * public_address;
        const char * second_address;
        int status;
    };
    const struct refusal_t refusals[] = {
        { "not an address", NULL, 0 },
        { link_local, NULL, 0 },
        { ipv4_address, "not an address", ROCKETNET_STATUS_INVALID_ADDRESS },
        { ipv4_port_zero, "not an address", ROCKETNET_STATUS_INVALID_ADDRESS },
        { ipv4_address, same_family, ROCKETNET_STATUS_INVALID_ADDRESS },
        { ipv4_address, wrong_port, ROCKETNET_STATUS_INVALID_ADDRESS },
        { ipv4_address, link_local, ROCKETNET_STATUS_INVALID_ADDRESS },
        { ipv4_address, other_interface, ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED },
    };

    for ( size_t i = 0; i < sizeof( refusals ) / sizeof( refusals[0] ); i++ )
    {
#if ROCKETNET_DEV
        rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV
        int status = 0;
        struct rocketnet_server_socket_t * refused = rocketnet_server_socket_create( NULL, refusals[i].public_address, refusal_config.packet_filter, 4, 1, 1, refusals[i].second_address, &status );
        if ( refused || status != refusals[i].status )
        {
            rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: refusal %d (%s, second %s): created %s, status %d want %d", case_name, (int) i, refusals[i].public_address,
                              refusals[i].second_address ? refusals[i].second_address : "none", refused ? "yes" : "no", status, refusals[i].status );
        }
        rocketnet_check( refused == NULL );
        rocketnet_check( status == refusals[i].status );
    }

    snprintf( command, sizeof( command ), "ip addr del %s/128 dev lo", lo_address );
    rocketnet_xdp_veth_run( command );

    rocketnet_xdp_veth_teardown();
    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: both families served, %d refusals refused", case_name, (int) ( sizeof( refusals ) / sizeof( refusals[0] ) ) );
}

void rocketnet_test_xdp_serves_both_families()
{
    rocketnet_xdp_serves_both_families( "test_xdp_transport_serves_both_families" );
}

void rocketnet_test_xdp_over_mtu_refused_ipv4()
{
    rocketnet_xdp_over_mtu_refused( "test_xdp_transport_over_mtu_frame_refused_ipv4" );
}

void rocketnet_test_xdp_gateway_change_while_serving()
{
    rocketnet_xdp_gateway_change_while_serving( "test_xdp_transport_gateway_change_while_serving" );
}

void rocketnet_test_xdp_keep_alive_before_first_payloads_ipv4()
{
    rocketnet_xdp_keep_alive_before_first_payloads( false, "test_xdp_transport_keep_alive_before_first_payloads_ipv4" );
}

void rocketnet_test_xdp_keep_alive_before_first_payloads_ipv6()
{
    rocketnet_xdp_keep_alive_before_first_payloads( true, "test_xdp_transport_keep_alive_before_first_payloads_ipv6" );
}

void rocketnet_test_xdp_max_size_both_ways_ipv4()
{
    rocketnet_xdp_max_size_both_ways( false, "test_xdp_transport_max_size_both_ways_ipv4" );
}

void rocketnet_test_xdp_max_size_both_ways_ipv6()
{
    rocketnet_xdp_max_size_both_ways( true, "test_xdp_transport_max_size_both_ways_ipv6" );
}

// NATIVE ATTACH ONLY: a device whose driver has no native XDP (a dummy
// device here) refuses the xdp transport by name; generic (skb) mode is
// never used. A pin on xdp refuses the create; "auto" logs the refusal and
// falls to the next transport. Root in a guest, as the veth cases.

#define ROCKETNET_XDP_DUMMY_DEVICE "rnxdpdum0"

static void rocketnet_xdp_dummy_teardown()
{
    if ( system( "ip link del " ROCKETNET_XDP_DUMMY_DEVICE " 2>/dev/null" ) != 0 )
    {
        // already gone
    }

    rocketnet_server_socket_forbid_commit();
}

// the transport create on address with the log captured at warn level;
// returns the server, NULL when refused
static struct rocketnet_server_transport_t * rocketnet_xdp_link_create( const char * transport, const char * address )
{
    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 4;
    config.num_xdp_threads = 1;
    config.num_gso_workers = 1;
    config.num_io_uring_workers = 1;
    config.num_os_cpus = 1;
    snprintf( config.transport, sizeof( config.transport ), "%s", transport );

    rocketnet_test_captured_log[0] = '\0';
    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();
    rocketnet_log_function( rocketnet_test_capture_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_WARN );

    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create( NULL, address, &config );

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );

    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "transport \"%s\" on %s: %s\n%s", transport, address,
                      server ? rocketnet_server_transport_io_name( server ) : "refused", rocketnet_test_captured_log );

    return server;
}

static void rocketnet_xdp_mount_bpffs()
{
    struct statfs bpffs;
    if ( statfs( "/sys/fs/bpf", &bpffs ) != 0 || (uint64_t) bpffs.f_type != (uint64_t) 0xcafe4a11 )
    {
        rocketnet_xdp_veth_run( "mount -t bpf bpf /sys/fs/bpf" );
    }
}

void rocketnet_test_xdp_no_native_attach_refused()
{
    atexit( rocketnet_xdp_dummy_teardown );
    rocketnet_xdp_mount_bpffs();

    if ( system( "ip link del " ROCKETNET_XDP_DUMMY_DEVICE " 2>/dev/null" ) != 0 )
    {
        // nothing left from an earlier run
    }

    rocketnet_xdp_veth_run( "ip link add " ROCKETNET_XDP_DUMMY_DEVICE " type dummy" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.9.1/24 dev " ROCKETNET_XDP_DUMMY_DEVICE );
    rocketnet_xdp_veth_run( "ip link set " ROCKETNET_XDP_DUMMY_DEVICE " up" );
    rocketnet_xdp_veth_run( "echo 2 > /sys/class/net/" ROCKETNET_XDP_DUMMY_DEVICE "/napi_defer_hard_irqs" );
    rocketnet_xdp_veth_run( "echo 200000 > /sys/class/net/" ROCKETNET_XDP_DUMMY_DEVICE "/gro_flush_timeout" );

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    // the pin: refused, by name

    struct rocketnet_server_transport_t * pinned = rocketnet_xdp_link_create( "xdp", "10.77.9.1:40412" );
    const bool pinned_named = strstr( rocketnet_test_captured_log, "could not attach in native mode to " ROCKETNET_XDP_DUMMY_DEVICE ) != NULL;
    if ( pinned )
    {
        rn_native_server_transport_stop_and_destroy( pinned );
    }
    rocketnet_check( pinned == NULL );
    rocketnet_check( pinned_named );

    // auto: the refusal is logged and the next transport is granted

    struct rocketnet_server_transport_t * automatic = rocketnet_xdp_link_create( "auto", "10.77.9.1:40412" );
    const bool auto_named = strstr( rocketnet_test_captured_log, "could not attach in native mode to " ROCKETNET_XDP_DUMMY_DEVICE ) != NULL &&
                            strstr( rocketnet_test_captured_log, "server transport xdp refused. trying the next candidate" ) != NULL;
    const bool auto_fell = automatic != NULL && strcmp( rocketnet_server_transport_io_name( automatic ), "xdp" ) != 0;
    if ( automatic )
    {
        rn_native_server_transport_stop_and_destroy( automatic );
    }
    rocketnet_check( auto_fell );
    rocketnet_check( auto_named );

    rocketnet_xdp_dummy_teardown();
}

// 802.1Q: the server's address on a VLAN device of the near end of the pair.
// The transport attaches to the near end, takes the client's frames tagged
// (in the data, or stripped by tx VLAN offload on the far end) and tags every
// frame it sends; the capture on the far end takes only frames tagged with
// the VLAN ID. The max-size exchange both ways, as the untagged cases: the
// largest datagram of each family in a frame 4 bytes longer than untagged.

void rocketnet_test_xdp_vlan_tag_in_data_ipv4()
{
    rocketnet_xdp_veth_vlan = 77;
    rocketnet_xdp_veth_vlan_tag_in_data = true;
    rocketnet_xdp_max_size_both_ways( false, "test_xdp_transport_vlan_tag_in_data_ipv4" );
}

void rocketnet_test_xdp_vlan_tag_in_data_ipv6()
{
    rocketnet_xdp_veth_vlan = 77;
    rocketnet_xdp_veth_vlan_tag_in_data = true;
    rocketnet_xdp_max_size_both_ways( true, "test_xdp_transport_vlan_tag_in_data_ipv6" );
}

void rocketnet_test_xdp_vlan_tag_stripped_ipv4()
{
    rocketnet_xdp_veth_vlan = 4094;
    rocketnet_xdp_veth_vlan_tag_in_data = false;
    rocketnet_xdp_max_size_both_ways( false, "test_xdp_transport_vlan_tag_stripped_ipv4" );
}

// A capture on the near end, in this namespace: an AF_PACKET tap sees a frame
// only after the XDP program passed it to the kernel stack, never one it
// redirected. Returns the tcpdump pid once the pcap header is written.

static pid_t rocketnet_xdp_veth_capture_near( const char * case_name, const char * filter, char * path, size_t path_bytes )
{
    // *.pcap: the name Ubuntu's AppArmor profile for tcpdump lets it read
    // and write (as rocketnet_xdp_veth_start's capture)
    snprintf( path, path_bytes, "/tmp/rocketnet_xdp_near_XXXXXX.pcap" );
    const int fd = mkstemps( path, 5 );
    rocketnet_check( fd >= 0 );
    close( fd );

    const pid_t pid = fork();
    rocketnet_check( pid >= 0 );
    if ( pid == 0 )
    {
        const int null_fd = open( "/dev/null", O_WRONLY );
        if ( null_fd >= 0 )
        {
            dup2( null_fd, 1 );
            dup2( null_fd, 2 );
        }
        execlp( "tcpdump", "tcpdump", "--immediate-mode", "-i", rocketnet_xdp_veth_net.near_name, "-n", "-U", "-s", "0", "-w", path, filter, (char *) NULL );
        _exit( 127 );
    }

    bool ready = false;
    const double wait_start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - wait_start < 10.0 )
    {
        struct stat pcap_stat;
        if ( stat( path, &pcap_stat ) == 0 && pcap_stat.st_size >= 24 )
        {
            ready = true;
            break;
        }
        if ( waitpid( pid, NULL, WNOHANG ) == pid )
        {
            break;
        }
        rocketnet_platform_sleep( 0.01 );
    }

    if ( !ready )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: FAILED: the near-end capture never became ready", case_name );
    }
    rocketnet_check( ready );
    return pid;
}

// the lines of a pcap read back with each frame's tag, that contain every one
// of the given texts
static int rocketnet_xdp_veth_count_lines( const char * path, const char * text, const char * also )
{
    char command[256];
    snprintf( command, sizeof( command ), "tcpdump -n -e -r %s 2>/dev/null", path );
    const std::vector<std::string> lines = rocketnet_xdp_veth_lines( command );
    int count = 0;
    for ( const std::string & line : lines )
    {
        if ( line.find( text ) != std::string::npos && ( also == NULL || line.find( also ) != std::string::npos ) )
        {
            count++;
        }
    }
    return count;
}

// OTHER VID AND UNTAGGED. The server's address is on VLAN 77 of the near end.
// The client's address moves, on the far end, between three devices, and
// each phase sends ROCKETNET_XDP_VETH_COUNT payloads with its own byte:
//
//   1. on the VLAN 77 device: the server's own VLAN. All are delivered.
//   2. on a VLAN 78 device: another VLAN. The program passes each frame to
//      the kernel stack: the near-end capture, which sees only frames the
//      program passed, has every one. The redirected counter does not move,
//      and the server delivers none.
//   3. on the bare far end: untagged. The program redirects each frame to the
//      server, which delivers it: the filter takes an untagged frame for the
//      server's address and port on either server (docs/LINUX.md, "A VLAN").
//      With the parent's rx-vlan-offload off, which the pre-flight requires,
//      such a frame was sent with no tag; with it on, a frame of any VLAN
//      would arrive the same way, which is why the pre-flight refuses that.
//
// The far-end capture shows each phase's frames on the wire as tagged 77,
// tagged 78 and untagged. A static neighbor entry takes the place of ARP,
// because nothing answers on VLAN 78 or untagged.

static void rocketnet_xdp_vlan_other_vid_and_untagged( const char * case_name )
{
    rocketnet_xdp_veth_vlan = 77;
    rocketnet_xdp_veth_vlan_tag_in_data = true;
    char server_address[128];
    struct rocketnet_server_transport_t * server = rocketnet_xdp_veth_start( false, case_name, server_address, sizeof( server_address ) );
    struct rocketnet_client_transport_t * client = rocketnet_xdp_veth_client( server_address );
    rocketnet_check( rocketnet_xdp_veth_capture_present );

    double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 10.0 )
    {
        rocketnet_client_transport_update( client, rocketnet_platform_time() );
        rocketnet_server_transport_update( server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( server );
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }
    rocketnet_check( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( server ) == 1 );

    const struct rocketnet_xdp_test_net_t & net = rocketnet_xdp_veth_net;
    char far_device_77[32];
    char far_device_78[32];
    rocketnet_xdp_veth_vlan_device( 'w', far_device_77, sizeof( far_device_77 ) );
    rocketnet_xdp_veth_vlan_device( 'y', far_device_78, sizeof( far_device_78 ) );

    uint8_t near_mac[6];
    {
        char command[1024];
        snprintf( command, sizeof( command ), "cat /sys/class/net/%s/address", net.near_name );
        const std::vector<std::string> lines = rocketnet_xdp_veth_lines( command );
        rocketnet_check( lines.size() == 1 );
        unsigned int octet[6] = { 0, 0, 0, 0, 0, 0 };
        rocketnet_check( sscanf( lines[0].c_str(), "%x:%x:%x:%x:%x:%x", &octet[0], &octet[1], &octet[2], &octet[3], &octet[4], &octet[5] ) == 6 );
        for ( int i = 0; i < 6; i++ )
        {
            near_mac[i] = (uint8_t) octet[i];
        }
    }
    char near_mac_text[32];
    snprintf( near_mac_text, sizeof( near_mac_text ), "%02x:%02x:%02x:%02x:%02x:%02x", near_mac[0], near_mac[1], near_mac[2], near_mac[3], near_mac[4], near_mac[5] );

    char near_pcap[64];
    const pid_t near_capture = rocketnet_xdp_veth_capture_near( case_name, "vlan 78 and udp dst port 40411", near_pcap, sizeof( near_pcap ) );

    const int count = ROCKETNET_XDP_VETH_COUNT;
    const uint8_t phase_byte[3] = { 0xa7, 0xb8, 0xc0 };
    int delivered[3] = { 0, 0, 0 };
    uint64_t redirected_delta[3] = { 0, 0, 0 };

    for ( int phase = 0; phase < 3; phase++ )
    {
        char command[1024];
        if ( phase == 1 )
        {
            snprintf( command, sizeof( command ), "ip -n %s addr del %s/24 dev %s", net.netns, net.far4, far_device_77 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s link add link %s name %s type vlan id 78", net.netns, net.far_name, far_device_78 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip netns exec %s ethtool -K %s tx off >/dev/null", net.netns, far_device_78 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s link set %s up", net.netns, far_device_78 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s addr add %s/24 dev %s", net.netns, net.far4, far_device_78 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s neigh replace %s lladdr %s dev %s nud permanent", net.netns, net.near4, near_mac_text, far_device_78 );
            rocketnet_xdp_veth_run( command );
        }
        else if ( phase == 2 )
        {
            snprintf( command, sizeof( command ), "ip -n %s addr del %s/24 dev %s", net.netns, net.far4, far_device_78 );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s addr add %s/24 dev %s", net.netns, net.far4, net.far_name );
            rocketnet_xdp_veth_run( command );
            snprintf( command, sizeof( command ), "ip -n %s neigh replace %s lladdr %s dev %s nud permanent", net.netns, net.near4, near_mac_text, net.far_name );
            rocketnet_xdp_veth_run( command );
        }

        uint8_t payload_out[100];
        memset( payload_out, phase_byte[phase], sizeof( payload_out ) );
        const uint64_t redirected_before = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_XDP_KERNEL_REDIRECTED );

        // a send every 10 ms, then 0.5 s for the last to land: every frame of
        // the phase is judged before the next phase moves the address

        int sent = 0;
        start = rocketnet_platform_time();
        double last_send = 0.0;
        while ( rocketnet_platform_time() - start < 3.0 )
        {
            const double now = rocketnet_platform_time();
            if ( sent < count && now - last_send >= 0.01 )
            {
                rocketnet_client_transport_send_packet( client, payload_out, (int) sizeof( payload_out ) );
                sent++;
                last_send = now;
            }
            rocketnet_client_transport_update( client, now );
            rocketnet_server_transport_update( server, now );
            rocketnet_server_transport_send_packets( server );

            const int num_payloads = rocketnet_server_transport_num_payloads( server );
            for ( int i = 0; i < num_payloads; i++ )
            {
                int payload_client_index, payload_bytes;
                uint8_t * payload = rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
                for ( int p = 0; p < 3; p++ )
                {
                    delivered[p] += payload_bytes == (int) sizeof( payload_out ) && payload[0] == phase_byte[p] ? 1 : 0;
                }
            }

            static uint8_t packet[ROCKETNET_RECEIVE_PAYLOAD_BYTES];
            while ( rocketnet_client_transport_receive_packet( client, packet, (int) sizeof( packet ) ) > 0 )
            {
            }

            if ( sent == count && now - last_send > 0.5 )
            {
                break;
            }
            rocketnet_platform_sleep( 0.001 );
        }
        rocketnet_check( sent == count );

        redirected_delta[phase] = rocketnet_counter_value( rocketnet_server_transport_counters( server ), ROCKETNET_COUNTER_XDP_KERNEL_REDIRECTED ) - redirected_before;
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: phase %d (%s): sent %d, server delivered %d, xdp redirected moved by %llu", case_name, phase + 1,
                          phase == 0 ? "VLAN 77, the server's" : ( phase == 1 ? "VLAN 78, another" : "untagged" ), sent, delivered[phase], (unsigned long long) redirected_delta[phase] );
    }

    kill( near_capture, SIGINT );
    waitpid( near_capture, NULL, 0 );
    if ( rocketnet_xdp_veth_capture_pid > 0 )
    {
        rocketnet_platform_sleep( 0.25 );
        kill( rocketnet_xdp_veth_capture_pid, SIGINT );
        waitpid( rocketnet_xdp_veth_capture_pid, NULL, 0 );
        rocketnet_xdp_veth_capture_pid = -1;
    }

    // the wire, from the far end: the frames to the server, by tag; and the
    // near end's kernel stack, which sees only frames the program passed

    char to_server[64];
    snprintf( to_server, sizeof( to_server ), " > %.15s.%d: ", net.near4, ROCKETNET_XDP_VETH_PORT );
    const int far_77 = rocketnet_xdp_veth_count_lines( rocketnet_xdp_veth_pcap, to_server, ": vlan 77, " );
    const int far_78 = rocketnet_xdp_veth_count_lines( rocketnet_xdp_veth_pcap, to_server, ": vlan 78, " );
    const int far_all = rocketnet_xdp_veth_count_lines( rocketnet_xdp_veth_pcap, to_server, NULL );
    const int far_untagged = far_all - far_77 - far_78;
    const int near_78 = rocketnet_xdp_veth_count_lines( near_pcap, to_server, ": vlan 78, " );
    unlink( near_pcap );
    rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s: far end saw to the server %d tagged 77, %d tagged 78, %d untagged; the near end's kernel stack saw %d tagged 78", case_name, far_77, far_78, far_untagged, near_78 );

    rocketnet_check( delivered[0] == count );
    rocketnet_check( redirected_delta[0] >= (uint64_t) count );

    rocketnet_check( delivered[1] == 0 );
    rocketnet_check( redirected_delta[1] == 0 );
    rocketnet_check( far_78 >= count );
    rocketnet_check( near_78 >= count );

    rocketnet_check( delivered[2] == count );
    rocketnet_check( redirected_delta[2] >= (uint64_t) count );
    rocketnet_check( far_untagged >= count );

    rn_native_client_transport_stop_and_destroy( client );
    rocketnet_xdp_veth_teardown();
}

void rocketnet_test_xdp_vlan_other_vid_and_untagged_ipv4()
{
    rocketnet_xdp_vlan_other_vid_and_untagged( "test_xdp_transport_vlan_other_vid_and_untagged_ipv4" );
}

// the stacked devices the transport refuses by name: QinQ, an 802.1ad VLAN,
// a VLAN on a device that is neither a NIC nor veth, and the address on a
// bond, a bridge or a macvlan. Each pin on xdp is refused with the reason;
// each "auto" logs it and is granted the next transport. Then a VLAN on a
// parent with rx VLAN offload on, refused by the pre-flight the same way.

#define ROCKETNET_XDP_STACK_LOWER "rnxdpstk0"
#define ROCKETNET_XDP_STACK_FAR  "rnxdpstk1"
#define ROCKETNET_XDP_STACK_DUMMY "rnxdpstkd"

static void rocketnet_xdp_stack_delete_links()
{
    if ( system( "ip link del " ROCKETNET_XDP_STACK_LOWER " 2>/dev/null; ip link del " ROCKETNET_XDP_STACK_DUMMY " 2>/dev/null; "
                 "ip link del rnxdpbond 2>/dev/null; ip link del rnxdpbr 2>/dev/null" ) != 0 )
    {
        // already gone
    }
}

// the end of the case: the links go and committing is forbidden again. Not
// the start: a production build has no allow, so a forbid there would refuse
// every create at its top, before the by-name refusal the case asserts

static void rocketnet_xdp_stack_teardown()
{
    rocketnet_xdp_stack_delete_links();
    rocketnet_server_socket_forbid_commit();
}

static void rocketnet_xdp_stack_refused( const char * address, const char * device, const char * reason )
{
    char wanted[128];
    snprintf( wanted, sizeof( wanted ), "xdp transport refused: the public address is on %s", device );

    struct rocketnet_server_transport_t * pinned = rocketnet_xdp_link_create( "xdp", address );
    const bool pinned_named = strstr( rocketnet_test_captured_log, wanted ) != NULL && strstr( rocketnet_test_captured_log, reason ) != NULL;
    if ( pinned )
    {
        rn_native_server_transport_stop_and_destroy( pinned );
    }
    if ( pinned || !pinned_named )
    {
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "FAILED: %s on %s: want refused, naming \"%s\" and \"%s\"", address, device, wanted, reason );
    }
    rocketnet_check( pinned == NULL );
    rocketnet_check( pinned_named );

    struct rocketnet_server_transport_t * automatic = rocketnet_xdp_link_create( "auto", address );
    const bool auto_named = strstr( rocketnet_test_captured_log, wanted ) != NULL &&
                            strstr( rocketnet_test_captured_log, "server transport xdp refused. trying the next candidate" ) != NULL;
    const bool auto_fell = automatic != NULL && strcmp( rocketnet_server_transport_io_name( automatic ), "xdp" ) != 0;
    if ( automatic )
    {
        rn_native_server_transport_stop_and_destroy( automatic );
    }
    rocketnet_check( auto_fell );
    rocketnet_check( auto_named );
}

void rocketnet_test_xdp_vlan_stacked_devices_refused()
{
    atexit( rocketnet_xdp_stack_teardown );
    rocketnet_xdp_mount_bpffs();
    rocketnet_xdp_stack_delete_links();

    rocketnet_xdp_veth_run( "ip link add " ROCKETNET_XDP_STACK_LOWER " type veth peer name " ROCKETNET_XDP_STACK_FAR );
    rocketnet_xdp_veth_run( "ip link add " ROCKETNET_XDP_STACK_DUMMY " type dummy" );
    rocketnet_xdp_veth_run( "ip link add link " ROCKETNET_XDP_STACK_LOWER " name rnxdpq.10 type vlan id 10" );
    rocketnet_xdp_veth_run( "ip link add link rnxdpq.10 name rnxdpq.10.20 type vlan id 20" );
    rocketnet_xdp_veth_run( "ip link add link " ROCKETNET_XDP_STACK_LOWER " name rnxdpad.30 type vlan proto 802.1ad id 30" );
    rocketnet_xdp_veth_run( "ip link add link " ROCKETNET_XDP_STACK_DUMMY " name rnxdpdv.40 type vlan id 40" );
    rocketnet_xdp_veth_run( "ip link add rnxdpbond type bond" );
    rocketnet_xdp_veth_run( "ip link add rnxdpbr type bridge" );
    rocketnet_xdp_veth_run( "ip link add link " ROCKETNET_XDP_STACK_LOWER " name rnxdpmv type macvlan mode bridge" );

    rocketnet_xdp_veth_run( "ip addr add 10.77.11.1/24 dev rnxdpq.10.20" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.12.1/24 dev rnxdpad.30" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.13.1/24 dev rnxdpdv.40" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.14.1/24 dev rnxdpbond" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.15.1/24 dev rnxdpbr" );
    rocketnet_xdp_veth_run( "ip addr add 10.77.16.1/24 dev rnxdpmv" );

    const char * up[] = { ROCKETNET_XDP_STACK_LOWER, ROCKETNET_XDP_STACK_FAR, ROCKETNET_XDP_STACK_DUMMY, "rnxdpq.10", "rnxdpq.10.20",
                          "rnxdpad.30", "rnxdpdv.40", "rnxdpbond", "rnxdpbr", "rnxdpmv" };
    for ( size_t i = 0; i < sizeof( up ) / sizeof( up[0] ); i++ )
    {
        char command[128];
        snprintf( command, sizeof( command ), "ip link set %s up", up[i] );
        rocketnet_xdp_veth_run( command );
    }

#if ROCKETNET_DEV
    rocketnet_server_socket_allow_commit();
#endif // #if ROCKETNET_DEV

    rocketnet_xdp_stack_refused( "10.77.11.1:40413", "rnxdpq.10.20", "QinQ" );
    rocketnet_xdp_stack_refused( "10.77.12.1:40413", "rnxdpad.30", "802.1ad" );
    rocketnet_xdp_stack_refused( "10.77.13.1:40413", "rnxdpdv.40", "stacked or virtual device" );
    rocketnet_xdp_stack_refused( "10.77.14.1:40413", "rnxdpbond", "kind bond" );
    rocketnet_xdp_stack_refused( "10.77.15.1:40413", "rnxdpbr", "kind bridge" );
    rocketnet_xdp_stack_refused( "10.77.16.1:40413", "rnxdpmv", "kind macvlan" );

    // a VLAN the transport takes, on a parent whose rx-vlan-offload flag is
    // on (a veth's is when made). The pre-flight judges the flag, so it
    // refuses the server by name (R2); with the flag off that refusal is gone

    rocketnet_xdp_veth_run( "ip addr add 10.77.17.1/24 dev rnxdpq.10" );
    rocketnet_xdp_veth_run( "ethtool -K " ROCKETNET_XDP_STACK_LOWER " rxvlan on" );

    const char * stripped = "strips the 802.1Q tag on receive (rx-vlan-offload on)";
    struct rocketnet_server_transport_t * pinned = rocketnet_xdp_link_create( "xdp", "10.77.17.1:40413" );
    const bool pinned_named = strstr( rocketnet_test_captured_log, stripped ) != NULL && strstr( rocketnet_test_captured_log, "ethtool -K " ROCKETNET_XDP_STACK_LOWER " rxvlan off" ) != NULL;
    if ( pinned )
    {
        rn_native_server_transport_stop_and_destroy( pinned );
    }
    rocketnet_check( pinned == NULL );
    rocketnet_check( pinned_named );

    struct rocketnet_server_transport_t * automatic = rocketnet_xdp_link_create( "auto", "10.77.17.1:40413" );
    const bool auto_fell = automatic != NULL && strcmp( rocketnet_server_transport_io_name( automatic ), "xdp" ) != 0 && strstr( rocketnet_test_captured_log, stripped ) != NULL &&
                           strstr( rocketnet_test_captured_log, "server transport xdp refused. trying the next candidate" ) != NULL;
    if ( automatic )
    {
        rn_native_server_transport_stop_and_destroy( automatic );
    }
    rocketnet_check( auto_fell );

    rocketnet_xdp_veth_run( "ethtool -K " ROCKETNET_XDP_STACK_LOWER " rxvlan off" );
    struct rocketnet_server_transport_t * offload_off = rocketnet_xdp_link_create( "xdp", "10.77.17.1:40413" );
    const bool off_unnamed = strstr( rocketnet_test_captured_log, stripped ) == NULL;
    if ( offload_off )
    {
        rn_native_server_transport_stop_and_destroy( offload_off );
    }
    rocketnet_check( off_unnamed );

    rocketnet_xdp_stack_teardown();
}

// the three hard-killed kinds on the xdp server cell. They live in the static
// table, not the generated hard-killed count, so a host where the veth gate
// is false omits them and an explicit --run prints the runs_here refusal.
// The body is in tests/functional/posix_hard_killed_client.cpp, which production
// does not compile.
#if ROCKETNET_DEV
extern void rocketnet_posix_hk_run_xdp_cell( int kind, bool ipv6 );

static void rocketnet_test_posix_hard_killed_client_xdp_ipv4_client_portable() { rocketnet_posix_hk_run_xdp_cell( 0, false ); }
static void rocketnet_test_posix_hard_killed_client_xdp_ipv6_client_portable() { rocketnet_posix_hk_run_xdp_cell( 0, true ); }
static void rocketnet_test_posix_send_to_closed_port_xdp_ipv4_client_portable() { rocketnet_posix_hk_run_xdp_cell( 1, false ); }
static void rocketnet_test_posix_send_to_closed_port_xdp_ipv6_client_portable() { rocketnet_posix_hk_run_xdp_cell( 1, true ); }
static void rocketnet_test_posix_client_server_gone_xdp_ipv4_client_portable() { rocketnet_posix_hk_run_xdp_cell( 2, false ); }
static void rocketnet_test_posix_client_server_gone_xdp_ipv6_client_portable() { rocketnet_posix_hk_run_xdp_cell( 2, true ); }
#endif // production excludes xdp hard-killed cells that call posix_hk_run_xdp_cell

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

// Cumulative wire totals over the in-process loopback transport: no socket is
// opened, and every datagram the transport carries is counted on both ends,
// handshake and keep-alives included. Because the loopback client transport uses
// the transport's polling receive thread (loopback_client_operations has no
// wait/wake hooks and rocketnet_client_transport_config_t has no calling-thread
// receive mode), these two cases belong in the functional tier where pumping
// yields to the receive thread. Both ends use [::1]: a dual-stack client binds
// as IPv6 even for an IPv4 server and the loopback transport reports that bind as
// the source, so one family keeps the cross-side totals comparable.

struct wire_totals_t
{
    uint64_t packets_sent;
    uint64_t packets_received;
    uint64_t bytes_sent;
    uint64_t bytes_received;
};

static void wire_totals_client( struct rocketnet_client_transport_t * client, wire_totals_t * totals )
{
    struct rocketnet_client_transport_stats_t stats;
    memset( &stats, 0, sizeof( stats ) );
    rocketnet_client_transport_stats( client, &stats );
    totals->packets_sent = stats.packets_sent;
    totals->packets_received = stats.packets_received;
    totals->bytes_sent = stats.bytes_sent;
    totals->bytes_received = stats.bytes_received;
}

static void wire_totals_server( struct rocketnet_server_transport_t * server, wire_totals_t * totals )
{
    struct rocketnet_server_transport_stats_t stats;
    memset( &stats, 0, sizeof( stats ) );
    rocketnet_server_transport_stats( server, &stats );
    totals->packets_sent = stats.packets_sent;
    totals->packets_received = stats.packets_received;
    totals->bytes_sent = stats.bytes_sent;
    totals->bytes_received = stats.bytes_received;
}

static void wire_totals_slot( struct rocketnet_server_transport_t * server, int slot, wire_totals_t * totals )
{
    struct rocketnet_server_transport_client_stats_t stats;
    memset( &stats, 0, sizeof( stats ) );
    rocketnet_server_transport_client_stats( server, slot, &stats );
    totals->packets_sent = stats.packets_sent;
    totals->packets_received = stats.packets_received;
    totals->bytes_sent = stats.bytes_sent;
    totals->bytes_received = stats.bytes_received;
}

static void wire_totals_pump( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server, double * time, int steps )
{
    for ( int i = 0; i < steps; i++ )
    {
        rocketnet_client_transport_update( client, *time );
        rocketnet_server_transport_update( server, *time );
        rocketnet_platform_sleep( 0.001 );
        *time += 0.001;
    }
}

static bool wire_totals_connect( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server, double * time )
{
    for ( int i = 0; i < 5000; i++ )
    {
        if ( rocketnet_client_transport_state( client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( server ) == 1 )
        {
            wire_totals_pump( client, server, time, 4 );
            return true;
        }

        wire_totals_pump( client, server, time, 1 );
    }

    return false;
}

// drain until both directions' totals match: the server's receive is
// synchronous in its update, but the client's loopback receive runs on the
// transport's polling thread, so the client's received totals lag the
// server's sent totals until that thread has run. pumping with a 1 ms sleep
// per step lets the receive thread catch up, then the cross-side checks hold.

static void wire_totals_print( const char * what, const wire_totals_t * c, const wire_totals_t * s )
{
    printf( "%s: client sent %llu packets %llu bytes, received %llu packets %llu bytes; server sent %llu packets %llu bytes, received %llu packets %llu bytes\n",
            what,
            (unsigned long long) c->packets_sent, (unsigned long long) c->bytes_sent,
            (unsigned long long) c->packets_received, (unsigned long long) c->bytes_received,
            (unsigned long long) s->packets_sent, (unsigned long long) s->bytes_sent,
            (unsigned long long) s->packets_received, (unsigned long long) s->bytes_received );
}

static bool wire_totals_drain( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server, double * time )
{
    wire_totals_t c, s;
    memset( &c, 0, sizeof( c ) );
    memset( &s, 0, sizeof( s ) );

    for ( int i = 0; i < 5000; i++ )
    {
        wire_totals_pump( client, server, time, 1 );

        wire_totals_client( client, &c );
        wire_totals_server( server, &s );
        if ( s.packets_sent == c.packets_received && c.packets_sent == s.packets_received )
        {
            return true;
        }
    }

    wire_totals_print( "wire_totals_drain gave up after 5000 pumps", &c, &s );

    return false;
}

// The drain for an exchange over real UDP sockets. Both counters are charged
// at the hand-off to and from the kernel, so with nothing lost the totals
// match within a few pumps. A receiver ahead of its sender is a double count
// and fails at once. Totals that do not match within WIRE_DRAIN_SETTLE_PUMPS
// never will: a datagram is gone. On a loaded Mac the kernel loses loopback
// datagrams after a successful send, before recvmsg, with no UDP counter
// moving (studio, 2026-11-12, six functional_production suites at once: the
// sender's syscall count equalled packets_sent and recvmsg's count equalled
// packets_received, and the deficit never closed). That ends this attempt;
// the case decides whether to try again.

#define WIRE_DRAIN_SETTLE_PUMPS 1000

enum wire_drain_result_t
{
    WIRE_DRAIN_EQUAL,
    WIRE_DRAIN_LOST,
    WIRE_DRAIN_DOUBLE_COUNT
};

static wire_drain_result_t wire_totals_drain_judged( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server,
                                                     double * time, const char * what )
{
    wire_totals_t c, s;
    memset( &c, 0, sizeof( c ) );
    memset( &s, 0, sizeof( s ) );

    for ( int i = 0; i < WIRE_DRAIN_SETTLE_PUMPS; i++ )
    {
        wire_totals_pump( client, server, time, 1 );

        wire_totals_client( client, &c );
        wire_totals_server( server, &s );

        if ( c.packets_received > s.packets_sent || s.packets_received > c.packets_sent )
        {
            wire_totals_print( what, &c, &s );
            printf( "%s: a receiver counted more packets than its sender sent (a double count)\n", what );
            return WIRE_DRAIN_DOUBLE_COUNT;
        }

        if ( s.packets_sent == c.packets_received && c.packets_sent == s.packets_received )
        {
            return WIRE_DRAIN_EQUAL;
        }
    }

    wire_totals_print( what, &c, &s );
    printf( "%s: after %d pumps the server is %llu packets behind the client and the client %llu behind the server\n", what,
            WIRE_DRAIN_SETTLE_PUMPS, (unsigned long long) ( c.packets_sent - s.packets_received ),
            (unsigned long long) ( s.packets_sent - c.packets_received ) );
    return WIRE_DRAIN_LOST;
}

// the drain for a later connection: the server's lifetime totals are larger
// than this client's, so convergence is judged on the server's totals since
// the baseline taken before this client existed.

static bool wire_totals_drain_since( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server,
                                     const wire_totals_t * server_before, double * time )
{
    for ( int i = 0; i < 5000; i++ )
    {
        wire_totals_pump( client, server, time, 1 );

        wire_totals_t c, s;
        wire_totals_client( client, &c );
        wire_totals_server( server, &s );
        if ( s.packets_sent - server_before->packets_sent == c.packets_received &&
             s.packets_received - server_before->packets_received == c.packets_sent )
        {
            return true;
        }
    }

    return false;
}

enum
{
    WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS = 1700000000ULL
};

static struct rocketnet_server_transport_t * wire_totals_server_create( const char * public_address, double time )
{
    struct rocketnet_server_transport_config_t config;
    rocketnet_server_transport_dev_config( &config );
    config.max_clients = 1;
    config.token_epoch_unix_seconds = WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS;
    snprintf( config.transport, sizeof( config.transport ), "%s", "loopback" );
    config.loopback_hub = rocketnet_test_loopback_hub();

    int status = -1;
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_current_internal( NULL, public_address, &config, time, &status );
    rocketnet_check( status == ROCKETNET_STATUS_OK );

    return server;
}

static struct rocketnet_client_transport_t * wire_totals_client_create( const char * address, uint64_t client_id, double time )
{
    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    if ( rocketnet_write_test_connect_token( address, client_id, rocketnet_functional_token_timestamp( WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS, time ), token, ROCKETNET_CONNECT_TOKEN_BYTES ) != ROCKETNET_STATUS_OK )
    {
        return NULL;
    }

    struct rocketnet_client_transport_config_t config;
    rocketnet_client_transport_default_config_current( &config );
    config.token_epoch_unix_seconds = WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS;
    snprintf( config.transport, sizeof( config.transport ), "%s", "loopback" );
    config.loopback_hub = rocketnet_test_loopback_hub();
    return rocketnet_client_transport_create_current( NULL, token, &config, time );
}

static void wire_totals_send_payloads( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server, double * time )
{
    uint8_t payload[32];

    for ( int round = 0; round < 3; round++ )
    {
        memset( payload, round + 1, sizeof( payload ) );

        for ( int i = 0; i < 4; i++ )
        {
            rocketnet_client_transport_send_packet( client, payload, (int) sizeof( payload ) );
            rocketnet_server_transport_send_packet( server, 0, payload, (int) sizeof( payload ) );
        }

        rocketnet_server_transport_send_packets( server );
        wire_totals_pump( client, server, time, 4 );
    }

    const int num_payloads = rocketnet_server_transport_num_payloads( server );
    for ( int i = 0; i < num_payloads; i++ )
    {
        int payload_client_index = -1;
        int payload_bytes = 0;
        rocketnet_server_transport_payload( server, i, &payload_client_index, &payload_bytes );
    }

    uint8_t received[64];
    while ( rocketnet_client_transport_receive_packet( client, received, (int) sizeof( received ) ) > 0 )
    {
    }
}

void wire_totals_count_every_packet_and_byte()
{
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_t * server = wire_totals_server_create( "[::1]:0", 1000.0 );
    rocketnet_check( server != NULL );

    char address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    const int server_port = rocketnet_server_transport_port( server );
    snprintf( address, sizeof( address ), "[::1]:%d", server_port );

    double time = 1000.0;
    struct rocketnet_client_transport_t * client = wire_totals_client_create( address, 0x5701ULL, time );
    rocketnet_check( client != NULL );
    rocketnet_check( wire_totals_connect( client, server, &time ) );

    wire_totals_t client_totals, server_totals, slot_totals;
    wire_totals_client( client, &client_totals );
    wire_totals_server( server, &server_totals );
    wire_totals_slot( server, 0, &slot_totals );

    rocketnet_check( client_totals.packets_sent > 0 );
    rocketnet_check( client_totals.packets_received > 0 );

    // a slot's totals start at its assignment: the handshake before it counts
    // in the whole-server totals only (the server keeps no per-source totals
    // for traffic it has not authenticated). settle, then take the handshake
    // share, which is fixed from here on.

    rocketnet_check( wire_totals_drain( client, server, &time ) );
    wire_totals_server( server, &server_totals );
    wire_totals_slot( server, 0, &slot_totals );
    const wire_totals_t handshake = { server_totals.packets_sent - slot_totals.packets_sent,
                                      server_totals.packets_received - slot_totals.packets_received,
                                      server_totals.bytes_sent - slot_totals.bytes_sent,
                                      server_totals.bytes_received - slot_totals.bytes_received };
    rocketnet_check( handshake.packets_received > 0 && handshake.packets_sent > 0 );
    rocketnet_check( handshake.bytes_received > 0 && handshake.bytes_sent > 0 );

    wire_totals_send_payloads( client, server, &time );
    rocketnet_check( wire_totals_drain( client, server, &time ) );
    wire_totals_client( client, &client_totals );
    wire_totals_server( server, &server_totals );
    wire_totals_slot( server, 0, &slot_totals );

    rocketnet_check( client_totals.packets_sent == server_totals.packets_received );
    rocketnet_check( client_totals.bytes_sent == server_totals.bytes_received );
    rocketnet_check( server_totals.packets_sent == client_totals.packets_received );
    rocketnet_check( server_totals.bytes_sent == client_totals.bytes_received );
    rocketnet_check( server_totals.packets_sent == slot_totals.packets_sent + handshake.packets_sent );
    rocketnet_check( server_totals.bytes_sent == slot_totals.bytes_sent + handshake.bytes_sent );
    rocketnet_check( server_totals.packets_received == slot_totals.packets_received + handshake.packets_received );
    rocketnet_check( server_totals.bytes_received == slot_totals.bytes_received + handshake.bytes_received );

    const uint64_t packets_before_disconnect = client_totals.packets_sent;

    rocketnet_client_transport_disconnect( client );
    rocketnet_check( wire_totals_drain( client, server, &time ) );
    wire_totals_client( client, &client_totals );
    wire_totals_server( server, &server_totals );

    rocketnet_check( client_totals.packets_sent > packets_before_disconnect );
    rocketnet_check( client_totals.packets_sent == server_totals.packets_received );
    rocketnet_check( client_totals.bytes_sent == server_totals.bytes_received );
    rocketnet_check( server_totals.packets_sent == client_totals.packets_received );
    rocketnet_check( server_totals.bytes_sent == client_totals.bytes_received );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void wire_totals_reset_per_connection_not_per_server()
{
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_transport_t * server = wire_totals_server_create( "[::1]:0", 1000.0 );
    rocketnet_check( server != NULL );

    char address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    const int server_port = rocketnet_server_transport_port( server );
    snprintf( address, sizeof( address ), "[::1]:%d", server_port );

    double time = 1000.0;
    struct rocketnet_client_transport_t * first = wire_totals_client_create( address, 0x5702ULL, time );
    rocketnet_check( first != NULL );
    rocketnet_check( wire_totals_connect( first, server, &time ) );
    wire_totals_send_payloads( first, server, &time );

    // the payloads' fixed pumps do not wait for the client's receive thread:
    // read the first connection's totals once both directions agree

    rocketnet_check( wire_totals_drain( first, server, &time ) );

    wire_totals_t first_slot, first_server;
    wire_totals_slot( server, 0, &first_slot );
    wire_totals_server( server, &first_server );
    rocketnet_check( first_slot.packets_sent > 0 );
    rocketnet_check( first_slot.packets_received > 0 );

    rocketnet_client_transport_disconnect( first );

    for ( int i = 0; i < 200 && rocketnet_server_transport_num_connected_clients( server ) > 0; i++ )
    {
        wire_totals_pump( first, server, &time, 1 );
    }

    // the first client's queued sends may still be in flight after the
    // disconnect: wait on the totals agreeing so a late packet cannot land
    // after the baseline below

    rocketnet_check( wire_totals_drain( first, server, &time ) );

    wire_totals_t free_slot;
    wire_totals_slot( server, 0, &free_slot );
    rocketnet_check( free_slot.packets_sent == 0 );
    rocketnet_check( free_slot.packets_received == 0 );
    rocketnet_check( free_slot.bytes_sent == 0 );
    rocketnet_check( free_slot.bytes_received == 0 );

    wire_totals_t before_second;
    wire_totals_server( server, &before_second );

    struct rocketnet_client_transport_t * second = wire_totals_client_create( address, 0x5703ULL, time );
    rocketnet_check( second != NULL );
    rocketnet_check( wire_totals_connect( second, server, &time ) );
    rocketnet_check( wire_totals_drain_since( second, server, &before_second, &time ) );

    wire_totals_t second_slot, second_server, second_client;
    wire_totals_slot( server, 0, &second_slot );
    wire_totals_server( server, &second_server );
    wire_totals_client( second, &second_client );

    // the reused slot holds this connection's traffic since its assignment and
    // nothing of the first connection's: it is above zero and below this
    // client's own totals by exactly the handshake before the assignment

    rocketnet_check( second_slot.packets_sent > 0 && second_slot.packets_sent < second_client.packets_received );
    rocketnet_check( second_slot.packets_received > 0 && second_slot.packets_received < second_client.packets_sent );
    rocketnet_check( second_slot.bytes_sent > 0 && second_slot.bytes_sent < second_client.bytes_received );
    rocketnet_check( second_slot.bytes_received > 0 && second_slot.bytes_received < second_client.bytes_sent );
    rocketnet_check( second_server.packets_sent > first_server.packets_sent );
    rocketnet_check( second_server.packets_received > first_server.packets_received );

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( second );
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( first );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

// The wire totals count each packet's own IP header: an IPv4 client adds 28 bytes
// (20 + 8) and an IPv6 client adds 48 (40 + 8). One exchange per family, with a
// settled baseline, then N packets each way whose sealed UDP payload sizes are
// known from finish_packet, so each counter delta is exact.

static bool wire_bytes_per_family_measure( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server,
                                           double * time_in, int ip_udp_header_bytes );

static bool wire_bytes_per_family_exchange( const char * public_address, const char * connect_host,
                                            uint64_t client_id, int ip_udp_header_bytes )
{
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    double time = 1000.0;

    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 1;
    server_config.token_epoch_unix_seconds = WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", "portable" );

    int server_status = -1;
    struct rocketnet_server_transport_t * server = rocketnet_server_transport_create_internal( NULL, public_address, &server_config, time, &server_status );
    rocketnet_check( server != NULL );
    rocketnet_check( server_status == ROCKETNET_STATUS_OK );

    char address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    const int server_port = rocketnet_server_transport_port( server );
    snprintf( address, sizeof( address ), "%s:%d", connect_host, server_port );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( address, client_id, rocketnet_functional_token_timestamp( WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS, time ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    client_config.token_epoch_unix_seconds = WIRE_TOTALS_TOKEN_EPOCH_UNIX_SECONDS;
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", "portable" );

    struct rocketnet_client_transport_t * client = rocketnet_client_transport_create( NULL, connect_token, &client_config, time );
    rocketnet_check( client != NULL );

    // a handshake that never completes ends the attempt as loss does: under
    // the machine's loss every handshake packet can be lost in turn. The
    // case's deadline still fails a client that never connects.

    bool exchanged = false;
    if ( !wire_totals_connect( client, server, &time ) )
    {
        printf( "wire_bytes_per_family %s: the client did not connect within 5000 pumps\n", public_address );
    }
    else
    {
        const wire_drain_result_t settled = wire_totals_drain_judged( client, server, &time, "wire_bytes_per_family baseline" );
        rocketnet_check( settled != WIRE_DRAIN_DOUBLE_COUNT );

        exchanged = settled == WIRE_DRAIN_EQUAL && wire_bytes_per_family_measure( client, server, &time, ip_udp_header_bytes );
    }

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( client );
    rocketnet_server_transport_stop( server );
    rocketnet_server_transport_update( server, time );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( server );

    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );

    return exchanged;
}

// N packets each way from a settled baseline, every counter delta exact.
// false when the totals did not settle (a datagram was lost) or a keep-alive
// crossed the measured window.

static bool wire_bytes_per_family_measure( struct rocketnet_client_transport_t * client, struct rocketnet_server_transport_t * server,
                                           double * time_in, int ip_udp_header_bytes )
{
    double time = *time_in;

    wire_totals_t client_before, server_before;
    wire_totals_client( client, &client_before );
    wire_totals_server( server, &server_before );

    const uint64_t client_ack_before = rocketnet_client_transport_counters( client )->values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED];
    const uint64_t server_ack_before = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_ACK_RECEIVED];
    const uint64_t client_keep_alive_before = rocketnet_client_transport_counters( client )->values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_RECEIVED];
    const uint64_t server_keep_alive_before = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_KEEP_ALIVE_RECEIVED];
    const int payload_count = 4;
    const int payload_bytes = 64;
    uint8_t payload[64];
    uint64_t client_wire = 0;
    uint64_t server_wire = 0;

    for ( int i = 0; i < payload_count; i++ )
    {
        memset( payload, i + 1, sizeof( payload ) );

        struct rocketnet_packet_context_t context;
        uint8_t * data = rocketnet_client_transport_start_packet( client, payload_bytes, &context );
        rocketnet_check( data != NULL );
        memcpy( data, payload, payload_bytes );

        const int wire_bytes = rocketnet_client_transport_finish_packet( client, &context, payload_bytes );
        rocketnet_check( wire_bytes > 0 );
        client_wire += (uint64_t) wire_bytes;
    }

    rocketnet_client_transport_send_packets( client );

    for ( int i = 0; i < payload_count; i++ )
    {
        memset( payload, 0x80 + i, sizeof( payload ) );

        struct rocketnet_packet_context_t context;
        uint8_t * data = rocketnet_server_transport_start_packet( server, 0, payload_bytes, &context );
        rocketnet_check( data != NULL );
        memcpy( data, payload, payload_bytes );

        const int wire_bytes = rocketnet_server_transport_finish_packet( server, &context, payload_bytes );
        rocketnet_check( wire_bytes > 0 );
        server_wire += (uint64_t) wire_bytes;
    }

    rocketnet_server_transport_send_packets( server );

    const wire_drain_result_t drained = wire_totals_drain_judged( client, server, &time, "wire_bytes_per_family exchange" );
    *time_in = time;
    rocketnet_check( drained != WIRE_DRAIN_DOUBLE_COUNT );
    if ( drained == WIRE_DRAIN_LOST )
    {
        return false;
    }

    // the window must carry only the payloads and their acknowledgments. A
    // drain that took longer than the keep-alive interval (a loaded machine
    // starving the client's receive thread) lets a keep-alive cross it, whose
    // size the test does not know: that window measures nothing exact, so
    // the case tries again.

    const uint64_t client_keep_alives = rocketnet_client_transport_counters( client )->values[ROCKETNET_COUNTER_CLIENT_KEEP_ALIVE_RECEIVED] - client_keep_alive_before;
    const uint64_t server_keep_alives = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_KEEP_ALIVE_RECEIVED] - server_keep_alive_before;
    if ( client_keep_alives != 0 || server_keep_alives != 0 )
    {
        printf( "wire_bytes_per_family exchange: %llu keep-alives reached the server and %llu the client inside the measured window\n",
                (unsigned long long) server_keep_alives, (unsigned long long) client_keep_alives );
        return false;
    }

    wire_totals_t client_after, server_after;
    wire_totals_client( client, &client_after );
    wire_totals_server( server, &server_after );

    // RN-1 t15: the four payloads elicit standalone acknowledgments. Their
    // receive counters independently identify the extra wire packets. All
    // sequences here are contiguous, so each ACK has the minimum block.

    const uint64_t client_acks = rocketnet_server_transport_counters( server )->values[ROCKETNET_COUNTER_ACK_RECEIVED] - server_ack_before;
    const uint64_t server_acks = rocketnet_client_transport_counters( client )->values[ROCKETNET_COUNTER_CLIENT_ACK_RECEIVED] - client_ack_before;
    const uint64_t headers = (uint64_t) payload_count * (uint64_t) ip_udp_header_bytes;
    client_wire += client_acks * (uint64_t) ( ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES + ip_udp_header_bytes );
    server_wire += server_acks * (uint64_t) ( ROCKETNET_CONNECTION_ACK_MIN_WIRE_BYTES + ip_udp_header_bytes );
    rocketnet_check( client_after.packets_sent - client_before.packets_sent == (uint64_t) payload_count + client_acks );
    rocketnet_check( client_after.packets_received - client_before.packets_received == (uint64_t) payload_count + server_acks );
    rocketnet_check( server_after.packets_sent - server_before.packets_sent == (uint64_t) payload_count + server_acks );
    rocketnet_check( server_after.packets_received - server_before.packets_received == (uint64_t) payload_count + client_acks );
    rocketnet_check( client_after.bytes_sent - client_before.bytes_sent == client_wire + headers );
    rocketnet_check( server_after.bytes_received - server_before.bytes_received == client_wire + headers );
    rocketnet_check( server_after.bytes_sent - server_before.bytes_sent == server_wire + headers );
    rocketnet_check( client_after.bytes_received - client_before.bytes_received == server_wire + headers );

    return true;
}

// A lost loopback datagram is the machine, not the library, and on a Mac no
// counter says so: run the whole exchange again on a fresh server, client and
// sockets until one exchange settles cleanly, for at most half the case's
// target time (the other half is the other family's). An exchange that never
// settles in that time, a double count, and every exact counter check of a
// clean window still fail.

static void wire_bytes_per_family( const char * public_address, const char * connect_host, uint64_t client_id, int ip_udp_header_bytes )
{
    const double deadline = rocketnet_platform_time() + ROCKETNET_FUNCTIONAL_CASE_TARGET_SECONDS * ROCKETNET_FUNCTIONAL_TIME_SCALE / 2.0;

    for ( int attempt = 1;; attempt++ )
    {
        if ( wire_bytes_per_family_exchange( public_address, connect_host, client_id, ip_udp_header_bytes ) )
        {
            if ( attempt > 1 )
            {
                printf( "wire_bytes_per_family %s: attempt %d settled\n", public_address, attempt );
            }
            return;
        }

        const bool expired = rocketnet_platform_time() >= deadline;
        printf( "wire_bytes_per_family %s: attempt %d did not settle cleanly; %s\n", public_address, attempt,
                expired ? "the case's deadline has passed" : "running the exchange again on fresh sockets" );
        rocketnet_check( !expired );
    }
}

void test_transport_wire_bytes_per_family()
{
    wire_bytes_per_family( "127.0.0.1:0", "127.0.0.1", 0x5704ULL,
                           ROCKETNET_IPV4_HEADER_BYTES + ROCKETNET_UDP_HEADER_BYTES );
    wire_bytes_per_family( "[::1]:0", "[::1]", 0x5705ULL,
                           ROCKETNET_IPV6_HEADER_BYTES + ROCKETNET_UDP_HEADER_BYTES );
}

struct rocketnet_functional_test_t
{
    const char * name;
    void ( *function )();
    bool ( *runs_here )(); // NULL: every host; else the case is in the suite only where it returns true
};

#if ROCKETNET_DEV
extern void test_client_destroy_early_threaded_frees();
extern void test_server_destroy_early_threaded_frees();
extern void test_client_destroy_early_threaded_keeps_then_frees();
extern void test_server_destroy_early_threaded_keeps_then_frees();
#endif // bodies live in destroy_early_keep.cpp, not in the production executable
extern void rocketnet_test_real_environment_dev_session_sequence_start();
extern void rocketnet_test_real_environment_log_level_before_init();
extern void rocketnet_test_real_environment_config_precedence_and_invalid();
extern void rocketnet_test_real_environment_client_step_driven();
extern void rocketnet_test_real_environment_dev_simulator_number();
extern void rocketnet_test_real_environment_server_ipv4_address();

// POSIX lifecycle stress: real sockets, counted file descriptors and threads
// (and on Linux locked memory), in tests/functional/posix_lifecycle_stress.cpp.
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_posix_init_term_1000();
extern void rocketnet_test_posix_server_create_destroy_1000();
extern void rocketnet_test_posix_client_create_destroy_1000();
extern void rocketnet_test_posix_server_restart_same_port_100();
extern void rocketnet_test_posix_destroy_under_traffic_100();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_posix_connect_disconnect_1000_portable_portable();
extern void rocketnet_test_posix_connect_disconnect_1000_portable_msgx();
extern void rocketnet_test_posix_connect_disconnect_1000_msgx_portable();
extern void rocketnet_test_posix_connect_disconnect_1000_msgx_msgx();
extern void rocketnet_test_posix_server_create_destroy_1000_portable();
extern void rocketnet_test_posix_server_create_destroy_1000_msgx();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
// one case per Linux server cell
extern bool rocketnet_test_posix_io_uring_offered();
extern bool rocketnet_test_posix_xdp_offered();
extern void rocketnet_test_posix_init_term_1000_portable();
extern void rocketnet_test_posix_init_term_1000_gso();
extern void rocketnet_test_posix_init_term_1000_io_uring();
extern void rocketnet_test_posix_init_term_1000_xdp();
extern void rocketnet_test_posix_server_create_destroy_1000_portable();
extern void rocketnet_test_posix_server_create_destroy_1000_gso();
extern void rocketnet_test_posix_server_create_destroy_1000_io_uring();
extern void rocketnet_test_posix_server_create_destroy_1000_xdp();
extern void rocketnet_test_posix_client_create_destroy_1000_portable();
extern void rocketnet_test_posix_client_create_destroy_1000_gso();
extern void rocketnet_test_posix_client_create_destroy_1000_io_uring();
extern void rocketnet_test_posix_client_create_destroy_1000_xdp();
extern void rocketnet_test_posix_server_restart_same_port_100_portable();
extern void rocketnet_test_posix_server_restart_same_port_100_gso();
extern void rocketnet_test_posix_server_restart_same_port_100_io_uring();
extern void rocketnet_test_posix_server_restart_same_port_100_xdp();
extern void rocketnet_test_posix_connect_disconnect_1000_portable();
extern void rocketnet_test_posix_connect_disconnect_1000_gso();
extern void rocketnet_test_posix_connect_disconnect_1000_io_uring();
extern void rocketnet_test_posix_connect_disconnect_1000_xdp();
extern void rocketnet_test_posix_destroy_under_traffic_100_portable();
extern void rocketnet_test_posix_destroy_under_traffic_100_gso();
extern void rocketnet_test_posix_destroy_under_traffic_100_io_uring();
extern void rocketnet_test_posix_destroy_under_traffic_100_xdp();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX

// the channel harness smoke cases (tests/functional/channel_smoke.cpp, picked up by
// the tests/functional/channel_*.cpp glob)
extern void harness_one_message_each_way_lossless();
extern void harness_one_message_each_way_lossy();
extern void harness_lossy_100_percent_negative_control();
extern void harness_no_allocation_after_create();
extern void harness_collect_preserves_other_channels();
extern void unreliable_receipts_over_lossy_link();
extern void promoted_receipts_over_lossy_reliable_blocks();
extern void reliable_receipts_over_lossy_link();
extern void state_stream_never_goes_backwards_over_lossy_link();
extern void reliable_state_stream_over_lossy_link();
extern void reliable_sequenced_long_run_across_epochs();
extern void reliable_sequenced_held_record_released();
extern void large_unreliable_sequenced_promotes_to_reliable();
extern void ordered_256k_chunked_stream_over_lossy_reordering_link();
extern void ordered_small_and_large_interleaved();
extern void config_mismatch_over_loopback();
extern void config_equal_over_lossy_loopback();
extern void config_mismatch_over_loopback_default();
extern void config_equal_over_lossy_loopback_default();
extern void reliable_receive_full_ordered_gap_recovers();
extern void reliable_receive_full_recovers_all_modes();
extern void reliable_receive_full_partial_packet_recovers();
extern void reliable_receive_full_recovers_client_to_server();
extern void reliable_receive_full_recovers_server_to_client();
extern void reliable_mixed_sizes_over_lossy_link();
extern void reliable_duplicate_after_gap_delivered_once();
extern void unreliable_at_most_once_over_duplicating_link();
extern void unreliable_dropped_while_reliable_waits_never_arrives();
extern void unreliable_dropped_when_builder_out_of_budget_never_arrives();
extern void control_disconnect_burst_each_end();
extern void control_standalone_ack_each_end();
extern void control_denied_when_server_full();
extern void default_one_mib_messages_all_modes();
extern void unreliable_small_messages_pack_in_place();
extern void unreliable_over_receive_budget_dropped_and_counted();
extern void reliable_delivered_when_unreliable_budget_full();
extern void resend_timing_table_over_lossy_links();
extern void resend_timing_table_over_lossy_links_default();
extern void block_resend_cost_over_long_path();
extern void rocketnet_test_cpp_transports_connect_over_loopback();
extern void live_message_matrix_loopback();
#if ROCKETNET_DEV
extern void live_message_matrix_late_probes();
#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
// the loopback client woken by a send, not polling (tests/functional/loopback_latency.cpp)
extern void rocketnet_test_loopback_client_woken_by_send();
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
#endif // #if ROCKETNET_DEV
extern void rocketnet_test_server_async_delivery_with_max_clients();

// the receive buffer sizing cases (tests/functional/server_receive_low_tick.cpp):
// the server socket's request is the formula's value at its max_clients, the
// grant is read back and a short grant names the limit to raise. The
// low-tick case (1000 clients at 256 kbps against a server updating at 10 Hz)
// reads the kernel drop count from procfs, so it is a Linux case. It is absent
// from the default suite and registered only when the load measurement is
// explicitly requested; its delivery and connection outcomes are gates while
// drop count and update cost remain measurements.
extern void rocketnet_test_server_receive_buffer_sized_from_max_clients();
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_server_gso_receive_buffer_request();
extern void rocketnet_test_server_receive_1000_clients_256kbps_10hz();
extern bool rocketnet_test_server_receive_low_tick_measurement_requested();
// receive latency (tests/functional/receive_latency.cpp): a message sent well
// inside a frame is returned by the first update after its send, one case per
// transport row
extern void rocketnet_test_receive_latency_server_gso();
extern void rocketnet_test_receive_latency_server_io_uring();
extern void rocketnet_test_receive_latency_server_xdp();
extern void rocketnet_test_receive_latency_client_gso();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_receive_latency_client_portable();
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
extern void rocketnet_test_receive_latency_client_iocp();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_receive_latency_server_msgx();
extern void rocketnet_test_receive_latency_client_msgx();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
// receive latency (tests/functional/receive_latency.cpp) on the Windows
// server transports
extern void rocketnet_test_receive_latency_server_rio();
extern void rocketnet_test_receive_latency_server_iocp();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
// oversize, runt and garbage datagrams at every Windows receive path (tests/functional/windows_socket_errors.cpp)
extern void windows_server_drops_oversize_datagram_portable_ipv4();
extern void windows_server_drops_oversize_datagram_portable_ipv6();
extern void windows_server_drops_oversize_datagram_iocp_ipv4();
extern void windows_server_drops_oversize_datagram_iocp_ipv6();
extern void windows_server_drops_oversize_datagram_rio_ipv4();
extern void windows_server_drops_oversize_datagram_rio_ipv6();
extern void windows_server_drops_runt_and_garbage_portable_ipv4();
extern void windows_server_drops_runt_and_garbage_portable_ipv6();
extern void windows_server_drops_runt_and_garbage_iocp_ipv4();
extern void windows_server_drops_runt_and_garbage_iocp_ipv6();
extern void windows_server_drops_runt_and_garbage_rio_ipv4();
extern void windows_server_drops_runt_and_garbage_rio_ipv6();
extern void windows_server_counts_oversize_as_prefilter_too_large_iocp();
extern void windows_server_counts_oversize_as_prefilter_too_large_rio();
extern void windows_server_counts_runt_as_prefilter_too_short_rio();
#if ROCKETNET_DEV
extern void windows_server_rio_failed_receives_reach_the_server();
#endif // #if ROCKETNET_DEV
extern void windows_client_drops_oversize_and_garbage_ipv4();
extern void windows_client_drops_oversize_and_garbage_ipv6();
extern void windows_client_drops_oversize_and_garbage_iocp_ipv4();
extern void windows_client_drops_oversize_and_garbage_iocp_ipv6();
extern void windows_per_packet_receive_counts_empty_datagram_ipv4();
extern void windows_per_packet_receive_counts_empty_datagram_ipv6();
// Windows lifecycle stress: 1000 cycles per case with handles, threads and
// private bytes counted (tests/functional/windows_lifecycle_stress.cpp). One row per
// case per server cell: portable, iocp and rio.
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
extern void rocketnet_test_windows_init_term_1000_portable();
extern void rocketnet_test_windows_server_create_destroy_1000_portable();
extern void rocketnet_test_windows_client_create_destroy_1000_portable();
extern void rocketnet_test_windows_connect_disconnect_1000_portable();
extern void rocketnet_test_windows_server_restart_1000_portable();
extern void rocketnet_test_windows_init_term_1000_iocp();
extern void rocketnet_test_windows_server_create_destroy_1000_iocp();
extern void rocketnet_test_windows_client_create_destroy_1000_iocp();
extern void rocketnet_test_windows_connect_disconnect_1000_iocp();
extern void rocketnet_test_windows_server_restart_1000_iocp();
extern void rocketnet_test_windows_init_term_1000_rio();
extern void rocketnet_test_windows_server_create_destroy_1000_rio();
extern void rocketnet_test_windows_client_create_destroy_1000_rio();
extern void rocketnet_test_windows_connect_disconnect_1000_rio();
extern void rocketnet_test_windows_server_restart_1000_rio();
extern void rocketnet_test_windows_lifecycle_ledger();
extern void rocketnet_test_windows_lifecycle_memory_accounting();
extern void rocketnet_test_windows_free_sparse_block_working_set();
extern void rocketnet_test_windows_auto_falls_past_iocp();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
// a hard-killed client never stalls a Windows receive (tests/functional/windows_connreset.cpp)
extern void windows_connreset_hard_killed_client_portable_ipv4();
extern void windows_connreset_hard_killed_client_portable_ipv6();
extern void windows_connreset_hard_killed_client_iocp_ipv4();
extern void windows_connreset_hard_killed_client_iocp_ipv6();
extern void windows_connreset_hard_killed_client_iocp_plain_ipv4();
extern void windows_connreset_hard_killed_client_iocp_plain_ipv6();
extern void windows_connreset_hard_killed_client_rio_ipv4();
extern void windows_connreset_hard_killed_client_rio_ipv6();
extern void windows_connreset_send_to_closed_port_portable_ipv4();
extern void windows_connreset_send_to_closed_port_portable_ipv6();
extern void windows_connreset_send_to_closed_port_iocp_ipv4();
extern void windows_connreset_send_to_closed_port_iocp_ipv6();
extern void windows_connreset_send_to_closed_port_iocp_plain_ipv4();
extern void windows_connreset_send_to_closed_port_iocp_plain_ipv6();
extern void windows_connreset_send_to_closed_port_rio_ipv4();
extern void windows_connreset_send_to_closed_port_rio_ipv6();
extern void windows_client_connreset_server_gone_ipv4();
extern void windows_client_connreset_server_gone_ipv6();
extern void windows_connreset_child_client();
extern void windows_connreset_child_parent();
extern void windows_connreset_child_dies_with_its_parent();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

// A destroyed client's receive thread always exits: destroy stores quit and
// wakes the receive thread's wait explicitly before the join. These cases use
// real threads and real waits, so they run here, not in the unit suite.

#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

struct rocketnet_test_receive_thread_quit_waiter_t
{
    std::atomic<int> about_to_wait;
    std::atomic<int> waits_done;
};

static void rocketnet_test_receive_thread_quit_long_wait( rocketnet_platform_thread_t * thread, void * data )
{
    rocketnet_test_receive_thread_quit_waiter_t * waiter = (rocketnet_test_receive_thread_quit_waiter_t *) data;
    waiter->about_to_wait.store( 1, std::memory_order_release );

    // an hour-long wait: only the wake ends it within the test

    rocketnet_platform_thread_wait( thread, 3600.0 );

    // once woken, every later wait returns at once

    rocketnet_platform_thread_wait( thread, 3600.0 );
    waiter->waits_done.store( 2, std::memory_order_release );
}

// the wake ends a wait whose timeout would not fire for an hour, whether the
// wake lands before the wait starts or during it, and stays set for later
// waits. Odd rounds wake at once (mostly before the wait), even rounds wake
// after the thread reaches its wait (mostly during it). A lost wake hangs the
// case, and the suite's time limit reports it.
void rocketnet_test_client_receive_thread_quit_wake_ends_a_long_wait()
{
    for ( int i = 0; i < 100; i++ )
    {
        rocketnet_test_receive_thread_quit_waiter_t waiter;
        waiter.about_to_wait.store( 0 );
        waiter.waits_done.store( 0 );

        rocketnet_platform_thread_t * thread = rocketnet_platform_thread_create( NULL, rocketnet_test_receive_thread_quit_long_wait, &waiter );
        rocketnet_check( thread );

        if ( ( i & 1 ) == 0 )
        {
            while ( !waiter.about_to_wait.load( std::memory_order_acquire ) )
            {
            }
        }

        rocketnet_platform_thread_wake( thread );
        rocketnet_platform_thread_join( thread );
        rocketnet_platform_thread_destroy( thread );
        rocketnet_check( waiter.waits_done.load( std::memory_order_acquire ) == 2 );
    }
}

#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

// Every allocation rocketnet_server_start and rocketnet_client_connect make,
// refused in turn on real transports: each refusal is OUT_OF_MEMORY with the
// allocator's outstanding count back where it was before the call, and the
// call then succeeds on the same object. A success must come with the armed
// allocation never reached, so a create that dropped its OUT_OF_MEMORY and
// was passed over for another candidate fails the sweep. Every server
// transport this platform lists (rocketnet_server_transport_io_availability)
// is swept pinned on its own, with its own client transport where the client
// list has it and portable where not, and the automatic transport order once; a listed
// transport that is not granted fails the sweep. Three are printed and
// skipped, each for a reason this host reports: loopback opens no socket and
// allocates nothing in its create (the unit loopback walks sweep it); xdp
// binds an explicit public port as root in a veth namespace (the xdp matrix
// cell); io_uring where the kernel disables it. The environment's transport
// pins are set aside for the sweep. Every transport create writes
// OUT_OF_MEMORY at the allocation that failed (rocketnet_create_status,
// sdk/rocketnet_internal.h).

struct rocketnet_test_oom_sweep_allocator_t
{
    std::atomic<int> live;
    std::atomic<int> calls;
    std::atomic<int> fail_at;
};

static void * rocketnet_test_oom_sweep_allocate( void * context, size_t bytes )
{
    rocketnet_test_oom_sweep_allocator_t * state = (rocketnet_test_oom_sweep_allocator_t *) context;
    const int call = ++state->calls;
    if ( state->fail_at.load() == call )
    {
        return NULL;
    }
    void * p = malloc( bytes );
    if ( p )
    {
        ++state->live;
    }
    return p;
}

static void rocketnet_test_oom_sweep_release( void * context, void * pointer )
{
    rocketnet_test_oom_sweep_allocator_t * state = (rocketnet_test_oom_sweep_allocator_t *) context;
    if ( !pointer )
    {
        return;
    }
    --state->live;
    free( pointer );
}

struct rocketnet_test_oom_sweep_keys_t
{
    uint64_t protocol_id;
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
};

// production keys, so the sweep runs in a production build as well

static void rocketnet_test_oom_sweep_keys( rocketnet_test_oom_sweep_keys_t * keys )
{
    keys->protocol_id = 0x57E9011FEC7C1E02ULL;
    for ( int i = 0; i < ROCKETNET_SERVER_KEY_BYTES; ++i )
    {
        keys->server_key[i] = (uint8_t) ( 0x5C ^ i );
    }
}

static struct rocketnet_server_t * rocketnet_test_oom_sweep_server( rocketnet_test_oom_sweep_allocator_t * state, const rocketnet_test_oom_sweep_keys_t * keys, const char * transport )
{
    struct rocketnet_server_config_t config;
    rocketnet_server_default_config( &config );
    config.protocol_id = keys->protocol_id;
    memcpy( config.server_key, keys->server_key, sizeof( config.server_key ) );
    config.max_clients = 2;
    if ( transport )
    {
        config.transport = transport;
    }

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( state, "127.0.0.1:0", NULL, &config, &status );
    rocketnet_check( server );
    return server;
}

static struct rocketnet_client_t * rocketnet_test_oom_sweep_client( rocketnet_test_oom_sweep_allocator_t * state, const char * transport )
{
    struct rocketnet_client_config_t config;
    rocketnet_client_default_config( &config );
    if ( transport )
    {
        config.transport = transport;
    }

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    struct rocketnet_client_t * client = rocketnet_client_create( state, &config, &status );
    rocketnet_check( client );
    return client;
}

// rocketnet_time keeps the origin of the first init across term and init:
// it never goes backwards (rocketnet.h: monotonic elapsed seconds). Real
// clock, so functional.

void rocketnet_test_time_keeps_its_origin_across_reinit()
{
    while ( rocketnet_time() < 0.02 )
    {
    }

    const double before = rocketnet_time();
    rocketnet_check( rocketnet_term() == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_time() >= before );
}

static void rocketnet_test_oom_sweep( const char * server_transport, const char * client_transport )
{
    const char * name = server_transport ? server_transport : "auto";

    rocketnet_test_oom_sweep_allocator_t state;
    state.live = 0;
    state.calls = 0;
    state.fail_at = 0;

    rocketnet_check( rocketnet_term() == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_init( &state, rocketnet_test_oom_sweep_allocate, rocketnet_test_oom_sweep_release ) == ROCKETNET_STATUS_OK );

    rocketnet_test_oom_sweep_keys_t keys;
    rocketnet_test_oom_sweep_keys( &keys );

    // the host grants the server transport itself, or the rung is skipped

    struct rocketnet_server_t * probe = rocketnet_test_oom_sweep_server( &state, &keys, server_transport );
    const enum rocketnet_status_t probe_status = rocketnet_server_start( probe );
    const bool probe_granted = probe_status == ROCKETNET_STATUS_OK &&
                               ( !server_transport || strcmp( rocketnet_server_transport_name( probe ), server_transport ) == 0 );
    rn_cli_server_stop_and_destroy( probe );
    if ( !probe_granted )
    {
        printf( "out of memory sweep: server transport %s is listed but not granted (%s)\n", name, rocketnet_status_name( probe_status ) );
    }
    rocketnet_check( probe_granted );

    struct rocketnet_server_t * server = rocketnet_test_oom_sweep_server( &state, &keys, server_transport );

    int start_refusals = 0;
    for ( int k = 1;; k++ )
    {
        rocketnet_check( k < 4096 );
        const int live_before = state.live.load();
        const int armed = state.calls.load() + k;
        state.fail_at = armed;
        const enum rocketnet_status_t start_status = rocketnet_server_start( server );
        const int reached = state.calls.load();
        state.fail_at = 0;
        if ( start_status == ROCKETNET_STATUS_OK )
        {
            // every allocation start makes came before the armed one
            if ( reached >= armed )
            {
                printf( "out of memory sweep: server transport %s started with allocation %d refused\n", name, k );
            }
            rocketnet_check( reached < armed );
            rocketnet_check( !server_transport || strcmp( rocketnet_server_transport_name( server ), server_transport ) == 0 );
            break;
        }
        if ( start_status != ROCKETNET_STATUS_OUT_OF_MEMORY )
        {
            printf( "out of memory sweep: server transport %s start refusal %d: %s\n", name, k, rocketnet_status_name( start_status ) );
        }
        rocketnet_check( start_status == ROCKETNET_STATUS_OUT_OF_MEMORY );
        rocketnet_check( state.live.load() == live_before );
        start_refusals++;
    }
    rocketnet_check( start_refusals > 0 );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    rocketnet_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ) );


    const char * server_addresses[] = { server_address };
    uint8_t token_bytes[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_production_connect_token( keys.server_key, keys.protocol_id, server_addresses, 1,
                                                               0xC11E18ULL, 0, 1ULL << 40, 5, NULL, token_bytes, sizeof( token_bytes ) ) == ROCKETNET_STATUS_OK );
    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    rocketnet_check( rocketnet_base64_encode_data( token_bytes, sizeof( token_bytes ), token, sizeof( token ) ) == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );

    // the host grants the client transport, or the connect half is skipped

    const char * client_name = client_transport ? client_transport : "auto";
    struct rocketnet_client_t * client_probe = rocketnet_test_oom_sweep_client( &state, client_transport );
    const enum rocketnet_status_t client_probe_status = rocketnet_client_connect( client_probe, token );
    const bool client_granted = client_probe_status == ROCKETNET_STATUS_OK &&
                                ( !client_transport || strcmp( rocketnet_client_transport_name( client_probe ), client_transport ) == 0 );
    rn_cli_client_stop_and_destroy( client_probe, 1000.0 );

    if ( !client_granted )
    {
        printf( "out of memory sweep: client transport %s is listed but not granted (%s)\n", client_name, rocketnet_status_name( client_probe_status ) );
    }
    rocketnet_check( client_granted );

    {
        struct rocketnet_client_t * client = rocketnet_test_oom_sweep_client( &state, client_transport );

        int connect_refusals = 0;
        for ( int k = 1;; k++ )
        {
            rocketnet_check( k < 4096 );
            const int live_before = state.live.load();
            const int armed = state.calls.load() + k;
            state.fail_at = armed;
            const enum rocketnet_status_t connect_status = rocketnet_client_connect( client, token );
            const int reached = state.calls.load();
            state.fail_at = 0;
            if ( connect_status == ROCKETNET_STATUS_OK )
            {
                // every allocation connect makes came before the armed one
                if ( reached >= armed )
                {
                    printf( "out of memory sweep: client transport %s connected with allocation %d refused\n", client_name, k );
                }
                rocketnet_check( reached < armed );
                rocketnet_check( !client_transport || strcmp( rocketnet_client_transport_name( client ), client_transport ) == 0 );
                break;
            }
            if ( connect_status != ROCKETNET_STATUS_OUT_OF_MEMORY )
            {
                printf( "out of memory sweep: client transport %s connect refusal %d: %s\n", client_name, k, rocketnet_status_name( connect_status ) );
            }
            rocketnet_check( connect_status == ROCKETNET_STATUS_OUT_OF_MEMORY );
            rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );
            rocketnet_check( state.live.load() == live_before );
            connect_refusals++;
        }
        rocketnet_check( connect_refusals > 0 );
        printf( "out of memory sweep: client transport %s swept (%d refusals)\n", client_name, connect_refusals );

        rn_cli_client_stop_and_destroy( client, 1000.0 );
    }

    rn_cli_server_stop_and_destroy( server );

    printf( "out of memory sweep: server transport %s swept (%d refusals)\n", name, start_refusals );

    rocketnet_check( rocketnet_term() == ROCKETNET_STATUS_OK );
    rocketnet_check( state.live.load() == 0 );
    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
}

// the reason a listed server transport is not swept on this host, or NULL

static const char * rocketnet_test_oom_sweep_not_offered( const char * transport )
{
    if ( strcmp( transport, "loopback" ) == 0 )
    {
        return "opens no socket and allocates nothing in its create; the unit loopback walks sweep it";
    }
    if ( strcmp( transport, "xdp" ) == 0 )
    {
        return "binds an explicit public port as root in a veth namespace; the xdp matrix cell runs it";
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    if ( strcmp( transport, "io_uring" ) == 0 && !rocketnet_test_posix_io_uring_offered() )
    {
        return "this kernel disables io_uring";
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    return NULL;
}

void rocketnet_test_public_start_and_connect_out_of_memory_sweep()
{
    // the sweep's pins are the only pins: an environment pin would override them

    struct rocketnet_test_env_guard_t server_pin;
    struct rocketnet_test_env_guard_t client_pin;
    rocketnet_test_env_clear( &server_pin, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin, "ROCKETNET_CLIENT_TRANSPORT" );

    int num_servers = 0;
    const int * servers = rocketnet_server_transport_io_availability( &num_servers );
    int num_clients = 0;
    const int * clients = rocketnet_client_transport_io_availability( &num_clients );

    for ( int i = 0; i < num_servers; i++ )
    {
        const char * server_transport = rocketnet_transport_name( servers[i] );
        const char * reason = rocketnet_test_oom_sweep_not_offered( server_transport );
        if ( reason )
        {
            printf( "out of memory sweep: server transport %s skipped: %s\n", server_transport, reason );
            continue;
        }

        const char * client_transport = "portable";
        for ( int j = 0; j < num_clients; j++ )
        {
            if ( clients[j] == servers[i] )
            {
                client_transport = server_transport;
            }
        }

        rocketnet_test_oom_sweep( server_transport, client_transport );
    }

    rocketnet_test_oom_sweep( NULL, NULL );

    rocketnet_test_env_restore( &client_pin );
    rocketnet_test_env_restore( &server_pin );
}

// 1000 create and destroy cycles of a client transport whose receive thread
// polls the in-memory loopback transport: every destroy returns
void rocketnet_test_client_receive_thread_quit_destroy_joins_1000_times()
{
    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config_current( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", "loopback" );
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    const double game_time = 1000.0;

    for ( int i = 0; i < 1000; i++ )
    {
        // a fresh token each cycle: the client checks a token's expiry
        // against the unix clock, and a slow build (tsan) outlives a dev
        // token's lifetime across 1000 cycles. 127.0.0.1:40000 is never
        // opened: the loopback transport opens no socket

        uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
        rocketnet_check( rocketnet_write_test_connect_token( "127.0.0.1:40000", 1, rocketnet_functional_token_timestamp( client_config.token_epoch_unix_seconds, game_time ), token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

        struct rocketnet_client_transport_t * client = rocketnet_client_transport_create_current( NULL, token, &client_config, game_time );
        rocketnet_check( client != NULL );
        rn_native_client_transport_stop_and_destroy( client );
    }
}

#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

static void rocketnet_test_receive_thread_quit_wait_after_wake( rocketnet_platform_thread_t * thread, void * data )
{
    rocketnet_test_receive_thread_quit_waiter_t * waiter = (rocketnet_test_receive_thread_quit_waiter_t *) data;

    // the test wakes this thread before it sets about_to_wait, so both waits start after the wake

    while ( !waiter->about_to_wait.load( std::memory_order_acquire ) )
    {
    }

    // an hour-long wait: only the stored wake ends it within the test

    rocketnet_platform_thread_wait( thread, 3600.0 );

    // once woken, every later wait returns at once

    rocketnet_platform_thread_wait( thread, 3600.0 );
    waiter->waits_done.store( 2, std::memory_order_release );
}

// a wake stored before the wait starts ends the wait and every later one. A
// lost wake hangs the case, and the suite's time limit reports it.
void rocketnet_test_client_receive_thread_quit_wake_before_wait_returns()
{
    for ( int i = 0; i < 4; i++ )
    {
        rocketnet_test_receive_thread_quit_waiter_t waiter;
        waiter.about_to_wait.store( 0 );
        waiter.waits_done.store( 0 );

        rocketnet_platform_thread_t * thread = rocketnet_platform_thread_create( NULL, rocketnet_test_receive_thread_quit_wait_after_wake, &waiter );
        rocketnet_check( thread );
        rocketnet_platform_thread_wake( thread );
        waiter.about_to_wait.store( 1, std::memory_order_release );
        rocketnet_platform_thread_join( thread );
        rocketnet_platform_thread_destroy( thread );
        rocketnet_check( waiter.waits_done.load( std::memory_order_acquire ) == 2 );
    }
}

#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS

// A real client and server over the portable transport on 127.0.0.1 (port
// 0): the server disconnects the connected client, and the client state reads
// ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED once its update accepts the
// server's disconnect packet. Over real UDP every copy of that packet can be
// lost, and then the client ends on its own timeout as CONNECTION_TIMED_OUT;
// the exact SERVER_DISCONNECTED is checked on the lossless loopback transport
// (tests/test_unit_server_disconnected_reason.cpp,
// test_server_disconnect_sets_server_disconnected_reason).

#if ROCKETNET_DEV
static void rocketnet_test_public_client_reads_server_disconnected()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 2;
    server_config.transport = "portable";

    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    if ( server && rocketnet_server_start( server ) != ROCKETNET_STATUS_OK )
    {
        rn_cli_server_stop_and_destroy( server );
        server = NULL;
    }

    rocketnet_check( server );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    rocketnet_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ) );


    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    rocketnet_check( rocketnet_create_dev_connect_token( server_address, NULL, ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS, 78, ROCKETNET_DEV_PROTOCOL_ID, rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), NULL, token ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";

    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, NULL );
    if ( client && rocketnet_client_connect( client, token ) != ROCKETNET_STATUS_OK )
    {
        rn_cli_client_stop_and_destroy( client, 1000.0 );
        client = NULL;
    }

    rocketnet_check( client );

    const double wall_start = rocketnet_time();
    while ( rocketnet_time() - wall_start < 10.0 )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        rocketnet_client_update( client, now );
        rocketnet_client_send_packets( client );
        rocketnet_server_send_packets( server );
        if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED &&
             rocketnet_server_client_connected( server, rocketnet_client_index( client ) ) )
        {
            break;
        }
        rocketnet_sleep( 0.005 );
    }

    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED );

    const int index = rocketnet_client_index( client );
    rocketnet_server_disconnect_client( server, index );
    rocketnet_server_send_packets( server );

    // the disconnect packet ends it at once; a lost burst ends it by the
    // client's timeout plus the update margin (rocketnet_functional_client_end_seconds)

    const double client_end_seconds = rocketnet_functional_client_end_seconds();
    const double disconnect_start = rocketnet_time();
    while ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED && rocketnet_time() - disconnect_start < client_end_seconds )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        rocketnet_server_send_packets( server );
        rocketnet_client_update( client, now );
        rocketnet_sleep( 0.005 );
    }

    // CONNECTION_TIMED_OUT is allowed only because over UDP every disconnect
    // packet can be lost; any other state still fails

    const enum rocketnet_client_state_t end_state = rocketnet_client_state( client );
    if ( end_state != ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED )
    {
        printf( "%s: the client ended in %s after the server's disconnect\n", __func__, rocketnet_client_state_name( end_state ) );
    }
    rocketnet_check( end_state == ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED || end_state == ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT );
    rocketnet_check( !rocketnet_server_client_connected( server, index ) );

    rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - wall_start ) );
    rn_cli_server_stop_and_destroy( server );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}

// rocketnet_server_stop on a real server transport (proofs/tla/ServerStopSpread.tla
// FullBurstBeforeStopped and NoSendCutAtStop): eight portable clients connect
// over 127.0.0.1, the server stops, and the caller only polls
// rocketnet_server_stopped while the clients update. Every client reads
// ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED, well inside its timeout: the
// stop handed every burst over and stopped the I/O only after the transport
// finished sending it. A transport this host cannot run is a named skip (the
// row's runs_here predicate); a create or start that fails is red.

static void rocketnet_test_server_stop_disconnects_every_client( const char * transport )
{
    const int num_clients = 8;

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = num_clients;
    server_config.transport = transport;
    // the hub is read only when a pin names loopback, as the CI transport
    // matrix's loopback cell does
    server_config.loopback_hub = rocketnet_test_loopback_hub();

    // a transport this host cannot run is a named skip in the registry (its
    // runs_here predicate); here a create or start that fails is a failure
    enum rocketnet_status_t create_status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &create_status );
    if ( !server )
    {
        printf( "    %s server create failed: %s\n", transport, rocketnet_status_name( create_status ) );
    }
    rocketnet_check( server );
    rocketnet_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    rocketnet_check( rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) ) );


    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";
    client_config.loopback_hub = rocketnet_test_loopback_hub();

    struct rocketnet_client_t * clients[8] = {};
    for ( int i = 0; i < num_clients; i++ )
    {
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        rocketnet_check( rocketnet_create_dev_connect_token( server_address, NULL, ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS,
                                                             (uint64_t) ( 100 + i ), ROCKETNET_DEV_PROTOCOL_ID, rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), NULL, token ) == ROCKETNET_STATUS_OK );
        clients[i] = rocketnet_client_create( NULL, &client_config, NULL );
        rocketnet_check( clients[i] );
        rocketnet_check( rocketnet_client_connect( clients[i], token ) == ROCKETNET_STATUS_OK );
    }

    const double wall_start = rocketnet_time();
    int connected = 0;
    while ( rocketnet_time() - wall_start < 10.0 && connected < num_clients )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        connected = 0;
        for ( int i = 0; i < num_clients; i++ )
        {
            rocketnet_client_update( clients[i], now );
            rocketnet_client_send_packets( clients[i] );
            connected += rocketnet_client_state( clients[i] ) == ROCKETNET_CLIENT_STATE_CONNECTED;
        }
        rocketnet_server_send_packets( server );
        rocketnet_sleep( 0.005 );
    }

    rocketnet_check( connected == num_clients );

    const struct rocketnet_counters_t * counters = rocketnet_server_transport_counter_block( server );
    rocketnet_check( counters );
    const uint64_t send_failures_before = rocketnet_counter_value( counters, ROCKETNET_COUNTER_SEND_FAILED );

    rocketnet_server_stop( server );

    // the clients' timeout is ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS; the
    // disconnect packets end every connection well inside it.
    //
    // rocketnet_server_stopped is polled every pass, before the clients read:
    // each poll is the next stop step (rocketnet_server_transport_stop_step),
    // and the stop seals only the bursts its send room takes per step. Asked
    // only once every client had disconnected, a burst the first step had no
    // room for never left, and its client never heard the stop (a loaded
    // ASan host, nightly 44886138237, portable/gso).

    const double stop_start = rocketnet_time();
    int disconnected = 0;
    bool stopped = false;
    while ( rocketnet_time() - stop_start < 2.0 && ( disconnected < num_clients || !stopped ) )
    {
        stopped = rocketnet_server_stopped( server );
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        disconnected = 0;
        for ( int i = 0; i < num_clients; i++ )
        {
            rocketnet_client_update( clients[i], now );
            disconnected += rocketnet_client_state( clients[i] ) == ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED;
        }
        rocketnet_sleep( 0.005 );
    }

    for ( int i = 0; i < num_clients; i++ )
    {
        rocketnet_check( rocketnet_client_state( clients[i] ) == ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED );
    }
    rocketnet_check( rocketnet_server_stopped( server ) );

    // A disconnect can arrive even if other copies in its burst were dropped.
    // Refresh the retiring transport's counter before destroy releases it.
    counters = rocketnet_server_transport_counter_block( server );
    rocketnet_check( counters );
    const uint64_t send_failures_after = rocketnet_counter_value( counters, ROCKETNET_COUNTER_SEND_FAILED );
    if ( send_failures_after != send_failures_before )
    {
        printf( "%s stop send failures: before=%llu after=%llu\n", transport,
                (unsigned long long) send_failures_before, (unsigned long long) send_failures_after );
    }
    rocketnet_check( send_failures_after == send_failures_before );

    for ( int i = 0; i < num_clients; i++ )
    {
        rn_cli_client_stop_and_destroy( clients[i], 1000.0 + ( rocketnet_time() - wall_start ) );
    }
    rocketnet_server_destroy( server );
}

static void rocketnet_test_server_stop_disconnects_every_client_portable() { rocketnet_test_server_stop_disconnects_every_client( "portable" ); }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
static void rocketnet_test_server_stop_disconnects_every_client_gso() { rocketnet_test_server_stop_disconnects_every_client( "gso" ); }
static void rocketnet_test_server_stop_disconnects_every_client_io_uring() { rocketnet_test_server_stop_disconnects_every_client( "io_uring" ); }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
static void rocketnet_test_server_stop_disconnects_every_client_iocp() { rocketnet_test_server_stop_disconnects_every_client( "iocp" ); }
static void rocketnet_test_server_stop_disconnects_every_client_rio() { rocketnet_test_server_stop_disconnects_every_client( "rio" ); }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#endif // #if ROCKETNET_DEV

// A development connect token naming both families, 127.0.0.1 and [::1] at
// the server's port, against a portable server bound to 127.0.0.1 (port 0),
// from a client whose host reports no IPv6 stack (the seam
// rocketnet_platform_set_ipv6_socket_available_for_testing): the client
// selects the IPv4 address and binds IPv4, the server matches the token's
// IPv4 address although its IPv6 flag is set, and the client connects.

#if ROCKETNET_DEV
static void rocketnet_test_two_address_token_connects_over_ipv4()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 2;
    server_config.transport = "portable";

    enum rocketnet_status_t create_status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &create_status );
    rocketnet_check( server && create_status == ROCKETNET_STATUS_OK );
    if ( server && rocketnet_server_start( server ) != ROCKETNET_STATUS_OK )
    {
        rn_cli_server_stop_and_destroy( server );
        server = NULL;
    }

    rocketnet_check( server );

    char ipv4_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char ipv6_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    snprintf( ipv4_address, sizeof( ipv4_address ), "127.0.0.1:%d", (int) rocketnet_server_port( server ) );
    snprintf( ipv6_address, sizeof( ipv6_address ), "[::1]:%d", (int) rocketnet_server_port( server ) );


    const uint64_t create_timestamp = rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() );
    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];

    rocketnet_check( rocketnet_create_dev_connect_token( ipv4_address, ipv6_address, 300, 10, 0x2FA4,
                                                         server_config.protocol_id, create_timestamp, NULL, token ) == ROCKETNET_STATUS_OK );

    rocketnet_platform_set_ipv6_socket_available_for_testing( false );

    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";
    create_status = ROCKETNET_STATUS_OK;

    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &create_status );
    rocketnet_check( client && create_status == ROCKETNET_STATUS_OK );
    rocketnet_check( client );

    const enum rocketnet_status_t connect_status = rocketnet_client_connect( client, token );
    rocketnet_check( connect_status == ROCKETNET_STATUS_OK );

    const double wall_start = rocketnet_time();
    while ( rocketnet_time() - wall_start < 10.0 )
    {
        const double now = 1000.0 + ( rocketnet_time() - wall_start );
        rocketnet_server_update( server, now );
        rocketnet_client_update( client, now );
        rocketnet_client_send_packets( client );
        rocketnet_server_send_packets( server );
        if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED &&
             rocketnet_server_client_connected( server, rocketnet_client_index( client ) ) )
        {
            break;
        }
        if ( rocketnet_client_state( client ) < ROCKETNET_CLIENT_STATE_DISCONNECTED )
        {
            break;
        }
        rocketnet_sleep( 0.005 );
    }

    printf( "two address token: client state %d\n", (int) rocketnet_client_state( client ) );
    rocketnet_check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_client_connected( server, rocketnet_client_index( client ) ) );

    rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - wall_start ) );
    rn_cli_server_stop_and_destroy( server );

    rocketnet_platform_set_ipv6_socket_available_for_testing( true );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}
#endif // #if ROCKETNET_DEV

// The family race frees nothing off the caller's thread (proofs/tla/RNClientRace.tla
// FreedOnlyByCaller). A development token naming both families, 127.0.0.1
// and [::1] at the port of a portable server serving both, makes each
// socket client transport dial both; the first cookie commits one family and
// the reading thread (the client's I/O thread) closes the other. Every
// allocator call goes through an allocator that counts the calls made on any
// thread but this one: none may be, across create, connect, the race, the
// connection, disconnect and destroy. The log line "client races both
// families" proves the race ran, so a host that refuses the second socket
// fails the case rather than passing it vacuously.

#if ROCKETNET_DEV
static std::thread::id race_caller_thread;
static std::atomic<uint64_t> race_off_caller_mallocs{ 0 };
static std::atomic<uint64_t> race_off_caller_frees{ 0 };
static std::atomic<uint64_t> race_logged{ 0 };

static void * race_malloc( void * context, size_t bytes )
{
    (void) context;
    if ( std::this_thread::get_id() != race_caller_thread )
    {
        race_off_caller_mallocs.fetch_add( 1 );
    }
    return malloc( bytes );
}

static void race_free( void * context, void * p )
{
    (void) context;
    if ( std::this_thread::get_id() != race_caller_thread )
    {
        race_off_caller_frees.fetch_add( 1 );
    }
    free( p );
}

static void race_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) level;
    static const char needle[] = "client races both families";
    const size_t needle_bytes = sizeof( needle ) - 1;
    for ( size_t i = 0; i + needle_bytes <= length; i++ )
    {
        if ( memcmp( message + i, needle, needle_bytes ) == 0 )
        {
            race_logged.fetch_add( 1 );
            return;
        }
    }
}

static void rocketnet_test_family_race_frees_on_caller_thread()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    race_caller_thread = std::this_thread::get_id();
    rocketnet_check( rocketnet_test_loopback_hub_release() );
    rocketnet_term();
    rocketnet_check( rocketnet_init( NULL, race_malloc, race_free ) == ROCKETNET_STATUS_OK );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );
    rocketnet_log_function( race_log, NULL );

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 2;
    server_config.transport = "portable";
    enum rocketnet_status_t create_status = ROCKETNET_STATUS_OK;
    // one server serving both families on one port
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", "[::1]:0", &server_config, &create_status );
    rocketnet_check( server && create_status == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );

    char ipv4_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char ipv6_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    snprintf( ipv4_address, sizeof( ipv4_address ), "127.0.0.1:%d", (int) rocketnet_server_port( server ) );
    snprintf( ipv6_address, sizeof( ipv6_address ), "[::1]:%d", (int) rocketnet_server_port( server ) );

    int num_available = 0;
    const int * available = rocketnet_client_transport_io_availability( &num_available );
    int raced = 0;

    // one clock for the whole case: the server lives across every transport's
    // client, and its time never steps back (a debug build asserts it)
    const double case_start = rocketnet_time();
    for ( int i = 0; i < num_available; i++ )
    {
        const char * transport = rocketnet_transport_name( available[i] );
        if ( strcmp( transport, "loopback" ) == 0 )
        {
            continue;
        }
        race_off_caller_mallocs.store( 0 );
        race_off_caller_frees.store( 0 );
        race_logged.store( 0 );

        const uint64_t create_timestamp = rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() );
        char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
        rocketnet_check( rocketnet_create_dev_connect_token( ipv4_address, ipv6_address, 300, 10, 0x2FA5 + (uint64_t) i,
                                                             server_config.protocol_id, create_timestamp, NULL, token ) == ROCKETNET_STATUS_OK );

        struct rocketnet_client_config_t client_config;
        rocketnet_client_default_config( &client_config );
        client_config.transport = transport;
        create_status = ROCKETNET_STATUS_OK;
        struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &create_status );
        rocketnet_check( client && create_status == ROCKETNET_STATUS_OK );
        rocketnet_check( rocketnet_client_connect( client, token ) == ROCKETNET_STATUS_OK );

        const double wall_start = rocketnet_time();
        while ( rocketnet_time() - wall_start < 10.0 )
        {
            const double now = 1000.0 + ( rocketnet_time() - case_start );
            rocketnet_server_update( server, now );
            rocketnet_client_update( client, now );
            rocketnet_client_send_packets( client );
            rocketnet_server_send_packets( server );
            if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED &&
                 rocketnet_server_client_connected( server, rocketnet_client_index( client ) ) )
            {
                break;
            }
            if ( rocketnet_client_state( client ) < ROCKETNET_CLIENT_STATE_DISCONNECTED )
            {
                break;
            }
            rocketnet_sleep( 0.005 );
        }
        // a few more frames, so the I/O thread reads after the commit and
        // closes the losing family
        for ( int frame = 0; frame < 20; frame++ )
        {
            const double now = 1000.0 + ( rocketnet_time() - case_start );
            rocketnet_server_update( server, now );
            rocketnet_client_update( client, now );
            rocketnet_client_send_packets( client );
            rocketnet_server_send_packets( server );
            rocketnet_sleep( 0.005 );
        }
        const bool connected = rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED;
        rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - case_start ) );
        printf( "family race over %s: connected %d, raced %d, allocator calls off the caller's thread: %llu mallocs, %llu frees\n",
                transport, connected ? 1 : 0, (int) race_logged.load(), (unsigned long long) race_off_caller_mallocs.load(),
                (unsigned long long) race_off_caller_frees.load() );
        rocketnet_check( connected );
        rocketnet_check( race_logged.load() > 0 );
        rocketnet_check( race_off_caller_mallocs.load() == 0 );
        rocketnet_check( race_off_caller_frees.load() == 0 );
        raced++;
    }
    rocketnet_check( raced > 0 );

    rn_cli_server_stop_and_destroy( server );
    rocketnet_log_function( NULL, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );
    rocketnet_check( rocketnet_test_loopback_hub_release() );
    rocketnet_check( rocketnet_term() == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_init( NULL, NULL, NULL ) == ROCKETNET_STATUS_OK );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}


// The family fallback on real sockets (proofs/tla/RNClientTransportOrder.tla). A
// development token names a live portable server bound to 127.0.0.1 and an
// IPv6 address no host reaches: [2001:db8::1] (the documentation prefix) and
// [fe80::1] (link-local with no interface). Each socket client transport
// connects over IPv4. Where the kernel refuses the IPv6 connect (2001:db8::1
// on a host with no IPv6 route; fe80::1 on Linux always) the client logs the
// fallback; where it accepts it the family race runs and the IPv4 server
// answers first. One of the two paths is required, and the case prints which.

#if ROCKETNET_DEV
static std::atomic<uint64_t> fallback_logged{ 0 };
static std::atomic<uint64_t> fallback_raced{ 0 };

static bool fallback_log_has( const char * message, size_t length, const char * needle )
{
    const size_t needle_bytes = strlen( needle );
    for ( size_t i = 0; i + needle_bytes <= length; i++ )
    {
        if ( memcmp( message + i, needle, needle_bytes ) == 0 )
        {
            return true;
        }
    }
    return false;
}

static void fallback_log( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
    (void) context;
    (void) level;
    if ( fallback_log_has( message, length, "refused the IPv6 server" ) )
    {
        fallback_logged.fetch_add( 1 );
    }
    if ( fallback_log_has( message, length, "client races both families" ) )
    {
        fallback_raced.fetch_add( 1 );
    }
}

static void rocketnet_test_unroutable_ipv6_falls_back_to_ipv4()
{
    // This fixture checks socket/family behavior or an explicit transport
    // selection; an outer suite pin must not replace that configuration.
    struct rocketnet_test_env_guard_t server_pin_guard, client_pin_guard;
    rocketnet_test_env_clear( &server_pin_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_pin_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 2;
    server_config.transport = "portable";
    enum rocketnet_status_t create_status = ROCKETNET_STATUS_OK;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &create_status );
    rocketnet_check( server && create_status == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_start( server ) == ROCKETNET_STATUS_OK );

    char ipv4_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    snprintf( ipv4_address, sizeof( ipv4_address ), "127.0.0.1:%d", (int) rocketnet_server_port( server ) );

    const char * const unroutable_hosts[] = { "2001:db8::1", "fe80::1" };

    const enum rocketnet_log_level_t saved_level = rocketnet_log_level_current();
    rocketnet_log_function( fallback_log, NULL );
    rocketnet_log_level( ROCKETNET_LOG_LEVEL_INFO );

    int num_available = 0;
    const int * available = rocketnet_client_transport_io_availability( &num_available );
    int dialed = 0;

    // one clock for the whole case: the server lives across every client
    const double case_start = rocketnet_time();
    for ( int i = 0; i < num_available; i++ )
    {
        const char * transport = rocketnet_transport_name( available[i] );
        if ( strcmp( transport, "loopback" ) == 0 )
        {
            continue;
        }

        for ( int h = 0; h < (int) ( sizeof( unroutable_hosts ) / sizeof( unroutable_hosts[0] ) ); h++ )
        {
            fallback_logged.store( 0 );
            fallback_raced.store( 0 );

            char ipv6_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
            snprintf( ipv6_address, sizeof( ipv6_address ), "[%s]:%d", unroutable_hosts[h], (int) rocketnet_server_port( server ) );

            const uint64_t create_timestamp = rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() );
            char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
            rocketnet_check( rocketnet_create_dev_connect_token( ipv4_address, ipv6_address, 300, 10, 0x2FB0 + (uint64_t) ( i * 2 + h ),
                                                                 server_config.protocol_id, create_timestamp, NULL, token ) == ROCKETNET_STATUS_OK );

            struct rocketnet_client_config_t client_config;
            rocketnet_client_default_config( &client_config );
            client_config.transport = transport;
            create_status = ROCKETNET_STATUS_OK;
            struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &create_status );
            rocketnet_check( client && create_status == ROCKETNET_STATUS_OK );
            const enum rocketnet_status_t connect_status = rocketnet_client_connect( client, token );

            const double wall_start = rocketnet_time();
            while ( connect_status == ROCKETNET_STATUS_OK && rocketnet_time() - wall_start < 10.0 )
            {
                const double now = 1000.0 + ( rocketnet_time() - case_start );
                rocketnet_server_update( server, now );
                rocketnet_client_update( client, now );
                rocketnet_client_send_packets( client );
                rocketnet_server_send_packets( server );
                if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED &&
                     rocketnet_server_client_connected( server, rocketnet_client_index( client ) ) )
                {
                    break;
                }
                if ( rocketnet_client_state( client ) < ROCKETNET_CLIENT_STATE_DISCONNECTED )
                {
                    break;
                }
                rocketnet_sleep( 0.005 );
            }

            const bool connected = rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED;
            printf( "unroutable ipv6 %s over %s: connect status %d, connected %d, fell back %d, raced %d\n", unroutable_hosts[h], transport,
                    (int) connect_status, connected ? 1 : 0, (int) fallback_logged.load(), (int) fallback_raced.load() );
            rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - case_start ) );

            rocketnet_check( connect_status == ROCKETNET_STATUS_OK );
            rocketnet_check( connected );
            rocketnet_check( fallback_logged.load() > 0 || fallback_raced.load() > 0 );
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            // Linux refuses a UDP connect to a link-local address with no
            // interface (EINVAL), so this one always takes the fallback
            if ( strcmp( unroutable_hosts[h], "fe80::1" ) == 0 )
            {
                rocketnet_check( fallback_logged.load() > 0 );
            }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
            dialed++;
        }
    }
    rocketnet_check( dialed > 0 );

    rocketnet_log_level( saved_level );
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
    rn_cli_server_stop_and_destroy( server );
    rocketnet_test_env_restore( &client_pin_guard );
    rocketnet_test_env_restore( &server_pin_guard );
}
#endif // #if ROCKETNET_DEV

// A public development token must complete the asynchronous connection and
// carry application bytes in both directions over a real portable socket.
static void rocketnet_test_public_dev_connect_token_round_trip()
{
    // This fixture deliberately selects portable in both configs. Keep an
    // outer transport pin from replacing that socket-based token exchange.
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct rocketnet_server_config_t server_config;
    enum rocketnet_status_t status = rocketnet_server_default_config( &server_config );
    if ( status != ROCKETNET_STATUS_OK )
    {
        rocketnet_check( false );
        return;
    }

    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.max_clients = 2;
    server_config.transport = "portable";

    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status );
    if ( server == NULL || status != ROCKETNET_STATUS_OK )
    {
        if ( server != NULL )
        {
            rn_cli_server_stop_and_destroy( server );
        }

        rocketnet_check( false );
        return;
    }

    status = rocketnet_server_start( server );
    if ( status != ROCKETNET_STATUS_OK )
    {
        rn_cli_server_stop_and_destroy( server );
        rocketnet_check( false );
        return;
    }

    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    int setup_ok = rocketnet_server_ipv4_address( server, server_address, sizeof( server_address ) );
    if ( setup_ok )
    {
        status = rocketnet_create_dev_connect_token( server_address, NULL,
                                                     ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS,
                                                     ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS,
                                                     0xD3E10, server_config.protocol_id,
                                                     rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ),
                                                     NULL, token );
        setup_ok = status == ROCKETNET_STATUS_OK;
    }

    struct rocketnet_client_config_t client_config;
    struct rocketnet_client_t * client = NULL;

    if ( setup_ok )
    {
        setup_ok = rocketnet_client_default_config( &client_config ) == ROCKETNET_STATUS_OK;
        client_config.transport = "portable";
    }

    if ( setup_ok )
    {
        client = rocketnet_client_create( NULL, &client_config, &status );
        setup_ok = client != NULL && status == ROCKETNET_STATUS_OK;
    }

    if ( setup_ok )
    {
        status = rocketnet_client_connect( client, token );
        setup_ok = status == ROCKETNET_STATUS_OK;
    }

    if ( !setup_ok )
    {
        if ( client != NULL )
        {
            rn_cli_client_stop_and_destroy( client, 1000.0 );
        }

        rn_cli_server_stop_and_destroy( server );
        rocketnet_check( false );
        return;
    }

    uint8_t client_payload[37];
    uint8_t server_payload[53];
    for ( int i = 0; i < (int) sizeof( client_payload ); ++i )
    {
        client_payload[i] = (uint8_t) ( 0x31 + i * 7 );
    }

    for ( int i = 0; i < (int) sizeof( server_payload ); ++i )
    {
        server_payload[i] = (uint8_t) ( 0xA7 - i * 3 );
    }

    int client_connected = 0;
    int server_connected = 0;
    int client_sent = 0;
    int server_sent = 0;
    int client_received = 0;
    int server_received = 0;
    int client_bytes = 0;
    int server_bytes = 0;
    int exchange_ok = 1;
    const double watchdog_start = rocketnet_time();
    while ( !( client_received && server_received ) && rocketnet_time() - watchdog_start < 30.0 )
    {
        const double now = 1000.0 + ( rocketnet_time() - watchdog_start );
        rocketnet_server_update( server, now );
        rocketnet_client_update( client, now );

        if ( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED )
        {
            client_connected = 1;
        }

        const int client_index = rocketnet_client_index( client );
        if ( client_index >= 0 && rocketnet_server_client_connected( server, client_index ) )
        {
            server_connected = 1;
        }

        if ( client_connected && !client_sent )
        {
            uint8_t * out = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE,
                                                            (int) sizeof( client_payload ) );

            if ( out == NULL )
            {
                exchange_ok = 0;
            }
            else
            {
                memcpy( out, client_payload, sizeof( client_payload ) );
                client_sent = rocketnet_client_finish_message( client, (int) sizeof( client_payload ) ) != 0;
                if ( !client_sent )
                {
                    exchange_ok = 0;
                }
            }
        }

        const struct rocketnet_message_batch_t * batch = NULL;
        while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
        {
            for ( int i = 0; i < batch->num_messages; ++i )
            {
                if ( batch->client_index[i] != client_index || batch->bytes[i] != (int) sizeof( client_payload ) ||
                     memcmp( batch->data[i], client_payload, sizeof( client_payload ) ) != 0 )
                {
                    exchange_ok = 0;
                }
                else
                {
                    server_received = 1;
                    server_bytes += batch->bytes[i];
                }
            }
        }

        if ( server_connected && server_received && !server_sent )
        {
            uint8_t * out = rocketnet_server_start_message( server, (uint64_t) client_index, 0,
                                                            ROCKETNET_RELIABILITY_RELIABLE,
                                                            (int) sizeof( server_payload ) );

            if ( out == NULL )
            {
                exchange_ok = 0;
            }
            else
            {
                memcpy( out, server_payload, sizeof( server_payload ) );
                server_sent = rocketnet_server_finish_message( server, (int) sizeof( server_payload ) ) != 0;
                if ( !server_sent )
                {
                    exchange_ok = 0;
                }
            }
        }

        while ( ( batch = rocketnet_client_receive_messages( client ) ) != NULL )
        {
            for ( int i = 0; i < batch->num_messages; ++i )
            {
                if ( batch->bytes[i] != (int) sizeof( server_payload ) ||
                     memcmp( batch->data[i], server_payload, sizeof( server_payload ) ) != 0 )
                {
                    exchange_ok = 0;
                }
                else
                {
                    client_received = 1;
                    client_bytes += batch->bytes[i];
                }
            }
        }

        rocketnet_client_send_packets( client );
        rocketnet_server_send_packets( server );

        if ( !( client_received && server_received ) )
        {
            rocketnet_sleep( 0.005 );
        }
    }

    const int both_connected = client_connected && server_connected &&
                               rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED &&
                               rocketnet_server_client_connected( server, rocketnet_client_index( client ) );
    const int completed = both_connected && client_sent && server_received && server_sent && client_received && exchange_ok &&
                          client_bytes == (int) sizeof( server_payload ) && server_bytes == (int) sizeof( client_payload );
    rn_cli_client_stop_and_destroy( client, 1000.0 + ( rocketnet_time() - watchdog_start ) );
    rn_cli_server_stop_and_destroy( server );
    printf( "public dev token exchange: client_connected=%d server_connected=%d client_bytes=%d server_bytes=%d cleanup=ok\n",
            client_connected, server_connected, client_bytes, server_bytes );
    rocketnet_check( completed );
    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

#endif // #if ROCKETNET_DEV

#if !defined( _WIN32 ) && ROCKETNET_DEV && !defined( ROCKETNET_USE_SYSTEM_SODIUM )

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

// An unavailable OS random source makes sodium abort the process
// (sodium_misuse). The misuse handler rocketnet_init installs logs one error
// line first. A child process takes sodium's misuse path; it must die by
// SIGABRT with exactly that one line on its output.

void rocketnet_test_sodium_misuse_logs_before_abort()
{
    int pipe_fds[2];
    rocketnet_check( pipe( pipe_fds ) == 0 );

    fflush( stdout );
    fflush( stderr );

    const pid_t pid = fork();
    rocketnet_check( pid >= 0 );
    if ( pid == 0 )
    {
        close( pipe_fds[0] );
        dup2( pipe_fds[1], 1 );
        dup2( pipe_fds[1], 2 );
        signal( SIGABRT, SIG_DFL );

        // the default sink at ERROR, and the library initialized: this
        // process's own init, or the child's now

        rocketnet_quiet( false );
        rocketnet_log_function( NULL, NULL );
        rocketnet_log_level( ROCKETNET_LOG_LEVEL_ERROR );
        const enum rocketnet_status_t init = rocketnet_init( NULL, NULL, NULL );
        if ( init != ROCKETNET_STATUS_OK && init != ROCKETNET_STATUS_ALREADY_INITIALIZED )
        {
            _exit( 2 );
        }
        rocketnet_sodium_misuse_for_test();
        _exit( 0 );     // sodium_misuse returned: the abort never came
    }

    close( pipe_fds[1] );

    // under `leaks --atExit` the child inherits libLeaksAtExit, which stops it (SIGSTOP)
    // as it dies, for a leaks attach that only watches this process, with the pipe still
    // open: continue it, and reap it before reading, so the read reaches the end of the
    // pipe. Its output is one line, far under the pipe's capacity.

    int child_status = 0;
    pid_t waited;
    while ( ( waited = waitpid( pid, &child_status, WUNTRACED ) ) == pid && WIFSTOPPED( child_status ) )
    {
        kill( pid, SIGCONT );
    }
    rocketnet_check( waited == pid );

    char output[4096];
    size_t length = 0;
    for ( ;; )
    {
        const ssize_t got = read( pipe_fds[0], output + length, sizeof( output ) - 1 - length );
        if ( got <= 0 )
        {
            break;
        }
        length += (size_t) got;
        if ( length == sizeof( output ) - 1 )
        {
            break;
        }
    }
    output[length] = '\0';
    close( pipe_fds[0] );

    const char * line = "sodium refused an operation it cannot complete";
    const char * first = strstr( output, line );
    const bool one_line = first != NULL && strstr( first + 1, line ) == NULL;
    if ( !WIFSIGNALED( child_status ) || WTERMSIG( child_status ) != SIGABRT || !one_line )
    {
        printf( "sodium misuse child: status 0x%x, output [%s]\n", child_status, output );
    }

    rocketnet_check( WIFSIGNALED( child_status ) && WTERMSIG( child_status ) == SIGABRT );
    rocketnet_check( one_line );
}

#endif // #if !defined( _WIN32 ) && ROCKETNET_DEV && !defined( ROCKETNET_USE_SYSTEM_SODIUM )

#if !defined( _WIN32 ) && ROCKETNET_DEV
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
void rocketnet_test_darwin_send_epipe_no_signal();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
void rocketnet_test_posix_server_receive_weather();
void rocketnet_test_posix_client_receive_weather();
void rocketnet_test_posix_client_drops_foreign_sources();
void rocketnet_test_posix_platform_send_seam();
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
void rocketnet_test_posix_msgx_retired_socket_counted();
void rocketnet_test_posix_msgx_finish_refused_counted();
void rocketnet_test_posix_msgx_dual_stack_client_sockets_open();
void rocketnet_test_posix_msgx_shared_receive_buffer_granted();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
void rocketnet_test_posix_transport_send_seam();
void rocketnet_test_posix_send_burst();
#if defined( __linux__ )
void rocketnet_test_linux_gso_sendmmsg_errors();
void rocketnet_test_linux_gso_recvmmsg_errors();
void rocketnet_test_linux_uring_receive_cqe_errors();
void rocketnet_test_linux_uring_send_cqe_errors();
void rocketnet_test_linux_gso_refuses_explicit_port_in_use();
void rocketnet_test_linux_uring_refuses_explicit_port_in_use();
void rocketnet_test_linux_gso_socket_hygiene();
void rocketnet_test_linux_uring_socket_hygiene();
#if ROCKETNET_XDP
void rocketnet_test_linux_xdp_receive_weather_ipv4();
void rocketnet_test_linux_xdp_receive_weather_ipv6();
bool rocketnet_test_linux_xdp_weather_runs_here();
bool rocketnet_test_xdp_veth_runs_here();
#endif // #if ROCKETNET_XDP
#endif // #if defined( __linux__ )
#endif // #if !defined( _WIN32 ) && ROCKETNET_DEV

// ---------------------------------------------------
// The macOS msgx client (docs/MACOS.md, "The msgx client"): the msgx backend's
// client is the portable client table (sdk/rocketnet_driver_builtin.cpp,
// rocketnet_msgx_transport), and the pin picks the pump through the name its
// create hands the socket create (portable_io_client_create ->
// portable_socket_create -> rocketnet_platform_socket_create_with_pump): "msgx"
// the sendmsg_x/recvmsg_x pump, "portable" the per-packet loop. These cases
// read the pump off the client's live socket, drive the runtime refusal
// through the platform's send seam, and carry payloads both ways per family
// against the msgx server and the portable server. The socket a client create
// made is the registry diff across the create.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC && ROCKETNET_DEV

#define MSGX_CLIENT_MAX_SOCKETS 256

struct msgx_client_pair_t
{
    struct rocketnet_server_transport_t * server;
    struct rocketnet_client_transport_t * client;
    struct rocketnet_platform_socket_t * client_socket;
    struct rocketnet_loss_gate_t gate;
};

// server_bind is the server's bind string, token_host the host the connect
// token names; client_transport NULL is the unpinned (auto) client
static void msgx_client_pair_create( struct msgx_client_pair_t * pair, const char * server_transport, const char * server_bind, const char * token_host, const char * client_transport )
{
    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", server_transport );
    rocketnet_loss_gate_begin( &pair->gate, "msgx client wire" );
    // a server created at the IPv6 wildcard advertises the IPv4 wildcard;
    // an IPv4 token names an address the server advertises only when the
    // server is created naming it too (t12 rule 6)
    if ( server_bind[0] == '[' && token_host[0] != '[' )
    {
        snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "%s", token_host );
    }
    pair->server = rocketnet_server_transport_create( NULL, server_bind, &server_config );
    rocketnet_check( pair->server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( pair->server ), server_transport ) == 0 );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "%s:%d", token_host, rocketnet_server_transport_port( pair->server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );

    if ( client_transport )
    {
        snprintf( client_config.transport, sizeof( client_config.transport ), "%s", client_transport );
    }

    struct rocketnet_platform_socket_t * before[MSGX_CLIENT_MAX_SOCKETS];
    const int num_before = rocketnet_platform_sockets_for_testing( before, MSGX_CLIENT_MAX_SOCKETS );

    pair->client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( pair->client );

    struct rocketnet_platform_socket_t * after[MSGX_CLIENT_MAX_SOCKETS];
    const int num_after = rocketnet_platform_sockets_for_testing( after, MSGX_CLIENT_MAX_SOCKETS );

    pair->client_socket = NULL;
    for ( int i = 0; i < num_after; i++ )
    {
        bool old = false;

        for ( int j = 0; j < num_before; j++ )
        {
            old = old || before[j] == after[i];
        }

        if ( !old )
        {
            rocketnet_check( pair->client_socket == NULL );
            pair->client_socket = after[i];
        }
    }

    rocketnet_check( pair->client_socket != NULL );

    // the client I/O thread runs the transport (docs/CLIENT-IO.md, RNClientIo)

    rocketnet_check( rocketnet_client_transport_client_io( pair->client ) != NULL );

    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );
        if ( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( pair->server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( pair->server ) == 1 );
}

static void msgx_client_pair_destroy( struct msgx_client_pair_t * pair )
{
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( pair->client );
    rocketnet_server_transport_stop( pair->server );
    rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( pair->server );
}

static const int MSGX_CLIENT_PAYLOAD_BYTES = 100;

static void msgx_client_fill_payload( uint8_t * payload, int tag )
{
    payload[0] = (uint8_t) tag;

    for ( int j = 1; j < MSGX_CLIENT_PAYLOAD_BYTES; j++ )
    {
        payload[j] = (uint8_t) ( tag * 31 + j );
    }
}

static int msgx_client_payload_tag( const uint8_t * payload, int bytes )
{
    rocketnet_check( bytes == MSGX_CLIENT_PAYLOAD_BYTES );
    for ( int j = 1; j < MSGX_CLIENT_PAYLOAD_BYTES; j++ )
    {
        rocketnet_check( payload[j] == (uint8_t) ( payload[0] * 31 + j ) );
    }

    return payload[0];
}

// one hand-off of num_packets client payloads, then the server collects them
// until every tag has arrived exactly once (num_packets <= 64: one client I/O
// batch, ROCKETNET_CLIENT_IO_BATCH, so two sendmsg_x chunks of 32 at most)
static void msgx_client_send_and_collect( struct msgx_client_pair_t * pair, int num_packets )
{
    rocketnet_check( num_packets > 0 && num_packets <= ROCKETNET_CLIENT_IO_BATCH );
    for ( int tag = 0; tag < num_packets; tag++ )
    {
        struct rocketnet_packet_context_t context = {};
        uint8_t * payload = rocketnet_client_transport_start_packet( pair->client, MSGX_CLIENT_PAYLOAD_BYTES, &context );
        rocketnet_check( payload );
        msgx_client_fill_payload( payload, tag );
        rocketnet_check( rocketnet_client_transport_finish_packet( pair->client, &context, MSGX_CLIENT_PAYLOAD_BYTES ) > MSGX_CLIENT_PAYLOAD_BYTES );
    }

    rocketnet_client_transport_send_packets( pair->client );

    // loopback can drop one (tests/kernel_drops.h): a tag still missing at the
    // deadline is sent again through the same client transport only when the
    // kernel counted that many receive drops; a tag twice fails at !seen

    bool seen[ROCKETNET_CLIENT_IO_BATCH] = {};
    int received = 0;
    double wait = 5.0;
    double start = rocketnet_platform_time();
    while ( received < num_packets )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: received %d of %d\n", pair->gate.name, received, num_packets );
            rocketnet_check( rocketnet_loss_gate_resend( &pair->gate, num_packets - received ) );
            for ( int tag = 0; tag < num_packets; tag++ )
            {
                if ( !seen[tag] )
                {
                    struct rocketnet_packet_context_t context = {};
                    uint8_t * payload = rocketnet_client_transport_start_packet( pair->client, MSGX_CLIENT_PAYLOAD_BYTES, &context );
                    rocketnet_check( payload );
                    msgx_client_fill_payload( payload, tag );
                    rocketnet_check( rocketnet_client_transport_finish_packet( pair->client, &context, MSGX_CLIENT_PAYLOAD_BYTES ) > MSGX_CLIENT_PAYLOAD_BYTES );
                }
            }
            rocketnet_client_transport_send_packets( pair->client );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );

        const int num_payloads = rocketnet_server_transport_num_payloads( pair->server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( pair->server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );

            const int tag = msgx_client_payload_tag( payload, payload_bytes );
            rocketnet_check( tag < num_packets && !seen[tag] );
            seen[tag] = true;
            received++;
        }

        uint8_t drain[ROCKETNET_RECEIVE_CEILING];
        while ( rocketnet_client_transport_receive_packet( pair->client, drain, (int) sizeof( drain ) ) > 0 )
        {
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == num_packets );
}

// num_packets server payloads to the client, every one received exactly once
static void msgx_client_receive_from_server( struct msgx_client_pair_t * pair, int num_packets )
{
    rocketnet_check( num_packets > 0 && num_packets <= ROCKETNET_CLIENT_IO_BATCH );

    uint8_t payload[MSGX_CLIENT_PAYLOAD_BYTES];

    for ( int tag = 0; tag < num_packets; tag++ )
    {
        msgx_client_fill_payload( payload, tag );
        rocketnet_server_transport_send_packet( pair->server, 0, payload, MSGX_CLIENT_PAYLOAD_BYTES );
    }

    rocketnet_server_transport_send_packets( pair->server );

    // loopback can drop one (tests/kernel_drops.h): a tag still missing at the
    // deadline is sent again through the same server transport only when the
    // kernel counted that many receive drops; a tag twice fails at !seen

    bool seen[ROCKETNET_CLIENT_IO_BATCH] = {};
    int received = 0;
    double wait = 5.0;
    double start = rocketnet_platform_time();
    while ( received < num_packets )
    {
        if ( rocketnet_platform_time() - start >= wait )
        {
            printf( "%s: client received %d of %d\n", pair->gate.name, received, num_packets );
            rocketnet_check( rocketnet_loss_gate_resend( &pair->gate, num_packets - received ) );
            for ( int tag = 0; tag < num_packets; tag++ )
            {
                if ( !seen[tag] )
                {
                    msgx_client_fill_payload( payload, tag );
                    rocketnet_server_transport_send_packet( pair->server, 0, payload, MSGX_CLIENT_PAYLOAD_BYTES );
                }
            }
            rocketnet_server_transport_send_packets( pair->server );
            wait = ROCKETNET_LOSS_GATE_WAIT;
            start = rocketnet_platform_time();
        }

        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( pair->client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            const int tag = msgx_client_payload_tag( packet, packet_bytes );
            rocketnet_check( tag < num_packets && !seen[tag] );
            seen[tag] = true;
            received++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == num_packets );
}

struct msgx_client_env_t
{
    struct rocketnet_test_env_guard_t server_guard;
    struct rocketnet_test_env_guard_t client_guard;
};

// the pins are the case's own: a whole-suite env pin would override them
static void msgx_client_env_clear( struct msgx_client_env_t * env )
{
    rocketnet_test_env_clear( &env->server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &env->client_guard, "ROCKETNET_CLIENT_TRANSPORT" );
}

static void msgx_client_env_restore( struct msgx_client_env_t * env )
{
    rocketnet_test_env_restore( &env->client_guard );
    rocketnet_test_env_restore( &env->server_guard );
}

// a pinned client's socket runs the pump its name asks for, before and after
// traffic both ways (the first batch call is the msgx probe and keeps msgx)
static void msgx_client_pin_selects( const char * client_transport, const char * pump )
{
    struct msgx_client_env_t env;
    msgx_client_env_clear( &env );

    struct msgx_client_pair_t pair;
    msgx_client_pair_create( &pair, "portable", "127.0.0.1", "127.0.0.1", client_transport );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( pair.client ), client_transport ? client_transport : "msgx" ) == 0 );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), pump ) == 0 );
    msgx_client_send_and_collect( &pair, 48 );
    msgx_client_receive_from_server( &pair, 48 );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), pump ) == 0 );
    msgx_client_pair_destroy( &pair );
    msgx_client_env_restore( &env );
}

void rocketnet_test_msgx_client_pin_selects_batch_pump()
{
    msgx_client_pin_selects( "msgx", "msgx" );

    // the auto choice on macOS is the msgx client, on the batch pump

    msgx_client_pin_selects( NULL, "msgx" );
}

void rocketnet_test_portable_client_pin_selects_portable_pump()
{
    msgx_client_pin_selects( "portable", "portable" );
}

// the darwin pump's runtime refusal mid-batch: one hand-off of 48 payloads is
// one client I/O batch, two sendmsg_x chunks (32 + 16). The send seam refuses
// the first sendmsg_x with ENOTSUP (not weather), which pauses the pump
// (ROCKETNET_MSGX_RETRY_SECONDS); the refused chunk finishes per-packet and
// the second chunk goes the portable loop, so every datagram of the batch is
// sent. the refused chunk counts once as a failed send (its delivered prefix
// is indeterminate) and its replay, which sent everything, counts nothing.
void rocketnet_test_msgx_client_degrades_without_loss()
{
    struct msgx_client_env_t env;
    msgx_client_env_clear( &env );

    struct msgx_client_pair_t pair;
    msgx_client_pair_create( &pair, "portable", "127.0.0.1", "127.0.0.1", "msgx" );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), "msgx" ) == 0 );

    // quiet: no client update, so the I/O thread finishes what it was handed
    // and the next batch it sends is the one below

    rocketnet_platform_sleep( 0.1 );

    const uint64_t failures_before = rocketnet_platform_socket_send_failures( pair.client_socket );

    rocketnet_platform_socket_fail_next_sends( pair.client_socket, 1, ENOTSUP );
    msgx_client_send_and_collect( &pair, 48 );
    rocketnet_platform_socket_fail_next_sends( pair.client_socket, 0, 0 );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), "portable" ) == 0 );
    rocketnet_check( rocketnet_platform_socket_send_failures( pair.client_socket ) == failures_before + 1 );

    // the paused socket keeps carrying both ways on the portable loop

    msgx_client_send_and_collect( &pair, 48 );
    msgx_client_receive_from_server( &pair, 48 );
    rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), "portable" ) == 0 );

    // the refused chunk's one count is the client's only refusal

    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT_EXCEPT( pair.client, ROCKETNET_COUNTER_SEND_FAILED );
    rocketnet_server_transport_stop( pair.server );
    rocketnet_server_transport_update( pair.server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( pair.server );
    msgx_client_env_restore( &env );
}

// the wire per family, the msgx client pinned, against the msgx server and
// the portable server: payloads both ways, the client socket on the batch pump
static void msgx_client_wire( const char * server_bind, const char * token_host )
{
    const char * servers[2] = { "msgx", "portable" };

    for ( int s = 0; s < 2; s++ )
    {
        struct msgx_client_env_t env;
        msgx_client_env_clear( &env );

        struct msgx_client_pair_t pair;
        msgx_client_pair_create( &pair, servers[s], server_bind, token_host, "msgx" );
        rocketnet_check( strcmp( rocketnet_client_transport_io_name( pair.client ), "msgx" ) == 0 );
        msgx_client_send_and_collect( &pair, 64 );
        msgx_client_receive_from_server( &pair, 64 );
        rocketnet_check( strcmp( rocketnet_platform_socket_pump( pair.client_socket ), "msgx" ) == 0 );
        msgx_client_pair_destroy( &pair );
        msgx_client_env_restore( &env );
    }
}

void rocketnet_test_msgx_client_transport_wire_ipv4() { msgx_client_wire( "127.0.0.1", "127.0.0.1" ); }
void rocketnet_test_msgx_client_transport_wire_ipv6() { msgx_client_wire( "[::1]", "[::1]" ); }
// a server on the IPv6 wildcard serving an IPv4 client
void rocketnet_test_msgx_client_transport_wire_dual_stack() { msgx_client_wire( "[::]", "127.0.0.1" ); }

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC && ROCKETNET_DEV

// ---------------------------------------------------
// The Windows iocp client (sdk/rocketnet_client_iocp_windows.cpp,
// proofs/tla/RNClientIocp.tla): the iocp client pinned, against the portable
// server, carries payloads both ways per family, the granted client
// transport is iocp, and the client runs the I/O thread design of
// docs/CLIENT-IO.md on the completion port's wait and wake.

#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

struct iocp_client_pair_t
{
    struct rocketnet_server_transport_t * server;
    struct rocketnet_client_transport_t * client;
};

static const int IOCP_CLIENT_PAYLOAD_BYTES = 100;

static void iocp_client_fill_payload( uint8_t * payload, int tag )
{
    payload[0] = (uint8_t) tag;

    for ( int j = 1; j < IOCP_CLIENT_PAYLOAD_BYTES; j++ )
    {
        payload[j] = (uint8_t) ( tag * 31 + j );
    }
}

static int iocp_client_payload_tag( const uint8_t * payload, int bytes )
{
    rocketnet_check( bytes == IOCP_CLIENT_PAYLOAD_BYTES );
    for ( int j = 1; j < IOCP_CLIENT_PAYLOAD_BYTES; j++ )
    {
        rocketnet_check( payload[j] == (uint8_t) ( payload[0] * 31 + j ) );
    }

    return payload[0];
}

static void iocp_client_pair_create( struct iocp_client_pair_t * pair, const char * server_bind, const char * token_host )
{
    struct rocketnet_server_transport_config_t server_config;
    rocketnet_server_transport_dev_config( &server_config );
    server_config.max_clients = 4;
    snprintf( server_config.transport, sizeof( server_config.transport ), "%s", "portable" );
    // a server created at the IPv6 wildcard advertises the IPv4 wildcard;
    // an IPv4 token names an address the server advertises only when the
    // server is created naming it too (t12 rule 6)
    if ( server_bind[0] == '[' && token_host[0] != '[' )
    {
        snprintf( server_config.second_public_address, sizeof( server_config.second_public_address ), "%s", token_host );
    }
    pair->server = rocketnet_server_transport_create( NULL, server_bind, &server_config );
    rocketnet_check( pair->server );
    rocketnet_check( strcmp( rocketnet_server_transport_io_name( pair->server ), "portable" ) == 0 );

    char server_address[64];
    snprintf( server_address, sizeof( server_address ), "%s:%d", token_host, rocketnet_server_transport_port( pair->server ) );

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_test_connect_token( server_address, rocketnet_random_uint64(), rocketnet_functional_token_timestamp( server_config.token_epoch_unix_seconds, rocketnet_platform_time() ), connect_token, ROCKETNET_CONNECT_TOKEN_BYTES ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_client_transport_default_config( &client_config );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", "iocp" );
    pair->client = rocketnet_client_transport_create( NULL, connect_token, &client_config, rocketnet_platform_time() );
    rocketnet_check( pair->client );
    rocketnet_check( strcmp( rocketnet_client_transport_io_name( pair->client ), "iocp" ) == 0 );

    // the client I/O thread runs the transport (docs/CLIENT-IO.md, RNClientIo)

    rocketnet_check( rocketnet_client_transport_client_io( pair->client ) != NULL );

    const double start = rocketnet_platform_time();
    while ( rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );
        if ( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED &&
             rocketnet_server_transport_num_connected_clients( pair->server ) == 1 )
        {
            break;
        }
        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( rocketnet_client_transport_state( pair->client ) == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED );
    rocketnet_check( rocketnet_server_transport_num_connected_clients( pair->server ) == 1 );
}

static void iocp_client_pair_destroy( struct iocp_client_pair_t * pair )
{
    ROCKETNET_FUNCTIONAL_DESTROY_CLIENT( pair->client );
    rocketnet_server_transport_stop( pair->server );
    rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
    ROCKETNET_FUNCTIONAL_DESTROY_SERVER( pair->server );
}

// one hand-off of num_packets client payloads; the server collects every tag once
static void iocp_client_send_and_collect( struct iocp_client_pair_t * pair, int num_packets )
{
    rocketnet_check( num_packets > 0 && num_packets <= ROCKETNET_CLIENT_IO_BATCH );
    for ( int tag = 0; tag < num_packets; tag++ )
    {
        struct rocketnet_packet_context_t context = {};
        uint8_t * payload = rocketnet_client_transport_start_packet( pair->client, IOCP_CLIENT_PAYLOAD_BYTES, &context );
        rocketnet_check( payload );
        iocp_client_fill_payload( payload, tag );
        rocketnet_check( rocketnet_client_transport_finish_packet( pair->client, &context, IOCP_CLIENT_PAYLOAD_BYTES ) > IOCP_CLIENT_PAYLOAD_BYTES );
    }

    rocketnet_client_transport_send_packets( pair->client );

    bool seen[ROCKETNET_CLIENT_IO_BATCH] = {};
    int received = 0;
    const double start = rocketnet_platform_time();
    while ( received < num_packets && rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );

        const int num_payloads = rocketnet_server_transport_num_payloads( pair->server );
        for ( int i = 0; i < num_payloads; i++ )
        {
            int payload_client_index, payload_bytes;
            uint8_t * payload = rocketnet_server_transport_payload( pair->server, i, &payload_client_index, &payload_bytes );
            rocketnet_check( payload_client_index == 0 );

            const int tag = iocp_client_payload_tag( payload, payload_bytes );
            rocketnet_check( tag < num_packets && !seen[tag] );
            seen[tag] = true;
            received++;
        }

        uint8_t drain[ROCKETNET_RECEIVE_CEILING];
        while ( rocketnet_client_transport_receive_packet( pair->client, drain, (int) sizeof( drain ) ) > 0 )
        {
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == num_packets );
}

// num_packets server payloads, every one received by the iocp client once
static void iocp_client_receive_from_server( struct iocp_client_pair_t * pair, int num_packets )
{
    rocketnet_check( num_packets > 0 && num_packets <= ROCKETNET_CLIENT_IO_BATCH );

    uint8_t payload[IOCP_CLIENT_PAYLOAD_BYTES];

    for ( int tag = 0; tag < num_packets; tag++ )
    {
        iocp_client_fill_payload( payload, tag );
        rocketnet_server_transport_send_packet( pair->server, 0, payload, IOCP_CLIENT_PAYLOAD_BYTES );
    }

    rocketnet_server_transport_send_packets( pair->server );

    bool seen[ROCKETNET_CLIENT_IO_BATCH] = {};
    int received = 0;
    const double start = rocketnet_platform_time();
    while ( received < num_packets && rocketnet_platform_time() - start < 5.0 )
    {
        rocketnet_client_transport_update( pair->client, rocketnet_platform_time() );
        rocketnet_server_transport_update( pair->server, rocketnet_platform_time() );
        rocketnet_server_transport_send_packets( pair->server );

        uint8_t packet[ROCKETNET_RECEIVE_CEILING];
        int packet_bytes;
        while ( ( packet_bytes = rocketnet_client_transport_receive_packet( pair->client, packet, (int) sizeof( packet ) ) ) > 0 )
        {
            const int tag = iocp_client_payload_tag( packet, packet_bytes );
            rocketnet_check( tag < num_packets && !seen[tag] );
            seen[tag] = true;
            received++;
        }

        rocketnet_platform_sleep( 0.001 );
    }

    rocketnet_check( received == num_packets );
}

static void iocp_client_wire( const char * server_bind, const char * token_host )
{
    struct rocketnet_test_env_guard_t server_guard, client_guard;
    rocketnet_test_env_clear( &server_guard, "ROCKETNET_SERVER_TRANSPORT" );
    rocketnet_test_env_clear( &client_guard, "ROCKETNET_CLIENT_TRANSPORT" );

    struct iocp_client_pair_t pair;
    iocp_client_pair_create( &pair, server_bind, token_host );
    iocp_client_send_and_collect( &pair, 64 );
    iocp_client_receive_from_server( &pair, 64 );

    // and again: every buffer the first round completed was re-posted

    iocp_client_send_and_collect( &pair, 64 );
    iocp_client_receive_from_server( &pair, 64 );
    iocp_client_pair_destroy( &pair );
    rocketnet_test_env_restore( &client_guard );
    rocketnet_test_env_restore( &server_guard );
}

void rocketnet_test_iocp_client_transport_wire_ipv4() { iocp_client_wire( "127.0.0.1", "127.0.0.1" ); }
void rocketnet_test_iocp_client_transport_wire_ipv6() { iocp_client_wire( "[::1]", "[::1]" ); }
// a server on the IPv6 wildcard serving an IPv4 client
void rocketnet_test_iocp_client_transport_wire_dual_stack() { iocp_client_wire( "[::]", "127.0.0.1" ); }

#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

// getaddrinfo can open a socket (the nscd lookup on glibc), so name
// resolution is a functional case, never a unit one.

#if ROCKETNET_DEV
static void rocketnet_test_hostname_resolve_localhost()
{
    rocketnet_address_t address, ipv6;
    rocketnet_check( rocketnet_platform_hostname_resolve( "localhost", "40000", &address ) );
    rocketnet_check( address.port == 40000 );
    rocketnet_check( rocketnet_address_parse( &ipv6, "[::1]:40000" ) );
    rocketnet_check( ( address.type == ROCKETNET_ADDRESS_IPV4 && address.data.ipv4[0] == 127 ) ||
                     rocketnet_address_equal( &address, &ipv6 ) );
}
#endif // #if ROCKETNET_DEV

extern void rocketnet_test_platform_thread();
extern void rocketnet_test_platform_wake_wait_writable();
#if defined( __APPLE__ ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
extern void rocketnet_test_bundled_rng_closes_and_reopens_on_mac();
extern void rocketnet_test_bundled_rng_opens_once_under_concurrent_keygen_on_mac();
#endif // #if defined(__APPLE__) && !defined(ROCKETNET_USE_SYSTEM_SODIUM)
#if !defined( _WIN32 ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
extern void rocketnet_test_sodium_crit_leave_unlocks_only_on_the_owner();
#endif // #if !defined( _WIN32 ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
extern void rocketnet_test_connect_token_mint_concurrent();
extern void rocketnet_test_ack_endpoints_independent_across_threads();
extern void rocketnet_test_platform_spin_lock_acquire_release_under_contention();
extern void test_api_polish_dev_token_string();
extern void test_dev_connect_token_timeout_is_the_named_constant();
extern void test_dev_token_minting_absent_in_release();
#if ROCKETNET_DEV
extern void test_loopback_hub_two_shared_objects();
#endif // #if ROCKETNET_DEV

// the corpus-consistency cases (tests/functional/corpus_consistency.cpp): each walks a
// directory of committed inputs that grows, so none is a unit case
extern void test_pcapng_corpus_replay();
extern void test_pcapng_corpus_witness_unread_packet_goes_red();
extern void test_pcapng_corpus_covers_control_packet_types();
extern void test_fuzz_prefilter_seed_names_match_outcomes();

// the transport-selection cases check what a create selects, so a whole-suite
// pin that names another transport takes them out of the suite

static bool rocketnet_test_server_pin_allows_portable() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "portable" ); }
static bool rocketnet_test_server_pin_allows_auto() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", NULL ); }
static bool rocketnet_test_client_pin_allows_auto() { return rocketnet_test_transport_pin_allows( "ROCKETNET_CLIENT_TRANSPORT", NULL ); }
static bool rocketnet_test_client_pin_allows_portable() { return rocketnet_test_transport_pin_allows( "ROCKETNET_CLIENT_TRANSPORT", "portable" ); }
static bool rocketnet_test_a_transport_pin_is_set() { return !rocketnet_test_server_pin_allows_auto() || !rocketnet_test_client_pin_allows_auto(); }

// the loopback hub case pins loopback in its configs: a whole-suite pin
// overrides that, the pair connects over another transport, and nothing
// registers on the hub, so the case is taken out of the suite under a pin
static bool rocketnet_test_no_transport_pin_is_set() { return !rocketnet_test_a_transport_pin_is_set(); }

// a case that needs a second cpu this process may run on (destroy_early_keep.cpp)
static bool rocketnet_test_two_usable_cpus() { return suite_usable_cpus() >= 2; }

// these cases create their server on port 0 (the port-zero law: the kernel
// grants the port), and xdp refuses that create because it cannot discover a
// kernel-granted port, so a whole-suite server pin of xdp takes them out of
// the suite
static bool rocketnet_test_server_pin_is_not_xdp()
{
    char pin[256];
    return !rocketnet_test_getenv( "ROCKETNET_SERVER_TRANSPORT", pin, sizeof( pin ) ) || strcmp( pin, "xdp" ) != 0;
}
static bool rocketnet_test_a_transport_pin_is_set_and_not_xdp() { return rocketnet_test_a_transport_pin_is_set() && rocketnet_test_server_pin_is_not_xdp(); }

// the bind cases (server_bind_address.cpp) check what the kernel does with a
// socket's bind: a held port, an address that is not this host's. A
// whole-suite server pin of loopback carries datagrams in process and binds
// no socket, so it takes them out of the suite
static bool rocketnet_test_server_pin_is_not_loopback()
{
    char pin[256];
    return !rocketnet_test_getenv( "ROCKETNET_SERVER_TRANSPORT", pin, sizeof( pin ) ) || strcmp( pin, "loopback" ) != 0;
}
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
static bool rocketnet_test_uring_available_and_server_pin_is_not_loopback() { return rocketnet_server_uring_available() && rocketnet_test_server_pin_is_not_loopback(); }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
static bool rocketnet_test_server_pin_allows_iocp() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "iocp" ); }
static bool rocketnet_test_server_pin_allows_rio() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "rio" ); }
static bool rocketnet_test_client_pin_allows_iocp() { return rocketnet_test_transport_pin_allows( "ROCKETNET_CLIENT_TRANSPORT", "iocp" ); }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
static bool rocketnet_test_server_pin_allows_gso() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "gso" ); }
static bool rocketnet_test_server_pin_allows_xdp() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "xdp" ); }
static bool rocketnet_test_client_pin_allows_gso() { return rocketnet_test_transport_pin_allows( "ROCKETNET_CLIENT_TRANSPORT", "gso" ); }
// a build without liburing still runs the case (the pin falls to portable);
// a kernel that refuses the ring takes it out
static bool rocketnet_test_server_pin_allows_io_uring()
{
    return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "io_uring" ) &&
           ( rocketnet_server_uring_available() || !rocketnet_transport_definition( ROCKETNET_TRANSPORT_IO_URING )->backend );
}
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
static bool rocketnet_test_server_pin_allows_msgx() { return rocketnet_test_transport_pin_allows( "ROCKETNET_SERVER_TRANSPORT", "msgx" ); }
static bool rocketnet_test_client_pin_allows_msgx() { return rocketnet_test_transport_pin_allows( "ROCKETNET_CLIENT_TRANSPORT", "msgx" ); }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC

extern void rocketnet_test_server_stats_creates_no_thread();
extern void rocketnet_test_public_step_driven_client_connects_without_a_thread();
extern void rocketnet_test_disconnect_reason_server_disconnected_portable();
extern void rocketnet_test_disconnect_reason_timed_out_portable();
extern void rocketnet_test_disconnect_reason_reliable_timed_out_portable();
extern void rocketnet_test_disconnect_reason_message_not_received_portable();
extern void rocketnet_test_conditions_portable();
extern void rocketnet_test_family_race_each_client_transport_carries_messages();
extern void rocketnet_test_server_disconnect_all_clients_ends_every_slot();
extern void rocketnet_test_aborted_messages_send_nothing();
extern void rocketnet_test_client_io_threaded_progress_batch();
#if ROCKETNET_DEV
extern void rocketnet_test_ack_apply_jobs_match_inline();
#endif // body lives in ack_apply_threads.cpp (the ack layer's internal calls), not in the production executable
extern void rocketnet_test_client_io_threaded_batch_flushes_mid_ring();
extern void rocketnet_test_client_io_threaded_single_datagrams();
extern void rocketnet_test_session_reconnect_isolation_portable();
extern void rocketnet_test_small_server_sessions_portable();
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_small_server_sessions_gso();
extern void rocketnet_test_small_server_sessions_io_uring();
#if ROCKETNET_XDP
extern void rocketnet_test_small_server_sessions_xdp();
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_small_server_sessions_msgx();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
extern void rocketnet_test_small_server_sessions_iocp();
extern void rocketnet_test_small_server_sessions_rio();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_server_bind_address_not_reached_on_another_address();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_server_bind_refused_portable();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_server_bind_refused_msgx();
extern void rocketnet_test_server_bind_dual_stack_ipv4_held();
extern void rocketnet_test_server_bind_dual_stack_port_zero();
extern void rocketnet_test_server_msgx_dual_stack_both_families_connect();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_server_bind_refused_gso();
extern void rocketnet_test_server_bind_refused_io_uring();
extern void rocketnet_test_server_datagram_hooks_io_uring();
extern void rocketnet_test_server_datagram_hooks_refused_portable();
extern void rocketnet_test_server_bind_refused_default_transports();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
extern void rocketnet_test_server_bind_refused_iocp();
extern void rocketnet_test_server_bind_refused_rio();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
extern void rocketnet_test_session_reconnect_isolation_gso();
extern void rocketnet_test_session_reconnect_isolation_io_uring();
#if ROCKETNET_XDP
extern void rocketnet_test_session_reconnect_isolation_xdp();
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
extern void rocketnet_test_session_reconnect_isolation_msgx();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
extern void rocketnet_test_session_reconnect_isolation_iocp();
extern void rocketnet_test_session_reconnect_isolation_rio();
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS

// With token_epoch_unix_seconds zero a client transport create judges its
// token by the wall clock: a token stamped in 1970 is refused as expired, and
// one stamped from the clock now is admitted. Moved from the unit suite
// (tests/test_unit_token_time_game_clock.cpp), which passes every time as an
// argument and reads no clock.

#include "rocketnet_test_vectors.h"

static int rocketnet_test_token_time_wall_clock_create( uint64_t create, uint64_t expire )
{
    struct rocketnet_connect_data_t token_fields;
    memset( &token_fields, 0, sizeof( token_fields ) );
    token_fields.version = ROCKETNET_WIRE_VERSION;
    token_fields.protocol_id = ROCKETNET_TEST_PROTOCOL_ID;
    token_fields.create_timestamp = create;
    token_fields.expire_timestamp = expire;
    token_fields.timeout_seconds = ROCKETNET_TEST_TIMEOUT;
    token_fields.address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    const uint8_t server_address[6] = { 203, 0, 113, 10, 0x40, 0x9c };
    memcpy( token_fields.ipv4_address, server_address, 6 );
    // a server key of its own: a production build refuses a token sealed
    // under the published development server key (by its key id) before it
    // reads the token's times
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    memset( server_key, 0x42, sizeof( server_key ) );

    struct rocketnet_connect_token_private_t private_fields;
    memset( &private_fields, 0, sizeof( private_fields ) );
    private_fields.client_id = ROCKETNET_TEST_CLIENT_ID;
    memcpy( private_fields.client_to_server_key, rocketnet_test_token_c2s_key, 32 );
    memcpy( private_fields.server_to_client_key, rocketnet_test_token_s2c_key, 32 );

    uint8_t token_data[ROCKETNET_CONNECT_TOKEN_BYTES];
    rocketnet_check( rocketnet_write_connect_token( &token_fields, &private_fields, server_key, token_data ) );

    struct rocketnet_client_transport_config_t config;
    rocketnet_client_transport_default_config_current( &config );
    snprintf( config.transport, sizeof( config.transport ), "%s", "loopback" );
    config.loopback_hub = rocketnet_test_loopback_hub();
    memset( config.packet_filter, 0x5A, sizeof( config.packet_filter ) );
    config.token_epoch_unix_seconds = 0;

    int status = 0;
    struct rocketnet_client_transport_t * transport = rocketnet_client_transport_create_current_internal( NULL, token_data, &config, 1000.0, &status );
    if ( transport )
    {
        rn_native_client_transport_stop_and_destroy( transport );
        return ROCKETNET_STATUS_OK;
    }

    return status;
}

static void rocketnet_test_token_time_game_clock_off_reads_the_wall_clock()
{
    rocketnet_check( rocketnet_test_token_time_wall_clock_create( 1000, 1010 ) == ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED );

    const uint64_t now = rocketnet_functional_token_timestamp( 0, 1000.0 );
    rocketnet_check( rocketnet_test_token_time_wall_clock_create( now, now + 60 ) == ROCKETNET_STATUS_OK );
}

// A message client created in a caller block of exactly the bytes
// required_memory reports for the create's send budget: with a budget above
// the config's field, and with a positive budget over a config field of 0,
// create makes the object at the start of that block. The refusal of a block
// of the config field's size, and required_memory itself, are unit tests
// (tests/test_unit_message_create_refusals.cpp). Functional because the
// client create starts its transport: a production client starts a network
// thread and probes IPv6 with a real socket. Runs in both builds.

static void rocketnet_test_message_client_create_takes_the_create_budget()
{
    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];
    rocketnet_check( rocketnet_generate_key( server_key ) == ROCKETNET_STATUS_OK );

    struct rocketnet_client_transport_config_t client_config;
    rocketnet_check( rocketnet_client_transport_default_config_sized( &client_config, sizeof( client_config ) ) == 1 );
    snprintf( client_config.transport, sizeof( client_config.transport ), "%s", "loopback" );
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    memset( client_config.packet_filter, 0x5A, sizeof( client_config.packet_filter ) );    // not the published test filter, which a production build refuses

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    const char * addresses[] = { "127.0.0.1:40000" };
    rocketnet_check( rocketnet_write_production_connect_token( server_key, 0x6d63727265717531ULL, addresses, 1,
                                                               0x2545f4914f6cdd1dULL, 0, 1ULL << 40, 60, NULL,
                                                               token, sizeof( token ) ) == ROCKETNET_STATUS_OK );

    const int32_t fields[2] = { 1000, 0 };

    for ( int f = 0; f < 2; f++ )
    {
        rocketnet_message_config_t config;
        rocketnet_message_default_config( &config );
        config.server_send_kbps = fields[f];
        config.client_send_kbps = fields[f];
        const uint32_t create_kbps = 10000;

        const uint64_t at_field = rocketnet_message_client_required_memory( &config, 0 );
        const uint64_t at_create = rocketnet_message_client_required_memory( &config, create_kbps );
        rocketnet_check( at_field > 0 && at_create > at_field );

        std::vector<uint8_t> storage( (size_t) at_create + ROCKETNET_ALLOCATION_ALIGNMENT, 0 );
        const uintptr_t base = (uintptr_t) storage.data();
        void * block = (void *) ( ( base + ROCKETNET_ALLOCATION_ALIGNMENT - 1 ) & ~(uintptr_t) ( ROCKETNET_ALLOCATION_ALIGNMENT - 1 ) );

        struct rocketnet_message_client_t * client = rocketnet_message_client_create( NULL, token, &client_config, &config, block, at_create, create_kbps );
        rocketnet_check( client != NULL );
        rocketnet_check( (void *) client == block );

        rn_native_message_client_stop_and_destroy( client );
    }
}

#if ROCKETNET_DEV

// Update-count latency cases over real loopback sockets (functional: real
// sockets and real worker threads, protocol time stepped at 60 Hz). Each
// update the application runs is: server update, client update, receive,
// client send_packets, server send_packets. They count updates, not time.

struct rocketnet_latency_pair_t
{
    struct rocketnet_server_t * server;
    struct rocketnet_client_t * client;
    char server_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
};

static void rocketnet_latency_pair_server( struct rocketnet_latency_pair_t * pair )
{
    struct rocketnet_server_config_t server_config;
    rocketnet_server_default_config( &server_config );
    server_config.protocol_id = ROCKETNET_DEV_PROTOCOL_ID;
    memcpy( server_config.server_key, rocketnet_dev_server_key, 32 );
    server_config.transport = "portable";
    // the hub is read only when a pin names loopback, as the CI transport
    // matrix's loopback cell does
    server_config.loopback_hub = rocketnet_test_loopback_hub();
    pair->server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, NULL );
    rocketnet_check( pair->server );
    rocketnet_check( rocketnet_server_start( pair->server ) == ROCKETNET_STATUS_OK );
    rocketnet_check( rocketnet_server_ipv4_address( pair->server, pair->server_address, sizeof( pair->server_address ) ) );
    pair->client = NULL;
}

static void rocketnet_latency_pair_connect( struct rocketnet_latency_pair_t * pair, uint64_t client_id )
{
    char token[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
    rocketnet_check( rocketnet_create_dev_connect_token( pair->server_address, NULL, ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS, ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS, client_id, ROCKETNET_DEV_PROTOCOL_ID, rocketnet_functional_token_timestamp( 0, rocketnet_platform_time() ), NULL, token ) == ROCKETNET_STATUS_OK );
    struct rocketnet_client_config_t client_config;
    rocketnet_client_default_config( &client_config );
    client_config.transport = "portable";
    client_config.loopback_hub = rocketnet_test_loopback_hub();
    pair->client = rocketnet_client_create( NULL, &client_config, NULL );
    rocketnet_check( pair->client );
    rocketnet_check( rocketnet_client_connect( pair->client, token ) == ROCKETNET_STATUS_OK );
}

static uint64_t rocketnet_latency_client_sent( struct rocketnet_client_t * client )
{
    struct rocketnet_client_stats_t stats;
    rocketnet_client_stats( client, &stats );
    return stats.packets_sent;
}

// The update time steps at 60 Hz; a short real sleep lets the loopback
// datagrams and the worker threads move between updates.
static double rocketnet_latency_step( double now )
{
    rocketnet_sleep( 0.002 );
    return now + 1.0 / 60.0;
}

static void rocketnet_latency_drain( struct rocketnet_latency_pair_t * pair )
{
    while ( rocketnet_client_receive_messages( pair->client ) )
    {
    }
    while ( rocketnet_server_receive_messages( pair->server ) )
    {
    }
}

// TRANSPORT.md t11 rule 7: the advance a reply makes (cookie: 1 -> 2,
// challenge: 2 -> 3) brings the next handshake send forward. The client
// takes at most one update between the update that processed the reply and
// its next handshake send; before the fix it waited out the 0.1 s send
// interval, five or six updates at 60 Hz.
void rocketnet_test_handshake_send_follows_reply()
{
    struct rocketnet_latency_pair_t pair;
    rocketnet_latency_pair_server( &pair );
    double now = 1000.0;
    for ( int attempt = 0; attempt < 8; attempt++ )
    {
        rocketnet_latency_pair_connect( &pair, (uint64_t) 0x5100 + (uint64_t) attempt );
        int state = (int) ROCKETNET_CLIENT_STATE_REQUESTING_COOKIE;
        int advance_update[5] = { -1, -1, -1, -1, -1 };
        int send_update[5] = { -1, -1, -1, -1, -1 };
        uint64_t sent = rocketnet_latency_client_sent( pair.client );
        for ( int update = 0; update < 600 && state != (int) ROCKETNET_CLIENT_STATE_CONNECTED; update++ )
        {
            rocketnet_server_update( pair.server, now );
            rocketnet_client_update( pair.client, now );
            const int after = (int) rocketnet_client_state( pair.client );
            rocketnet_check( after >= state );
            if ( after != state && after >= 2 && after <= 4 )
            {
                advance_update[after] = update;
            }
            state = after;
            rocketnet_latency_drain( &pair );
            rocketnet_client_send_packets( pair.client );
            rocketnet_server_send_packets( pair.server );
            const uint64_t sent_now = rocketnet_latency_client_sent( pair.client );
            if ( sent_now > sent && state >= 2 && state <= 3 && send_update[state] < 0 )
            {
                send_update[state] = update;
            }
            sent = sent_now;
            now = rocketnet_latency_step( now );
        }
        rocketnet_check( state == (int) ROCKETNET_CLIENT_STATE_CONNECTED );
        for ( int s = 2; s <= 3; s++ )
        {
            rocketnet_check( advance_update[s] >= 0 && send_update[s] >= 0 );
            const int updates = send_update[s] - advance_update[s];
            if ( updates > 1 )
            {
                printf( "attempt %d: state %d entered at update %d, first send at update %d\n", attempt, s, advance_update[s], send_update[s] );
            }
            rocketnet_check( updates <= 1 );
        }
        rocketnet_client_disconnect( pair.client );
        for ( int i = 0; i < 600 && !rocketnet_client_disconnected( pair.client ); i++ )
        {
            rocketnet_client_update( pair.client, now );
            rocketnet_server_update( pair.server, now );
            rocketnet_server_send_packets( pair.server );
            now = rocketnet_latency_step( now );
        }
        rn_cli_client_stop_and_destroy( pair.client, now );
        pair.client = NULL;
    }
    rn_cli_server_stop_and_destroy( pair.server );
}

#endif // ROCKETNET_DEV

static const struct rocketnet_functional_test_t rocketnet_functional_tests[] = {
#if ROCKETNET_DEV
    { "test_client_destroy_early_threaded_frees", test_client_destroy_early_threaded_frees, NULL },
    { "test_server_destroy_early_threaded_frees", test_server_destroy_early_threaded_frees, NULL },
    { "test_client_destroy_early_threaded_keeps_then_frees", test_client_destroy_early_threaded_keeps_then_frees, rocketnet_test_two_usable_cpus },
    { "test_server_destroy_early_threaded_keeps_then_frees", test_server_destroy_early_threaded_keeps_then_frees, NULL },
    { "test_real_environment_dev_session_sequence_start", rocketnet_test_real_environment_dev_session_sequence_start, NULL },
    { "test_real_environment_log_level_before_init", rocketnet_test_real_environment_log_level_before_init, NULL },
    { "test_real_environment_config_precedence_and_invalid", rocketnet_test_real_environment_config_precedence_and_invalid, NULL },
    { "test_real_environment_client_step_driven", rocketnet_test_real_environment_client_step_driven, NULL },
    { "test_real_environment_dev_simulator_number", rocketnet_test_real_environment_dev_simulator_number, NULL },
    { "test_real_environment_server_ipv4_address", rocketnet_test_real_environment_server_ipv4_address, NULL },
#endif // production excludes scaffolding cases (environment/dev-token/seam/thread-count)
#if ROCKETNET_DEV
    { "test_hostname_resolve_localhost", rocketnet_test_hostname_resolve_localhost, NULL },
#endif // #if ROCKETNET_DEV
    { "test_platform_thread", rocketnet_test_platform_thread, NULL },
    { "test_platform_wake_wait_writable", rocketnet_test_platform_wake_wait_writable, NULL },
    { "test_message_client_create_takes_the_create_budget", rocketnet_test_message_client_create_takes_the_create_budget, NULL },
    { "test_token_time_game_clock_off_reads_the_wall_clock", rocketnet_test_token_time_game_clock_off_reads_the_wall_clock, NULL },
#if defined( __APPLE__ ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
    // moved from the unit suite: reads a real OS resource (the macOS descriptor table)
    { "test_bundled_rng_closes_and_reopens_on_mac", rocketnet_test_bundled_rng_closes_and_reopens_on_mac, NULL },
    { "test_bundled_rng_opens_once_under_concurrent_keygen_on_mac", rocketnet_test_bundled_rng_opens_once_under_concurrent_keygen_on_mac, NULL },
#endif // #if defined(__APPLE__) && !defined(ROCKETNET_USE_SYSTEM_SODIUM)
#if !defined( _WIN32 ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
    { "test_sodium_crit_leave_unlocks_only_on_the_owner", rocketnet_test_sodium_crit_leave_unlocks_only_on_the_owner, NULL },
#endif // #if !defined( _WIN32 ) && !defined( ROCKETNET_USE_SYSTEM_SODIUM )
    { "test_pcapng_corpus_replay", test_pcapng_corpus_replay, NULL },
    { "test_pcapng_corpus_witness_unread_packet_goes_red", test_pcapng_corpus_witness_unread_packet_goes_red, NULL },
    { "test_pcapng_corpus_covers_control_packet_types", test_pcapng_corpus_covers_control_packet_types, NULL },
    { "test_fuzz_prefilter_seed_names_match_outcomes", test_fuzz_prefilter_seed_names_match_outcomes, NULL },
    { "test_connect_token_mint_concurrent", rocketnet_test_connect_token_mint_concurrent, NULL },
#if ROCKETNET_DEV
    { "test_api_polish_dev_token_string", test_api_polish_dev_token_string, NULL },
    { "test_dev_connect_token_timeout_is_the_named_constant", test_dev_connect_token_timeout_is_the_named_constant, NULL },
    { "test_dev_token_minting_absent_in_release", test_dev_token_minting_absent_in_release, NULL },
    { "test_public_dev_connect_token_round_trip", rocketnet_test_public_dev_connect_token_round_trip, NULL },
#endif // #if ROCKETNET_DEV
#if ROCKETNET_DEV
    { "test_loopback_hub_two_shared_objects", test_loopback_hub_two_shared_objects, rocketnet_test_no_transport_pin_is_set },
#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    { "test_loopback_client_woken_by_send", rocketnet_test_loopback_client_woken_by_send, rocketnet_test_no_transport_pin_is_set },
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
#endif // #if ROCKETNET_DEV
    { "test_ack_endpoints_independent_across_threads", rocketnet_test_ack_endpoints_independent_across_threads, NULL },
    { "test_platform_spin_lock_acquire_release_under_contention", rocketnet_test_platform_spin_lock_acquire_release_under_contention, NULL },
    { "test_server_refuses_keyless_config", rocketnet_test_server_refuses_keyless_config, NULL },
    { "test_server_async_delivery_with_max_clients", rocketnet_test_server_async_delivery_with_max_clients, NULL },
    { "test_server_receive_buffer_sized_from_max_clients", rocketnet_test_server_receive_buffer_sized_from_max_clients, NULL },
    { "test_time_keeps_its_origin_across_reinit", rocketnet_test_time_keeps_its_origin_across_reinit, NULL },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_server_gso_receive_buffer_request", rocketnet_test_server_gso_receive_buffer_request, rocketnet_test_server_pin_allows_gso },
    { "test_server_receive_1000_clients_256kbps_10hz", rocketnet_test_server_receive_1000_clients_256kbps_10hz, rocketnet_test_server_receive_low_tick_measurement_requested },
    { "test_receive_latency_server_gso", rocketnet_test_receive_latency_server_gso, rocketnet_test_server_pin_allows_gso },
    { "test_receive_latency_server_io_uring", rocketnet_test_receive_latency_server_io_uring, rocketnet_test_server_pin_allows_io_uring },
#if ROCKETNET_XDP
    { "test_receive_latency_server_xdp", rocketnet_test_receive_latency_server_xdp, rocketnet_test_xdp_veth_runs_here },
#endif // #if ROCKETNET_XDP
    { "test_receive_latency_client_gso", rocketnet_test_receive_latency_client_gso, rocketnet_test_client_pin_allows_gso },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_receive_latency_client_portable", rocketnet_test_receive_latency_client_portable, rocketnet_test_client_pin_allows_portable },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_receive_latency_client_iocp", rocketnet_test_receive_latency_client_iocp, rocketnet_test_client_pin_allows_iocp },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_receive_latency_client_msgx", rocketnet_test_receive_latency_client_msgx, rocketnet_test_client_pin_allows_msgx },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
    // Windows keeps its sleep and its wake is a no-op, so only POSIX runs the wake cases
    { "test_client_receive_thread_quit_wake_ends_a_long_wait", rocketnet_test_client_receive_thread_quit_wake_ends_a_long_wait, NULL },
    { "test_client_receive_thread_quit_wake_before_wait_returns", rocketnet_test_client_receive_thread_quit_wake_before_wait_returns, NULL },
#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
    { "test_client_receive_thread_quit_destroy_joins_1000_times", rocketnet_test_client_receive_thread_quit_destroy_joins_1000_times, NULL },
    { "test_public_start_and_connect_out_of_memory_sweep", rocketnet_test_public_start_and_connect_out_of_memory_sweep, NULL },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_portable_transport_posix_init_term_1000", rocketnet_test_posix_init_term_1000_portable, NULL },
    { "test_gso_transport_posix_init_term_1000", rocketnet_test_posix_init_term_1000_gso, NULL },
    { "test_io_uring_transport_posix_init_term_1000", rocketnet_test_posix_init_term_1000_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_init_term_1000", rocketnet_test_posix_init_term_1000_xdp, rocketnet_test_posix_xdp_offered },
    { "test_portable_transport_posix_server_create_destroy_1000", rocketnet_test_posix_server_create_destroy_1000_portable, NULL },
    { "test_gso_transport_posix_server_create_destroy_1000", rocketnet_test_posix_server_create_destroy_1000_gso, NULL },
    { "test_io_uring_transport_posix_server_create_destroy_1000", rocketnet_test_posix_server_create_destroy_1000_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_server_create_destroy_1000", rocketnet_test_posix_server_create_destroy_1000_xdp, rocketnet_test_posix_xdp_offered },
    { "test_portable_transport_posix_client_create_destroy_1000", rocketnet_test_posix_client_create_destroy_1000_portable, NULL },
    { "test_gso_transport_posix_client_create_destroy_1000", rocketnet_test_posix_client_create_destroy_1000_gso, NULL },
    { "test_io_uring_transport_posix_client_create_destroy_1000", rocketnet_test_posix_client_create_destroy_1000_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_client_create_destroy_1000", rocketnet_test_posix_client_create_destroy_1000_xdp, rocketnet_test_posix_xdp_offered },
    { "test_portable_transport_posix_server_restart_same_port_100", rocketnet_test_posix_server_restart_same_port_100_portable, NULL },
    { "test_gso_transport_posix_server_restart_same_port_100", rocketnet_test_posix_server_restart_same_port_100_gso, NULL },
    { "test_io_uring_transport_posix_server_restart_same_port_100", rocketnet_test_posix_server_restart_same_port_100_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_server_restart_same_port_100", rocketnet_test_posix_server_restart_same_port_100_xdp, rocketnet_test_posix_xdp_offered },
    { "test_portable_transport_posix_connect_disconnect_1000", rocketnet_test_posix_connect_disconnect_1000_portable, NULL },
    { "test_gso_transport_posix_connect_disconnect_1000", rocketnet_test_posix_connect_disconnect_1000_gso, NULL },
    { "test_io_uring_transport_posix_connect_disconnect_1000", rocketnet_test_posix_connect_disconnect_1000_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_connect_disconnect_1000", rocketnet_test_posix_connect_disconnect_1000_xdp, rocketnet_test_posix_xdp_offered },
    { "test_portable_transport_posix_destroy_under_traffic_100", rocketnet_test_posix_destroy_under_traffic_100_portable, NULL },
    { "test_gso_transport_posix_destroy_under_traffic_100", rocketnet_test_posix_destroy_under_traffic_100_gso, NULL },
    { "test_io_uring_transport_posix_destroy_under_traffic_100", rocketnet_test_posix_destroy_under_traffic_100_io_uring, rocketnet_test_posix_io_uring_offered },
    { "test_xdp_transport_posix_destroy_under_traffic_100", rocketnet_test_posix_destroy_under_traffic_100_xdp, rocketnet_test_posix_xdp_offered },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_posix_init_term_1000", rocketnet_test_posix_init_term_1000, NULL },
    { "test_posix_server_create_destroy_1000_portable", rocketnet_test_posix_server_create_destroy_1000_portable, NULL },
    { "test_posix_server_create_destroy_1000_msgx", rocketnet_test_posix_server_create_destroy_1000_msgx, NULL },
    { "test_posix_client_create_destroy_1000", rocketnet_test_posix_client_create_destroy_1000, NULL },
    { "test_posix_server_restart_same_port_100", rocketnet_test_posix_server_restart_same_port_100, NULL },
    { "test_posix_connect_disconnect_1000_portable_portable", rocketnet_test_posix_connect_disconnect_1000_portable_portable, NULL },
    { "test_posix_connect_disconnect_1000_portable_msgx", rocketnet_test_posix_connect_disconnect_1000_portable_msgx, NULL },
    { "test_posix_connect_disconnect_1000_msgx_portable", rocketnet_test_posix_connect_disconnect_1000_msgx_portable, NULL },
    { "test_posix_connect_disconnect_1000_msgx_msgx", rocketnet_test_posix_connect_disconnect_1000_msgx_msgx, NULL },
    { "test_posix_destroy_under_traffic_100", rocketnet_test_posix_destroy_under_traffic_100, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_transport_disconnect_delivery", rocketnet_test_transport_disconnect_delivery, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_reconnect_churn", rocketnet_test_transport_reconnect_churn, rocketnet_test_server_pin_is_not_xdp },
    { "test_client_disconnect_reports_state_change", rocketnet_test_client_disconnect_reports_state_change, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_client_io_linux_handoff_round_trip", rocketnet_test_client_io_linux_handoff_round_trip, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
    { "test_client_io_apple_handoff_round_trip", rocketnet_test_client_io_apple_handoff_round_trip, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
    { "test_transport_ring_exhaustion", rocketnet_test_transport_ring_exhaustion, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_client_concurrent_fill", rocketnet_test_transport_client_concurrent_fill, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_concurrent_fill", rocketnet_test_transport_concurrent_fill, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_wire_totals_concurrent_send_exact", rocketnet_test_transport_wire_totals_concurrent_send_exact, NULL },
    { "test_transport_start_finish_shape", rocketnet_test_transport_start_finish_shape, rocketnet_test_server_pin_is_not_xdp },
    { "test_loopback_transport_udp", rocketnet_test_transport_udp_loopback, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_DEV
    { "test_client_ipv4_without_ipv6_stack", rocketnet_test_client_ipv4_without_ipv6_stack, NULL },
#endif // production excludes scaffolding cases (environment/dev-token/seam/thread-count)
    { "test_loopback_transport_cpp_transports_connect", rocketnet_test_cpp_transports_connect_over_loopback, rocketnet_test_server_pin_is_not_xdp },
    { "test_client_receive_keeps_payloads_on_bad_capacity", rocketnet_test_client_receive_keeps_payloads_on_bad_capacity, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_stats", rocketnet_test_transport_stats, rocketnet_test_server_pin_is_not_xdp },
    { "test_client_ack_stats_computed_on_read", rocketnet_test_client_ack_stats_computed_on_read, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_update_time_clamped", rocketnet_test_transport_update_time_clamped, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_packet_loss_stats", rocketnet_test_transport_packet_loss_stats, rocketnet_test_server_pin_is_not_xdp },
    { "test_platform_socket", rocketnet_test_platform_socket, NULL },
    { "test_receive_drops_oversize_datagram", rocketnet_test_receive_drops_oversize_datagram, NULL },
    { "test_platform_batch_pump", rocketnet_test_platform_batch_pump, NULL },
    { "test_platform_batch_pump_degraded", rocketnet_test_platform_batch_pump_degraded, NULL },
#if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
    { "test_platform_wake_event_only", rocketnet_test_platform_wake_event_only, NULL },
#endif // #if defined( ROCKETNET_PLATFORM_HAS_EVENT_ONLY_WAKE )
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_platform_wake_linux_wakes_and_reads", rocketnet_test_platform_wake_linux_wakes_and_reads, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_client_io_linux_mmsg_batch_round_trip", rocketnet_test_client_io_linux_mmsg_batch_round_trip, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
    { "test_sleep_resumes_after_signal", rocketnet_test_sleep_resumes_after_signal, NULL },
#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
    { "test_platform_wake_apple_wakes_and_reads", rocketnet_test_platform_wake_apple_wakes_and_reads, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_platform_wake_windows_wakes_and_reads", rocketnet_test_platform_wake_windows_wakes_and_reads, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_client_io_windows_handoff_round_trip", rocketnet_test_client_io_windows_handoff_round_trip, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if !defined( _WIN32 ) && ROCKETNET_DEV
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
    { "test_darwin_send_epipe_no_signal", rocketnet_test_darwin_send_epipe_no_signal, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_IOS
#if !defined( ROCKETNET_USE_SYSTEM_SODIUM )
    { "test_sodium_misuse_logs_before_abort", rocketnet_test_sodium_misuse_logs_before_abort, NULL },
#endif // #if !defined( ROCKETNET_USE_SYSTEM_SODIUM )
    { "test_posix_server_receive_weather", rocketnet_test_posix_server_receive_weather, NULL },
    { "test_posix_client_receive_weather", rocketnet_test_posix_client_receive_weather, NULL },
    { "test_posix_client_drops_foreign_sources", rocketnet_test_posix_client_drops_foreign_sources, NULL },
    { "test_posix_platform_send_seam", rocketnet_test_posix_platform_send_seam, NULL },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_posix_msgx_retired_socket_counted", rocketnet_test_posix_msgx_retired_socket_counted, NULL },
    { "test_posix_msgx_finish_refused_counted", rocketnet_test_posix_msgx_finish_refused_counted, NULL },
    { "test_posix_msgx_dual_stack_client_sockets_open", rocketnet_test_posix_msgx_dual_stack_client_sockets_open, NULL },
    { "test_posix_msgx_shared_receive_buffer_granted", rocketnet_test_posix_msgx_shared_receive_buffer_granted, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_posix_transport_send_seam", rocketnet_test_posix_transport_send_seam, NULL },
    { "test_posix_send_burst", rocketnet_test_posix_send_burst, NULL },
#endif // #if !defined( _WIN32 ) && ROCKETNET_DEV
#if defined( __linux__ ) && ROCKETNET_DEV
    { "test_gso_transport_linux_sendmmsg_errors", rocketnet_test_linux_gso_sendmmsg_errors, NULL },
    { "test_gso_transport_linux_recvmmsg_errors", rocketnet_test_linux_gso_recvmmsg_errors, NULL },
    { "test_io_uring_transport_linux_receive_cqe_errors", rocketnet_test_linux_uring_receive_cqe_errors, rocketnet_server_uring_available },
    { "test_io_uring_transport_linux_send_cqe_errors", rocketnet_test_linux_uring_send_cqe_errors, rocketnet_server_uring_available },
    { "test_gso_server_refuses_explicit_port_in_use", rocketnet_test_linux_gso_refuses_explicit_port_in_use, NULL },
    { "test_uring_server_refuses_explicit_port_in_use", rocketnet_test_linux_uring_refuses_explicit_port_in_use, NULL },
    { "test_gso_server_socket_hygiene", rocketnet_test_linux_gso_socket_hygiene, NULL },
    { "test_uring_server_socket_hygiene", rocketnet_test_linux_uring_socket_hygiene, rocketnet_server_uring_available },
#if ROCKETNET_XDP
    { "test_xdp_transport_linux_receive_weather_ipv4", rocketnet_test_linux_xdp_receive_weather_ipv4, rocketnet_test_linux_xdp_weather_runs_here },
    { "test_xdp_transport_linux_receive_weather_ipv6", rocketnet_test_linux_xdp_receive_weather_ipv6, rocketnet_test_linux_xdp_weather_runs_here },
#endif // #if ROCKETNET_XDP
#endif // #if defined( __linux__ ) && ROCKETNET_DEV
#if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
    { "test_platform_batch_pump_refused_destination", rocketnet_test_platform_batch_pump_refused_destination, NULL },
    { "test_platform_pump_zero_length_chaff", rocketnet_test_platform_pump_zero_length_chaff, NULL },
#endif // #if ROCKETNET_PLATFORM != ROCKETNET_PLATFORM_WINDOWS
    { "test_transport_acks_and_client_stats", rocketnet_test_transport_acks_and_client_stats, rocketnet_test_server_pin_is_not_xdp },
    { "test_client_stats_of_empty_slot_read_zero", rocketnet_test_client_stats_of_empty_slot_read_zero, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_acked_unfragmented_was_in_exactly_one_batch", rocketnet_test_transport_acked_unfragmented_was_in_exactly_one_batch, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_reply_opens_a_later_update", rocketnet_test_transport_reply_opens_a_later_update, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_DEV
    { "test_transport_reply_opens_a_later_update_in_process", rocketnet_test_transport_reply_opens_a_later_update_in_process, NULL },
#endif // #if ROCKETNET_DEV
    { "test_loopback_transport_ipv6", rocketnet_test_transport_ipv6_loopback, rocketnet_test_server_pin_is_not_xdp },
    { "test_transport_dual_stack_ipv4_client", rocketnet_test_transport_dual_stack_ipv4_client, rocketnet_test_server_pin_is_not_xdp },
    { "test_server_serves_both_families", rocketnet_test_server_serves_both_families, NULL },
    { "test_max_size_packet_crosses_a_1500_mtu_link_ipv4", rocketnet_test_max_size_packet_crosses_a_1500_mtu_link_ipv4, rocketnet_test_server_pin_is_not_xdp },
    { "test_max_size_packet_crosses_a_1500_mtu_link_ipv6", rocketnet_test_max_size_packet_crosses_a_1500_mtu_link_ipv6, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    { "test_xdp_transport_max_size_both_ways_ipv4", rocketnet_test_xdp_max_size_both_ways_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_max_size_both_ways_ipv6", rocketnet_test_xdp_max_size_both_ways_ipv6, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_keep_alive_before_first_payloads_ipv4", rocketnet_test_xdp_keep_alive_before_first_payloads_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_keep_alive_before_first_payloads_ipv6", rocketnet_test_xdp_keep_alive_before_first_payloads_ipv6, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_gateway_change_while_serving", rocketnet_test_xdp_gateway_change_while_serving, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_over_mtu_frame_refused_ipv4", rocketnet_test_xdp_over_mtu_refused_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_serves_both_families", rocketnet_test_xdp_serves_both_families, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_no_native_attach_refused", rocketnet_test_xdp_no_native_attach_refused, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_vlan_tag_in_data_ipv4", rocketnet_test_xdp_vlan_tag_in_data_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_vlan_tag_in_data_ipv6", rocketnet_test_xdp_vlan_tag_in_data_ipv6, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_vlan_tag_stripped_ipv4", rocketnet_test_xdp_vlan_tag_stripped_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_vlan_other_vid_and_untagged_ipv4", rocketnet_test_xdp_vlan_other_vid_and_untagged_ipv4, rocketnet_test_xdp_veth_runs_here },
    { "test_xdp_transport_vlan_stacked_devices_refused", rocketnet_test_xdp_vlan_stacked_devices_refused, rocketnet_test_xdp_veth_runs_here },
#if ROCKETNET_DEV
    { "test_posix_hard_killed_client_xdp_ipv4_client_portable", rocketnet_test_posix_hard_killed_client_xdp_ipv4_client_portable, rocketnet_test_xdp_veth_runs_here },
    { "test_posix_hard_killed_client_xdp_ipv6_client_portable", rocketnet_test_posix_hard_killed_client_xdp_ipv6_client_portable, rocketnet_test_xdp_veth_runs_here },
    { "test_posix_send_to_closed_port_xdp_ipv4_client_portable", rocketnet_test_posix_send_to_closed_port_xdp_ipv4_client_portable, rocketnet_test_xdp_veth_runs_here },
    { "test_posix_send_to_closed_port_xdp_ipv6_client_portable", rocketnet_test_posix_send_to_closed_port_xdp_ipv6_client_portable, rocketnet_test_xdp_veth_runs_here },
    { "test_posix_client_server_gone_xdp_ipv4_client_portable", rocketnet_test_posix_client_server_gone_xdp_ipv4_client_portable, rocketnet_test_xdp_veth_runs_here },
    { "test_posix_client_server_gone_xdp_ipv6_client_portable", rocketnet_test_posix_client_server_gone_xdp_ipv6_client_portable, rocketnet_test_xdp_veth_runs_here },
#endif // production excludes xdp hard-killed cells
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    { "test_config_out_of_range_refuses_create", rocketnet_test_config_out_of_range_refuses_create, NULL },
#if ROCKETNET_DEV
    { "test_server_handshake_deadline_from_config", rocketnet_test_server_handshake_deadline_from_config, NULL },
#endif // production excludes dev-key/test-filter cases
    { "test_config_precedence", rocketnet_test_config_precedence, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_DEV
    { "test_public_client_server_queries", rocketnet_test_public_client_server_queries, NULL },
    { "test_handshake_send_follows_reply", rocketnet_test_handshake_send_follows_reply, NULL },
    { "test_public_client_reads_server_disconnected", rocketnet_test_public_client_reads_server_disconnected, NULL },
    { "test_server_stop_disconnects_every_client_portable", rocketnet_test_server_stop_disconnects_every_client_portable, NULL },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_server_stop_disconnects_every_client_gso", rocketnet_test_server_stop_disconnects_every_client_gso, NULL },
    { "test_server_stop_disconnects_every_client_io_uring", rocketnet_test_server_stop_disconnects_every_client_io_uring, rocketnet_server_uring_available },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_server_stop_disconnects_every_client_iocp", rocketnet_test_server_stop_disconnects_every_client_iocp, NULL },
    { "test_server_stop_disconnects_every_client_rio", rocketnet_test_server_stop_disconnects_every_client_rio, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_two_address_token_connects_over_ipv4", rocketnet_test_two_address_token_connects_over_ipv4, NULL },
    { "test_family_race_frees_on_caller_thread", rocketnet_test_family_race_frees_on_caller_thread, NULL },
    { "test_unroutable_ipv6_falls_back_to_ipv4", rocketnet_test_unroutable_ipv6_falls_back_to_ipv4, NULL },
#endif // production excludes dev-key/test-filter cases
    { "test_portable_transport_server_io_pin", rocketnet_test_server_transport_io_pin_portable, rocketnet_test_server_pin_allows_portable },
    { "test_loopback_transport_server_io_pin", rocketnet_test_server_transport_io_pin_loopback, NULL },
    { "test_loopback_transport_env_pins", rocketnet_test_transport_env_pins_loopback, NULL },
    { "test_transport_env_pin_is_honoured", transport_env_pin_is_honoured, rocketnet_test_a_transport_pin_is_set_and_not_xdp },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_iocp_transport_server_io_pin", rocketnet_test_server_transport_io_pin_iocp, rocketnet_test_server_pin_allows_iocp },
    { "test_rio_transport_server_io_pin", rocketnet_test_server_transport_io_pin_rio, rocketnet_test_server_pin_allows_rio },
    { "test_rio_transport_server_probe", rocketnet_test_server_rio_probe, NULL },
    { "test_rio_transport_server_wire_ipv4", rocketnet_test_server_rio_wire_ipv4, NULL },
    { "test_rio_transport_server_wire_ipv6", rocketnet_test_server_rio_wire_ipv6, NULL },
    { "test_rio_transport_server_wire_dual_stack", rocketnet_test_server_rio_wire_dual_stack, NULL },
    { "test_rio_transport_server_send_full", rocketnet_test_server_rio_send_full, NULL },
    { "test_rio_transport_server_unroutable_takes_no_slot", rocketnet_test_server_rio_unroutable_takes_no_slot, NULL },
#if ROCKETNET_DEV
    { "test_rio_transport_lanes_through_the_server", rocketnet_test_server_rio_lanes_through_the_server, rocketnet_test_server_pin_allows_rio },
#endif // #if ROCKETNET_DEV
    { "test_iocp_transport_server_uso_uro_probe", rocketnet_test_server_iocp_uso_uro_probe, NULL },
    { "test_iocp_transport_server_uso_wire", rocketnet_test_server_iocp_uso_wire, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_server_port_zero_transport", rocketnet_test_server_port_zero_transport, rocketnet_test_server_pin_allows_auto },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_gso_transport_server_io_pin", rocketnet_test_server_transport_io_pin_gso, rocketnet_test_server_pin_allows_gso },
    { "test_io_uring_transport_server_io_pin", rocketnet_test_server_transport_io_pin_io_uring, rocketnet_test_server_pin_allows_io_uring },
    { "test_xdp_transport_server_io_pin", rocketnet_test_server_transport_io_pin_xdp, rocketnet_test_server_pin_allows_xdp },
#if ROCKETNET_XDP && ROCKETNET_DEV
    { "test_xdp_transport_create_refuses_link_local", rocketnet_test_xdp_create_refuses_link_local, NULL },
#endif // #if ROCKETNET_XDP && ROCKETNET_DEV
    { "test_server_transport_io_fall", rocketnet_test_server_transport_io_fall, rocketnet_test_server_pin_allows_gso },
    { "test_gso_transport_server_probe", rocketnet_test_server_gso_probe, NULL },
    { "test_gso_transport_server_wire_ipv4", rocketnet_test_server_gso_wire_ipv4, NULL },
    { "test_gso_transport_server_wire_plain", rocketnet_test_server_gso_wire_plain, NULL },
    { "test_gso_transport_server_wire_ipv6", rocketnet_test_server_gso_wire_ipv6, NULL },
    { "test_gso_transport_server_wire_dual_stack", rocketnet_test_server_gso_wire_dual_stack, NULL },
#if ROCKETNET_DEV
    { "test_gso_client_transport_wire_ipv4", rocketnet_test_gso_client_wire_ipv4, NULL },
    { "test_gso_client_transport_wire_ipv6", rocketnet_test_gso_client_wire_ipv6, NULL },
    { "test_gso_client_transport_wire_plain", rocketnet_test_gso_client_wire_plain, NULL },
    { "test_gso_client_transport_wire_gro", rocketnet_test_gso_client_wire_gro, NULL },
    { "test_gso_client_transport_wire_gro_simulated", rocketnet_test_gso_client_wire_gro_simulated, NULL },
    { "test_gso_transport_worker_pin", rocketnet_test_server_gso_worker_pin, NULL },
    { "test_gso_transport_pin_refusals_reach_server_counters", rocketnet_test_server_gso_pin_refusals_reach_server_counters, NULL },
    { "test_portable_transport_worker_placement", rocketnet_test_server_portable_worker_placement, NULL },
    { "test_gso_transport_cpu_0_reserved_and_not", rocketnet_test_server_gso_cpu_0_reserved_and_not, NULL },
    { "test_gso_transport_refused_pin_no_priority", rocketnet_test_server_gso_refused_pin_no_priority, NULL },
#endif // #if ROCKETNET_DEV
    { "test_gso_transport_server_send_overflow", rocketnet_test_server_gso_send_overflow, NULL },
#if ROCKETNET_DEV
    { "test_gso_shutdown_send_interruptions", rocketnet_test_server_gso_shutdown_send_interruptions, NULL },
    { "test_gso_transport_held_receive_view", rocketnet_test_server_gso_held_receive_view, NULL },
    { "test_gso_transport_receive_overflow_counted", rocketnet_test_server_gso_receive_overflow_counted, NULL },
#endif // #if ROCKETNET_DEV
    { "test_io_uring_transport_server_probe", rocketnet_test_server_uring_probe, rocketnet_server_uring_available },
    { "test_io_uring_transport_probe_needs_multishot", rocketnet_test_server_uring_probe_needs_multishot, rocketnet_server_uring_available },
#if ROCKETNET_DEV
    { "test_io_uring_transport_auto_refused_grants_gso", rocketnet_test_server_auto_uring_refused_grants_gso, rocketnet_server_uring_available },
    { "test_io_uring_transport_create_retries_enomem", rocketnet_test_server_uring_create_retries_enomem, rocketnet_server_uring_available },
#endif // #if ROCKETNET_DEV
    { "test_io_uring_transport_server_wire_ipv4", rocketnet_test_server_uring_wire_ipv4, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_ipv6", rocketnet_test_server_uring_wire_ipv6, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_dual_stack", rocketnet_test_server_uring_wire_dual_stack, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_gso_ipv4", rocketnet_test_server_uring_wire_gso_ipv4, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_gso_ipv6", rocketnet_test_server_uring_wire_gso_ipv6, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_plain", rocketnet_test_server_uring_wire_plain, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_gro_ipv4", rocketnet_test_server_uring_wire_gro_ipv4, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_wire_gro_ipv6", rocketnet_test_server_uring_wire_gro_ipv6, rocketnet_server_uring_available },
    { "test_io_uring_transport_gro_cmsg_faults_counted", rocketnet_test_server_uring_gro_cmsg_faults_counted, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_send_overflow", rocketnet_test_server_uring_send_overflow, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_send_wrong_family", rocketnet_test_server_uring_send_wrong_family, rocketnet_server_uring_available },
    { "test_io_uring_transport_worker_pin", rocketnet_test_server_uring_worker_pin, rocketnet_server_uring_available },
    { "test_io_uring_transport_rows_reach_the_server", rocketnet_test_server_uring_rows_reach_the_server, rocketnet_server_uring_available },
#if ROCKETNET_DEV
    { "test_io_uring_transport_cpu_0_reserved_and_not", rocketnet_test_server_uring_cpu_0_reserved_and_not, rocketnet_server_uring_available },
    { "test_io_uring_transport_refused_pin_no_priority", rocketnet_test_server_uring_refused_pin_no_priority, rocketnet_server_uring_available },
#endif // #if ROCKETNET_DEV
    { "test_io_uring_transport_buffer_step", rocketnet_test_server_uring_buffer_step, rocketnet_server_uring_available },
    { "test_io_uring_transport_receive_left_at_stop_counted", rocketnet_test_server_uring_receive_left_at_stop_counted, rocketnet_server_uring_available },
    { "test_io_uring_transport_server_receive_rearms_after_no_buffers", rocketnet_test_server_uring_receive_rearms_after_no_buffers, rocketnet_server_uring_available },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_msgx_transport_server_io_pin", rocketnet_test_server_transport_io_pin_msgx, rocketnet_test_server_pin_allows_msgx },
    { "test_receive_latency_server_msgx", rocketnet_test_receive_latency_server_msgx, rocketnet_test_server_pin_allows_msgx },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC && ROCKETNET_DEV
    { "test_msgx_client_pin_selects_batch_pump", rocketnet_test_msgx_client_pin_selects_batch_pump, NULL },
    { "test_portable_client_pin_selects_portable_pump", rocketnet_test_portable_client_pin_selects_portable_pump, NULL },
    { "test_msgx_client_degrades_without_loss", rocketnet_test_msgx_client_degrades_without_loss, NULL },
    { "test_msgx_client_transport_wire_ipv4", rocketnet_test_msgx_client_transport_wire_ipv4, NULL },
    { "test_msgx_client_transport_wire_ipv6", rocketnet_test_msgx_client_transport_wire_ipv6, NULL },
    { "test_msgx_client_transport_wire_dual_stack", rocketnet_test_msgx_client_transport_wire_dual_stack, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC && ROCKETNET_DEV
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_iocp_client_transport_wire_ipv4", rocketnet_test_iocp_client_transport_wire_ipv4, NULL },
    { "test_iocp_client_transport_wire_ipv6", rocketnet_test_iocp_client_transport_wire_ipv6, NULL },
    { "test_iocp_client_transport_wire_dual_stack", rocketnet_test_iocp_client_transport_wire_dual_stack, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_transport_all_skipped_uses_auto", rocketnet_test_transport_all_skipped_uses_auto, rocketnet_test_server_pin_allows_auto },
    { "test_config_env_aliases", rocketnet_test_config_env_aliases, NULL },
    { "test_client_transport_io", rocketnet_test_client_transport_io, rocketnet_test_client_pin_allows_auto },
    { "test_lifecycle_transport", rocketnet_test_lifecycle_transport, rocketnet_test_server_pin_is_not_xdp },
    { "test_loopback_transport_message_objects_from_t1000", rocketnet_test_message_objects_loopback_from_t1000, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_DEV
    { "test_harness_one_message_each_way_lossless", harness_one_message_each_way_lossless, NULL },
    { "test_harness_one_message_each_way_lossy", harness_one_message_each_way_lossy, NULL },
    { "test_harness_lossy_100_percent_negative_control", harness_lossy_100_percent_negative_control, NULL },
    { "test_harness_no_allocation_after_create", harness_no_allocation_after_create, NULL },
    { "test_harness_collect_preserves_other_channels", harness_collect_preserves_other_channels, NULL },
    { "test_unreliable_receipts_over_lossy_link", unreliable_receipts_over_lossy_link, NULL },
    { "test_promoted_receipts_over_lossy_reliable_blocks", promoted_receipts_over_lossy_reliable_blocks, NULL },
    { "test_reliable_receipts_over_lossy_link", reliable_receipts_over_lossy_link, NULL },
    { "test_state_stream_never_goes_backwards_over_lossy_link", state_stream_never_goes_backwards_over_lossy_link, NULL },
    { "test_reliable_state_stream_over_lossy_link", reliable_state_stream_over_lossy_link, NULL },
    { "test_reliable_sequenced_long_run_across_epochs", reliable_sequenced_long_run_across_epochs, NULL },
    { "test_reliable_sequenced_held_record_released", reliable_sequenced_held_record_released, NULL },
    { "test_large_unreliable_sequenced_promotes_to_reliable", large_unreliable_sequenced_promotes_to_reliable, NULL },
    { "test_ordered_256k_chunked_stream_over_lossy_reordering_link", ordered_256k_chunked_stream_over_lossy_reordering_link, NULL },
    { "test_ordered_small_and_large_interleaved", ordered_small_and_large_interleaved, NULL },
    { "test_loopback_transport_config_mismatch", config_mismatch_over_loopback, NULL },
    { "test_loopback_transport_config_equal_over_lossy", config_equal_over_lossy_loopback, NULL },
    { "test_loopback_transport_config_mismatch_default", config_mismatch_over_loopback_default, NULL },
    { "test_loopback_transport_config_equal_over_lossy_default", config_equal_over_lossy_loopback_default, NULL },
    { "test_reliable_receive_full_ordered_gap_recovers", reliable_receive_full_ordered_gap_recovers, NULL },
    { "test_reliable_receive_full_recovers_all_modes", reliable_receive_full_recovers_all_modes, NULL },
    { "test_reliable_receive_full_partial_packet_recovers", reliable_receive_full_partial_packet_recovers, NULL },
    { "test_reliable_receive_full_recovers_client_to_server", reliable_receive_full_recovers_client_to_server, NULL },
    { "test_reliable_receive_full_recovers_server_to_client", reliable_receive_full_recovers_server_to_client, NULL },
    { "test_reliable_mixed_sizes_over_lossy_link", reliable_mixed_sizes_over_lossy_link, NULL },
    { "test_reliable_duplicate_after_gap_delivered_once", reliable_duplicate_after_gap_delivered_once, NULL },
    { "test_unreliable_at_most_once_over_duplicating_link", unreliable_at_most_once_over_duplicating_link, NULL },
    { "test_unreliable_dropped_while_reliable_waits_never_arrives", unreliable_dropped_while_reliable_waits_never_arrives, NULL },
    { "test_unreliable_dropped_when_builder_out_of_budget_never_arrives", unreliable_dropped_when_builder_out_of_budget_never_arrives, NULL },
    { "test_control_disconnect_burst_each_end", control_disconnect_burst_each_end, NULL },
    { "test_control_standalone_ack_each_end", control_standalone_ack_each_end, NULL },
    { "test_control_denied_when_server_full", control_denied_when_server_full, NULL },
    { "test_default_one_mib_messages_all_modes", default_one_mib_messages_all_modes, NULL },
    { "test_unreliable_small_messages_pack_in_place", unreliable_small_messages_pack_in_place, NULL },
    { "test_unreliable_over_receive_budget_dropped_and_counted", unreliable_over_receive_budget_dropped_and_counted, NULL },
    { "test_reliable_delivered_when_unreliable_budget_full", reliable_delivered_when_unreliable_budget_full, NULL },
    { "test_resend_timing_table_over_lossy_links", resend_timing_table_over_lossy_links, NULL },
    { "test_resend_timing_table_over_lossy_links_default", resend_timing_table_over_lossy_links_default, NULL },
    { "test_block_resend_cost_over_long_path", block_resend_cost_over_long_path, NULL },
#endif // production excludes channel harness (network simulator) cases
    { "test_wire_totals_count_every_packet_and_byte", wire_totals_count_every_packet_and_byte, NULL },
    { "test_wire_totals_reset_per_connection_not_per_server", wire_totals_reset_per_connection_not_per_server, NULL },
    { "test_transport_wire_bytes_per_family", test_transport_wire_bytes_per_family, NULL },
    { "test_loopback_transport_live_message_matrix", live_message_matrix_loopback, rocketnet_test_server_pin_is_not_xdp },
#if ROCKETNET_DEV
    { "test_loopback_transport_live_message_matrix_late_probes", live_message_matrix_late_probes, rocketnet_test_server_pin_is_not_xdp },
#endif // #if ROCKETNET_DEV
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_receive_latency_server_rio", rocketnet_test_receive_latency_server_rio, rocketnet_test_server_pin_allows_rio },
    { "test_receive_latency_server_iocp", rocketnet_test_receive_latency_server_iocp, rocketnet_test_server_pin_allows_iocp },
#if ROCKETNET_DEV
    // These files use development-only socket seams and the resource ledger.
    // Production omits their cases; it must not replace them with empty bodies.
    { "test_portable_transport_windows_server_drops_oversize_datagram_ipv4", windows_server_drops_oversize_datagram_portable_ipv4, NULL },
    { "test_portable_transport_windows_server_drops_oversize_datagram_ipv6", windows_server_drops_oversize_datagram_portable_ipv6, NULL },
    { "test_iocp_transport_windows_server_drops_oversize_datagram_ipv4", windows_server_drops_oversize_datagram_iocp_ipv4, NULL },
    { "test_iocp_transport_windows_server_drops_oversize_datagram_ipv6", windows_server_drops_oversize_datagram_iocp_ipv6, NULL },
    { "test_rio_transport_windows_server_drops_oversize_datagram_ipv4", windows_server_drops_oversize_datagram_rio_ipv4, NULL },
    { "test_rio_transport_windows_server_drops_oversize_datagram_ipv6", windows_server_drops_oversize_datagram_rio_ipv6, NULL },
    { "test_portable_transport_windows_server_drops_runt_and_garbage_ipv4", windows_server_drops_runt_and_garbage_portable_ipv4, NULL },
    { "test_portable_transport_windows_server_drops_runt_and_garbage_ipv6", windows_server_drops_runt_and_garbage_portable_ipv6, NULL },
    { "test_iocp_transport_windows_server_drops_runt_and_garbage_ipv4", windows_server_drops_runt_and_garbage_iocp_ipv4, NULL },
    { "test_iocp_transport_windows_server_drops_runt_and_garbage_ipv6", windows_server_drops_runt_and_garbage_iocp_ipv6, NULL },
    { "test_rio_transport_windows_server_drops_runt_and_garbage_ipv4", windows_server_drops_runt_and_garbage_rio_ipv4, NULL },
    { "test_rio_transport_windows_server_drops_runt_and_garbage_ipv6", windows_server_drops_runt_and_garbage_rio_ipv6, NULL },
    { "test_windows_server_counts_oversize_as_prefilter_too_large_iocp", windows_server_counts_oversize_as_prefilter_too_large_iocp, NULL },
    { "test_windows_server_counts_oversize_as_prefilter_too_large_rio", windows_server_counts_oversize_as_prefilter_too_large_rio, NULL },
    { "test_windows_server_counts_runt_as_prefilter_too_short_rio", windows_server_counts_runt_as_prefilter_too_short_rio, NULL },
#if ROCKETNET_DEV
    { "test_rio_transport_windows_server_failed_receives_reach_the_server", windows_server_rio_failed_receives_reach_the_server, NULL },
#endif // #if ROCKETNET_DEV
    { "test_windows_client_drops_oversize_and_garbage_ipv4", windows_client_drops_oversize_and_garbage_ipv4, NULL },
    { "test_windows_client_drops_oversize_and_garbage_ipv6", windows_client_drops_oversize_and_garbage_ipv6, NULL },
    { "test_windows_client_drops_oversize_and_garbage_iocp_ipv4", windows_client_drops_oversize_and_garbage_iocp_ipv4, NULL },
    { "test_windows_client_drops_oversize_and_garbage_iocp_ipv6", windows_client_drops_oversize_and_garbage_iocp_ipv6, NULL },
    { "test_windows_per_packet_receive_counts_empty_datagram_ipv4", windows_per_packet_receive_counts_empty_datagram_ipv4, NULL },
    { "test_windows_per_packet_receive_counts_empty_datagram_ipv6", windows_per_packet_receive_counts_empty_datagram_ipv6, NULL },
    { "test_windows_lifecycle_ledger", rocketnet_test_windows_lifecycle_ledger, NULL },
    { "test_windows_lifecycle_memory_accounting", rocketnet_test_windows_lifecycle_memory_accounting, NULL },
    { "test_windows_free_sparse_block_working_set", rocketnet_test_windows_free_sparse_block_working_set, NULL },
    { "test_windows_auto_falls_past_iocp", rocketnet_test_windows_auto_falls_past_iocp, NULL },
    { "test_portable_transport_windows_init_term_1000", rocketnet_test_windows_init_term_1000_portable, NULL },
    { "test_portable_transport_windows_server_create_destroy_1000", rocketnet_test_windows_server_create_destroy_1000_portable, NULL },
    { "test_portable_transport_windows_client_create_destroy_1000", rocketnet_test_windows_client_create_destroy_1000_portable, NULL },
    { "test_portable_transport_windows_connect_disconnect_1000", rocketnet_test_windows_connect_disconnect_1000_portable, NULL },
    { "test_portable_transport_windows_server_restart_1000", rocketnet_test_windows_server_restart_1000_portable, NULL },
    { "test_iocp_transport_windows_init_term_1000", rocketnet_test_windows_init_term_1000_iocp, NULL },
    { "test_iocp_transport_windows_server_create_destroy_1000", rocketnet_test_windows_server_create_destroy_1000_iocp, NULL },
    { "test_iocp_transport_windows_client_create_destroy_1000", rocketnet_test_windows_client_create_destroy_1000_iocp, NULL },
    { "test_iocp_transport_windows_connect_disconnect_1000", rocketnet_test_windows_connect_disconnect_1000_iocp, NULL },
    { "test_iocp_transport_windows_server_restart_1000", rocketnet_test_windows_server_restart_1000_iocp, NULL },
    { "test_rio_transport_windows_init_term_1000", rocketnet_test_windows_init_term_1000_rio, NULL },
    { "test_rio_transport_windows_server_create_destroy_1000", rocketnet_test_windows_server_create_destroy_1000_rio, NULL },
    { "test_rio_transport_windows_client_create_destroy_1000", rocketnet_test_windows_client_create_destroy_1000_rio, NULL },
    { "test_rio_transport_windows_connect_disconnect_1000", rocketnet_test_windows_connect_disconnect_1000_rio, NULL },
    { "test_rio_transport_windows_server_restart_1000", rocketnet_test_windows_server_restart_1000_rio, NULL },
#endif // production excludes Windows socket-error and lifecycle scaffold cases
    { "test_portable_transport_windows_connreset_hard_killed_client_ipv4", windows_connreset_hard_killed_client_portable_ipv4, NULL },
    { "test_portable_transport_windows_connreset_hard_killed_client_ipv6", windows_connreset_hard_killed_client_portable_ipv6, NULL },
    { "test_iocp_transport_windows_connreset_hard_killed_client_ipv4", windows_connreset_hard_killed_client_iocp_ipv4, NULL },
    { "test_iocp_transport_windows_connreset_hard_killed_client_ipv6", windows_connreset_hard_killed_client_iocp_ipv6, NULL },
#if ROCKETNET_DEV
    // Forcing plain IOCP requires the development-only USO/URO test seam.
    { "test_iocp_transport_windows_connreset_hard_killed_client_plain_ipv4", windows_connreset_hard_killed_client_iocp_plain_ipv4, NULL },
    { "test_iocp_transport_windows_connreset_hard_killed_client_plain_ipv6", windows_connreset_hard_killed_client_iocp_plain_ipv6, NULL },
#endif // #if ROCKETNET_DEV
    { "test_rio_transport_windows_connreset_hard_killed_client_ipv4", windows_connreset_hard_killed_client_rio_ipv4, NULL },
    { "test_rio_transport_windows_connreset_hard_killed_client_ipv6", windows_connreset_hard_killed_client_rio_ipv6, NULL },
    { "test_portable_transport_windows_connreset_send_to_closed_port_ipv4", windows_connreset_send_to_closed_port_portable_ipv4, NULL },
    { "test_portable_transport_windows_connreset_send_to_closed_port_ipv6", windows_connreset_send_to_closed_port_portable_ipv6, NULL },
    { "test_iocp_transport_windows_connreset_send_to_closed_port_ipv4", windows_connreset_send_to_closed_port_iocp_ipv4, NULL },
    { "test_iocp_transport_windows_connreset_send_to_closed_port_ipv6", windows_connreset_send_to_closed_port_iocp_ipv6, NULL },
#if ROCKETNET_DEV
    { "test_iocp_transport_windows_connreset_send_to_closed_port_plain_ipv4", windows_connreset_send_to_closed_port_iocp_plain_ipv4, NULL },
    { "test_iocp_transport_windows_connreset_send_to_closed_port_plain_ipv6", windows_connreset_send_to_closed_port_iocp_plain_ipv6, NULL },
#endif // #if ROCKETNET_DEV
    { "test_rio_transport_windows_connreset_send_to_closed_port_ipv4", windows_connreset_send_to_closed_port_rio_ipv4, NULL },
    { "test_rio_transport_windows_connreset_send_to_closed_port_ipv6", windows_connreset_send_to_closed_port_rio_ipv6, NULL },
    { "test_windows_client_connreset_server_gone_ipv4", windows_client_connreset_server_gone_ipv4, NULL },
    { "test_windows_client_connreset_server_gone_ipv6", windows_client_connreset_server_gone_ipv6, NULL },
    { "test_windows_connreset_child_client", windows_connreset_child_client, NULL },
    { "test_windows_connreset_child_parent", windows_connreset_child_parent, NULL },
    { "test_windows_connreset_child_dies_with_its_parent", windows_connreset_child_dies_with_its_parent, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_DEV
    { "test_server_stats_creates_no_thread", rocketnet_test_server_stats_creates_no_thread, NULL },
    { "test_public_step_driven_client_connects_without_a_thread", rocketnet_test_public_step_driven_client_connects_without_a_thread, NULL },
#endif // production excludes scaffolding cases (environment/dev-token/seam/thread-count)
    { "test_disconnect_reason_server_disconnected_portable", rocketnet_test_disconnect_reason_server_disconnected_portable, NULL },
    { "test_disconnect_reason_timed_out_portable", rocketnet_test_disconnect_reason_timed_out_portable, NULL },
    { "test_disconnect_reason_reliable_timed_out_portable", rocketnet_test_disconnect_reason_reliable_timed_out_portable, NULL },
    { "test_disconnect_reason_message_not_received_portable", rocketnet_test_disconnect_reason_message_not_received_portable, NULL },
    { "test_conditions_portable", rocketnet_test_conditions_portable, NULL },
    { "test_family_race_each_client_transport_carries_messages", rocketnet_test_family_race_each_client_transport_carries_messages, NULL },
    { "test_server_disconnect_all_clients_ends_every_slot", rocketnet_test_server_disconnect_all_clients_ends_every_slot, NULL },
    { "test_aborted_messages_send_nothing", rocketnet_test_aborted_messages_send_nothing, NULL },
    { "test_client_io_threaded_progress_batch", rocketnet_test_client_io_threaded_progress_batch, NULL },
#if ROCKETNET_DEV
    { "test_ack_apply_jobs_match_inline", rocketnet_test_ack_apply_jobs_match_inline, NULL },
#endif // #if ROCKETNET_DEV
    { "test_client_io_threaded_batch_flushes_mid_ring", rocketnet_test_client_io_threaded_batch_flushes_mid_ring, NULL },
    { "test_client_io_threaded_single_datagrams", rocketnet_test_client_io_threaded_single_datagrams, NULL },
    { "test_session_reconnect_isolation_portable", rocketnet_test_session_reconnect_isolation_portable, NULL },
    { "test_small_server_sessions_portable", rocketnet_test_small_server_sessions_portable, NULL },
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_small_server_sessions_gso", rocketnet_test_small_server_sessions_gso, NULL },
    { "test_small_server_sessions_io_uring", rocketnet_test_small_server_sessions_io_uring, rocketnet_server_uring_available },
#if ROCKETNET_XDP
    { "test_small_server_sessions_xdp", rocketnet_test_small_server_sessions_xdp, rocketnet_test_xdp_veth_runs_here },
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_small_server_sessions_msgx", rocketnet_test_small_server_sessions_msgx, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_small_server_sessions_iocp", rocketnet_test_small_server_sessions_iocp, NULL },
    { "test_small_server_sessions_rio", rocketnet_test_small_server_sessions_rio, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_server_bind_refused_portable", rocketnet_test_server_bind_refused_portable, rocketnet_test_server_pin_is_not_loopback },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX || ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_server_bind_refused_msgx", rocketnet_test_server_bind_refused_msgx, rocketnet_test_server_pin_is_not_loopback },
    { "test_server_bind_dual_stack_ipv4_held", rocketnet_test_server_bind_dual_stack_ipv4_held, NULL },
    { "test_server_bind_dual_stack_port_zero", rocketnet_test_server_bind_dual_stack_port_zero, NULL },
#if ROCKETNET_DEV
    { "test_server_msgx_dual_stack_both_families_connect", rocketnet_test_server_msgx_dual_stack_both_families_connect, NULL },
#endif // production excludes dev-key cases
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_server_bind_refused_iocp", rocketnet_test_server_bind_refused_iocp, rocketnet_test_server_pin_is_not_loopback },
    { "test_server_bind_refused_rio", rocketnet_test_server_bind_refused_rio, rocketnet_test_server_pin_is_not_loopback },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    { "test_server_bind_address_not_reached_on_another_address", rocketnet_test_server_bind_address_not_reached_on_another_address, rocketnet_test_server_pin_allows_portable },
    { "test_server_bind_refused_gso", rocketnet_test_server_bind_refused_gso, rocketnet_test_server_pin_is_not_loopback },
    { "test_server_bind_refused_io_uring", rocketnet_test_server_bind_refused_io_uring, rocketnet_test_uring_available_and_server_pin_is_not_loopback },
    { "test_server_datagram_hooks_io_uring", rocketnet_test_server_datagram_hooks_io_uring, rocketnet_test_uring_available_and_server_pin_is_not_loopback },
    { "test_server_datagram_hooks_refused_portable", rocketnet_test_server_datagram_hooks_refused_portable, rocketnet_test_server_pin_allows_portable },
    { "test_server_bind_refused_default_transports", rocketnet_test_server_bind_refused_default_transports, rocketnet_test_uring_available_and_server_pin_is_not_loopback },
    { "test_session_reconnect_isolation_gso", rocketnet_test_session_reconnect_isolation_gso, NULL },
    { "test_session_reconnect_isolation_io_uring", rocketnet_test_session_reconnect_isolation_io_uring, rocketnet_server_uring_available },
#if ROCKETNET_XDP
    { "test_session_reconnect_isolation_xdp", rocketnet_test_session_reconnect_isolation_xdp, rocketnet_test_xdp_veth_runs_here },
#endif // #if ROCKETNET_XDP
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    { "test_session_reconnect_isolation_msgx", rocketnet_test_session_reconnect_isolation_msgx, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    { "test_session_reconnect_isolation_iocp", rocketnet_test_session_reconnect_isolation_iocp, NULL },
    { "test_session_reconnect_isolation_rio", rocketnet_test_session_reconnect_isolation_rio, NULL },
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
};

static rocketnet_test_environment_t * rocketnet_functional_environment = NULL;

void rocketnet_functional_restore_log_function()
{
    rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
}

// The suite captures the SDK's log lines and prints them only for a failed
// check. A case with a check of its own calls this before it exits, so the
// error lines behind the failure (an errno, a refused rung) are in its output.

void rocketnet_functional_log_ring_dump()
{
    rocketnet_test_log_ring_dump();
    fflush( stdout );
}

// whether a captured line holds the text (a case that retries a create the OS
// refused reads the refusal's error line), and the capture emptied after it
bool rocketnet_functional_log_ring_has( const char * text )
{
    std::lock_guard<std::mutex> guard( rocketnet_test_log_lock );
    const int lines = rocketnet_test_log_ring_lines < ROCKETNET_FUNCTIONAL_LOG_RING_LINES ? rocketnet_test_log_ring_lines : ROCKETNET_FUNCTIONAL_LOG_RING_LINES;
    const int first = rocketnet_test_log_ring_lines - lines;
    for ( int i = 0; i < lines; i++ )
    {
        if ( strstr( rocketnet_test_log_ring[( first + i ) % ROCKETNET_FUNCTIONAL_LOG_RING_LINES], text ) )
        {
            return true;
        }
    }
    return false;
}

void rocketnet_functional_log_ring_clear()
{
    rocketnet_test_log_ring_clear();
}

// A failed library assert in a case: the library's default logs through the
// installed log function, which a case may replace with one that keeps only
// what it counts, and the suite's own capture holds error lines for a failed
// check, so the assert's line would be lost and the case would end as a bare
// signal. This prints the line and the captured log first, on stdout and
// unbuffered, then traps as the default does, so the signal is the same.

static void rocketnet_functional_assert( const char * condition, const char * function, const char * file, int line )
{
    printf( "assert failed: ( %s ), function %s, file %s, line %d\n", condition, function, file, line );
    rocketnet_test_log_ring_dump();
    fflush( stdout );
#if defined( _MSC_VER )
    __debugbreak();
#elif defined( __clang__ )
    __builtin_debugtrap();
#else
    __builtin_trap();
#endif // #if defined( _MSC_VER )
}

void rocketnet_functional_restore_assert_function()
{
    rocketnet_assert_function( rocketnet_functional_assert );
}

#if !ROCKETNET_DEV && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
// the kernel command line of a virtme-ng guest names virtme (as
// rocketnet_xdp_veth_inside_virtme reads it for the veth rows)
static bool rocketnet_functional_inside_virtme()
{
    FILE * file = fopen( "/proc/cmdline", "r" );
    if ( !file )
    {
        return false;
    }
    char line[4096];
    const bool read = fgets( line, sizeof( line ), file ) != NULL;
    fclose( file );
    return read && strstr( line, "virtme" ) != NULL;
}
#endif // #if !ROCKETNET_DEV && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

void rocketnet_functional_prepare()
{
    char verbose[256];
    if ( !rocketnet_test_getenv( "ROCKETNET_TEST_VERBOSE", verbose, sizeof( verbose ) ) )
    {
        rocketnet_test_suite_log_function = rocketnet_test_log_capture;
        rocketnet_log_function( rocketnet_test_suite_log_function, NULL );
    }

    rocketnet_functional_restore_assert_function();

#if !ROCKETNET_DEV && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP
    // The production library has no rocketnet_server_socket_allow_commit
    // (it is a development call), so the development suite's per-case opt-in
    // before an XDP create on its veth pair has no production form, and with
    // the barrier up every XDP row of functional_production could only fail
    // or skip. Inside a virtme-ng guest, as root, there is no host NIC to
    // protect (the rows attach to the guest's own veth pair), so there the
    // production suite leaves the barrier down; everywhere else it is up,
    // as in the development suite.
    if ( !( geteuid() == 0 && rocketnet_functional_inside_virtme() ) )
    {
        rocketnet_forbid_xdp_commit();
    }
#else
    rocketnet_forbid_xdp_commit();
#endif // #if !ROCKETNET_DEV && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX && ROCKETNET_XDP

    if ( rocketnet_functional_environment == NULL )
    {
        rocketnet_functional_environment = new rocketnet_test_environment_t();
    }
#if !ROCKETNET_DEV
    // the production library refuses the published test packet filter, so
    // the production suite runs on a private filter (base64 of 51 52 53 54)

    setenv( "ROCKETNET_CLIENT_PACKET_FILTER", "UVJTVA==", 1 );
    setenv( "ROCKETNET_SERVER_PACKET_FILTER", "UVJTVA==", 1 );
#endif // #if !ROCKETNET_DEV
}

// the hard-killed client and ICMP-error cases (tests/functional/posix_hard_killed_client.cpp)
// are a generated table of their own, one case per transport cell, after the
// static table. The xdp server cell is in the static table, gated by
// rocketnet_test_xdp_veth_runs_here, and is not repeated here.

int rocketnet_posix_hard_killed_client_test_count();
const char * rocketnet_posix_hard_killed_client_test_name( int index );
void rocketnet_posix_hard_killed_client_test_run( int index );

static const int rocketnet_functional_num_tests = (int) ( sizeof( rocketnet_functional_tests ) / sizeof( rocketnet_functional_tests[0] ) );

// the table entries that run on this host, in table order
static int rocketnet_functional_here[rocketnet_functional_num_tests];

// the name a SKIPPED line prints for a row's runs_here predicate
static const char * rocketnet_functional_predicate_name( bool ( *predicate )() )
{
    if ( predicate == rocketnet_test_two_usable_cpus )
    {
        return "rocketnet_test_two_usable_cpus";
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
    if ( predicate == rocketnet_server_uring_available )
    {
        return "rocketnet_server_uring_available";
    }
    if ( predicate == rocketnet_test_posix_io_uring_offered )
    {
        return "rocketnet_test_posix_io_uring_offered";
    }
    if ( predicate == rocketnet_test_posix_xdp_offered )
    {
        return "rocketnet_test_posix_xdp_offered";
    }
#if ROCKETNET_DEV && ROCKETNET_XDP
    if ( predicate == rocketnet_test_linux_xdp_weather_runs_here )
    {
        return "rocketnet_test_linux_xdp_weather_runs_here";
    }
#endif // #if ROCKETNET_DEV && ROCKETNET_XDP
    if ( predicate == rocketnet_test_server_receive_low_tick_measurement_requested )
    {
        return "rocketnet_test_server_receive_low_tick_measurement_requested";
    }
    if ( predicate == rocketnet_test_server_pin_allows_gso )
    {
        return "rocketnet_test_server_pin_allows_gso";
    }
    if ( predicate == rocketnet_test_client_pin_allows_gso )
    {
        return "rocketnet_test_client_pin_allows_gso";
    }
    if ( predicate == rocketnet_test_server_pin_allows_xdp )
    {
        return "rocketnet_test_server_pin_allows_xdp";
    }
    if ( predicate == rocketnet_test_server_pin_allows_io_uring )
    {
        return "rocketnet_test_server_pin_allows_io_uring";
    }
    if ( predicate == rocketnet_test_uring_available_and_server_pin_is_not_loopback )
    {
        return "rocketnet_test_uring_available_and_server_pin_is_not_loopback";
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_LINUX
#if defined( __linux__ ) && ROCKETNET_XDP
    if ( predicate == rocketnet_test_xdp_veth_runs_here )
    {
        return "rocketnet_test_xdp_veth_runs_here";
    }
#endif // #if defined( __linux__ ) && ROCKETNET_XDP
    if ( predicate == rocketnet_test_server_pin_allows_portable )
    {
        return "rocketnet_test_server_pin_allows_portable";
    }
    if ( predicate == rocketnet_test_server_pin_allows_auto )
    {
        return "rocketnet_test_server_pin_allows_auto";
    }
    if ( predicate == rocketnet_test_client_pin_allows_auto )
    {
        return "rocketnet_test_client_pin_allows_auto";
    }
    if ( predicate == rocketnet_test_client_pin_allows_portable )
    {
        return "rocketnet_test_client_pin_allows_portable";
    }
    if ( predicate == rocketnet_test_a_transport_pin_is_set )
    {
        return "rocketnet_test_a_transport_pin_is_set";
    }
    if ( predicate == rocketnet_test_no_transport_pin_is_set )
    {
        return "rocketnet_test_no_transport_pin_is_set";
    }
    if ( predicate == rocketnet_test_server_pin_is_not_xdp )
    {
        return "rocketnet_test_server_pin_is_not_xdp";
    }
    if ( predicate == rocketnet_test_a_transport_pin_is_set_and_not_xdp )
    {
        return "rocketnet_test_a_transport_pin_is_set_and_not_xdp";
    }
    if ( predicate == rocketnet_test_server_pin_is_not_loopback )
    {
        return "rocketnet_test_server_pin_is_not_loopback";
    }
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
    if ( predicate == rocketnet_test_server_pin_allows_iocp )
    {
        return "rocketnet_test_server_pin_allows_iocp";
    }
    if ( predicate == rocketnet_test_server_pin_allows_rio )
    {
        return "rocketnet_test_server_pin_allows_rio";
    }
    if ( predicate == rocketnet_test_client_pin_allows_iocp )
    {
        return "rocketnet_test_client_pin_allows_iocp";
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_WINDOWS
#if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    if ( predicate == rocketnet_test_server_pin_allows_msgx )
    {
        return "rocketnet_test_server_pin_allows_msgx";
    }
    if ( predicate == rocketnet_test_client_pin_allows_msgx )
    {
        return "rocketnet_test_client_pin_allows_msgx";
    }
#endif // #if ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    return "runs_here";
}

static int rocketnet_functional_static_test_count()
{
    static int count = -1;
    if ( count < 0 )
    {
        suite_enable_skipped_reporting();
        count = 0;

        for ( int i = 0; i < rocketnet_functional_num_tests; i++ )
        {
            if ( !rocketnet_functional_tests[i].runs_here || rocketnet_functional_tests[i].runs_here() )
            {
                rocketnet_functional_here[count++] = i;
            }
            else
            {
                suite_note_skipped( rocketnet_functional_tests[i].name, rocketnet_functional_predicate_name( rocketnet_functional_tests[i].runs_here ) );
            }
        }
    }

    return count;
}

int rocketnet_functional_test_count()
{
#if !ROCKETNET_DEV
    return rocketnet_functional_static_test_count();
#else
    return rocketnet_functional_static_test_count() + rocketnet_posix_hard_killed_client_test_count();
#endif // #if !ROCKETNET_DEV
}

const char * rocketnet_functional_test_name( int index )
{
#if !ROCKETNET_DEV
    (void) index;
#else
    if ( index >= rocketnet_functional_static_test_count() )
    {
        return rocketnet_posix_hard_killed_client_test_name( index - rocketnet_functional_static_test_count() );
    }
#endif // #if !ROCKETNET_DEV
    return rocketnet_functional_tests[rocketnet_functional_here[index]].name;
}

int rocketnet_functional_run_named( const char * name )
{
    for ( int i = 0; i < rocketnet_functional_num_tests; i++ )
    {
        if ( strcmp( rocketnet_functional_tests[i].name, name ) != 0 )
        {
            continue;
        }

        if ( rocketnet_functional_tests[i].runs_here && !rocketnet_functional_tests[i].runs_here() )
        {
            printf( "check failed: ( runs_here() ), test %s cannot run on this host\n", name );
            return 1;
        }

        rocketnet_test_log_ring_clear();
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s", name );
        fflush( stdout );
        rocketnet_functional_tests[i].function();
        return 0;
    }
#if ROCKETNET_DEV
    for ( int i = 0; i < rocketnet_posix_hard_killed_client_test_count(); i++ )
    {
        if ( strcmp( rocketnet_posix_hard_killed_client_test_name( i ), name ) != 0 )
        {
            continue;
        }
        rocketnet_test_log_ring_clear();
        rocketnet_printf( ROCKETNET_LOG_LEVEL_NONE, "%s", name );
        fflush( stdout );
        rocketnet_posix_hard_killed_client_test_run( i );
        return 0;
    }
#endif // #if ROCKETNET_DEV
    fprintf( stderr, "unknown functional test %s\n", name );

    return 2;
}
