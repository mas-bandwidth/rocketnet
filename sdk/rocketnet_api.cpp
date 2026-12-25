/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The public client and server (rocketnet.h) over the SDK's layers: a public
// client is a session object holding one message client per connection, and
// a public server a lifecycle object holding one message server per run, so
// every call here is a guard, a state check and one call down. The configs are resolved here: the public
// struct is split into the transport config and the message config the
// layers take, and every override, transport rows included, is applied once
// at public create by the split.

#include "rocketnet_internal.h"
#include "rocketnet_test_seams.h"
#include "rocketnet_config.h"
#include "rocketnet_counters.h"
#include "rocketnet_message_object.h"
#include "rocketnet_send_budget.h"
#include "rocketnet_connection_reset.h"
#include "rocketnet_base64.h"
#include "rocketnet_address.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_platform.h"
#include "rocketnet_memory.h"
#include "rocketnet_driver_loopback.h"
#include "rocketnet_fill_phase.h"

#include <sodium.h>

#include <limits.h>
#if !ROCKETNET_FIXED_POINT
#include <math.h>
#endif // #if !ROCKETNET_FIXED_POINT
#include <string.h>

// ---------------------------------------------------------------
//                     the contracts this file keeps
// ---------------------------------------------------------------

// The transport's -10 (a small-order challenge in the handshake) reads back
// as the public PROTOCOL_VIOLATION: proofs/tla/ClientSession.tla HandshakeViolation.
static_assert( ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION == ROCKETNET_CLIENT_TRANSPORT_STATE_PROTOCOL_VIOLATION, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_MTU_PROBE_FAILED == ROCKETNET_CLIENT_TRANSPORT_STATE_MTU_PROBE_FAILED, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN == ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_REQUEST_TIMED_OUT, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT == ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECTION_DENIED == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_DISCONNECTED == ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_REQUESTING_COOKIE == ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_REQUEST == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_RESPONSE == ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE, "client state" );
static_assert( ROCKETNET_CLIENT_STATE_CONNECTED == ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED, "client state" );

static_assert( sizeof( struct rocketnet_receipt_t ) == sizeof( struct rocketnet_message_receipt_t ) &&
                   offsetof( struct rocketnet_receipt_t, serial ) == offsetof( struct rocketnet_message_receipt_t, serial ) &&
                   offsetof( struct rocketnet_receipt_t, status ) == offsetof( struct rocketnet_message_receipt_t, status ),
               "the public receipt is the message receipt" );

static_assert( ROCKETNET_SEND_BUDGET_MAX_KBPS == ROCKETNET_SEND_KBPS_UNLIMITED - 1, "every budget below the unlimited sentinel is a budget" );
#if ROCKETNET_XDP
static_assert( (uint64_t) ROCKETNET_XDP_UMEM_FRAMES * ROCKETNET_XDP_FRAME_SIZE == 384ULL * 1024 * 1024 && ROCKETNET_XDP_UMEM_FRAMES == 98304, "rocketnet.h states the xdp UMEM as 98304 frames, 384 MiB, per queue" );
#endif // #if ROCKETNET_XDP
static_assert( ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS <= ROCKETNET_SEND_BUDGET_MAX_KBPS && ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS <= ROCKETNET_SEND_BUDGET_MAX_KBPS, "the default budgets are valid budgets" );

uint32_t rocketnet_version( void )
{
    return ROCKETNET_VERSION;
}

// ---------------------------------------------------------------
//                          the config split
// ---------------------------------------------------------------

// every message field, one row each, in the order of rocketnet_message_config_t

#define RN_PUBLIC_MESSAGE_FIELDS( X ) \
    X( num_channels ) X( reliable_messages_in_flight ) X( receive_message_buffer_bytes ) X( max_message_bytes ) X( send_message_buffer_bytes ) \
    X( send_queue_messages ) X( packets_in_flight ) X( packets_per_update ) X( unreliable_messages_per_update )      \
    X( sequenced_messages_held ) X( max_message_receipts ) X( message_resend_delay_initial_ms ) X( message_resend_delay_min_ms ) X( message_resend_delay_max_ms ) X( reliable_message_timeout_ms ) X( low_bandwidth ) X( low_bandwidth_outstanding_events )

// the send budget fields: one int each, read under the endpoint's env name.
// 0 is the directional default rate, ROCKETNET_SEND_KBPS_UNLIMITED is no
// budget, and a negative rate is refused as INVALID_ARGUMENT
// (rn_public_send_kbps).

static const struct rocketnet_config_field_t rn_client_budget_fields[] = {
    { "send_kbps", ROCKETNET_CONFIG_KIND_INT, 0, (int) sizeof( int ), (int64_t) INT_MIN, (int64_t) ROCKETNET_SEND_KBPS_UNLIMITED, 0 },
};

static const struct rocketnet_config_field_t rn_server_budget_fields[] = {
    { "per_client_send_kbps", ROCKETNET_CONFIG_KIND_INT, 0, (int) sizeof( int ), (int64_t) INT_MIN, (int64_t) ROCKETNET_SEND_KBPS_UNLIMITED, 0 },
};

#if ROCKETNET_DEV
const struct rocketnet_config_field_t * rocketnet_client_budget_config_fields( int * num_fields )
{
    *num_fields = 1;
    return rn_client_budget_fields;
}

const struct rocketnet_config_field_t * rocketnet_server_budget_config_fields( int * num_fields )
{
    *num_fields = 1;
    return rn_server_budget_fields;
}
#endif // #if ROCKETNET_DEV

static uint32_t rn_budget_kbps( int kbps )
{
    return kbps <= 0 ? 0u : (uint32_t) kbps;                   // 0: uncapped
}

// The public send rate to the message layer's: 0 is the default rate (the
// value default_config writes), ROCKETNET_SEND_KBPS_UNLIMITED is no budget,
// which the message layer holds as 0 (uncapped, with no create-time reserve
// for it), and a negative rate is refused.

static bool rn_public_send_kbps( const char * endpoint, const char * field, int kbps, int default_kbps, int * resolved, enum rocketnet_status_t * failure )
{
    if ( kbps < 0 )
    {
        rocketnet_error( "%s config refused: %s is %d; a send rate is 0 (the default), a budget in kbps, or ROCKETNET_SEND_KBPS_UNLIMITED", endpoint, field, kbps );

        if ( failure )
        {
            *failure = ROCKETNET_STATUS_INVALID_ARGUMENT;
        }

        return false;
    }

    if ( kbps == 0 )
    {
        kbps = default_kbps;
    }

    *resolved = kbps == ROCKETNET_SEND_KBPS_UNLIMITED ? 0 : kbps;

    return true;
}

// a NULL or empty string is the default; a longer one than the layer holds
// is refused, loudly, never cut

static bool rn_copy_config_string( char * dest, size_t dest_size, const char * source, const char * fallback, const char * endpoint, const char * field )
{
    if ( !source || source[0] == '\0' )
    {
        source = fallback;
    }

    const size_t length = strlen( source );
    if ( length + 1 > dest_size )
    {
        rocketnet_error( "%s config refused: %s is %d characters, the most is %d", endpoint, field, (int) length, (int) dest_size - 1 );
        return false;
    }

    memcpy( dest, source, length + 1 );

    return true;
}

// the message table's two budget rows, client_send_kbps and server_send_kbps,
// take no variable here: the endpoint's budget is its one budget field above,
// ROCKETNET_CLIENT_SEND_KBPS or ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS, which
// rn_client_split and rn_server_split resolve for the create

static enum rocketnet_status_t rn_apply_message_and_budget_env( const char * endpoint, struct rocketnet_message_config_t * message, int * kbps, const struct rocketnet_config_field_t * budget_fields )
{
    int num_message_fields = 0;
    const struct rocketnet_config_field_t * message_fields = rocketnet_message_config_fields( &num_message_fields );

    for ( int i = 0; i < num_message_fields; i++ )
    {
        if ( strcmp( message_fields[i].name, "client_send_kbps" ) == 0 || strcmp( message_fields[i].name, "server_send_kbps" ) == 0 )
        {
            continue;
        }
        if ( !rocketnet_config_apply_env( endpoint, message, &message_fields[i], 1 ) )
        {
            return ROCKETNET_STATUS_CONFIG_ENV_INVALID;
        }
    }

    if ( !rocketnet_config_apply_env( endpoint, kbps, budget_fields, 1 ) )
    {
        return ROCKETNET_STATUS_CONFIG_ENV_INVALID;
    }

    return rocketnet_config_validate( endpoint, kbps, budget_fields, 1 ) ? ROCKETNET_STATUS_OK : ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
}

ROCKETNET_STATIC_ASSERT( ROCKETNET_MAX_ADDRESS_STRING_LENGTH == ROCKETNET_MAX_ADDRESS_STRING_BYTES, "one address string bound, public and internal" );
ROCKETNET_STATIC_ASSERT( ROCKETNET_FILTER_VALUE_BYTES == ROCKETNET_PACKET_FILTER_BYTES, "one packet filter size, public and wire" );

// The development network simulator's environment form, read at create in a
// development library only: ROCKETNET_DEV_CLIENT_LATENCY_MS and the rest; an
// unset or empty variable leaves the field, a bad value refuses the create.
#if ROCKETNET_DEV
// one variable: found is rocketnet_platform_getenv's answer (1 set, 0 unset,
// -1 too long) and text its value

static bool rn_dev_env_int( const char * name, int found, const char * text, int min_value, int max_value, int * value )
{
    if ( found == 0 )
    {
        return true;
    }

    // logged as every other override is (rocketnet.h, Config): an empty
    // variable is ignored and said so, an applied one names what it displaced

    if ( found == 1 && text[0] == '\0' )
    {
        rocketnet_info( "config ignores empty %s (set a value, or unset the variable)", name );
        return true;
    }

    // ASCII digits only, checked before strtol, which would take leading
    // whitespace and a '+': the same rule as every other numeric override
    // (rocketnet_config_numeric_charset, sdk/rocketnet_config.cpp). Every
    // range here starts at 0, so no sign is valid.

    bool digits = found == 1;
    for ( const char * cursor = text; digits && *cursor != '\0'; cursor++ )
    {
        digits = *cursor >= '0' && *cursor <= '9';
    }

    char * end = NULL;
    const long parsed = digits ? strtol( text, &end, 10 ) : 0;
    if ( !digits || end == text || *end != '\0' || parsed < min_value || parsed > max_value )
    {
        rocketnet_error( "%s=\"%s\" refused: expected %d .. %d", name, text, min_value, max_value );
        return false;
    }

    rocketnet_info( "config override %s=%s (displaces %d)", name, text, *value );
    *value = (int) parsed;

    return true;
}
#endif // ROCKETNET_DEV

template <typename transport_config_t> static bool rn_dev_simulator_env( const char * side, transport_config_t * transport )
{
#if ROCKETNET_DEV
    char text[64];

    if ( side[0] == 'c' )
    {
        return rn_dev_env_int( "ROCKETNET_DEV_CLIENT_LATENCY_MS", rocketnet_platform_getenv( "ROCKETNET_DEV_CLIENT_LATENCY_MS", text, sizeof( text ) ), text, 0, 60000, &transport->simulated_latency_ms ) &&
               rn_dev_env_int( "ROCKETNET_DEV_CLIENT_JITTER_MS", rocketnet_platform_getenv( "ROCKETNET_DEV_CLIENT_JITTER_MS", text, sizeof( text ) ), text, 0, 60000, &transport->simulated_jitter_ms ) &&
               rn_dev_env_int( "ROCKETNET_DEV_CLIENT_PACKET_LOSS_PERCENT", rocketnet_platform_getenv( "ROCKETNET_DEV_CLIENT_PACKET_LOSS_PERCENT", text, sizeof( text ) ), text, 0, 100, &transport->simulated_loss_percent ) &&
               rn_dev_env_int( "ROCKETNET_DEV_CLIENT_DUPLICATE_PERCENT", rocketnet_platform_getenv( "ROCKETNET_DEV_CLIENT_DUPLICATE_PERCENT", text, sizeof( text ) ), text, 0, 100, &transport->simulated_duplicate_percent );
    }

    return rn_dev_env_int( "ROCKETNET_DEV_SERVER_LATENCY_MS", rocketnet_platform_getenv( "ROCKETNET_DEV_SERVER_LATENCY_MS", text, sizeof( text ) ), text, 0, 60000, &transport->simulated_latency_ms ) &&
           rn_dev_env_int( "ROCKETNET_DEV_SERVER_JITTER_MS", rocketnet_platform_getenv( "ROCKETNET_DEV_SERVER_JITTER_MS", text, sizeof( text ) ), text, 0, 60000, &transport->simulated_jitter_ms ) &&
           rn_dev_env_int( "ROCKETNET_DEV_SERVER_PACKET_LOSS_PERCENT", rocketnet_platform_getenv( "ROCKETNET_DEV_SERVER_PACKET_LOSS_PERCENT", text, sizeof( text ) ), text, 0, 100, &transport->simulated_loss_percent ) &&
           rn_dev_env_int( "ROCKETNET_DEV_SERVER_DUPLICATE_PERCENT", rocketnet_platform_getenv( "ROCKETNET_DEV_SERVER_DUPLICATE_PERCENT", text, sizeof( text ) ), text, 0, 100, &transport->simulated_duplicate_percent );
#else
    (void) side;

    (void) transport;

    return true;
#endif // #if ROCKETNET_DEV
}

static void rn_client_default_config_current( struct rocketnet_client_config_t * config );
static void rn_server_default_config_current( struct rocketnet_server_config_t * config );

// The transport half of the one resolution create makes: every transport
// table row's override (ROCKETNET_<SIDE>_<FIELD>) over the struct's values,
// and the operator memory budget (ROCKETNET_<SIDE>_MEMORY_BUDGET_BYTES), read
// here once, so validation and sizing at create see the same values start and
// connect use, and neither reads the environment again
// (rocketnet_*_transport_create_resolved).

static bool rn_transport_env( const char * side, void * transport, const struct rocketnet_config_field_t * fields, int num_fields,
                              uint64_t * memory_budget, enum rocketnet_status_t * failure )
{
    uint64_t budget = 0;
    if ( strcmp( side, "server" ) == 0 )
    {
        rocketnet_config_warn_retired_server_env();
    }

    if ( !rocketnet_config_apply_env( side, transport, fields, num_fields ) ||
         !rocketnet_config_apply_env_uint64( side, "memory_budget_bytes", &budget ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_ENV_INVALID;
        }

        return false;
    }

    if ( memory_budget )
    {
        *memory_budget = budget;
    }

    return true;
}

static bool rn_client_split( const struct rocketnet_client_config_t * config, bool read_env,
                             struct rocketnet_client_transport_config_t * transport, struct rocketnet_message_config_t * message, uint32_t * kbps, enum rocketnet_status_t * failure = NULL,
                             uint64_t * memory_budget = NULL )
{
    struct rocketnet_client_config_t defaults;

    if ( !config )
    {
        rn_client_default_config_current( &defaults );

        config = &defaults;
    }

    rocketnet_client_transport_default_config_current( transport );

    memcpy( transport->packet_filter, config->packet_filter, sizeof( transport->packet_filter ) );
    if ( !rn_copy_config_string( transport->transport, sizeof( transport->transport ), config->transport, "auto", "client", "transport" ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }

    transport->state_change_callback = config->state_change_callback;
    transport->loopback_hub = config->loopback_hub;
    transport->token_epoch_unix_seconds = config->token_epoch_unix_seconds;
    memcpy( transport->link_mtus, config->link_mtus, sizeof( transport->link_mtus ) );
    transport->num_link_mtus = config->num_link_mtus;

    // A browser has no SDK network thread. It pumps I/O from the game loop.
#if ROCKETNET_DEV || defined( __EMSCRIPTEN__ )
    transport->time_callback = config->time_callback;
    transport->step_driven = config->step_driven ? 1 : 0;
#else // !ROCKETNET_DEV
    if ( config->step_driven || config->time_callback )
    {
        rocketnet_error( "client config refused: step_driven and time_callback are development only; a production build (ROCKETNET_DEV=0) takes neither" );

        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }
#endif // #if ROCKETNET_DEV

    if ( memory_budget )
    {
        *memory_budget = 0;
    }

    if ( read_env )
    {
        int num_fields = 0;
        const struct rocketnet_config_field_t * fields = rocketnet_client_transport_config_fields( &num_fields );
        if ( !rn_transport_env( "client", transport, fields, num_fields, memory_budget, failure ) )
        {
            return false;
        }
    }

    if ( read_env && !rn_dev_simulator_env( "client", transport ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_ENV_INVALID;
        }

        return false;
    }

    rocketnet_message_default_config( message );
#define RN_COPY( name ) message->name = config->name;
    RN_PUBLIC_MESSAGE_FIELDS( RN_COPY )
#undef RN_COPY

    int send_kbps = config->send_kbps;
    const enum rocketnet_status_t env_status = read_env ? rn_apply_message_and_budget_env( "client", message, &send_kbps, rn_client_budget_fields ) : ROCKETNET_STATUS_OK;
    if ( env_status != ROCKETNET_STATUS_OK )
    {
        if ( failure )
        {
            *failure = env_status;
        }

        return false;
    }

    if ( !read_env && !rocketnet_config_validate( "client", &send_kbps, rn_client_budget_fields, 1 ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }

    int resolved = 0;
    if ( !rn_public_send_kbps( "client", "send_kbps", send_kbps, ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS, &resolved, failure ) )
    {
        return false;
    }

    if ( message->low_bandwidth < 0 || message->low_bandwidth > ROCKETNET_LOW_BANDWIDTH_COMPACT )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return false;
    }
    transport->low_bandwidth = message->low_bandwidth;
    message->client_send_kbps = resolved;
    rn_sparse_limits( message );
    *kbps = rn_budget_kbps( resolved );

    return true;
}

// served is the families create serves (RN_SERVES_IPV4 | RN_SERVES_IPV6).
// A resolve that has no addresses passes 0 and keeps every environment bind
// address for start to judge; create's resolve passes what it serves

#define RN_SERVES_IPV4 1
#define RN_SERVES_IPV6 2

static bool rn_server_split( const struct rocketnet_server_config_t * config, bool read_env,
                             struct rocketnet_server_transport_config_t * transport, struct rocketnet_message_config_t * message, uint32_t * kbps, enum rocketnet_status_t * failure = NULL,
                             uint64_t * memory_budget = NULL, int served = 0 )
{
    struct rocketnet_server_config_t defaults;

    if ( !config )
    {
        rn_server_default_config_current( &defaults );

        config = &defaults;
    }

    rocketnet_server_transport_default_config_current( transport );

    transport->protocol_id = config->protocol_id;
    transport->max_clients = config->max_clients;
    memcpy( transport->packet_filter, config->packet_filter, sizeof( transport->packet_filter ) );
    memcpy( transport->server_key, config->server_key, sizeof( transport->server_key ) );
    transport->num_xdp_threads = config->num_xdp_threads;
    transport->num_os_cpus = config->num_os_cpus;
    transport->num_gso_workers = config->num_gso_workers;
    transport->num_io_uring_workers = config->num_io_uring_workers;
    transport->num_rio_lanes = config->num_rio_lanes;
    transport->num_iocp_completion_workers = config->num_iocp_completion_workers;
    transport->num_iocp_send_threads = config->num_iocp_send_threads;
    transport->num_msgx_transmit_workers = config->num_msgx_transmit_workers;
    transport->gso_reserve_cpu_0 = config->gso_reserve_cpu_0;
    transport->io_uring_reserve_cpu_0 = config->io_uring_reserve_cpu_0;
    transport->portable_reserve_cpu_0 = config->portable_reserve_cpu_0;
#if ROCKETNET_FIXED_POINT
    transport->payload_ring_packets = config->payload_ring_packets;
#endif // #if ROCKETNET_FIXED_POINT
    transport->max_timeout_seconds = config->max_timeout_seconds;
    transport->handshake_deadline_seconds = config->handshake_deadline_seconds;
    transport->disconnect_packets_per_update = config->disconnect_packets_per_update;
    transport->handshakes_per_update = config->handshakes_per_update;
    transport->loopback_hub = config->loopback_hub;
    transport->token_epoch_unix_seconds = config->token_epoch_unix_seconds;
    memcpy( transport->link_mtus, config->link_mtus, sizeof( transport->link_mtus ) );
    transport->num_link_mtus = config->num_link_mtus;
    if ( read_env && !rn_dev_simulator_env( "server", transport ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_ENV_INVALID;
        }

        return false;
    }

    if ( !rn_copy_config_string( transport->transport, sizeof( transport->transport ), config->transport, "auto", "server", "transport" ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }

    if ( !rn_copy_config_string( transport->bind_ipv4_address, sizeof( transport->bind_ipv4_address ), config->bind_ipv4_address, "", "server", "bind_ipv4_address" ) ||
         !rn_copy_config_string( transport->bind_ipv6_address, sizeof( transport->bind_ipv6_address ), config->bind_ipv6_address, "", "server", "bind_ipv6_address" ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }

    // the served addresses come from create's arguments (rn_server_addresses)

    transport->public_address[0] = '\0';
    transport->second_public_address[0] = '\0';

    rocketnet_message_default_config( message );
#define RN_COPY( name ) message->name = config->name;
    RN_PUBLIC_MESSAGE_FIELDS( RN_COPY )
#undef RN_COPY

    // every transport override applies here, before validation and before
    // the message server and the transport are sized: max_clients sizes
    // both, the filter is checked against the production posture, and
    // start creates the transport from this config without reading the
    // environment again

    if ( memory_budget )
    {
        *memory_budget = 0;
    }

    if ( read_env )
    {
        char bind_before[2][ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
        rocketnet_copy_string( bind_before[0], transport->bind_ipv4_address, sizeof( bind_before[0] ) );
        rocketnet_copy_string( bind_before[1], transport->bind_ipv6_address, sizeof( bind_before[1] ) );

        int num_fields = 0;
        const struct rocketnet_config_field_t * fields = rocketnet_server_transport_config_fields( &num_fields );
        if ( !rn_transport_env( "server", transport, fields, num_fields, memory_budget, failure ) )
        {
            return false;
        }

        // a specific bind applies only to a server of one family
        if ( served != 0 )
        {
            rocketnet_server_transport_ignore_ambient_bind( transport, bind_before[0], bind_before[1], served == RN_SERVES_IPV4, served == RN_SERVES_IPV6 );
        }
    }

    int send_kbps = config->per_client_send_kbps;
    const enum rocketnet_status_t env_status = read_env ? rn_apply_message_and_budget_env( "server", message, &send_kbps, rn_server_budget_fields ) : ROCKETNET_STATUS_OK;
    if ( env_status != ROCKETNET_STATUS_OK )
    {
        if ( failure )
        {
            *failure = env_status;
        }

        return false;
    }

    if ( !read_env && !rocketnet_config_validate( "server", &send_kbps, rn_server_budget_fields, 1 ) )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return false;
    }

    int resolved = 0;
    if ( !rn_public_send_kbps( "server", "per_client_send_kbps", send_kbps, ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS, &resolved, failure ) )
    {
        return false;
    }

    if ( message->low_bandwidth < 0 || message->low_bandwidth > ROCKETNET_LOW_BANDWIDTH_COMPACT )
    {
        if ( failure )
        {
            *failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return false;
    }
    transport->low_bandwidth = message->low_bandwidth;
    message->server_send_kbps = resolved;
    rn_sparse_limits( message );
    *kbps = rn_budget_kbps( resolved );

    return true;
}

#if ROCKETNET_DEV
bool rocketnet_client_config_resolve( const struct rocketnet_client_config_t * config, bool read_env,
                                      struct rocketnet_client_transport_config_t * transport, struct rocketnet_message_config_t * message, uint32_t * kbps )
{
    return rn_client_split( config, read_env, transport, message, kbps );
}

bool rocketnet_server_config_resolve( const struct rocketnet_server_config_t * config, bool read_env,
                                      struct rocketnet_server_transport_config_t * transport, struct rocketnet_message_config_t * message, uint32_t * kbps )
{
    return rn_server_split( config, read_env, transport, message, kbps );
}
#endif // #if ROCKETNET_DEV

// ---------------------------------------------------------------
//                              client
// ---------------------------------------------------------------

// The public client is a session object (proofs/tla/ClientSession.tla): it holds
// the resolved config (the model's `kept`), one memory block made at create,
// the not-connected drop count that outlives a connection, and, between rocketnet_client_connect and rocketnet_client_disconnect, one
// connection: a message client over its own client transport, created in the
// block by connect (the model's Connect) and ended by disconnect, destroy, or
// the next connect after the server ended it (End, then Reset). Every end
// runs the connection reset of sdk/rocketnet_connection_reset.h (the
// protocol's at the terminal transition, the message object's here), then
// destroys the connection, so the
// next connect starts from a block in which nothing of the last connection
// remains.
//
// The socket and the I/O thread are per connection: the token decides the
// server's address family, and the socket binds to that family after the
// token parses, so a client that connects to an IPv4 server and then an IPv6
// one needs a socket of each.

// The counts each public stats struct carries. A client connection's packet
// and message totals stay on that connection. Not-connected drops are the
// one count copied onto the handle when the connection object goes. Internal:
// the public form is struct rocketnet_client_stats_t and struct
// rocketnet_server_stats_t.
enum rn_client_count_t
{
    RN_CLIENT_PACKETS_SENT,
    RN_CLIENT_PACKETS_RECEIVED,
    RN_CLIENT_BYTES_SENT,
    RN_CLIENT_BYTES_RECEIVED,
    RN_CLIENT_PAYLOADS_RECEIVED,
    RN_CLIENT_MESSAGES_RESENT,
    RN_CLIENT_MESSAGES_DUPLICATE,
    RN_CLIENT_RECEIPTS_ACKED,
    RN_CLIENT_RECEIPTS_LOST,
    RN_CLIENT_RECEIPTS_DROPPED,
    RN_CLIENT_BUDGET_DROPS,
    RN_CLIENT_NOT_CONNECTED_DROPS,
    RN_CLIENT_COUNT
};

enum rn_server_count_t
{
    RN_SERVER_PACKETS_SENT,
    RN_SERVER_PACKETS_RECEIVED,
    RN_SERVER_BYTES_SENT,
    RN_SERVER_BYTES_RECEIVED,
    RN_SERVER_CLIENTS_CONNECTED,
    RN_SERVER_CLIENTS_DENIED_FULL,
    RN_SERVER_HANDSHAKES_OVER_BUDGET,
    RN_SERVER_PAYLOADS_RECEIVED,
    RN_SERVER_MESSAGES_RESENT,
    RN_SERVER_MESSAGES_DUPLICATE,
    RN_SERVER_RECEIPTS_ACKED,
    RN_SERVER_RECEIPTS_LOST,
    RN_SERVER_RECEIPTS_DROPPED,
    RN_SERVER_BUDGET_DROPS,
    RN_SERVER_NOT_CONNECTED_DROPS,
    RN_SERVER_COUNT
};

// the client's state, everything but the receive batch: create and adopt
// value-initialize it, so the update clock's doubles start at 0.0

struct rn_client_head_t
{
    void * context;
    struct rocketnet_client_transport_config_t transport;   // resolved once at create; connect reads no environment
    struct rocketnet_message_config_t message;
    uint32_t kbps;
    bool ack_of_ack;                                    // retained between connections
    bool short_messages;                                // likewise
    uint64_t memory_budget_bytes;                       // ROCKETNET_CLIENT_MEMORY_BUDGET_BYTES as create read it; 0 is none
    int owns_block;                                     // 1: this struct and the block are one rocketnet_malloc
    uint8_t * block;                                    // the connection's memory, ROCKETNET_ALLOCATION_ALIGNMENT aligned
    uint64_t block_bytes;
    struct rocketnet_message_client_t * connection;     // NULL while DISCONNECTED or after a refused connect
    struct rocketnet_message_client_t * retiring;       // retained until worker completion and synchronous reclamation
    int refused_state;                                  // token refusal or terminal state retained during retry, 0 otherwise
    int reported_state;                                 // the rocketnet_client_state the state change callback last reported
    int in_state_callback;                              // 1 while the state change callback runs: a changing call from it is refused
    int receipts_retained;                              // 1 from a disconnect until the next update: the retiring connection's receipts read
    int update_timed;                                   // 1 once an update without a live connection read a good time
    rocketnet_time_t update_time;                                // that clock (rocketnet_update_clock_advance): the last good time,
    rocketnet_time_t update_raw_time;                            // the caller's last time,
    rocketnet_time_t update_time_offset;                         // and how far the caller's clock stepped back
    void ( *state_change_callback )( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state );
    uint64_t lifetime[RN_CLIENT_COUNT];                 // not-connected drops that outlived their connection
};

struct rocketnet_client_t : rn_client_head_t
{
    struct rocketnet_message_batch_t batch;             // the one receive batch, refilled by each receive (in the create-time block)
};

static inline uint64_t rn_round_up_alignment( uint64_t bytes )
{
    return ( bytes + ROCKETNET_ALLOCATION_ALIGNMENT - 1 ) / ROCKETNET_ALLOCATION_ALIGNMENT * ROCKETNET_ALLOCATION_ALIGNMENT;
}

static const uint64_t rn_client_header_bytes = rn_round_up_alignment( sizeof( struct rocketnet_client_t ) );

// The required_memory calls size a region the caller puts its own heap over
// (tlsf or similar), so they are conservative, not exact: the planned peak
// plus this fixed slack for that heap's block headers, alignment and
// fragmentation. tests/test_unit_memory_plan_lifecycle.cpp holds the slack to
// 64 bytes for each allocation a lifecycle makes.

static const uint64_t rn_required_memory_slack_bytes = (uint64_t) 1024 * 1024;

struct rocketnet_message_client_t * rocketnet_client_message_client( struct rocketnet_client_t * client )
{
    return client ? ( client->connection ? client->connection : client->retiring ) : NULL;
}

#if ROCKETNET_DEV
struct rocketnet_client_t * rocketnet_client_adopt( void * context, struct rocketnet_message_client_t * connection )
{
    if ( !rocketnet_api_null_guard( connection ) )
    {
        return NULL;
    }

    struct rocketnet_client_t * client = (struct rocketnet_client_t *) rocketnet_malloc( context, sizeof( struct rocketnet_client_t ) );
    if ( !client )
    {
        return NULL;
    }

    static_cast<rn_client_head_t &>( *client ) = rn_client_head_t();
    client->batch.num_messages = 0;
    client->context = context;
    rocketnet_client_transport_default_config( &client->transport );

    rocketnet_message_default_config( &client->message );

    client->owns_block = 1;
    client->connection = connection;
    return client;
}
#endif // #if ROCKETNET_DEV

static void rn_client_default_config_current( struct rocketnet_client_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return;
    }

    memset( config, 0, sizeof( *config ) );
    config->config_bytes = sizeof( *config );

    struct rocketnet_client_transport_config_t transport;
    rocketnet_client_transport_default_config_current( &transport );

    memcpy( config->packet_filter, transport.packet_filter, sizeof( config->packet_filter ) );
    config->transport = NULL;
    config->state_change_callback = transport.state_change_callback;
    config->token_epoch_unix_seconds = transport.token_epoch_unix_seconds;
    memcpy( config->link_mtus, transport.link_mtus, sizeof( config->link_mtus ) );
    config->num_link_mtus = transport.num_link_mtus;
    config->send_kbps = ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS;

    struct rocketnet_message_config_t message;
    rocketnet_message_default_config( &message );
#define RN_COPY( name ) config->name = message.name;
    RN_PUBLIC_MESSAGE_FIELDS( RN_COPY )
#undef RN_COPY
}

// docs/ABI-EVOLUTION.md: a public config's first field, config_bytes, is the
// size of the struct the caller compiled against, set by the header's inline
// default_config. Below the first field (a zeroed config included) is refused:
// the config was never initialized. A newer caller's larger struct reads as
// far as this library knows and its tail is ignored; an older caller's smaller
// struct reads its prefix and the rest takes the defaults. Every byte the
// library reads or writes is below the caller's config_bytes.
#define RN_PUBLIC_FIELD_END( struct_name, field ) ( offsetof( struct struct_name, field ) + sizeof( ( (struct struct_name *) 0 )->field ) )

static constexpr size_t rn_client_config_field_ends[] = {
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, config_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, transport ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, state_change_callback ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, packet_filter ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, send_kbps ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, num_channels ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, reliable_messages_in_flight ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, receive_message_buffer_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, max_message_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, send_message_buffer_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, send_queue_messages ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, packets_in_flight ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, packets_per_update ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, unreliable_messages_per_update ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, sequenced_messages_held ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, max_message_receipts ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, message_resend_delay_initial_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, message_resend_delay_min_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, message_resend_delay_max_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, reliable_message_timeout_ms ),
    ROCKETNET_CLIENT_CONFIG_BYTES_1,
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, loopback_hub ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, time_callback ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, step_driven ),
    ROCKETNET_CLIENT_CONFIG_BYTES_3,
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, token_epoch_unix_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, num_link_mtus ),
    ROCKETNET_CLIENT_CONFIG_BYTES_5,
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, low_bandwidth ),
    ROCKETNET_CLIENT_CONFIG_BYTES_6,
    RN_PUBLIC_FIELD_END( rocketnet_client_config_t, low_bandwidth_outstanding_events ),
    ROCKETNET_CLIENT_CONFIG_BYTES_7,
};
static_assert( rn_client_config_field_ends[sizeof( rn_client_config_field_ends ) / sizeof( rn_client_config_field_ends[0] ) - 1] == sizeof( struct rocketnet_client_config_t ), "client config field ends" );

static constexpr size_t rn_server_config_field_ends[] = {
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, config_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, protocol_id ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, max_clients ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, packet_filter ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, server_key ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_xdp_threads ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_os_cpus ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, max_timeout_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, handshake_deadline_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, transport ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, per_client_send_kbps ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_channels ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, reliable_messages_in_flight ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, receive_message_buffer_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, max_message_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, send_message_buffer_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, send_queue_messages ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, packets_in_flight ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, packets_per_update ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, unreliable_messages_per_update ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, sequenced_messages_held ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, max_message_receipts ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, message_resend_delay_initial_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, message_resend_delay_min_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, message_resend_delay_max_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, reliable_message_timeout_ms ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, disconnect_packets_per_update ),
    ROCKETNET_SERVER_CONFIG_BYTES_2,
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, loopback_hub ),
    ROCKETNET_SERVER_CONFIG_BYTES_4,
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, token_epoch_unix_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, bind_ipv4_address ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, bind_ipv6_address ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_gso_workers ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_io_uring_workers ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_rio_lanes ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_iocp_completion_workers ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_iocp_send_threads ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_msgx_transmit_workers ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, gso_reserve_cpu_0 ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, io_uring_reserve_cpu_0 ),
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, portable_reserve_cpu_0 ),
    ROCKETNET_SERVER_CONFIG_BYTES_8,
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, num_link_mtus ),
    ROCKETNET_SERVER_CONFIG_BYTES_9,
#if ROCKETNET_FIXED_POINT
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, payload_ring_packets ),
    ROCKETNET_SERVER_CONFIG_BYTES_10,
#endif // #if ROCKETNET_FIXED_POINT
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, low_bandwidth ),
    ROCKETNET_SERVER_CONFIG_BYTES_11,
    RN_PUBLIC_FIELD_END( rocketnet_server_config_t, low_bandwidth_outstanding_events ),
    ROCKETNET_SERVER_CONFIG_BYTES_12,
};
static_assert( rn_server_config_field_ends[sizeof( rn_server_config_field_ends ) / sizeof( rn_server_config_field_ends[0] ) - 1] == sizeof( struct rocketnet_server_config_t ), "server config field ends" );

static constexpr size_t rn_connect_token_config_field_ends[] = {
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, config_bytes ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, server_key ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, reserved_0 ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, server_address_ipv4 ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, server_address_ipv6 ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, reserved_1 ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, client_id ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, protocol_id ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, user_data ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, expire_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, timeout_seconds ),
    RN_PUBLIC_FIELD_END( rocketnet_connect_token_config_t, unix_timestamp ),
};
static_assert( rn_connect_token_config_field_ends[sizeof( rn_connect_token_config_field_ends ) / sizeof( rn_connect_token_config_field_ends[0] ) - 1] == sizeof( struct rocketnet_connect_token_config_t ), "connect token config field ends" );

#undef RN_PUBLIC_FIELD_END

static enum rocketnet_status_t rn_public_config_bytes( const char * endpoint, size_t bytes, size_t current, const size_t * field_ends, size_t num_field_ends, size_t * use )
{
    if ( bytes < sizeof( size_t ) )
    {
        rocketnet_error( "%s config refused: config_bytes is %d; fill the config with rocketnet_%s_default_config first", endpoint, (int) bytes, endpoint );
        return ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED;
    }

    // docs/ABI-EVOLUTION.md rule 5: never reads or writes past config_bytes, so a size below the struct size must end exactly at a field end

    if ( bytes < current )
    {
        bool on_field_end = false;

        for ( size_t i = 0; i < num_field_ends; i++ )
        {
            on_field_end = on_field_end || field_ends[i] == bytes;
        }

        if ( !on_field_end )
        {
            rocketnet_error( "%s config refused: config_bytes is %d and ends inside a field; fill the config with rocketnet_%s_default_config first", endpoint, (int) bytes, endpoint );
            return ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED;
        }
    }

    *use = bytes < current ? bytes : current;

    return ROCKETNET_STATUS_OK;
}

// copies [config_bytes's end, use) from source to dest: every field after the
// size, never the size itself

static void rn_public_config_copy( void * dest, const void * source, size_t use )
{
    if ( use > sizeof( size_t ) )
    {
        memcpy( (uint8_t *) dest + sizeof( size_t ), (const uint8_t *) source + sizeof( size_t ), use - sizeof( size_t ) );
    }
}

enum rocketnet_status_t rocketnet_client_default_config_internal( struct rocketnet_client_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    size_t use = 0;
    const enum rocketnet_status_t status = rn_public_config_bytes( "client", config->config_bytes, sizeof( struct rocketnet_client_config_t ), rn_client_config_field_ends, sizeof( rn_client_config_field_ends ) / sizeof( rn_client_config_field_ends[0] ), &use );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    struct rocketnet_client_config_t defaults;
    rn_client_default_config_current( &defaults );

    rn_public_config_copy( config, &defaults, use );

    return ROCKETNET_STATUS_OK;
}

// the connect token config (sdk/rocketnet.h): zero keys, addresses and ids,
// the recommended lifetime and the development token's timeout

static void rn_connect_token_default_config_current( struct rocketnet_connect_token_config_t * config )
{
    memset( config, 0, sizeof( *config ) );
    config->config_bytes = sizeof( *config );
    config->expire_seconds = ROCKETNET_DEV_CONNECT_TOKEN_EXPIRE_SECONDS;
    config->timeout_seconds = ROCKETNET_DEV_CONNECT_TOKEN_TIMEOUT_SECONDS;
}

enum rocketnet_status_t rocketnet_connect_token_default_config_internal( struct rocketnet_connect_token_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    size_t use = 0;
    const enum rocketnet_status_t status = rn_public_config_bytes( "connect_token", config->config_bytes, sizeof( struct rocketnet_connect_token_config_t ), rn_connect_token_config_field_ends, sizeof( rn_connect_token_config_field_ends ) / sizeof( rn_connect_token_config_field_ends[0] ), &use );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    struct rocketnet_connect_token_config_t defaults;
    rn_connect_token_default_config_current( &defaults );

    rn_public_config_copy( config, &defaults, use );

    return ROCKETNET_STATUS_OK;
}

// one server address of a token: within ROCKETNET_MAX_ADDRESS_STRING_BYTES,
// of the named family, and not port 0, which names no server (the client
// refuses such a token with ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO)

static bool rn_connect_token_address( const char * address, int family )
{
    if ( memchr( address, '\0', ROCKETNET_MAX_ADDRESS_STRING_BYTES ) == NULL )
    {
        rocketnet_error( "connect token refused: an address is %d bytes or longer", ROCKETNET_MAX_ADDRESS_STRING_BYTES );
        return false;
    }

    struct rocketnet_address_t parsed;
    if ( !rocketnet_address_parse( &parsed, address ) || parsed.type != family )
    {
        rocketnet_error( "connect token refused: %s is not an %s address", address, family == ROCKETNET_ADDRESS_IPV4 ? "IPv4" : "IPv6" );
        return false;
    }

    if ( parsed.port == 0 )
    {
        rocketnet_error( "connect token refused: %s has port 0", address );
        return false;
    }

    // an IPv4-mapped address (::ffff:a.b.c.d) is no server's IPv6 address:
    // the server serves IPv4 there, so it goes in the IPv4 field
    if ( rocketnet_address_is_ipv4_in_ipv6( &parsed ) )
    {
        rocketnet_error( "connect token refused: %s is IPv4-mapped; pass the IPv4 address instead", address );
        return false;
    }

    return true;
}

enum rocketnet_status_t rocketnet_create_connect_token( const struct rocketnet_connect_token_config_t * config, char * connect_token )
{
    // the production writer over the caller's keys, handed out as the base64
    // string the client's connect takes. It reads no clock and allocates
    // nothing; nothing is written on a failure

    if ( !rocketnet_api_null_guard( config ) || !rocketnet_api_null_guard( connect_token ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    size_t use = 0;
    const enum rocketnet_status_t bytes_status = rn_public_config_bytes( "connect_token", config->config_bytes, sizeof( struct rocketnet_connect_token_config_t ), rn_connect_token_config_field_ends, sizeof( rn_connect_token_config_field_ends ) / sizeof( rn_connect_token_config_field_ends[0] ), &use );
    if ( bytes_status != ROCKETNET_STATUS_OK )
    {
        return bytes_status;
    }

    struct rocketnet_connect_token_config_t resolved;
    rn_connect_token_default_config_current( &resolved );
    rn_public_config_copy( &resolved, config, use );

    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;

    if ( !resolved.server_address_ipv4 && !resolved.server_address_ipv6 )
    {
        rocketnet_error( "connect token refused: both server addresses are NULL" );

        rocketnet_api_misuse_record();                  // at least one address is a required argument

        status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
    else if ( ( resolved.server_address_ipv4 && !rn_connect_token_address( resolved.server_address_ipv4, ROCKETNET_ADDRESS_IPV4 ) ) ||
              ( resolved.server_address_ipv6 && !rn_connect_token_address( resolved.server_address_ipv6, ROCKETNET_ADDRESS_IPV6 ) ) )
    {
        status = ROCKETNET_STATUS_INVALID_ADDRESS;
    }
    else if ( resolved.expire_seconds <= 0 || resolved.timeout_seconds <= 0 || resolved.protocol_id == 0 )
    {
        rocketnet_error( "connect token refused: expire_seconds %d, timeout_seconds %d and protocol_id must be above zero", resolved.expire_seconds, resolved.timeout_seconds );
        status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
    else if ( resolved.unix_timestamp > UINT64_MAX - (uint64_t) resolved.expire_seconds )
    {
        rocketnet_error( "connect token refused: unix_timestamp plus expire_seconds is past the range of a Unix time" );
        status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
    else if ( sodium_is_zero( resolved.server_key, sizeof( resolved.server_key ) ) )
    {
        // t6.6 rule 5: an all-zero server key is no key
        rocketnet_error( "connect token refused: server_key is all zeros" );
        status = ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
#if !ROCKETNET_DEV
    else
    {
        // a production build refuses the published development server key, as
        // server start does (rocketnet_server_transport_create), by its key id:
        // the key itself is not in a production build

        uint8_t key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
        rocketnet_server_key_id( key_id, resolved.server_key );
        if ( rocketnet_server_key_id_is_dev( key_id ) )
        {
            rocketnet_error( "connect token refused: the development server key in a production build (ROCKETNET_DEV=0)" );
            status = ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION;
        }
    }
#endif // #if !ROCKETNET_DEV

    if ( status == ROCKETNET_STATUS_OK )
    {
        const char * server_addresses[2];
        int num_server_addresses = 0;
        if ( resolved.server_address_ipv4 )
        {
            server_addresses[num_server_addresses++] = resolved.server_address_ipv4;
        }

        if ( resolved.server_address_ipv6 )
        {
            server_addresses[num_server_addresses++] = resolved.server_address_ipv6;
        }

        uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
        status = rocketnet_write_production_connect_token( resolved.server_key,
                                                           resolved.protocol_id, server_addresses, num_server_addresses,
                                                           resolved.client_id, resolved.unix_timestamp, resolved.unix_timestamp + (uint64_t) resolved.expire_seconds,
                                                           resolved.timeout_seconds, resolved.user_data, token, sizeof( token ) );
        if ( status == ROCKETNET_STATUS_OK )
        {
            char encoded[ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES];
            const int length = rocketnet_base64_encode_data( token, sizeof( token ), encoded, sizeof( encoded ) );
            rocketnet_assert( length == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );

            if ( length == ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 )
            {
                memcpy( connect_token, encoded, sizeof( encoded ) );
            }
            else
            {
                status = ROCKETNET_STATUS_INVALID_ARGUMENT;
            }

            sodium_memzero( encoded, sizeof( encoded ) );
        }

        sodium_memzero( token, sizeof( token ) );
    }

    sodium_memzero( &resolved, sizeof( resolved ) );

    return status;
}

// the light-client profile (sdk/rocketnet.h): the defaults, then the light
// geometry inside the caller's config_bytes

enum rocketnet_status_t rocketnet_client_light_config_internal( struct rocketnet_client_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    const enum rocketnet_status_t status = rocketnet_client_default_config_internal( config );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    const size_t use = config->config_bytes < sizeof( *config ) ? config->config_bytes : sizeof( *config );
#define RN_LIGHT_SET( field, value ) do { if ( offsetof( struct rocketnet_client_config_t, field ) + sizeof( config->field ) <= use ) { config->field = ( value ); } } while ( 0 )

    // Workload: one 1500-byte MTU each way every 100 ms.
    // 10 * 1500 * 8 = 120000 bits/s, about 120 kbps. Sized to hold the default 10 s
    // connection timeout of sends, so 10 s * 10 messages/s = 100 messages.
    // A message at the 1415-byte ceiling can take ceil(1415 / 1152) = 2
    // window numbers, so 200 numbers. Validation refuses values below its
    // minimums; it never clamps. These assignments stay inside those ranges.

    RN_LIGHT_SET( send_kbps, 256 );                                              // 256 / 120 = 2.13, at least 2x the 120 kbps wire rate
    RN_LIGHT_SET( num_channels, ROCKETNET_LIGHT_NUM_CHANNELS );                  // one channel per reliability mode (fewer in a build of fewer); one 10 Hz update uses one mode
    RN_LIGHT_SET( reliable_messages_in_flight, 256 );                            // 200 numbers, next power of two; minimum is 64
    RN_LIGHT_SET( receive_message_buffer_bytes, 142400 );                        // 100 * 1424; 1415 rounds up to a 16-byte ring placement
    RN_LIGHT_SET( max_message_bytes, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 );   // 1415 bytes, the payload ceiling minus the form byte; packets_per_update sends one of these
    RN_LIGHT_SET( send_message_buffer_bytes, 141500 );                           // 100 * 1415 bytes over the 10 s timeout
    RN_LIGHT_SET( send_queue_messages, 128 );                                    // 100 messages in 10 s, rounded up; minimum is 16
    RN_LIGHT_SET( packets_in_flight, 256 );                                      // 200 packets in 10 s (2 per ceiling message), rounded up; at least the window
    RN_LIGHT_SET( packets_per_update, 4 );                                       // one data packet, plus the second chunk and an acknowledgement
    RN_LIGHT_SET( unreliable_messages_per_update, 4 );                           // one message per update, with room for a short burst
    RN_LIGHT_SET( sequenced_messages_held, 100 );                                // 10 messages/s * 10 s
    RN_LIGHT_SET( max_message_receipts, 128 );                                   // 100 receipts in 10 s, rounded up; minimum is 16
#undef RN_LIGHT_SET
    return ROCKETNET_STATUS_OK;
}

// the caller's config over the defaults, as far as both know; NULL is the
// defaults (read stays NULL)

static enum rocketnet_status_t rn_client_config_read( rocketnet_client_config_t * current,
                                                      const rocketnet_client_config_t * config,
                                                      const rocketnet_client_config_t ** read )
{
    *read = NULL;

    if ( !config )
    {
        return ROCKETNET_STATUS_OK;
    }

    size_t use = 0;
    const enum rocketnet_status_t status = rn_public_config_bytes( "client", config->config_bytes, sizeof( *current ), rn_client_config_field_ends, sizeof( rn_client_config_field_ends ) / sizeof( rn_client_config_field_ends[0] ), &use );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    rn_client_default_config_current( current );

    rn_public_config_copy( current, config, use );

    *read = current;

    return ROCKETNET_STATUS_OK;
}

// A loopback pin needs a hub this library can use: present, and made by this
// build (rocketnet_loopback_hub_check). Any other list never reads the hub:
// loopback in a longer list is skipped at the parse.

static enum rocketnet_status_t rn_loopback_hub_valid( const char * endpoint, const struct rocketnet_transport_order_t & transport_order, const struct rocketnet_loopback_hub_t * hub )
{
    for ( int i = 0; i < transport_order.num_candidates; i++ )
    {
        if ( transport_order.candidates[i] != ROCKETNET_TRANSPORT_LOOPBACK )
        {
            continue;
        }

        const enum rocketnet_status_t status = rocketnet_loopback_hub_check( hub );
        if ( status == ROCKETNET_STATUS_LOOPBACK_HUB_MISSING )
        {
            rocketnet_error( "%s create refused: the transport is loopback and loopback_hub is NULL; create a hub with rocketnet_loopback_hub_create and set loopback_hub", endpoint );
        }
        else if ( status != ROCKETNET_STATUS_OK )
        {
            rocketnet_error( "%s create refused: loopback_hub was made by another build of the library (magic, version or layout differ)", endpoint );
        }

        return status;
    }

    return ROCKETNET_STATUS_OK;
}

// The one validation behind create: the transport table's
// ranges, the public link simulator's posture and the transport list's parse,
// each the check connect runs on the same values
// (rocketnet_client_transport_create_impl),
// then the message config's rules. Each refusal logs the rule it broke.

static enum rocketnet_status_t rn_client_config_valid( const struct rocketnet_client_transport_config_t * transport, const struct rocketnet_message_config_t * message )
{
    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_client_transport_config_fields( &num_fields );
    if ( !rocketnet_config_validate( "client", transport, fields, num_fields ) )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }
    if ( !rocketnet_config_validate_public_link_simulator( "client", transport, fields, num_fields, rocketnet_public_link_simulator_development() ) )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }
    if ( rocketnet_config_packet_filter_refused( "client", transport->packet_filter ) )
    {
        return ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION;
    }

    const int link_mtus = rocketnet_config_link_mtus_status( "client", transport->link_mtus, transport->num_link_mtus );
    if ( link_mtus != ROCKETNET_STATUS_OK )
    {
        return (enum rocketnet_status_t) link_mtus;
    }

    int num_available = 0;
    const int * available = rocketnet_client_transport_io_availability( &num_available );
    struct rocketnet_transport_order_t transport_order;
    if ( !rocketnet_transport_order_parse( transport->transport, available, num_available, &transport_order, false ) )
    {
        return ROCKETNET_STATUS_INVALID_TRANSPORT_LIST;
    }

    const enum rocketnet_status_t hub = rn_loopback_hub_valid( "client", transport_order, transport->loopback_hub );
    if ( hub != ROCKETNET_STATUS_OK )
    {
        return hub;
    }

    if ( rocketnet_message_validate_config( message ) == 0 )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }

    // the message config's fragments at the list's smallest packet size, a
    // check of the two together (the default list never refuses here)

    return (enum rocketnet_status_t) rocketnet_config_link_mtus_message_status( "client", transport->link_mtus, transport->num_link_mtus, message );
}

static size_t rn_client_required_memory_current( const struct rocketnet_client_config_t * config )

{
    struct rocketnet_client_transport_config_t transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;
    if ( !rn_client_split( config, true, &transport, &message, &kbps ) )
    {
        return 0;
    }
    if ( rn_client_config_valid( &transport, &message ) != ROCKETNET_STATUS_OK )
    {
        return 0;
    }

    const uint64_t connection_bytes = rocketnet_message_client_required_memory( &message, 0 );
    if ( connection_bytes == 0 )
    {
        return 0;
    }

    // the peak over the lifecycle: create's one block as the allocator sees
    // it, plus the transport connect creates for the candidate it grants;
    // disconnect retires it and the next connect frees it before it creates
    // the next, so a reconnect takes the same bytes again; then the slack

    uint64_t total = rn_client_header_bytes + connection_bytes;
    if ( !rocketnet_memory_add( total, 1, rocketnet_allocation_overhead() ) ||
         !rocketnet_memory_add( total, 1, rocketnet_client_transport_order_allocator_bytes( &transport ) ) ||
         !rocketnet_memory_add( total, 1, rn_required_memory_slack_bytes ) )
    {
        return 0;
    }

    return total > (uint64_t) SIZE_MAX ? 0 : (size_t) total;
}

size_t rocketnet_client_required_memory( const struct rocketnet_client_config_t * config )
{
    struct rocketnet_client_config_t current;
    const struct rocketnet_client_config_t * read = NULL;
    if ( rn_client_config_read( &current, config, &read ) != ROCKETNET_STATUS_OK )
    {
        return 0;
    }

    return rn_client_required_memory_current( read );
}

// proofs/tla/ClientSession.tla Create: a fresh object, DISCONNECTED, with no token
// and no connection, its resolved config and one memory block.

static struct rocketnet_client_t * rn_client_create_current( void * context, const struct rocketnet_client_config_t * config, void * memory, size_t memory_bytes, enum rocketnet_status_t * status )
{
    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    // the lifecycle state is read once here, before any allocation; a create
    // before rocketnet_init is refused, logged and counted, as the transport
    // create refuses it at connect (rocketnet_client_transport_create_impl)

    if ( !rocketnet_library_initialized() )
    {
        rocketnet_error( "rocketnet_client_create: rocketnet_init must be called first" );

        rocketnet_api_misuse_record();

        if ( status )
        {
            *status = ROCKETNET_STATUS_NOT_INITIALIZED;
        }

        return NULL;
    }

    struct rocketnet_client_transport_config_t transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;
    uint64_t memory_budget = 0;
    enum rocketnet_status_t failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    if ( !rn_client_split( config, true, &transport, &message, &kbps, &failure, &memory_budget ) )
    {
        if ( status )
        {
            *status = failure;
        }

        return NULL;
    }

    const enum rocketnet_status_t valid = rn_client_config_valid( &transport, &message );
    if ( valid != ROCKETNET_STATUS_OK )
    {
        if ( status )
        {
            *status = valid;
        }

        return NULL;
    }

    const uint64_t connection_bytes = rocketnet_message_client_required_memory( &message, 0 );
    if ( connection_bytes == 0 )
    {
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return NULL;
    }

    const uint64_t total = rn_client_header_bytes + connection_bytes;
    uint8_t * base = (uint8_t *) memory;
    if ( base )
    {
        if ( memory_bytes < total || ( (uintptr_t) base % ROCKETNET_ALLOCATION_ALIGNMENT ) != 0 )
        {
            rocketnet_error( "client create refused: the memory block is short or not %d-aligned", ROCKETNET_ALLOCATION_ALIGNMENT );

            if ( status )
            {
                *status = ROCKETNET_STATUS_INVALID_ARGUMENT;
            }

            return NULL;
        }
    }
    else
    {
        // a plan past what size_t holds (a 32-bit build) is refused as a
        // failed allocation, never cast down to a smaller block
        base = total > (uint64_t) SIZE_MAX ? NULL : (uint8_t *) rocketnet_malloc( context, (size_t) total );
        if ( !base )
        {
            rocketnet_error( "client create refused: %llu bytes", (unsigned long long) total );

            if ( status )
            {
                *status = ROCKETNET_STATUS_OUT_OF_MEMORY;
            }

            return NULL;
        }
    }

    struct rocketnet_client_t * client = (struct rocketnet_client_t *) base;

    // the receive batch is last and is written only as far as each receive fills it, so its pages are touched only by use

    static_cast<rn_client_head_t &>( *client ) = rn_client_head_t();
    client->batch.num_messages = 0;
    client->context = context;
    client->transport = transport;
    client->message = message;
    client->kbps = kbps;
    client->ack_of_ack = true;
    client->memory_budget_bytes = memory_budget;

    // the public client reports rocketnet_client_state to the callback
    // (rn_client_report_state); its connections' transports carry none, as
    // their own callback would report the transport's state

    client->state_change_callback = transport.state_change_callback;
    client->transport.state_change_callback = NULL;
    client->owns_block = memory ? 0 : 1;
    client->block = base + rn_client_header_bytes;
    client->block_bytes = connection_bytes;
    return client;
}

struct rocketnet_client_t * rocketnet_client_create( void * context, const struct rocketnet_client_config_t * config, enum rocketnet_status_t * status )
{
    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    struct rocketnet_client_config_t current;
    const struct rocketnet_client_config_t * read = NULL;
    const enum rocketnet_status_t read_status = rn_client_config_read( &current, config, &read );
    if ( read_status != ROCKETNET_STATUS_OK )
    {
        if ( status )
        {
            *status = read_status;
        }

        return NULL;
    }

    return rn_client_create_current( context, read, NULL, 0, status );
}

static void rn_client_connection_counts( struct rocketnet_message_client_t * message_client, uint64_t counts[RN_CLIENT_COUNT], struct rocketnet_client_transport_stats_t * transport_stats );

// An early destroy steps the retiring transport and polls its stop, sleeping
// a millisecond between polls, for at most this long: a threaded worker
// needs wall-clock time to see its stop and exit. One second is a chosen
// design value, not a measurement recorded in docs/runs/. One that has not
// exited by then is left owning its memory rather than freed under it.
static const rocketnet_time_t RN_DESTROY_STOP_SECONDS = ROCKETNET_TIME_SECONDS( 1 );

#if ROCKETNET_DEV
static rocketnet_time_t rn_destroy_stop_seconds = RN_DESTROY_STOP_SECONDS;

void rocketnet_destroy_stop_seconds_for_test( rocketnet_time_t seconds )
{
#if ROCKETNET_FIXED_POINT
    rn_destroy_stop_seconds = seconds < 0 ? RN_DESTROY_STOP_SECONDS : seconds;
#else // #if ROCKETNET_FIXED_POINT
    rn_destroy_stop_seconds = seconds < 0.0 ? RN_DESTROY_STOP_SECONDS : seconds;
#endif // #if ROCKETNET_FIXED_POINT
}
#else
static const rocketnet_time_t rn_destroy_stop_seconds = RN_DESTROY_STOP_SECONDS;
#endif // #if ROCKETNET_DEV

// The retiring connection is destroyed. Its packet, byte and message totals
// belong to that connection and are not kept. Not-connected drops have no
// other home once the object is gone, so that one count moves onto the
// handle. The next connect creates its connection fresh in the same block.

static void rn_client_end_connection( struct rocketnet_client_t * client )
{
    if ( !client->retiring )
    {
        return;
    }

    rocketnet_assert( rocketnet_client_disconnected( client ) );

    uint64_t counts[RN_CLIENT_COUNT];
    rn_client_connection_counts( client->retiring, counts, NULL );

    client->lifetime[RN_CLIENT_NOT_CONNECTED_DROPS] += counts[RN_CLIENT_NOT_CONNECTED_DROPS];
    rocketnet_message_client_destroy( client->retiring );

    client->retiring = NULL;
    client->receipts_retained = 0;
}

static int rn_client_state( const struct rocketnet_client_t * client )
{
    if ( client->connection )
    {
        return rocketnet_message_client_state( client->connection );
    }

    return client->refused_state;
}

// the token string to its bytes: a bounded scan for the NUL (never strlen on
// a caller's string), exactly the token's base64 length, then the decode

static bool rn_connect_token_decode( const char * connect_token, uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES] )
{
    const char * end = (const char *) memchr( connect_token, '\0', ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES );
    if ( !end || end - connect_token != ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 )
    {
        rocketnet_error( "client connect refused: the connect token string is not %d base64 characters", ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );
        return false;
    }

    if ( rocketnet_base64_decode_data( connect_token, token, ROCKETNET_CONNECT_TOKEN_BYTES ) != ROCKETNET_CONNECT_TOKEN_BYTES )
    {
        rocketnet_error( "client connect refused: the connect token string is not base64 of one token" );
        return false;
    }

    return true;
}

static bool rn_connect_token_decode_for_verify( const char * connect_token, uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES] )
{
    const char * end = (const char *) memchr( connect_token, '\0', ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES );
    if ( !end || end - connect_token != ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 )
    {
        rocketnet_error( "connect token verify refused: the connect token string is not %d base64 characters", ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 );
        return false;
    }

    if ( rocketnet_base64_decode_data( connect_token, token, ROCKETNET_CONNECT_TOKEN_BYTES ) != ROCKETNET_CONNECT_TOKEN_BYTES )
    {
        rocketnet_error( "connect token verify refused: the connect token string is not base64 of one token" );
        return false;
    }

    return true;
}

enum rocketnet_status_t rocketnet_verify_connect_token( const char * connect_token,
                                                        const uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES],
                                                        struct rocketnet_verified_connect_token_t * out )
{
    if ( out )
    {
        memset( out, 0, sizeof( *out ) );
    }

    if ( !rocketnet_api_null_guard( connect_token ) || !rocketnet_api_null_guard( server_key ) || !rocketnet_api_null_guard( out ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( sodium_is_zero( server_key, ROCKETNET_SERVER_KEY_BYTES ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    uint8_t raw[ROCKETNET_CONNECT_TOKEN_BYTES];
    if ( !rn_connect_token_decode_for_verify( connect_token, raw ) )
    {
        sodium_memzero( raw, sizeof( raw ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    struct rocketnet_connect_token_t token;
    rocketnet_read_connect_token( &token, raw );
    sodium_memzero( raw, sizeof( raw ) );

    if ( !rocketnet_connect_data_version_is_current( token.connect_data ) ||
         !rocketnet_connect_data_pad_is_zero( token.connect_data ) )
    {
        sodium_memzero( &token, sizeof( token ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    uint8_t expected_key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
    rocketnet_server_key_id( expected_key_id, server_key );
    if ( !rocketnet_connect_data_names_server_key( token.connect_data, expected_key_id ) )
    {
        sodium_memzero( &token, sizeof( token ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    struct rocketnet_connect_token_private_t priv;
    if ( !rocketnet_open_connect_token( &priv, token.connect_data, server_key ) )
    {
        sodium_memzero( &token, sizeof( token ) );
        sodium_memzero( &priv, sizeof( priv ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    if ( sodium_memcmp( token.client_to_server_key, priv.client_to_server_key, ROCKETNET_KEY_BYTES ) != 0 ||
         sodium_memcmp( token.server_to_client_key, priv.server_to_client_key, ROCKETNET_KEY_BYTES ) != 0 )
    {
        sodium_memzero( &token, sizeof( token ) );
        sodium_memzero( &priv, sizeof( priv ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    struct rocketnet_connect_data_t data;
    rocketnet_read_connect_data( &data, token.connect_data );

    const uint8_t valid_flags = (uint8_t) ( ROCKETNET_ADDRESS_FLAG_IPV4 | ROCKETNET_ADDRESS_FLAG_IPV6 );
    if ( data.address_flags == 0 || ( data.address_flags & ~valid_flags ) != 0 ||
         data.timeout_seconds <= 0 || data.expire_timestamp <= data.create_timestamp )
    {
        sodium_memzero( &token, sizeof( token ) );
        sodium_memzero( &priv, sizeof( priv ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    out->version = data.version;
    out->protocol_id = data.protocol_id;
    out->create_timestamp = data.create_timestamp;
    out->expire_timestamp = data.expire_timestamp;
    out->timeout_seconds = data.timeout_seconds;
    out->client_id = priv.client_id;
    memcpy( out->user_data, priv.user_data, ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES );
    out->address_flags = data.address_flags;
    out->has_ipv4 = ( data.address_flags & ROCKETNET_ADDRESS_FLAG_IPV4 ) ? 1 : 0;
    out->has_ipv6 = ( data.address_flags & ROCKETNET_ADDRESS_FLAG_IPV6 ) ? 1 : 0;

    sodium_memzero( &token, sizeof( token ) );
    sodium_memzero( &priv, sizeof( priv ) );
    return ROCKETNET_STATUS_OK;
}

// proofs/tla/ClientSession.tla StateReported: the state change callback reports each
// change of rocketnet_client_state, once, with the value it last reported as
// the previous state. Every public call that can change the state (connect,
// update, disconnect, and a start message whose memory exhaustion ends the
// connection) ends here, so the callback sees exactly the transitions a poll
// of rocketnet_client_state after each call would see. The value is stored
// before the call, so a callback that reads the state reads the new one.

// A call that changes the client, made from inside the state change callback,
// is refused: counted as API misuse, logged, and returned at once with the
// client untouched. The flag is set only around the callback, so every path
// out of rn_client_report_state leaves it clear.

static bool rn_client_reentry_guard( struct rocketnet_client_t * client, const char * function )
{
    if ( !client->in_state_callback )
    {
        return true;
    }

    rocketnet_api_misuse_record();

    rocketnet_error( "%s refused: called from the client's state change callback", function );
    return false;
}

static void rn_client_report_state( struct rocketnet_client_t * client )
{
    const int previous_state = client->reported_state;
    const int current_state = (int) rocketnet_client_state( client );
    if ( current_state == previous_state )
    {
        return;
    }

    client->reported_state = current_state;

    if ( !client->state_change_callback )
    {
        return;
    }

    client->in_state_callback = 1;
    client->state_change_callback( client->context, (enum rocketnet_client_state_t) previous_state, (enum rocketnet_client_state_t) current_state );
    client->in_state_callback = 0;
}

static void rn_client_disconnect( struct rocketnet_client_t * client );

// proofs/tla/ClientSession.tla RetryPending: from a terminal state whose worker is
// still running, connect asks that worker to stop and returns
// CLIENT_NOT_DISCONNECTED, keeping the public state and starting nothing.
// proofs/tla/ClientSession.tla Connect: its five outcomes are a malformed string
// refused with nothing changed, a handshake started, INVALID_CONNECT_TOKEN,
// CONNECT_TOKEN_EXPIRED, and any other create failure left DISCONNECTED.

static enum rocketnet_status_t rn_client_connect( struct rocketnet_client_t * client, const char * connect_token_string )
{
    // the connection's clock starts at its first update, as create's always has (documented in rocketnet.h)

    if ( rn_client_state( client ) > ROCKETNET_CLIENT_STATE_DISCONNECTED )
    {
        rocketnet_api_misuse_record();

        rocketnet_error( "client connect refused: the client is not disconnected" );
        return ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED;
    }

    // Reject a malformed string before changing a terminal attempt. The
    // caller submits the token again after an old worker completes; no token
    // or key material is retained across that pending interval.

    uint8_t connect_token[ROCKETNET_CONNECT_TOKEN_BYTES];
    if ( !rn_connect_token_decode( connect_token_string, connect_token ) )
    {
        sodium_memzero( connect_token, sizeof( connect_token ) );
        return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN;
    }

    // Every terminal state may retry. Preserve its public state while the
    // old worker retires; the explicit disconnect API still clears it to
    // DISCONNECTED. A DISCONNECTED message object may carry a more specific
    // server/message reason through rocketnet_client_state.

    if ( client->connection )
    {
        const int terminal_state = rocketnet_client_state( client );

        rn_client_disconnect( client );

        client->refused_state = terminal_state;
    }

    if ( client->retiring )
    {
        if ( !rocketnet_client_disconnected( client ) )
        {
            sodium_memzero( connect_token, sizeof( connect_token ) );
            return ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED;
        }

        rn_client_end_connection( client );
    }

    // A fresh attempt starts here. A later socket/thread failure must leave
    // DISCONNECTED, while invalid/expired token failures set their own state.

    client->refused_state = ROCKETNET_CLIENT_STATE_DISCONNECTED;

    // standard/TRANSPORT.md t11 rule 2: the token's expire check, made once
    // here. With a configured epoch it reads the epoch plus the caller's time
    // as the handle last knew it: the most recent update's, zero if never
    // updated. With the epoch 0 the transport reads the wall clock instead.

    const uint64_t epoch = client->transport.token_epoch_unix_seconds;
#if ROCKETNET_FIXED_POINT
    const rocketnet_time_t caller_time = client->update_timed && client->update_time > 0 ? client->update_time : 0;
#else // #if ROCKETNET_FIXED_POINT
    const double caller_time = client->update_timed && client->update_time > 0.0 ? client->update_time : 0.0;
#endif // #if ROCKETNET_FIXED_POINT
    const uint64_t token_timestamp = epoch != 0 ? rocketnet_platform_token_clock( epoch, caller_time ) : 0;

    int status = ROCKETNET_STATUS_OK;
    client->connection = rocketnet_message_client_create_resolved( client->context, connect_token, &client->transport, &client->message,
                                                                   client->block, client->block_bytes, client->kbps, &status, client->message.client_send_kbps <= 0,
                                                                   client->memory_budget_bytes, token_timestamp );

    sodium_memzero( connect_token, sizeof( connect_token ) );

    if ( client->connection )
    {
        rocketnet_client_transport_set_ack_of_ack( rocketnet_message_client_transport( client->connection ), client->ack_of_ack );
        rn_message_object_set_short_messages( &client->connection->object, client->short_messages );
        return ROCKETNET_STATUS_OK;
    }

    if ( status == ROCKETNET_STATUS_INVALID_CONNECT_TOKEN )
    {
        client->refused_state = ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN;
    }
    else if ( status == ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED )
    {
        client->refused_state = ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED;
    }

    return status == ROCKETNET_STATUS_OK ? ROCKETNET_STATUS_INVALID_ARGUMENT : (enum rocketnet_status_t) status;
}

enum rocketnet_status_t rocketnet_client_connect( struct rocketnet_client_t * client, const char * connect_token_string )
{
    if ( !rocketnet_api_null_guard( client ) || !rocketnet_api_null_guard( connect_token_string ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_connect" ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    const enum rocketnet_status_t status = rn_client_connect( client, connect_token_string );

    rn_client_report_state( client );

    return status;
}

// proofs/tla/ClientSession.tla Destroy: the object goes only once its worker has
// stopped; an early destroy drives the stop first and keeps a client whose
// worker has not exited.

void rocketnet_client_destroy( struct rocketnet_client_t * client )
{
    if ( !client )
    {
        return;                                         // as free(NULL): silent, uncounted
    }

    if ( !rn_client_reentry_guard( client, "rocketnet_client_destroy" ) )
    {
        return;
    }

    rocketnet_assert( rocketnet_client_disconnected( client ) );

    if ( !rocketnet_client_disconnected( client ) )
    {
        // Release has no assert: say what was skipped, count it, then do the
        // shutdown the caller skipped, polling for at most
        // RN_DESTROY_STOP_SECONDS: a worker that has not exited by then still
        // owns the memory, so it is kept.
        rocketnet_api_misuse_record();

        rocketnet_error( "rocketnet_client_destroy: the client is not disconnected; call rocketnet_client_disconnect and poll rocketnet_client_disconnected before destroy" );

        rocketnet_client_disconnect( client );

        const rocketnet_time_t deadline = rocketnet_platform_time() + rn_destroy_stop_seconds;
        for ( ;; )
        {
            struct rocketnet_client_transport_t * transport = client->retiring ? rocketnet_message_client_transport( client->retiring ) : NULL;
            if ( transport )
            {
#if ROCKETNET_FIXED_POINT
                rocketnet_client_transport_update( transport, 0 );
#else // #if ROCKETNET_FIXED_POINT
                rocketnet_client_transport_update( transport, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
            }
            if ( rocketnet_client_disconnected( client ) || rocketnet_platform_time() >= deadline )
            {
                break;
            }
            rocketnet_platform_sleep( ROCKETNET_TIME_MS( 1 ) );
        }

        if ( !rocketnet_client_disconnected( client ) )
        {
            rocketnet_error( "rocketnet_client_destroy: the worker has not exited; the client is kept, not freed" );
            return;
        }
    }

    rn_client_end_connection( client );

    // the connection's keys were wiped by its transport's destroy; the header
    // and the block hold config and message bytes, no secret, so they are
    // freed or given back as they are. The OS zero-fills a page before
    // another process gets it, and wiping the block would touch every page
    // of its plan.

    if ( client->owns_block )
    {
        rocketnet_free( client->context, client );
    }
}

// proofs/tla/ClientSession.tla HandshakeStep: the connection's update moves the
// handshake on as the server's replies arrive; Deny, TokenExpires, Timer and
// ServerDisconnect: the same update ends the connection on a denial, the
// token's expiry, a stage or connected timeout, or the server's disconnect;
// Deliver: what arrives opens only under the connection's own keys;
// WorkerComplete: a retiring connection's transport is stepped through its
// stop until its worker completes; MessageEnd: the message layer ends a
// CONNECTED connection (reliable timeout, protocol violation, config
// mismatch, message memory exhausted, message not received).

// With no live connection the time still meets update's rule: a non-finite,
// negative, above-ceiling or backwards time is counted as API misuse and logged, and the last good time
// is kept, by the clock a connection keeps (rocketnet_update_clock_advance).
// Disconnect hands the ended connection's clock to it (rn_client_disconnect),
// so the update after a disconnect is held to the times before it. A new
// connection's clock starts at its first update.
//
// Update times are finite, non-negative and at most
// ROCKETNET_UPDATE_TIME_MAX_SECONDS, the first included (rocketnet.h
// rocketnet_client_update). This clock starts at 0.0, as a connection's
// message clock is seeded (rn_message_object_create), and takes every time
// through the same advance: every negative time is refused before the clock
// reads it, counted and logged, and the clock starts at the first time it
// accepts, so both clocks agree.

static void rn_client_update_time( struct rocketnet_client_t * client, rocketnet_time_t time )
{
    bool clamped = false;
    client->update_time = rocketnet_update_clock_advance( client->update_time, &client->update_raw_time, &client->update_time_offset, time, &clamped );
    if ( !clamped )
    {
        client->update_timed = 1;
    }
}

void rocketnet_client_update( struct rocketnet_client_t * client, rocketnet_time_t time )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_update" ) )
    {
        return;
    }

    // the retiring connection's receipts were readable until this update

    client->receipts_retained = 0;

    if ( client->connection )
    {
        (void) rocketnet_message_client_update( client->connection, time );
    }
    else
    {
        rn_client_update_time( client, time );

        struct rocketnet_client_transport_t * transport = client->retiring ? rocketnet_message_client_transport( client->retiring ) : NULL;
        if ( transport )
        {
            rocketnet_client_transport_update( transport, time );
        }
    }

    rn_client_report_state( client );
}

void rocketnet_client_send_packets( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_send_packets" ) )
    {
        return;
    }
    if ( !client->connection )
    {
        return;
    }

    rocketnet_message_client_send_packets( client->connection );
}

// proofs/tla/ClientSession.tla ClientDisconnect: from a live state the connection
// is kicked (its disconnect burst) and its worker asked to stop;
// DisconnectFromError: from an error state only the stop is asked; both
// leave the client DISCONNECTED. The ended connection's receipts stay
// readable until the next update.

static void rn_client_disconnect( struct rocketnet_client_t * client )
{
    if ( client->connection )
    {
        if ( rocketnet_message_client_state( client->connection ) > ROCKETNET_CLIENT_STATE_DISCONNECTED )
        {
            rn_message_object_kick( &client->connection->object, 0, ROCKETNET_DISCONNECT_REASON_NONE );
        }

        const struct rn_message_object_t * object = &client->connection->object;
        if ( object->clock_started )
        {
            client->update_timed = 1;
            client->update_time = object->time;
            client->update_raw_time = object->raw_time;
            client->update_time_offset = object->time_offset;
        }

        client->retiring = client->connection;
        client->connection = NULL;
        client->receipts_retained = 1;

        struct rocketnet_client_transport_t * transport = rocketnet_message_client_transport( client->retiring );
        if ( transport )
        {
            rocketnet_client_transport_stop( transport );
        }
    }

    client->refused_state = ROCKETNET_CLIENT_STATE_DISCONNECTED;
}

void rocketnet_client_disconnect( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_disconnect" ) )
    {
        return;
    }

    rn_client_disconnect( client );

    rn_client_report_state( client );
}

bool rocketnet_client_disconnected( const struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) || client->connection )
    {
        return false;
    }

    struct rocketnet_client_transport_t * transport = client->retiring ? rocketnet_message_client_transport( client->retiring ) : NULL;
    return !transport || rocketnet_client_transport_stopped( transport );
}

enum rocketnet_client_state_t rocketnet_client_state( const struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        rocketnet_error( "rocketnet_client_state: the client is NULL" );
        return ROCKETNET_CLIENT_STATE_DISCONNECTED;
    }

    const int state = rn_client_state( client );
    if ( state != ROCKETNET_CLIENT_STATE_DISCONNECTED || !client->connection )
    {
        return (enum rocketnet_client_state_t) state;
    }

    // a connection that ended after CONNECTED is DISCONNECTED in the message
    // layer with its reason: the public state is that reason's own negative
    // state, kept until disconnect or the next connect ends the connection

    switch ( rocketnet_message_client_disconnect_reason( client->connection ) )
    {
        case ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED:      return ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED;
        case ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT:       return ROCKETNET_CLIENT_STATE_RELIABLE_TIMED_OUT;
        case ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION:       return ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION;
        case ROCKETNET_DISCONNECT_REASON_CONFIG_MISMATCH:          return ROCKETNET_CLIENT_STATE_CONFIG_MISMATCH;
        case ROCKETNET_DISCONNECT_REASON_MESSAGE_MEMORY_EXHAUSTED: return ROCKETNET_CLIENT_STATE_MESSAGE_MEMORY_EXHAUSTED;
        case ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED:     return ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED;
        default:                                                   return ROCKETNET_CLIENT_STATE_DISCONNECTED;
    }
}

// the enum suffix, upper case, or "UNKNOWN" for a value that is not a state

const char * rocketnet_client_state_name( enum rocketnet_client_state_t state )
{
    // read as the int a C caller passed, as rocketnet_log_level does: a load of an enum outside its range of values is undefined in C++

    int value;
    memcpy( &value, &state, sizeof( value ) );

    switch ( value )
    {
        case ROCKETNET_CLIENT_STATE_MTU_PROBE_FAILED:              return "MTU_PROBE_FAILED";
        case ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED:          return "MESSAGE_NOT_RECEIVED";
        case ROCKETNET_CLIENT_STATE_MESSAGE_MEMORY_EXHAUSTED:      return "MESSAGE_MEMORY_EXHAUSTED";
        case ROCKETNET_CLIENT_STATE_CONFIG_MISMATCH:               return "CONFIG_MISMATCH";
        case ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION:            return "PROTOCOL_VIOLATION";
        case ROCKETNET_CLIENT_STATE_RELIABLE_TIMED_OUT:            return "RELIABLE_TIMED_OUT";
        case ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED:           return "SERVER_DISCONNECTED";
        case ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED:         return "CONNECT_TOKEN_EXPIRED";
        case ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN:         return "INVALID_CONNECT_TOKEN";
        case ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT:          return "CONNECTION_TIMED_OUT";
        case ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT: return "CONNECTION_RESPONSE_TIMED_OUT";
        case ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT:  return "CONNECTION_REQUEST_TIMED_OUT";
        case ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT:      return "COOKIE_REQUEST_TIMED_OUT";
        case ROCKETNET_CLIENT_STATE_CONNECTION_DENIED:             return "CONNECTION_DENIED";
        case ROCKETNET_CLIENT_STATE_DISCONNECTED:                  return "DISCONNECTED";
        case ROCKETNET_CLIENT_STATE_REQUESTING_COOKIE:             return "REQUESTING_COOKIE";
        case ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_REQUEST:    return "SENDING_CONNECTION_REQUEST";
        case ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_RESPONSE:   return "SENDING_CONNECTION_RESPONSE";
        case ROCKETNET_CLIENT_STATE_CONNECTED:                     return "CONNECTED";
        default:                                                   return "UNKNOWN";
    }
}

// the enum suffix, upper case, or "UNKNOWN" for a value that is not a reason

const char * rocketnet_disconnect_reason_name( enum rocketnet_disconnect_reason_t reason )
{
    // read as the int a C caller passed, as rocketnet_log_level does: a load of an enum outside its range of values is undefined in C++

    int value;
    memcpy( &value, &reason, sizeof( value ) );

    switch ( value )
    {
        case ROCKETNET_DISCONNECT_REASON_NONE:                     return "NONE";
        case ROCKETNET_DISCONNECT_REASON_CONFIG_MISMATCH:          return "CONFIG_MISMATCH";
        case ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION:       return "PROTOCOL_VIOLATION";
        case ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT:       return "RELIABLE_TIMED_OUT";
        case ROCKETNET_DISCONNECT_REASON_MESSAGE_MEMORY_EXHAUSTED: return "MESSAGE_MEMORY_EXHAUSTED";
        case ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED:      return "SERVER_DISCONNECTED";
        case ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED:     return "MESSAGE_NOT_RECEIVED";
        case ROCKETNET_DISCONNECT_REASON_TIMED_OUT:                return "TIMED_OUT";
        case ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED:      return "CLIENT_DISCONNECTED";
        default:                                                   return "UNKNOWN";
    }
}

int rocketnet_client_index( const struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return -1;
    }
    if ( !client->connection )
    {
        return -1;
    }

    // only a CONNECTED client holds a server slot: before then the transport's index is -1 (rocketnet_client_protocol_init)

    if ( rocketnet_message_client_state( client->connection ) != ROCKETNET_CLIENT_STATE_CONNECTED )
    {
        return -1;
    }

    const int index = (int) rocketnet_client_transport_client_index( rocketnet_message_client_transport( client->connection ) );
    rocketnet_assert( index >= 0 );

    return index;
}

int rocketnet_client_max_packet_bytes( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return 0;
    }
    if ( !client->connection )
    {
        return 0;
    }

    // the connection's packet size (sdk/rocketnet_link_mtu.h), bound in the
    // message layer from the handshake's choice; 0 before CONNECTED

    return rocketnet_message_client_max_packet_bytes( client->connection );
}

int rocketnet_client_link_mtu( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return 0;
    }
    if ( !client->connection )
    {
        return 0;
    }

    // the link MTU list entry of the connection's packet size, noted in the
    // message layer beside it; 0 before CONNECTED

    return rocketnet_message_client_link_mtu( client->connection );
}

int rocketnet_client_max_unreliable_message_bytes( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return 0;
    }
    if ( !client->connection )
    {
        return 0;
    }

    return rocketnet_message_client_max_unreliable_message_bytes( client->connection );
}

const char * rocketnet_client_transport_name( const struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return NULL;
    }
    if ( !client->connection )
    {
        return NULL;
    }

    return rocketnet_client_transport_io_name( rocketnet_message_client_transport( client->connection ) );
}

// A message is sent only while the client is CONNECTED (standard/MESSAGES.md
// m1.5; proofs/tla/ClientSession.tla DropSend). In every other state a start is
// dropped: NULL, no log, not misuse, nothing held for later, counted once in
// NOT_CONNECTED_DROPS. With no connection object the count goes straight to
// the lifetime counters; with one, the message layer drops it and counts
// MESSAGE_SEND_NOT_CONNECTED, which the public counter reads.
// proofs/tla/ClientSession.tla Send: while CONNECTED the start goes down to the
// connection's message layer.

uint8_t * rocketnet_client_start_message( struct rocketnet_client_t * client, int channel, enum rocketnet_reliability_t reliability, int max_bytes )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return NULL;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_start_message" ) )
    {
        return NULL;
    }

    if ( !client->connection )
    {
        client->lifetime[RN_CLIENT_NOT_CONNECTED_DROPS]++;
        return NULL;
    }

    static_assert( sizeof( reliability ) == sizeof( int ), "rocketnet_reliability_t is int-sized" );
    int reliability_value = 0;
    memcpy( &reliability_value, &reliability, sizeof( reliability_value ) );

    uint8_t * pointer = rocketnet_message_client_start( client->connection, channel, reliability_value, max_bytes );

    // a start the connection's message memory cannot hold is refused and the connection goes on (m1.7); only a
    // region already exhausted by the receive side ends it (MESSAGE_MEMORY_EXHAUSTED, proofs/tla/ClientSession.tla MessageEnd)

    if ( !pointer )
    {
        rn_client_report_state( client );
    }

    return pointer;
}

// a finish with no start pending (a dropped start included) asserts in a
// debug build and returns 0 in a release build, counted nowhere; a refused
// bytes_written aborts the pending start (rn_message_object_finish)

uint32_t rocketnet_client_finish_message( struct rocketnet_client_t * client, int bytes_written )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return 0;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_finish_message" ) )
    {
        return 0;
    }

    if ( !client->connection )
    {
        rocketnet_assert( client->connection != NULL );
        return 0;
    }

    return rocketnet_message_client_finish( client->connection, bytes_written );
}

void rocketnet_client_abort_message( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_abort_message" ) )
    {
        return;
    }
    if ( !client->connection )
    {
        return;
    }

    rocketnet_message_client_abort( client->connection );
}

// the room query: rn_message_object_send_room shares start message's checks,
// its route and the region's allocation decision, so the answer is the
// start's. Pure; with no connection object there is nothing to send on

bool rocketnet_client_can_send_message( const struct rocketnet_client_t * client, int channel, enum rocketnet_reliability_t reliability, int max_bytes )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return false;
    }
    if ( !client->connection )
    {
        return false;
    }

    static_assert( sizeof( reliability ) == sizeof( int ), "rocketnet_reliability_t is int-sized" );
    int reliability_value = 0;
    memcpy( &reliability_value, &reliability, sizeof( reliability_value ) );

    return rn_message_object_send_room( &client->connection->object, 0, channel, reliability_value, max_bytes );
}

const struct rocketnet_message_batch_t * rocketnet_client_receive_messages( struct rocketnet_client_t * client )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return NULL;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_receive_messages" ) )
    {
        return NULL;
    }

    client->batch.num_messages = 0;
    if ( client->connection )
    {
        (void) rocketnet_message_client_receive_messages( client->connection, &client->batch );
    }

    return client->batch.num_messages > 0 ? &client->batch : NULL;
}

// a connection that ended at disconnect (or at the connect that retries a
// terminal state) keeps its recorded outcomes readable until the next update

int rocketnet_client_receipts( struct rocketnet_client_t * client, struct rocketnet_receipt_t * out, int capacity )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return 0;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_receipts" ) )
    {
        return 0;
    }

    // a NULL out with room to fill is misuse in every state, as the connection's own read counts it

    if ( capacity > 0 && !rocketnet_api_null_guard( out ) )
    {
        return 0;
    }

    struct rocketnet_message_client_t * connection = client->connection ? client->connection : ( client->receipts_retained ? client->retiring : NULL );
    if ( !connection )
    {
        return 0;
    }

    return rocketnet_message_client_receipts( connection, (struct rocketnet_message_receipt_t *) out, capacity );
}

// a negative rate is an invalid argument; 0 is the endpoint's default rate. A connection that is not
// CONNECTED has no budget to set (the config's rate is its starting rate)

static enum rocketnet_status_t rn_send_kbps_runtime( const char * endpoint, int kbps, int default_kbps, int32_t * resolved )
{
    if ( kbps < 0 )
    {
        rocketnet_error( "%s set_send_kbps refused: %d kbps is negative", endpoint, kbps );
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    // ROCKETNET_SEND_KBPS_UNLIMITED is no send budget: the message layer holds that as 0, which uncaps the connection

    *resolved = (int32_t) ( kbps == 0 ? default_kbps : ( kbps == ROCKETNET_SEND_KBPS_UNLIMITED ? 0 : kbps ) );

    return ROCKETNET_STATUS_OK;
}

enum rocketnet_status_t rocketnet_client_set_send_kbps( struct rocketnet_client_t * client, int kbps )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_set_send_kbps" ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    int32_t resolved = 0;
    const enum rocketnet_status_t range = rn_send_kbps_runtime( "client", kbps, ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS, &resolved );
    if ( range != ROCKETNET_STATUS_OK )
    {
        return range;
    }

    // not connected: nothing to set, a plain no-op

    if ( rn_client_state( client ) != ROCKETNET_CLIENT_STATE_CONNECTED )
    {
        return ROCKETNET_STATUS_OK;
    }

    return rocketnet_message_client_set_send_kbps( client->connection, resolved ) ? ROCKETNET_STATUS_OK : ROCKETNET_STATUS_INVALID_ARGUMENT;
}

static uint64_t rn_counter_sum( const struct rocketnet_counters_t * a, const struct rocketnet_counters_t * b, int counter )
{
    return ( a ? rocketnet_counter_value( a, counter ) : 0 ) + ( b ? rocketnet_counter_value( b, counter ) : 0 );
}

// One read of the connection's transport stats and counter blocks: every
// count of one read comes from the same moment.

static void rn_client_connection_counts( struct rocketnet_message_client_t * message_client, uint64_t counts[RN_CLIENT_COUNT], struct rocketnet_client_transport_stats_t * transport_stats )
{
    struct rocketnet_client_transport_t * transport = rocketnet_message_client_transport( message_client );
    const struct rocketnet_counters_t * transport_counters = rocketnet_client_transport_counters( transport );
    const struct rocketnet_counters_t * message_counters = rocketnet_message_client_counters( message_client );
    struct rocketnet_client_transport_stats_t stats;
    memset( &stats, 0, sizeof( stats ) );

    rocketnet_client_transport_stats( transport, &stats );

    counts[RN_CLIENT_PACKETS_SENT] = stats.packets_sent;
    counts[RN_CLIENT_PACKETS_RECEIVED] = stats.packets_received;
    counts[RN_CLIENT_BYTES_SENT] = stats.bytes_sent;
    counts[RN_CLIENT_BYTES_RECEIVED] = stats.bytes_received;
    counts[RN_CLIENT_PAYLOADS_RECEIVED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_CLIENT_PAYLOAD_DELIVERED );
    counts[RN_CLIENT_MESSAGES_RESENT] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RESENT );
    counts[RN_CLIENT_MESSAGES_DUPLICATE] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_DUPLICATE );
    counts[RN_CLIENT_RECEIPTS_ACKED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_ACKED );
    counts[RN_CLIENT_RECEIPTS_LOST] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_LOSS );
    counts[RN_CLIENT_RECEIPTS_DROPPED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_RING_FULL );
    counts[RN_CLIENT_BUDGET_DROPS] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_UNRELIABLE_OVER_BUDGET );
    counts[RN_CLIENT_NOT_CONNECTED_DROPS] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_SEND_NOT_CONNECTED );

    if ( transport_stats )
    {
        *transport_stats = stats;
    }
}

void rocketnet_client_set_ack_of_ack( struct rocketnet_client_t * client, bool enabled )
{
    if ( !rocketnet_api_null_guard( client ) || !rn_client_reentry_guard( client, "rocketnet_client_set_ack_of_ack" ) )
    {
        return;
    }

    client->ack_of_ack = enabled;
    if ( client->connection )
    {
        rocketnet_client_transport_set_ack_of_ack( rocketnet_message_client_transport( client->connection ), enabled );
    }
}

void rocketnet_client_set_short_messages( struct rocketnet_client_t * client, bool enabled )
{
    if ( !rocketnet_api_null_guard( client ) || !rn_client_reentry_guard( client, "rocketnet_client_set_short_messages" ) )
    {
        return;
    }

    client->short_messages = enabled;
    if ( client->connection )
    {
        rn_message_object_set_short_messages( &client->connection->object, enabled );
    }
}

void rocketnet_client_ack_stats( const struct rocketnet_client_t * client, struct rocketnet_ack_stats_t * stats )
{
    if ( !rocketnet_api_null_guard( stats ) )
    {
        return;
    }

    memset( stats, 0, sizeof( *stats ) );
    if ( !rocketnet_api_null_guard( client ) || rn_client_state( client ) != ROCKETNET_CLIENT_STATE_CONNECTED )
    {
        return;
    }

    rocketnet_client_transport_ack_stats( rocketnet_message_client_transport( client->connection ), stats );
    stats->messages_resent = client->connection->object.connections[0].ordered.builder.messages_resent;
}

void rocketnet_client_stats( const struct rocketnet_client_t * client, struct rocketnet_client_stats_t * stats )
{
    if ( !rocketnet_api_null_guard( stats ) )
    {
        return;
    }

    memset( stats, 0, sizeof( *stats ) );

    const bool null_client = !rocketnet_api_null_guard( client );

    stats->api_misuses = rocketnet_api_misuse_count();
    stats->thread_priority_refusals = rocketnet_get_thread_priority_refusals();

    if ( null_client )
    {
        return;
    }

    uint64_t counts[RN_CLIENT_COUNT];
    memset( counts, 0, sizeof( counts ) );

    // Session totals are only client->connection. Disconnect moves that
    // object to retiring and clears connection, and the client can already
    // be disconnected while retiring still exists. The retiring object's
    // packets, bytes and messages are not published. Not-connected drops
    // stay visible for the whole window, then move onto the handle when
    // retiring is destroyed.

    counts[RN_CLIENT_NOT_CONNECTED_DROPS] = client->lifetime[RN_CLIENT_NOT_CONNECTED_DROPS];

    if ( client->retiring )
    {
        uint64_t retiring_counts[RN_CLIENT_COUNT];
        rn_client_connection_counts( client->retiring, retiring_counts, NULL );

        counts[RN_CLIENT_NOT_CONNECTED_DROPS] += retiring_counts[RN_CLIENT_NOT_CONNECTED_DROPS];
    }

    if ( client->connection )
    {
        uint64_t connection[RN_CLIENT_COUNT];
        struct rocketnet_client_transport_stats_t transport_stats;
        rn_client_connection_counts( client->connection, connection, &transport_stats );

        for ( int i = 0; i < RN_CLIENT_COUNT; i++ )
        {
            counts[i] += connection[i];
        }

#if ROCKETNET_FIXED_POINT
        stats->rtt = transport_stats.rtt;
        stats->jitter = transport_stats.jitter;
        stats->packet_loss_percent_q16 = transport_stats.packet_loss_q16;
        stats->packets_sent_per_second_q16 = (rocketnet_fixed_t) transport_stats.packets_sent_per_second << ROCKETNET_FIXED_FRACTION_BITS;
        stats->packets_received_per_second_q16 = (rocketnet_fixed_t) transport_stats.packets_received_per_second << ROCKETNET_FIXED_FRACTION_BITS;
        stats->bandwidth_sent_kbps_q16 = transport_stats.bandwidth_sent_kbps_q16;
        stats->bandwidth_received_kbps_q16 = transport_stats.bandwidth_received_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
        stats->rtt_ms = (double) transport_stats.rtt;
        stats->jitter_ms = (double) transport_stats.jitter;
        stats->packet_loss_percent = (double) transport_stats.packet_loss;
        stats->packets_sent_per_second = transport_stats.packets_sent_per_second;
        stats->packets_received_per_second = transport_stats.packets_received_per_second;
        stats->bandwidth_sent_kbps = (double) transport_stats.bandwidth_sent_kbps;
        stats->bandwidth_received_kbps = (double) transport_stats.bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
    }

    stats->packets_sent = counts[RN_CLIENT_PACKETS_SENT];
    stats->packets_received = counts[RN_CLIENT_PACKETS_RECEIVED];
    stats->bytes_sent = counts[RN_CLIENT_BYTES_SENT];
    stats->bytes_received = counts[RN_CLIENT_BYTES_RECEIVED];
    stats->payloads_received = counts[RN_CLIENT_PAYLOADS_RECEIVED];
    stats->messages_resent = counts[RN_CLIENT_MESSAGES_RESENT];
    stats->messages_duplicated = counts[RN_CLIENT_MESSAGES_DUPLICATE];
    stats->receipts_acked = counts[RN_CLIENT_RECEIPTS_ACKED];
    stats->receipts_lost = counts[RN_CLIENT_RECEIPTS_LOST];
    stats->receipts_dropped = counts[RN_CLIENT_RECEIPTS_DROPPED];
    stats->messages_dropped_over_budget = counts[RN_CLIENT_BUDGET_DROPS];
    stats->messages_dropped_not_connected = counts[RN_CLIENT_NOT_CONNECTED_DROPS];
}

// ---------------------------------------------------------------
//                              server
// ---------------------------------------------------------------

// The public server is a lifecycle object (proofs/tla/ServerSession.tla): create
// validates the config and makes the one memory block, binding nothing;
// rocketnet_server_start creates the running server -- a message server over
// its own server transport, bound at the address -- in that block;
// rocketnet_server_stop disconnects every client (the redundant disconnect
// packets, then the per-slot connection reset of
// sdk/rocketnet_connection_reset.h, the model's EndSlot) and releases the
// transport, leaving the server stopped and able to start again. The server's
// counters are kept across starts.

struct rocketnet_server_t
{
    void * context;
    char address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    struct rocketnet_server_transport_config_t transport;   // holds the secret key: wiped at destroy; resolved once at create
    struct rocketnet_message_config_t message;
    uint32_t kbps;
    bool ack_of_ack;                                    // retained between server runs
    bool short_messages;                                // likewise
    int takeover_milliseconds;                          // likewise, 0 for off
    rocketnet_parallel_for_function_t parallel_for;            // retained between server runs
    void * parallel_for_context;
    uint32_t one_thread_a_client;                           // 1: an earlier run's check was armed (main thread only); each start arms the new transport's check
    uint64_t memory_budget_bytes;                           // ROCKETNET_SERVER_MEMORY_BUDGET_BYTES as create read it; 0 is none
    int max_clients;
    int owns_block;
    uint8_t * block;
    uint64_t block_bytes;
    struct rocketnet_message_server_t * retiring;           // retained until stop completion
    std::atomic<struct rocketnet_message_server_t *> running;   // NULL while stopped; the calls game threads make load it once, before their check (rn_server_sending)
    struct rocketnet_server_transport_t * failed_start;     // a failed start's transport whose worker had not exited, NULL otherwise
    uint64_t lifetime[RN_SERVER_COUNT];                     // the counts of every earlier run
    uint64_t connection_id_base;                            // the connection ids every earlier run handed out
    struct rocketnet_message_batch_t batch;                 // the one receive batch across every client (in the create-time block)
};

static const uint64_t rn_server_header_bytes = rn_round_up_alignment( sizeof( struct rocketnet_server_t ) );

static inline struct rocketnet_message_server_t * rn_server( const struct rocketnet_server_t * server )
{
    return server->running.load( std::memory_order_relaxed );     // the main thread's: it alone stores it
}

static inline struct rocketnet_server_transport_t * rn_server_transport( const struct rocketnet_server_t * server )
{
    struct rocketnet_message_server_t * running = rn_server( server );
    return running ? rocketnet_message_server_transport( running ) : NULL;
}

// The calls a game thread may make while the main thread makes another (the
// three sends and update_client; finish_message and abort_message, which count
// as a main thread call only once they have found their message; and the
// unchecked room query) read the running server once, here, and use that
// copy, so a stop on the main thread at the same time races no read of the
// server's. That stop is a rule broken: the check of the call they go on to
// make refuses it when the two meet; a stop that runs whole before that check
// is not seen, and leaves the copy alive, retiring, until the next start or
// destroy (rn_server_finish_stop never publishes it again).

static inline struct rocketnet_message_server_t * rn_server_sending( const struct rocketnet_server_t * server )
{
    return server->running.load( std::memory_order_acquire );
}

struct rocketnet_message_server_t * rocketnet_server_message_server( struct rocketnet_server_t * server )
{
    struct rocketnet_message_server_t * running = server ? rn_server( server ) : NULL;
    return server ? ( running ? running : server->retiring ) : NULL;
}

#if ROCKETNET_DEV
bool rocketnet_server_served_address( const struct rocketnet_server_t * server, int family, char * address, size_t address_bytes )
{
    if ( !rocketnet_api_null_guard( server ) || !rocketnet_api_null_guard( address ) || address_bytes == 0 )
    {
        return false;
    }
    address[0] = '\0';

    const char * served[2] = { server->address, server->transport.second_public_address };

    for ( int i = 0; i < 2; i++ )
    {
        struct rocketnet_address_t parsed;
        if ( served[i][0] != '\0' && rocketnet_address_parse( &parsed, served[i] ) && parsed.type == family )
        {
            const size_t length = strlen( served[i] );
            if ( length + 1 > address_bytes )
            {
                rocketnet_error( "served address refused: the buffer is %d bytes, the address needs %d", (int) address_bytes, (int) ( length + 1 ) );
                return false;
            }

            memcpy( address, served[i], length + 1 );
            return true;
        }
    }

    return false;
}

struct rocketnet_server_t * rocketnet_server_adopt( void * context, struct rocketnet_message_server_t * running )
{
    if ( !rocketnet_api_null_guard( running ) )
    {
        return NULL;
    }

    struct rocketnet_server_t * server = (struct rocketnet_server_t *) rocketnet_malloc( context, sizeof( struct rocketnet_server_t ) );
    if ( !server )
    {
        return NULL;
    }

    memset( (void *) server, 0, sizeof( *server ) );
    server->context = context;
    rocketnet_server_transport_default_config( &server->transport );

    rocketnet_message_default_config( &server->message );

    server->max_clients = ( (const struct rn_message_object_t *) running )->num_connections;
    server->owns_block = 1;
    server->running = running;
    return server;
}
#endif // #if ROCKETNET_DEV

// A destination id with ROCKETNET_FLOW_ID_BIT set is a flow id: reserved,
// refused and counted until flows exist (ROCKETNET_STATUS_FLOW_ID_RESERVED).

static bool rn_server_destination_refused( uint64_t destination_id )
{
    if ( ( destination_id & ROCKETNET_FLOW_ID_BIT ) == 0 )
    {
        return false;
    }

    rocketnet_api_misuse_record();

    rocketnet_error( "server send refused: %s (destination id has the flow bit set)", rocketnet_status_name( ROCKETNET_STATUS_FLOW_ID_RESERVED ) );

    return true;
}

// a slot index for a client index: in range of max_clients while running

static bool rn_server_slot( const struct rocketnet_server_t * server, int client_index, int * slot )
{
    // an index outside the config's slots is the caller's error, counted;
    // a stopped server's slots are valid indexes that read empty

    if ( client_index < 0 || client_index >= server->max_clients )
    {
        rocketnet_api_misuse_record();

        rocketnet_error( "server call refused: client index %d is outside 0 .. %d", client_index, server->max_clients - 1 );
        return false;
    }

    if ( !server->running )
    {
        return false;
    }

    *slot = client_index;

    return true;
}

static void rn_server_config_from_transport_current( struct rocketnet_server_config_t * config, const struct rocketnet_server_transport_config_t * transport )
{
    memset( config, 0, sizeof( *config ) );
    config->config_bytes = sizeof( *config );
    config->protocol_id = transport->protocol_id;
    config->max_clients = transport->max_clients;
    memcpy( config->packet_filter, transport->packet_filter, sizeof( config->packet_filter ) );
    memcpy( config->server_key, transport->server_key, sizeof( config->server_key ) );
    config->num_xdp_threads = transport->num_xdp_threads;
    config->num_os_cpus = transport->num_os_cpus;
    config->num_gso_workers = transport->num_gso_workers;
    config->num_io_uring_workers = transport->num_io_uring_workers;
    config->num_rio_lanes = transport->num_rio_lanes;
    config->num_iocp_completion_workers = transport->num_iocp_completion_workers;
    config->num_iocp_send_threads = transport->num_iocp_send_threads;
    config->num_msgx_transmit_workers = transport->num_msgx_transmit_workers;
    config->gso_reserve_cpu_0 = transport->gso_reserve_cpu_0;
    config->io_uring_reserve_cpu_0 = transport->io_uring_reserve_cpu_0;
    config->portable_reserve_cpu_0 = transport->portable_reserve_cpu_0;
#if ROCKETNET_FIXED_POINT
    config->payload_ring_packets = transport->payload_ring_packets;
#endif // #if ROCKETNET_FIXED_POINT
    config->max_timeout_seconds = transport->max_timeout_seconds;
    config->handshake_deadline_seconds = transport->handshake_deadline_seconds;
    config->disconnect_packets_per_update = transport->disconnect_packets_per_update;
    config->handshakes_per_update = transport->handshakes_per_update;
    config->loopback_hub = transport->loopback_hub;
    config->token_epoch_unix_seconds = transport->token_epoch_unix_seconds;
    memcpy( config->link_mtus, transport->link_mtus, sizeof( config->link_mtus ) );
    config->num_link_mtus = transport->num_link_mtus;
    config->transport = NULL;
    config->per_client_send_kbps = ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS;

    struct rocketnet_message_config_t message;
    rocketnet_message_default_config( &message );
#define RN_COPY( name ) config->name = message.name;
    RN_PUBLIC_MESSAGE_FIELDS( RN_COPY )
#undef RN_COPY
}

static void rn_server_default_config_current( struct rocketnet_server_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return;
    }

    struct rocketnet_server_transport_config_t transport;
    rocketnet_server_transport_default_config_current( &transport );

    rn_server_config_from_transport_current( config, &transport );

    sodium_memzero( &transport, sizeof( transport ) );
}

enum rocketnet_status_t rocketnet_server_default_config_internal( struct rocketnet_server_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    size_t use = 0;
    const enum rocketnet_status_t status = rn_public_config_bytes( "server", config->config_bytes, sizeof( struct rocketnet_server_config_t ), rn_server_config_field_ends, sizeof( rn_server_config_field_ends ) / sizeof( rn_server_config_field_ends[0] ), &use );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    struct rocketnet_server_config_t defaults;
    rn_server_default_config_current( &defaults );

    rn_public_config_copy( config, &defaults, use );

    return ROCKETNET_STATUS_OK;
}

// the light-client profile (sdk/rocketnet.h): the defaults, then the light
// geometry inside the caller's config_bytes

enum rocketnet_status_t rocketnet_server_light_config_internal( struct rocketnet_server_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    const enum rocketnet_status_t status = rocketnet_server_default_config_internal( config );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    const size_t use = config->config_bytes < sizeof( *config ) ? config->config_bytes : sizeof( *config );
#define RN_LIGHT_SET( field, value ) do { if ( offsetof( struct rocketnet_server_config_t, field ) + sizeof( config->field ) <= use ) { config->field = ( value ); } } while ( 0 )

    // Workload: one 1500-byte MTU each way every 100 ms.
    // 10 * 1500 * 8 = 120000 bits/s, about 120 kbps. Sized to hold the default 10 s
    // connection timeout of sends, so 10 s * 10 messages/s = 100 messages.
    // A message at the 1415-byte ceiling can take ceil(1415 / 1152) = 2
    // window numbers, so 200 numbers. Validation refuses values below its
    // minimums; it never clamps. These assignments stay inside those ranges.

    RN_LIGHT_SET( per_client_send_kbps, 256 );                                   // 256 / 120 = 2.13, at least 2x the 120 kbps wire rate
    RN_LIGHT_SET( num_channels, ROCKETNET_LIGHT_NUM_CHANNELS );                  // one channel per reliability mode (fewer in a build of fewer); one 10 Hz update uses one mode
    RN_LIGHT_SET( reliable_messages_in_flight, 256 );                            // 200 numbers, next power of two; minimum is 64
    RN_LIGHT_SET( receive_message_buffer_bytes, 142400 );                        // 100 * 1424; 1415 rounds up to a 16-byte ring placement
    RN_LIGHT_SET( max_message_bytes, ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 );   // 1415 bytes, the payload ceiling minus the form byte; packets_per_update sends one of these
    RN_LIGHT_SET( send_message_buffer_bytes, 141500 );                           // 100 * 1415 bytes over the 10 s timeout
    RN_LIGHT_SET( send_queue_messages, 128 );                                    // 100 messages in 10 s, rounded up; minimum is 16
    RN_LIGHT_SET( packets_in_flight, 256 );                                      // 200 packets in 10 s (2 per ceiling message), rounded up; at least the window
    RN_LIGHT_SET( packets_per_update, 4 );                                       // one data packet, plus the second chunk and an acknowledgement
    RN_LIGHT_SET( unreliable_messages_per_update, 4 );                           // one message per update, with room for a short burst
    RN_LIGHT_SET( sequenced_messages_held, 100 );                                // 10 messages/s * 10 s
    RN_LIGHT_SET( max_message_receipts, 128 );                                   // 100 receipts in 10 s, rounded up; minimum is 16
#undef RN_LIGHT_SET
    return ROCKETNET_STATUS_OK;
}

static enum rocketnet_status_t rn_server_config_read( rocketnet_server_config_t * current,
                                                      const rocketnet_server_config_t * config,
                                                      const rocketnet_server_config_t ** read )
{
    *read = NULL;

    if ( !config )
    {
        return ROCKETNET_STATUS_OK;
    }

    size_t use = 0;
    const enum rocketnet_status_t status = rn_public_config_bytes( "server", config->config_bytes, sizeof( *current ), rn_server_config_field_ends, sizeof( rn_server_config_field_ends ) / sizeof( rn_server_config_field_ends[0] ), &use );
    if ( status != ROCKETNET_STATUS_OK )
    {
        return status;
    }

    rn_server_default_config_current( current );

    rn_public_config_copy( current, config, use );

    *read = current;

    return ROCKETNET_STATUS_OK;
}

// The one validation behind create: the transport table's
// ranges, the public link simulator's posture and the transport list's parse,
// each the check start runs on the same values
// (rocketnet_server_transport_create_impl),
// then the message config's rules. The keys are not checked here; start
// refuses a config with none. Each refusal logs the rule it broke.

static enum rocketnet_status_t rn_server_config_valid( const struct rocketnet_server_transport_config_t * transport, const struct rocketnet_message_config_t * message )
{
    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_server_transport_config_fields( &num_fields );
    if ( !rocketnet_config_validate( "server", transport, fields, num_fields ) )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }
    if ( !rocketnet_config_validate_public_link_simulator( "server", transport, fields, num_fields, rocketnet_public_link_simulator_development() ) )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }
    if ( rocketnet_config_packet_filter_refused( "server", transport->packet_filter ) )
    {
        return ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION;
    }

    const int link_mtus = rocketnet_config_link_mtus_status( "server", transport->link_mtus, transport->num_link_mtus );
    if ( link_mtus != ROCKETNET_STATUS_OK )
    {
        return (enum rocketnet_status_t) link_mtus;
    }

    // the list is the resolved one (rn_server_split applied its override), the one start tries

    int num_available = 0;
    const int * available = rocketnet_server_transport_io_availability( &num_available );
    struct rocketnet_transport_order_t transport_order;
    if ( !rocketnet_transport_order_parse( transport->transport, available, num_available, &transport_order ) )
    {
        return ROCKETNET_STATUS_INVALID_TRANSPORT_LIST;
    }

    const enum rocketnet_status_t hub = rn_loopback_hub_valid( "server", transport_order, transport->loopback_hub );
    if ( hub != ROCKETNET_STATUS_OK )
    {
        return hub;
    }

    if ( rocketnet_message_validate_config( message ) == 0 )
    {
        return ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    }

    // the message config's fragments at the list's smallest packet size, a
    // check of the two together (the default list never refuses here)

    return (enum rocketnet_status_t) rocketnet_config_link_mtus_message_status( "server", transport->link_mtus, transport->num_link_mtus, message );
}

static size_t rn_server_required_memory_current( const struct rocketnet_server_config_t * config )

{
    struct rocketnet_server_transport_config_t transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;
    if ( !rn_server_split( config, true, &transport, &message, &kbps ) )
    {
        sodium_memzero( &transport, sizeof( transport ) );
        return 0;
    }

    if ( rn_server_config_valid( &transport, &message ) != ROCKETNET_STATUS_OK )
    {
        sodium_memzero( &transport, sizeof( transport ) );
        return 0;
    }

    const uint64_t running_bytes = rocketnet_message_server_required_memory( &transport, &message, 0 );

    // the peak over the lifecycle: create's one block as the allocator sees
    // it, plus the transport start creates for the candidate it grants; stop
    // retires it and the next start frees it before it creates the next, so
    // a restart takes the same bytes again; then the slack

    bool unplannable = false;
    const uint64_t transport_bytes = rocketnet_server_transport_order_allocator_bytes( &transport, &unplannable );

    sodium_memzero( &transport, sizeof( transport ) );

    // no candidate in the list plans (a count below 1, iocp send threads
    // past the send lanes): start would refuse every one, so
    // the config has no size to give and this call answers 0, never the
    // size without the transport
    if ( running_bytes == 0 || unplannable )
    {
        return 0;
    }

    uint64_t total = rn_server_header_bytes + running_bytes;
    if ( !rocketnet_memory_add( total, 1, rocketnet_allocation_overhead() ) || !rocketnet_memory_add( total, 1, transport_bytes ) ||
         !rocketnet_memory_add( total, 1, rn_required_memory_slack_bytes ) )
    {
        return 0;
    }

    return total > (uint64_t) SIZE_MAX ? 0 : (size_t) total;
}

size_t rocketnet_server_required_memory( const struct rocketnet_server_config_t * config )
{
    struct rocketnet_server_config_t current;
    const struct rocketnet_server_config_t * read = NULL;
    size_t result = 0;

    if ( rn_server_config_read( &current, config, &read ) == ROCKETNET_STATUS_OK )
    {
        result = rn_server_required_memory_current( read );
    }

    sodium_memzero( &current, sizeof( current ) );

    return result;
}

// The addresses a server serves: create's IPv4 and IPv6 arguments, each
// overridden by ROCKETNET_SERVER_IPV4_ADDRESS or ROCKETNET_SERVER_IPV6_ADDRESS
// when that is set, for every server created. Either may be NULL, not both;
// each must parse as its own family. The first served address is the one the
// transport binds; with both, the IPv6 one is the second family on the same
// port, so two different ports are refused here rather than at start.

static enum rocketnet_status_t rn_server_addresses( const char * ipv4_address, const char * ipv6_address,
                                                    char * primary, size_t primary_bytes, char * second, size_t second_bytes )
{
    char ipv4_env[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char ipv6_env[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    const int ipv4_found = rocketnet_platform_getenv( "ROCKETNET_SERVER_IPV4_ADDRESS", ipv4_env, sizeof( ipv4_env ) );
    const int ipv6_found = rocketnet_platform_getenv( "ROCKETNET_SERVER_IPV6_ADDRESS", ipv6_env, sizeof( ipv6_env ) );
    if ( ipv4_found < 0 || ipv6_found < 0 )
    {
        rocketnet_error( "server create refused: ROCKETNET_SERVER_IPV%s_ADDRESS is too long", ipv4_found < 0 ? "4" : "6" );
        return ROCKETNET_STATUS_CONFIG_ENV_INVALID;
    }

    if ( ipv4_found == 1 && ipv4_env[0] == '\0' )
    {
        rocketnet_info( "server config ignores empty ROCKETNET_SERVER_IPV4_ADDRESS (set a value, or unset the variable)" );
    }
    if ( ipv6_found == 1 && ipv6_env[0] == '\0' )
    {
        rocketnet_info( "server config ignores empty ROCKETNET_SERVER_IPV6_ADDRESS (set a value, or unset the variable)" );
    }

    if ( ipv4_found == 1 && ipv4_env[0] != '\0' )
    {
        rocketnet_info( "server config override ROCKETNET_SERVER_IPV4_ADDRESS=%s (displaces %s)", ipv4_env, ipv4_address ? ipv4_address : "none" );

        ipv4_address = ipv4_env;
    }

    if ( ipv6_found == 1 && ipv6_env[0] != '\0' )
    {
        rocketnet_info( "server config override ROCKETNET_SERVER_IPV6_ADDRESS=%s (displaces %s)", ipv6_env, ipv6_address ? ipv6_address : "none" );

        ipv6_address = ipv6_env;
    }

    if ( !ipv4_address && !ipv6_address )
    {
        rocketnet_api_misuse_record();

        rocketnet_error( "server create refused: no address; pass an IPv4 address, an IPv6 address, or both" );
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    const char * addresses[2] = { ipv4_address, ipv6_address };
    const int families[2] = { ROCKETNET_ADDRESS_IPV4, ROCKETNET_ADDRESS_IPV6 };
    struct rocketnet_address_t parsed[2];
    memset( parsed, 0, sizeof( parsed ) );

    for ( int i = 0; i < 2; i++ )
    {
        if ( !addresses[i] )
        {
            continue;
        }

        if ( memchr( addresses[i], '\0', ROCKETNET_MAX_ADDRESS_STRING_BYTES ) == NULL || !rocketnet_address_parse( &parsed[i], addresses[i] ) || parsed[i].type != families[i] )
        {
            rocketnet_error( "server create refused: the %s address does not parse as one", i == 0 ? "IPv4" : "IPv6" );
            return ROCKETNET_STATUS_INVALID_ADDRESS;
        }

        // an IPv4-mapped address (::ffff:a.b.c.d) is an IPv4 client's address
        // as a dual-stack socket reports it, never a served IPv6 address: no
        // handshake could reach it (the bind-address rule, rocketnet.h)
        if ( i == 1 && rocketnet_address_is_ipv4_in_ipv6( &parsed[i] ) )
        {
            rocketnet_error( "server create refused: the IPv6 address %s is IPv4-mapped; pass the IPv4 address instead", addresses[i] );
            return ROCKETNET_STATUS_INVALID_ADDRESS;
        }
    }

    if ( ipv4_address && ipv6_address && parsed[0].port != parsed[1].port )
    {
        rocketnet_error( "server create refused: the IPv4 port %d and the IPv6 port %d differ; with both, the two share one port", (int) parsed[0].port, (int) parsed[1].port );
        return ROCKETNET_STATUS_INVALID_ADDRESS;
    }

    const char * first = ipv4_address ? ipv4_address : ipv6_address;
    const char * other = ipv4_address && ipv6_address ? ipv6_address : "";
    rocketnet_copy_string( primary, first, primary_bytes );
    rocketnet_copy_string( second, other, second_bytes );

    return ROCKETNET_STATUS_OK;
}

// proofs/tla/ServerSession.tla Create: STOPPED, no transport bound, the one memory
// block made.

static struct rocketnet_server_t * rn_server_create_current( void * context, const char * ipv4_address, const char * ipv6_address, const struct rocketnet_server_config_t * config, void * memory, size_t memory_bytes, enum rocketnet_status_t * status )
{
    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    // the lifecycle state is read once here, before any allocation; a create
    // before rocketnet_init is refused, logged and counted, as the transport
    // create refuses it at start (rocketnet_server_transport_create_impl)

    if ( !rocketnet_library_initialized() )
    {
        rocketnet_error( "rocketnet_server_create: rocketnet_init must be called first" );

        rocketnet_api_misuse_record();

        if ( status )
        {
            *status = ROCKETNET_STATUS_NOT_INITIALIZED;
        }

        return NULL;
    }

    char address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    char second_address[ROCKETNET_MAX_ADDRESS_STRING_BYTES];
    const enum rocketnet_status_t address_status = rn_server_addresses( ipv4_address, ipv6_address, address, sizeof( address ), second_address, sizeof( second_address ) );
    if ( address_status != ROCKETNET_STATUS_OK )
    {
        if ( status )
        {
            *status = address_status;
        }

        return NULL;
    }

    struct rocketnet_server_transport_config_t transport;
    struct rocketnet_message_config_t message;
    uint32_t kbps = 0;
    uint64_t memory_budget = 0;
    enum rocketnet_status_t failure = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
    // the families create serves, for the bind environment's rule
    // (rocketnet_server_transport_ignore_ambient_bind)
    int served = 0;
    struct rocketnet_address_t served_address;
    if ( rocketnet_address_parse( &served_address, address ) )
    {
        served |= served_address.type == ROCKETNET_ADDRESS_IPV4 ? RN_SERVES_IPV4 : RN_SERVES_IPV6;
    }
    if ( second_address[0] != '\0' && rocketnet_address_parse( &served_address, second_address ) )
    {
        served |= served_address.type == ROCKETNET_ADDRESS_IPV4 ? RN_SERVES_IPV4 : RN_SERVES_IPV6;
    }

    if ( !rn_server_split( config, true, &transport, &message, &kbps, &failure, &memory_budget, served ) )
    {
        sodium_memzero( &transport, sizeof( transport ) );

        if ( status )
        {
            *status = failure;
        }

        return NULL;
    }

    rocketnet_copy_string( transport.second_public_address, second_address, sizeof( transport.second_public_address ) );

    const enum rocketnet_status_t valid = rn_server_config_valid( &transport, &message );
    if ( valid != ROCKETNET_STATUS_OK )
    {
        sodium_memzero( &transport, sizeof( transport ) );

        if ( status )
        {
            *status = valid;
        }

        return NULL;
    }

    const uint64_t running_bytes = rocketnet_message_server_required_memory( &transport, &message, 0 );
    if ( running_bytes == 0 )
    {
        sodium_memzero( &transport, sizeof( transport ) );

        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }

        return NULL;
    }

    const uint64_t total = rn_server_header_bytes + running_bytes;
    uint8_t * base = (uint8_t *) memory;
    if ( base )
    {
        if ( memory_bytes < total || ( (uintptr_t) base % ROCKETNET_ALLOCATION_ALIGNMENT ) != 0 )
        {
            rocketnet_error( "server create refused: the memory block is short or not %d-aligned", ROCKETNET_ALLOCATION_ALIGNMENT );

            sodium_memzero( &transport, sizeof( transport ) );

            if ( status )
            {
                *status = ROCKETNET_STATUS_INVALID_ARGUMENT;
            }

            return NULL;
        }
    }
    else
    {
        // a plan past what size_t holds (a 32-bit build) is refused as a
        // failed allocation, never cast down to a smaller block
        base = total > (uint64_t) SIZE_MAX ? NULL : (uint8_t *) rocketnet_malloc( context, (size_t) total );
        if ( !base )
        {
            sodium_memzero( &transport, sizeof( transport ) );

            rocketnet_error( "server create refused: %llu bytes", (unsigned long long) total );

            if ( status )
            {
                *status = ROCKETNET_STATUS_OUT_OF_MEMORY;
            }

            return NULL;
        }
    }

    struct rocketnet_server_t * server = (struct rocketnet_server_t *) base;
    memset( (void *) server, 0, offsetof( struct rocketnet_server_t, batch ) );
    server->batch.num_messages = 0;
    server->context = context;

    {
        // server is zeroed above, so the copy stays NUL-terminated
        const size_t address_length = strlen( address );
        const size_t address_capacity = sizeof( server->address ) - 1;
        memcpy( server->address, address, address_length < address_capacity ? address_length : address_capacity );
    }

    server->transport = transport;
    server->message = message;
    server->kbps = kbps;
    server->ack_of_ack = true;
    server->takeover_milliseconds = 0;
    server->parallel_for = NULL;
    server->parallel_for_context = NULL;
    server->memory_budget_bytes = memory_budget;
    server->max_clients = transport.max_clients;
    server->owns_block = memory ? 0 : 1;
    server->block = base + rn_server_header_bytes;
    server->block_bytes = running_bytes;

    sodium_memzero( &transport, sizeof( transport ) );

    return server;
}

struct rocketnet_server_t * rocketnet_server_create( void * context, const char * ipv4_address, const char * ipv6_address, const struct rocketnet_server_config_t * config, enum rocketnet_status_t * status )
{
    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    struct rocketnet_server_config_t current;
    const struct rocketnet_server_config_t * read = NULL;
    const enum rocketnet_status_t read_status = rn_server_config_read( &current, config, &read );
    if ( read_status != ROCKETNET_STATUS_OK )
    {
        sodium_memzero( &current, sizeof( current ) );

        if ( status )
        {
            *status = read_status;
        }

        return NULL;
    }

    struct rocketnet_server_t * result = rn_server_create_current( context, ipv4_address, ipv6_address, read, NULL, 0, status );

    sodium_memzero( &current, sizeof( current ) );

    return result;
}

static void rn_server_finish_stop( struct rocketnet_server_t * server );
static void rn_server_arm_one_thread_a_client( struct rocketnet_message_server_t * running );
static struct rocketnet_fill_phase_t * rn_server_fill_phase( struct rocketnet_message_server_t * running );

// proofs/tla/ServerSession.tla Start: from STOPPED only, a new message server and
// server transport in the block (a fresh used-token history, every slot's
// reason NONE); a running server is refused. The new transport's thread
// check starts not armed; a server whose game has opted in to game threads
// (rocketnet_server_t in sdk/rocketnet.h: the check runs from the server's
// first call that opts in) arms it here, so a stop and a start never leave
// it off.

enum rocketnet_status_t rocketnet_server_start( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    // a stopping run, or a failed start's transport whose worker had not
    // exited (proofs/tla/ServerSession.tla StartFailsKept): refused until it
    // has, then finished, which frees that transport

    if ( server->retiring || server->failed_start )
    {
        if ( !rocketnet_server_stopped( server ) )
        {
            return ROCKETNET_STATUS_SERVER_NOT_STOPPED;
        }

        rn_server_finish_stop( server );
    }

    if ( server->running )
    {
        rocketnet_api_misuse_record();

        rocketnet_error( "server start refused: the server is already running" );
        return ROCKETNET_STATUS_SERVER_NOT_STOPPED;
    }

    // proofs/tla/ServerSession.tla StartFailsKept: a create that fails after
    // its transport's worker started, and cannot wait that worker out, hands
    // the transport to failed_start rather than free it under the worker;
    // the server is then stopping until the worker exits

    int status = ROCKETNET_STATUS_OK;
    server->running = rocketnet_message_server_create_resolved( server->context, server->address, &server->transport, &server->message,
                                                                server->block, server->block_bytes, server->kbps, &status, server->message.server_send_kbps <= 0,
                                                                server->memory_budget_bytes, &server->failed_start );
    if ( server->running )
    {
        rocketnet_server_transport_set_ack_of_ack( rn_server_transport( server ), server->ack_of_ack );
        rn_message_object_set_short_messages( &rn_server( server )->object, server->short_messages );
        rocketnet_server_transport_set_takeover( rn_server_transport( server ), server->takeover_milliseconds );
        rocketnet_server_transport_set_parallel_for( rn_server_transport( server ), server->parallel_for, server->parallel_for_context );
        if ( server->one_thread_a_client )
        {
            rn_server_arm_one_thread_a_client( rn_server( server ) );
        }
        return ROCKETNET_STATUS_OK;
    }

    return status == ROCKETNET_STATUS_OK ? ROCKETNET_STATUS_INVALID_ARGUMENT : (enum rocketnet_status_t) status;
}

static void rn_server_running_counts( const struct rocketnet_server_t * server, uint64_t counts[RN_SERVER_COUNT], struct rocketnet_server_transport_stats_t * transport_stats );

// Every slot as rocketnet_server_disconnect_client ends one: a slot the
// message layer holds CONNECTED is kicked (rn_message_object_kick), which
// cancels its open in-place start,
// marks it KICKED with reason SERVER_DISCONNECTED and disconnects it at the
// transport through the link; a slot the transport holds connected that the message layer has
// not yet observed is disconnected at the transport (proofs/tla/RNSlots.tla
// PublicDisconnect). The whole loop is one step: every connected slot ends in
// this same call, and a slot still in the handshake is left as it is
// (proofs/tla/ServerSession.tla DisconnectAll).

void rocketnet_server_disconnect_all_clients( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    // the running server read once, and that copy used throughout

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return;
    }
    struct rocketnet_server_transport_t * transport = rocketnet_message_server_transport( running );

    // one main-thread operation, checked whole before any client is touched:
    // the kicks and the transport disconnects inside are its own work
    // (sdk/rocketnet_fill_phase.h). A stop on another thread that ran whole
    // between the read and this check left nothing to disconnect.

    rocketnet_fill_phase_main_scope_t phase( rocketnet_server_transport_fill_phase( transport ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    for ( int i = 0; i < server->max_clients; i++ )
    {
        rn_message_object_kick( &running->object, i, ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED );

        if ( rocketnet_server_transport_is_client_connected( transport, i ) )
        {
            rocketnet_server_transport_disconnect_client( transport, i );
        }
    }
}

// proofs/tla/ServerSession.tla Stop, proofs/tla/ServerStopSpread.tla Stop and
// proofs/tla/RNDisconnectBurstRing.tla Stop: one call, every connected slot
// disconnected at the transport and kicked, its burst waiting in the
// disconnect ring, the transport STOPPING, and the server no longer running
// on return. The bursts leave across the stop steps, as much as the transport
// has room for each step, before its I/O stops; rocketnet_server_stopped is each later step.

void rocketnet_server_stop( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    // the running server read once, and that copy used throughout

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return;
    }

    // a running server always holds a server transport: start creates the
    // message server over one, and so does every development adopter

    struct rocketnet_server_transport_t * transport = rocketnet_message_server_transport( running );
    rocketnet_assert( transport );

    // one main-thread operation, checked whole before anything stops: the
    // shutdown disconnects, the kicks and the transport stop inside are its
    // own work (sdk/rocketnet_fill_phase.h). A refused stop leaves the server
    // running.

    rocketnet_fill_phase_main_scope_t phase( rocketnet_server_transport_fill_phase( transport ) );
    if ( !phase.entered )
    {
        return;
    }

    // a stop on another thread that ran whole between the read and this check
    // left this one nothing to do: the copy is retiring, kept by the server
    // until the next start or destroy

    if ( rn_server( server ) != running )
    {
        return;
    }

    for ( int i = 0; i < server->max_clients; i++ )
    {
        // Disconnect the transport first, its burst appended to the
        // disconnect ring. The message kick's regular link callback then
        // finds a free slot.
        if ( rocketnet_server_transport_is_client_connected( transport, i ) )
        {
            rocketnet_server_transport_disconnect_client_shutdown( transport, i );
        }

        rn_message_object_kick( &running->object, i, ROCKETNET_DISCONNECT_REASON_NONE );
    }

    server->retiring = running;
    server->running = NULL;

    rocketnet_server_transport_stop( transport );
}

// proofs/tla/ServerSession.tla StopCompletes: a stopping server reports stopped only
// once its retiring transport's workers have exited and it stores STOPPED.
// While disconnect bursts wait, the transport's stopped is the next stop step
// (proofs/tla/ServerStopSpread.tla SealOne, Flush and RequestIoStop).

bool rocketnet_server_stopped( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) || server->running )
    {
        return false;
    }

    // a failed start's transport is stopping until its worker exits
    // (proofs/tla/ServerSession.tla StartFailsKept, then StopCompletes)
    if ( server->failed_start && !rocketnet_server_transport_failed_create_stopped( server->failed_start ) )
    {
        return false;
    }

    struct rocketnet_server_transport_t * transport = server->retiring ? rocketnet_message_server_transport( server->retiring ) : NULL;
    return !transport || rocketnet_server_transport_stopped( transport );
}

static void rn_server_finish_stop( struct rocketnet_server_t * server )
{
    // a failed start's transport, its worker exited: freed before the next
    // start or the destroy (it never coexists with a retiring run;
    // proofs/tla/RNCreateUnwind.tla RetainedFrees)
    if ( server->failed_start )
    {
        rocketnet_assert( rocketnet_server_stopped( server ) );
        rocketnet_server_transport_destroy( server->failed_start );
        server->failed_start = NULL;
    }

    if ( !server->retiring )
    {
        return;
    }

    rocketnet_assert( rocketnet_server_stopped( server ) );

    // the retiring server, never published as running again: a game call's
    // copy of running (rn_server_sending) never finds one being destroyed
    struct rocketnet_message_server_t * retiring = server->retiring;

    uint64_t counts[RN_SERVER_COUNT];
    rn_server_running_counts( server, counts, NULL );     // running is NULL: it reads the retiring server

    for ( int i = 0; i < RN_SERVER_COUNT; i++ )
    {
        server->lifetime[i] += counts[i];
    }

    // proofs/tla/ServerSession.tla Start: the next run's transport numbers its
    // connections from 1 again, so the public id adds every earlier run's count
    // (ConnIdNeverRepeats)
    server->connection_id_base += rocketnet_server_transport_connections_assigned( rocketnet_message_server_transport( retiring ) );

    // the thread check's latch outlives the transport: a check armed in this
    // run arms the next start's (read here, on the main thread, so the calls
    // that arm it write nothing of the server's)

    struct rocketnet_fill_phase_t * phase = rocketnet_server_transport_fill_phase( rocketnet_message_server_transport( retiring ) );
    if ( phase && rocketnet_fill_phase_armed( phase ) )
    {
        server->one_thread_a_client = 1;
    }

    // no per-slot reset: the object goes, and the next start creates every slot fresh in the same block

    server->retiring = NULL;
    rocketnet_message_server_destroy( retiring );
}

bool rocketnet_server_running( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return false;
    }

    return server->running != NULL;
}

#if ROCKETNET_DEV
int rocketnet_server_secret_spans_for_test( const void * object, size_t * offsets, size_t * bytes, int max )
{
    (void) object;
    if ( max < 1 )
    {
        return 0;
    }

    offsets[0] = offsetof( struct rocketnet_server_t, transport ) + offsetof( struct rocketnet_server_transport_config_t, server_key );
    bytes[0] = sizeof( ( (struct rocketnet_server_transport_config_t *) 0 )->server_key );

    return 1;
}
#endif // #if ROCKETNET_DEV

// proofs/tla/ServerSession.tla Destroy: from any state; a running server is
// stopped first, then the object goes.

void rocketnet_server_destroy( struct rocketnet_server_t * server )
{
    if ( !server )
    {
        return;                                         // as free(NULL): silent, uncounted
    }

    // a failed start left a transport whose worker had not exited: not
    // misuse, since start's failure is all the caller saw. Destroy polls it
    // as an early destroy polls a stop, for at most RN_DESTROY_STOP_SECONDS,
    // and keeps the server if the worker still has not exited.
    if ( server->failed_start )
    {
        const rocketnet_time_t deadline = rocketnet_platform_time() + rn_destroy_stop_seconds;
        while ( !rocketnet_server_stopped( server ) && rocketnet_platform_time() < deadline )
        {
            rocketnet_platform_sleep( ROCKETNET_TIME_MS( 1 ) );
        }

        if ( !rocketnet_server_stopped( server ) )
        {
            rocketnet_error( "rocketnet_server_destroy: a failed start's worker has not exited; the server is kept, not freed" );
            return;
        }
    }

    rocketnet_assert( rocketnet_server_stopped( server ) );

    if ( !rocketnet_server_stopped( server ) )
    {
        // Release has no assert: say what was skipped, count it, then do the
        // shutdown the caller skipped, polling for at most
        // RN_DESTROY_STOP_SECONDS: a worker that has not exited by then still
        // owns the memory, so it is kept.
        rocketnet_api_misuse_record();

        rocketnet_error( "rocketnet_server_destroy: the server is not stopped; call rocketnet_server_stop and poll rocketnet_server_stopped before destroy" );

        // the stop is refused while a fill call or another main-thread
        // operation runs (sdk/rocketnet_fill_phase.h), so it is asked again
        // every tenth of a second until it takes, inside the same bounded
        // wait (each refusal logs and counts, so not on every poll). An
        // update in three calls left open is finished first: the stop is
        // refused inside it, and its acks would stay open. The plain read
        // of update_stage races nothing: only the main thread writes it
        // (rn_message_object_update_begin and _end, under the update calls'
        // main scope), destroy is a main-thread call, and by the contract no
        // game thread is inside a server call when the main thread makes one
        // (rocketnet.h, rocketnet_server_t); update_client, the one
        // game-thread reader, only reads it
        const rocketnet_time_t start = rocketnet_platform_time();
        const rocketnet_time_t deadline = start + rn_destroy_stop_seconds;
        rocketnet_time_t next_retry = start;
        for ( ;; )
        {
            const rocketnet_time_t now = rocketnet_platform_time();
            if ( rn_server( server ) && now >= next_retry )
            {
                next_retry = now + ROCKETNET_TIME_MS( 100 );
                if ( rn_server( server )->object.update_stage != RN_MESSAGE_UPDATE_CLOSED )
                {
                    rocketnet_server_update_finish( server );
                }
                rocketnet_server_stop( server );
            }
            struct rocketnet_server_transport_t * transport = server->retiring ? rocketnet_message_server_transport( server->retiring ) : NULL;
            if ( transport )
            {
#if ROCKETNET_FIXED_POINT
                rocketnet_server_transport_update( transport, 0 );
#else // #if ROCKETNET_FIXED_POINT
                rocketnet_server_transport_update( transport, 0.0 );
#endif // #if ROCKETNET_FIXED_POINT
            }
            if ( rocketnet_server_stopped( server ) || rocketnet_platform_time() >= deadline )
            {
                break;
            }
            rocketnet_platform_sleep( ROCKETNET_TIME_MS( 1 ) );
        }

        if ( server->running )
        {
            rocketnet_error( "rocketnet_server_destroy: the stop was refused for the whole wait (a fill call or another main-thread operation is running); the server is kept, not freed" );
            return;
        }

        if ( !rocketnet_server_stopped( server ) )
        {
            rocketnet_error( "rocketnet_server_destroy: the worker has not exited; the server is kept, not freed" );
            return;
        }
    }

    rn_server_finish_stop( server );

    // the server key is the header's one secret: it is wiped, and
    // the rest of the header and the block, config and message bytes, are
    // freed or given back as they are. The session keys went with the
    // transport. Wiping the block would touch every page of a plan that can
    // reach gigabytes, most of it never used; the OS zero-fills a page
    // before another process gets it (proofs/tla/RNDestroyWipe.tla Destroy).

    sodium_memzero( server->transport.server_key, sizeof( server->transport.server_key ) );

    if ( server->owns_block )
    {
        rocketnet_free( server->context, server );
    }
}

// proofs/tla/ServerSession.tla Read, ClientConnects, Establish, Deny, SlotTimeout,
// ClientLeaves and Deliver: only a running server's update reads datagrams;
// it takes each client's request into a free slot, establishes it when its
// response opens, ends a slot on a denial, a timeout or the client's own
// disconnect, and opens a client's traffic only under its slot's session keys.

void rocketnet_server_update( struct rocketnet_server_t * server, rocketnet_time_t time )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    // a stopped server has nothing to update or send: a plain no-op

    if ( !server->running )
    {
        return;
    }

    (void) rocketnet_message_server_update( server->running, time );
}

// proofs/tla/RNAckApplyPhase.tla: rocketnet_server_update in three calls, so
// the game's jobs apply the received acks client by client. The split update
// is the game saying its game threads call the server (update_client): it
// arms the thread check (sdk/rocketnet_fill_phase.h), as the first call that
// names a client does, so from it on the window from update_receive to
// update_finish refuses every call but update_client and update_finish.

static void rn_server_arm_one_thread_a_client( struct rocketnet_message_server_t * running );

void rocketnet_server_update_receive( struct rocketnet_server_t * server, rocketnet_time_t time )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }
    if ( !server->running )
    {
        return;
    }
    rn_server_arm_one_thread_a_client( rn_server( server ) );
    rocketnet_message_server_update_receive( server->running, time );
}

int rocketnet_server_update_client( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }
    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return 0;
    }
    return rocketnet_message_server_update_client_acks( running, client_index );
}

void rocketnet_server_update_finish( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }
    if ( !server->running )
    {
        return;
    }
    (void) rocketnet_message_server_update_finish( server->running );
}

void rocketnet_server_send_packets( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    // a stopped server has nothing to update or send: a plain no-op

    if ( !server->running )
    {
        return;
    }

    rocketnet_message_server_send_packets( server->running );
}

static bool rn_server_family_address( const struct rocketnet_server_t * server, int family, char * address, size_t address_bytes )
{
    if ( !rocketnet_api_null_guard( server ) || !rocketnet_api_null_guard( address ) )
    {
        return false;
    }
    if ( address_bytes > 0 )
    {
        address[0] = '\0';
    }
    if ( !server->running )
    {
        return false;
    }

    struct rocketnet_address_t advertised;
    if ( !rocketnet_server_transport_advertised_address( rn_server_transport( server ), family, &advertised ) )
    {
        return false;
    }

    char buffer[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    rocketnet_address_to_string( &advertised, buffer );

    const size_t length = strlen( buffer );
    if ( length + 1 > address_bytes )
    {
        rocketnet_error( "server address refused: the buffer is %d bytes, the address needs %d", (int) address_bytes, (int) ( length + 1 ) );
        return false;
    }

    memcpy( address, buffer, length + 1 );

    return true;
}

bool rocketnet_server_ipv4_address( const struct rocketnet_server_t * server, char * address, size_t address_bytes )
{
    return rn_server_family_address( server, ROCKETNET_ADDRESS_IPV4, address, address_bytes );
}

bool rocketnet_server_ipv6_address( const struct rocketnet_server_t * server, char * address, size_t address_bytes )
{
    return rn_server_family_address( server, ROCKETNET_ADDRESS_IPV6, address, address_bytes );
}

uint16_t rocketnet_server_port( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }
    if ( !server->running )
    {
        return 0;
    }

    return rocketnet_server_transport_port( rn_server_transport( server ) );
}

const char * rocketnet_server_transport_name( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return NULL;
    }
    if ( !server->running )
    {
        return NULL;
    }

    return rocketnet_server_transport_io_name( rn_server_transport( server ) );
}

int rocketnet_server_max_clients( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    return server->max_clients;
}

int rocketnet_server_num_connected_clients( const struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }
    if ( !server->running )
    {
        return 0;
    }

    return rocketnet_server_transport_num_connected_clients( rn_server_transport( server ) );
}

bool rocketnet_server_client_connected( const struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return false;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return false;
    }

    return rocketnet_message_server_client_connected( rn_server( server ), slot ) != 0;
}

int rocketnet_server_client_max_packet_bytes( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    // the slot's packet size (sdk/rocketnet_link_mtu.h), bound in the message
    // layer from the handshake's choice when the slot connected

    return rocketnet_message_server_client_max_packet_bytes( rn_server( server ), slot );
}

int rocketnet_server_client_link_mtu( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    return rocketnet_message_server_client_link_mtu( rn_server( server ), slot );
}

int rocketnet_server_client_max_unreliable_message_bytes( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    return rocketnet_message_server_client_max_unreliable_message_bytes( rn_server( server ), slot );
}

uint64_t rocketnet_server_client_id( const struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    return rocketnet_server_transport_client_id( rn_server_transport( server ), slot );
}

// proofs/tla/ServerSession.tla Establish: the transport's id for the slot's
// connection (0 once the slot is reset), offset by the ids of the server's
// earlier runs, so it never repeats for the server's lifetime

uint64_t rocketnet_server_client_connection_id( const struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    const uint64_t id = rocketnet_server_transport_client_connection_id( rn_server_transport( server ), slot );
    if ( id == 0 )
    {
        return 0;
    }

    rocketnet_assert( id <= UINT64_MAX - server->connection_id_base );

    return server->connection_id_base + id;
}

static_assert( ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES == ROCKETNET_USER_DATA_BYTES, "connect token user data bytes" );

// the slot's copy of its token's user data, read where client_id is read: a
// slot without a connected client, or a stopped server, writes zeros

bool rocketnet_server_client_user_data( const struct rocketnet_server_t * server, int client_index, uint8_t * user_data )
{
    if ( !rocketnet_api_null_guard( user_data ) )
    {
        return false;
    }

    memset( user_data, 0, ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES );

    if ( !rocketnet_api_null_guard( server ) )
    {
        return false;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return false;
    }

    return rocketnet_server_transport_client_user_data( rn_server_transport( server ), slot, user_data );
}

// as rn_server_family_address: every failure leaves an empty string, so a
// caller never reads part of an address; a zero-sized buffer is untouched

static void rn_server_client_address_clear( char * address, size_t address_bytes )
{
    if ( address_bytes > 0 )
    {
        address[0] = '\0';
    }
}

// the connected address of the slot, read where the transport sends to it
// (rocketnet_server_protocol_client_address), and only while
// rocketnet_server_client_connected reads true: a slot the message layer has
// let go of reports no address even while the transport finishes with it

bool rocketnet_server_client_address( const struct rocketnet_server_t * server, int client_index, char * address, size_t address_bytes )
{
    if ( !rocketnet_api_null_guard( address ) )
    {
        return false;
    }

    rn_server_client_address_clear( address, address_bytes );

    if ( !rocketnet_api_null_guard( server ) )
    {
        return false;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return false;
    }

    if ( rocketnet_message_server_client_connected( rn_server( server ), slot ) == 0 )
    {
        return false;
    }

    struct rocketnet_address_t connected;
    if ( !rocketnet_server_transport_client_address( rn_server_transport( server ), slot, &connected ) )
    {
        return false;
    }

    // a formatting failure writes "NONE" into the local buffer: that is no
    // address, and the caller's buffer keeps its empty string

    char buffer[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    rocketnet_address_to_string( &connected, buffer );
    if ( strcmp( buffer, "NONE" ) == 0 )
    {
        return false;
    }

    const size_t length = strlen( buffer );
    if ( length + 1 > address_bytes )
    {
        // as rn_server_family_address: the buffer keeps its empty string

        rocketnet_error( "client address refused: the buffer is %d bytes, the address needs %d", (int) address_bytes, (int) ( length + 1 ) );
        return false;
    }

    memcpy( address, buffer, length + 1 );

    return true;
}

// The slot ends at once, before the next update, in every query and send: a
// slot the message layer holds CONNECTED is kicked (rn_message_object_kick),
// which cancels its open in-place start,
// marks it KICKED with reason SERVER_DISCONNECTED, so
// rocketnet_server_client_connected reads
// false and a start drops as not connected, and disconnects it at the
// transport through the link; a slot the transport holds connected that the
// message layer has not yet observed is disconnected at the transport, which
// returns at once for a slot it does not hold
// (rocketnet_server_transport_disconnect_client; proofs/tla/RNSlots.tla
// PublicDisconnect).
// proofs/tla/ServerSession.tla DisconnectClient: a CONNECTED slot is kicked and
// disconnected at the transport, which sends its burst and resets the slot.

void rocketnet_server_disconnect_client( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return;
    }

    // the running server read once, and that copy used throughout

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return;
    }

    // one main-thread operation: the kick and the transport disconnect are
    // its own work. A stop on another thread that ran whole between the read
    // and this check left nothing to disconnect.

    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    rn_message_object_kick( &running->object, slot, ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED );

    rocketnet_server_transport_disconnect_client( rocketnet_message_server_transport( running ), slot );
}

enum rocketnet_disconnect_reason_t rocketnet_server_disconnect_reason( const struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return ROCKETNET_DISCONNECT_REASON_NONE;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return ROCKETNET_DISCONNECT_REASON_NONE;
    }

    return (enum rocketnet_disconnect_reason_t) rocketnet_message_server_disconnect_reason( rn_server( server ), slot );
}

// A message is sent only to a CONNECTED client (standard/MESSAGES.md m1.5;
// proofs/tla/ServerSession.tla ServerDropSend). An index below max_clients with no
// CONNECTED client is dropped: NULL, not misuse, nothing held for later,
// counted once in NOT_CONNECTED_DROPS (the message layer's
// MESSAGE_SEND_NOT_CONNECTED while running, the lifetime counters while
// stopped). An index at or past max_clients is misuse.
// proofs/tla/ServerSession.tla ServerSend: to a CONNECTED slot of a running server
// the start goes down to the message layer.

uint8_t * rocketnet_server_start_message( struct rocketnet_server_t * server, uint64_t destination_id, int channel, enum rocketnet_reliability_t reliability, int max_bytes )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return NULL;
    }
    if ( rn_server_destination_refused( destination_id ) )
    {
        return NULL;
    }

    if ( destination_id >= (uint64_t) server->max_clients )
    {
        rocketnet_api_misuse_record();
        return NULL;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        rocketnet_platform_atomic_add_u64( &server->lifetime[RN_SERVER_NOT_CONNECTED_DROPS], 1 );     // fill threads may count it
        return NULL;
    }

    static_assert( sizeof( reliability ) == sizeof( int ), "rocketnet_reliability_t is int-sized" );
    int reliability_value = 0;
    memcpy( &reliability_value, &reliability, sizeof( reliability_value ) );

    return rocketnet_message_server_start( running, (int) destination_id, channel, reliability_value, max_bytes );
}

// finish and abort without a destination act on the server's one open
// start: the forms for a server used from one thread. With more than one
// message open (fill threads each holding one on its own client, the
// _client_message forms) they cannot tell which is meant: a finish asserts in
// a debug build and returns 0 in a release build, an abort does nothing. A
// finish with no start pending (a dropped start included) asserts in a debug
// build and returns 0 in a release build, counted nowhere; a refused
// bytes_written aborts the pending start (rn_message_object_finish).

static int rn_server_pending_slot( const struct rocketnet_message_server_t * running )
{
    if ( !running )
    {
        return -1;
    }

    const struct rn_message_object_t * object = &running->object;
    const int64_t open = rn_message_open_count( object );
    if ( open != 1 )
    {
        if ( open > 1 )
        {
            rocketnet_api_misuse_record();              // more than one open: which is meant cannot be told
        }
        return -1;
    }

    // the one open message, whichever thread started it: the calling
    // thread's last start when that is it, else the one connection that
    // holds a start (another thread started it, or this thread's last start
    // was closed since)

    const int last = rn_message_open_last( object );
    if ( last >= 0 && last < object->num_connections && object->connections[last].open.pending )
    {
        return last;
    }
    for ( int index = 0; index < object->num_connections; ++index )
    {
        if ( object->connections[index].open.pending )
        {
            return index;
        }
    }
    return -1;
}

// finish and abort without a destination are the calls of a server used one
// thread at a time: once the check has begun they are main-thread calls,
// wherever the message was started, so their scope is entered before the
// scan for the open message (proofs/tla/RNFillPhase.tla MainAnnounce ..
// MainDrop, a main operation of kind "other"). The scan then reads the
// connections with no fill call running; in the window, or beside a fill
// call, the call is refused and counted MAIN_THREAD_CALL_OVERLAP and
// changes nothing. The finish itself, inside the scope, is the scope's own
// work (a fill call from the main operation's thread checks nothing), and
// the scope's end begins a new fill phase, so the client's claim the
// starting thread held is ended. Before the check begins the scope does
// nothing, as every scope does. RNFillPhase states the rule as PlainChecked,
// with the old order, the scan before any check, as PlainScan
// (MCRNFillPhaseBrokenScanFirst.cfg); test_wide_fill_plain_finish_checked
// binds it to this code.
static struct rocketnet_fill_phase_t * rn_server_fill_phase( struct rocketnet_message_server_t * running )
{
    return running ? rocketnet_server_transport_fill_phase( rocketnet_message_server_transport( running ) ) : NULL;
}

// finish and abort of the message open on one client: any number of fill
// threads, each on its own clients (sdk/rocketnet_fill_phase.h). The first
// of these calls is the game saying it sends from game threads: from it on,
// one thread a client between main-thread calls is enforced.

static void rn_server_arm_one_thread_a_client( struct rocketnet_message_server_t * running )
{
    struct rocketnet_fill_phase_t * phase = rocketnet_server_transport_fill_phase( rocketnet_message_server_transport( running ) );
    if ( phase )
    {
        rocketnet_fill_phase_arm( phase, true );
    }
}

uint32_t rocketnet_server_finish_client_message( struct rocketnet_server_t * server, int client_index, int bytes_written )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    if ( client_index < 0 || client_index >= server->max_clients )
    {
        rocketnet_api_misuse_record();
        return 0;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        rocketnet_assert( running );
        return 0;
    }

    rn_server_arm_one_thread_a_client( running );

    // the writer's finish: an unreliable message written in place leaves in
    // its frame from this call, on this thread; one with no capacity is
    // refused here rather than queued
    return rocketnet_message_server_finish_client( running, client_index, bytes_written );
}

void rocketnet_server_abort_client_message( struct rocketnet_server_t * server, int client_index )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    if ( client_index < 0 || client_index >= server->max_clients )
    {
        rocketnet_api_misuse_record();
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return;
    }

    rn_server_arm_one_thread_a_client( running );
    rocketnet_message_server_abort( running, client_index );
}

uint32_t rocketnet_server_finish_message( struct rocketnet_server_t * server, int bytes_written )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered )
    {
        return 0;
    }
    const int slot = rn_server_pending_slot( running );
    if ( slot < 0 )
    {
        rocketnet_assert( slot >= 0 );
        return 0;
    }

    return rocketnet_message_server_finish( running, slot, bytes_written );
}

// the room query for one slot: start message's destination rules (an index at
// or past max_clients is misuse; a stopped server or an empty slot answers
// false), then rn_message_object_send_room. Pure

bool rocketnet_server_can_send_message( const struct rocketnet_server_t * server, int client_index, int channel, enum rocketnet_reliability_t reliability, int max_bytes )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return false;
    }

    if ( client_index < 0 || client_index >= server->max_clients )
    {
        rocketnet_api_misuse_record();
        return false;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return false;
    }

    static_assert( sizeof( reliability ) == sizeof( int ), "rocketnet_reliability_t is int-sized" );
    int reliability_value = 0;
    memcpy( &reliability_value, &reliability, sizeof( reliability_value ) );

    return rn_message_object_send_room( &running->object, client_index, channel, reliability_value, max_bytes );
}

void rocketnet_server_abort_message( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered )
    {
        return;
    }
    const int slot = rn_server_pending_slot( running );
    if ( slot < 0 )
    {
        return;
    }

    rocketnet_message_server_abort( running, slot );
}

const struct rocketnet_message_batch_t * rocketnet_server_receive_messages( struct rocketnet_server_t * server )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return NULL;
    }

    // the running server read once; the batch is written only inside the
    // receive's check, so a refused receive leaves the held batch as it was
    // (rocketnet.h, rocketnet_server_t)

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    if ( !running )
    {
        return NULL;
    }

    return rocketnet_message_server_receive_messages( running, &server->batch ) > 0 ? &server->batch : NULL;
}

int rocketnet_server_receipts( struct rocketnet_server_t * server, int client_index, struct rocketnet_receipt_t * out, int capacity )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return 0;
    }

    // a NULL out with room to fill is misuse in every state, as the slot's own read counts it

    if ( capacity > 0 && !rocketnet_api_null_guard( out ) )
    {
        return 0;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return 0;
    }

    return rocketnet_message_server_receipts( rn_server( server ), slot, (struct rocketnet_message_receipt_t *) out, capacity );
}

enum rocketnet_status_t rocketnet_server_set_send_kbps( struct rocketnet_server_t * server, int client_index, int kbps )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    // an index outside 0 .. max_clients - 1 is misuse, counted before the rate is read

    int slot = -1;
    const bool live = rn_server_slot( server, client_index, &slot );
    if ( !live && ( client_index < 0 || client_index >= server->max_clients ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    int32_t resolved = 0;
    const enum rocketnet_status_t range = rn_send_kbps_runtime( "server", kbps, ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS, &resolved );
    if ( range != ROCKETNET_STATUS_OK )
    {
        return range;
    }

    // a stopped server has nothing to set, a plain no-op; the running server
    // read once, and that copy used throughout

    struct rocketnet_message_server_t * running = live ? rn_server_sending( server ) : NULL;
    if ( !running )
    {
        return ROCKETNET_STATUS_OK;
    }

    // one main-thread operation, checked before the slot's state is read
    // (sdk/rocketnet_fill_phase.h): made while a fill call runs it is refused
    // and counted on a connected slot and an empty one alike

    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    // a stop on another thread that ran whole between the read and this
    // check left the server stopped: nothing to set, as for any stopped server

    if ( rn_server( server ) != running )
    {
        return ROCKETNET_STATUS_OK;
    }

    // a slot with no CONNECTED client has no budget to set, a plain no-op:
    // the slot's reset starts each connection at the config's rate

    if ( !rocketnet_message_server_client_connected( running, slot ) )
    {
        return ROCKETNET_STATUS_OK;
    }

    return rocketnet_message_server_set_send_kbps( running, slot, resolved ) ? ROCKETNET_STATUS_OK : ROCKETNET_STATUS_INVALID_ARGUMENT;
}

// One read of the running server's transport stats and counter blocks.

static void rn_server_running_counts( const struct rocketnet_server_t * server, uint64_t counts[RN_SERVER_COUNT], struct rocketnet_server_transport_stats_t * transport_stats )
{
    memset( counts, 0, sizeof( uint64_t ) * RN_SERVER_COUNT );

    if ( transport_stats )
    {
        memset( transport_stats, 0, sizeof( *transport_stats ) );
    }

    struct rocketnet_message_server_t * held = rn_server( server ) ? rn_server( server ) : server->retiring;
    struct rocketnet_server_transport_t * transport = held ? rocketnet_message_server_transport( held ) : NULL;
    if ( !transport )
    {
        return;
    }

    const struct rocketnet_counters_t * transport_counters = rocketnet_server_transport_counters( transport );
    const struct rocketnet_counters_t * message_counters = rocketnet_message_server_counters( held );
    struct rocketnet_server_transport_stats_t stats;
    memset( &stats, 0, sizeof( stats ) );

    rocketnet_server_transport_stats( transport, &stats );

    counts[RN_SERVER_PACKETS_SENT] = stats.packets_sent;
    counts[RN_SERVER_PACKETS_RECEIVED] = stats.packets_received;
    counts[RN_SERVER_BYTES_SENT] = stats.bytes_sent;
    counts[RN_SERVER_BYTES_RECEIVED] = stats.bytes_received;
    counts[RN_SERVER_CLIENTS_CONNECTED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_CLIENT_CONNECTED );
    counts[RN_SERVER_CLIENTS_DENIED_FULL] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_CONNECTION_REQUEST_NO_SLOTS ) +
                                            rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_CONNECTION_RESPONSE_NO_SLOTS );
    counts[RN_SERVER_HANDSHAKES_OVER_BUDGET] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED );
    counts[RN_SERVER_PAYLOADS_RECEIVED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_PAYLOAD_DELIVERED );
    counts[RN_SERVER_MESSAGES_RESENT] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RESENT );
    counts[RN_SERVER_MESSAGES_DUPLICATE] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_DUPLICATE );
    counts[RN_SERVER_RECEIPTS_ACKED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_ACKED );
    counts[RN_SERVER_RECEIPTS_LOST] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_LOSS );
    counts[RN_SERVER_RECEIPTS_DROPPED] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_RECEIPT_RING_FULL );
    counts[RN_SERVER_BUDGET_DROPS] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_UNRELIABLE_OVER_BUDGET );
    counts[RN_SERVER_NOT_CONNECTED_DROPS] = rn_counter_sum( transport_counters, message_counters, ROCKETNET_COUNTER_MESSAGE_SEND_NOT_CONNECTED );

    if ( transport_stats )
    {
        *transport_stats = stats;
    }
}

void rocketnet_server_stats( const struct rocketnet_server_t * server, struct rocketnet_server_stats_t * stats )
{
    if ( !rocketnet_api_null_guard( stats ) )
    {
        return;
    }

    memset( stats, 0, sizeof( *stats ) );

    const bool null_server = !rocketnet_api_null_guard( server );

    stats->api_misuses = rocketnet_api_misuse_count();
    stats->thread_priority_refusals = rocketnet_get_thread_priority_refusals();

    if ( null_server )
    {
        return;
    }

    uint64_t counts[RN_SERVER_COUNT];
    struct rocketnet_server_transport_stats_t transport_stats;
    rn_server_running_counts( server, counts, &transport_stats );

    for ( int i = 0; i < RN_SERVER_COUNT; i++ )
    {
        counts[i] += server->lifetime[i];
    }

    if ( server->running )
    {
#if ROCKETNET_FIXED_POINT
        stats->packets_sent_per_second_q16 = (rocketnet_fixed_t) transport_stats.packets_sent_per_second << ROCKETNET_FIXED_FRACTION_BITS;
        stats->packets_received_per_second_q16 = (rocketnet_fixed_t) transport_stats.packets_received_per_second << ROCKETNET_FIXED_FRACTION_BITS;
        stats->bandwidth_sent_kbps_q16 = transport_stats.bandwidth_sent_kbps_q16;
        stats->bandwidth_received_kbps_q16 = transport_stats.bandwidth_received_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
        stats->packets_sent_per_second = (double) transport_stats.packets_sent_per_second;
        stats->packets_received_per_second = (double) transport_stats.packets_received_per_second;
        stats->bandwidth_sent_kbps = (double) transport_stats.bandwidth_sent_kbps;
        stats->bandwidth_received_kbps = (double) transport_stats.bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
    }

    stats->packets_sent = counts[RN_SERVER_PACKETS_SENT];
    stats->packets_received = counts[RN_SERVER_PACKETS_RECEIVED];
    stats->bytes_sent = counts[RN_SERVER_BYTES_SENT];
    stats->bytes_received = counts[RN_SERVER_BYTES_RECEIVED];
    stats->connections_accepted = counts[RN_SERVER_CLIENTS_CONNECTED];
    stats->connections_denied_full = counts[RN_SERVER_CLIENTS_DENIED_FULL];
    stats->handshakes_dropped_over_budget = counts[RN_SERVER_HANDSHAKES_OVER_BUDGET];
    stats->payloads_received = counts[RN_SERVER_PAYLOADS_RECEIVED];
    stats->messages_resent = counts[RN_SERVER_MESSAGES_RESENT];
    stats->messages_duplicated = counts[RN_SERVER_MESSAGES_DUPLICATE];
    stats->receipts_acked = counts[RN_SERVER_RECEIPTS_ACKED];
    stats->receipts_lost = counts[RN_SERVER_RECEIPTS_LOST];
    stats->receipts_dropped = counts[RN_SERVER_RECEIPTS_DROPPED];
    stats->messages_dropped_over_budget = counts[RN_SERVER_BUDGET_DROPS];
    stats->messages_dropped_not_connected = counts[RN_SERVER_NOT_CONNECTED_DROPS];
}

#if ROCKETNET_DEV
// The delivery capture and counter blocks of rocketnet_layers.h: development
// builds only, for the load tools; not public API.

void rocketnet_server_delivery_capture( struct rocketnet_server_t * server, int client_index, struct rocketnet_delivery_capture_t * capture )
{
    if ( !rocketnet_api_null_guard( capture ) )
    {
        return;
    }

    memset( capture, 0, sizeof( *capture ) );

    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) || !server->running )
    {
        return;
    }

    rocketnet_server_transport_delivery_capture( rn_server_transport( server ), slot, capture );

    if ( capture->connected )
    {
        rocketnet_message_server_delivery_capture( server->running, slot, capture );
    }
}

void rocketnet_client_delivery_capture( struct rocketnet_client_t * client, struct rocketnet_delivery_capture_t * capture )
{
    if ( !rocketnet_api_null_guard( capture ) )
    {
        return;
    }

    memset( capture, 0, sizeof( *capture ) );

    if ( !rocketnet_api_null_guard( client ) || !client->connection )
    {
        return;
    }

    rocketnet_client_transport_delivery_capture( rocketnet_message_client_transport( client->connection ), capture );

    if ( capture->connected )
    {
        rocketnet_message_client_delivery_capture( client->connection, capture );
    }
}
#endif // #if ROCKETNET_DEV

// the counter block readers are the same in every build: counters are ABI
// (tests/counter_contract.inc), and so are the ways to read them

const struct rocketnet_counters_t * rocketnet_server_transport_counter_block( struct rocketnet_server_t * server )
{
    struct rocketnet_message_server_t * held = rocketnet_server_message_server( server );
    struct rocketnet_server_transport_t * transport = held ? rocketnet_message_server_transport( held ) : NULL;
    return transport ? rocketnet_server_transport_counters( transport ) : NULL;
}

const struct rocketnet_counters_t * rocketnet_server_message_counter_block( struct rocketnet_server_t * server )
{
    struct rocketnet_message_server_t * held = rocketnet_server_message_server( server );
    return held ? rocketnet_message_server_counters( held ) : NULL;
}

const struct rocketnet_counters_t * rocketnet_client_transport_counter_block( struct rocketnet_client_t * client )
{
    struct rocketnet_message_client_t * connection = client ? client->connection : NULL;
    struct rocketnet_client_transport_t * transport = connection ? rocketnet_message_client_transport( connection ) : NULL;
    return transport ? rocketnet_client_transport_counters( transport ) : NULL;
}

const struct rocketnet_counters_t * rocketnet_client_message_counter_block( struct rocketnet_client_t * client )
{
    struct rocketnet_message_client_t * connection = client ? client->connection : NULL;
    return connection ? rocketnet_message_client_counters( connection ) : NULL;
}

// rocketnet_conditions_t is size-revisioned: fill a full copy, then hand the
// caller the bytes its build knows; a caller built against a later, larger
// struct reads zeros in the fields this library does not know
static bool rn_conditions_out( const struct rocketnet_conditions_t * full, bool ok, struct rocketnet_conditions_t * conditions, int conditions_bytes )
{
    const size_t bytes = conditions_bytes < (int) sizeof( *full ) ? (size_t) conditions_bytes : sizeof( *full );
    static const struct rocketnet_conditions_t none = {};
    memcpy( conditions, ok ? full : &none, bytes );
    if ( (size_t) conditions_bytes > bytes )
    {
        // bytes is the library's whole struct here, so the tail starts just past it
        memset( conditions + 1, 0, (size_t) conditions_bytes - bytes );
    }
    return ok;
}

bool rocketnet_server_client_conditions( const struct rocketnet_server_t * server, int client_index, struct rocketnet_conditions_t * conditions, int conditions_bytes )
{
    if ( !rocketnet_api_null_guard( conditions ) || conditions_bytes <= 0 )
    {
        return false;
    }
    struct rocketnet_conditions_t full = {};
    int slot = 0;
    bool ok = rocketnet_api_null_guard( server ) && rn_server_slot( server, client_index, &slot ) && server->running &&
              rocketnet_message_server_conditions( server->running, slot, &full );
    if ( ok )
    {
#if ROCKETNET_FIXED_POINT
        full.since_heard = rocketnet_server_transport_heard_age( rn_server_transport( server ), slot );
#else // #if ROCKETNET_FIXED_POINT
        full.seconds_since_heard = rocketnet_server_transport_heard_age( rn_server_transport( server ), slot );
#endif // #if ROCKETNET_FIXED_POINT
    }
    return rn_conditions_out( &full, ok, conditions, conditions_bytes );
}

bool rocketnet_server_set_datagram_hooks( struct rocketnet_server_t * server, const struct rocketnet_server_datagram_hooks_t * hooks, int hooks_bytes )
{
    if ( !rocketnet_api_null_guard( server ) || !rocketnet_api_null_guard( hooks ) )
    {
        return false;
    }

    if ( hooks_bytes < (int) sizeof( *hooks ) || !hooks->send || !hooks->flush || !hooks->receive )
    {
        return false;
    }

    return server->running && rocketnet_server_transport_set_datagram_hooks( rocketnet_message_server_transport( server->running ), hooks );
}

bool rocketnet_client_conditions( const struct rocketnet_client_t * client, struct rocketnet_conditions_t * conditions, int conditions_bytes )
{
    if ( !rocketnet_api_null_guard( conditions ) || conditions_bytes <= 0 )
    {
        return false;
    }
    struct rocketnet_conditions_t full = {};
    bool ok = rocketnet_api_null_guard( client ) && rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_CONNECTED && client->connection && rocketnet_message_client_conditions( client->connection, &full );
    if ( ok )
    {
#if ROCKETNET_FIXED_POINT
        full.since_heard = rocketnet_client_transport_heard_age( rocketnet_message_client_transport( client->connection ) );
#else // #if ROCKETNET_FIXED_POINT
        full.seconds_since_heard = rocketnet_client_transport_heard_age( rocketnet_message_client_transport( client->connection ) );
#endif // #if ROCKETNET_FIXED_POINT
        full.newest_received = rocketnet_client_transport_newest_received( rocketnet_message_client_transport( client->connection ) );
    }
    return rn_conditions_out( &full, ok, conditions, conditions_bytes );
}

void rocketnet_server_set_ack_of_ack( struct rocketnet_server_t * server, bool enabled )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    server->ack_of_ack = enabled;
    if ( running )
    {
        rocketnet_server_transport_set_ack_of_ack( rocketnet_message_server_transport( running ), enabled );
    }
}

void rocketnet_server_set_short_messages( struct rocketnet_server_t * server, bool enabled )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    server->short_messages = enabled;
    if ( running )
    {
        rn_message_object_set_short_messages( &running->object, enabled );
    }
}

void rocketnet_server_set_takeover( struct rocketnet_server_t * server, int silence_milliseconds )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    server->takeover_milliseconds = silence_milliseconds > 0 ? silence_milliseconds : 0;
    if ( running )
    {
        rocketnet_server_transport_set_takeover( rocketnet_message_server_transport( running ), server->takeover_milliseconds );
    }
}

void rocketnet_server_set_parallel_for( struct rocketnet_server_t * server, rocketnet_parallel_for_function_t parallel_for, void * context )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server_sending( server );
    rocketnet_fill_phase_main_scope_t phase( rn_server_fill_phase( running ) );
    if ( !phase.entered || rn_server( server ) != running )
    {
        return;
    }

    server->parallel_for = parallel_for;
    server->parallel_for_context = context;
    if ( running )
    {
        rocketnet_server_transport_set_parallel_for( rocketnet_message_server_transport( running ), parallel_for, context );
    }
}

void rocketnet_server_client_ack_stats( const struct rocketnet_server_t * server, int client_index, struct rocketnet_ack_stats_t * stats )
{
    if ( !rocketnet_api_null_guard( stats ) )
    {
        return;
    }

    memset( stats, 0, sizeof( *stats ) );
    if ( !rocketnet_server_client_connected( server, client_index ) )
    {
        return;
    }

    struct rocketnet_message_server_t * running = rn_server( server );
    rocketnet_server_transport_client_ack_stats( rocketnet_message_server_transport( running ), client_index, stats );
    stats->messages_resent = running->object.connections[client_index].ordered.builder.messages_resent;
}

void rocketnet_server_client_stats( const struct rocketnet_server_t * server, int client_index, struct rocketnet_server_client_stats_t * stats )
{
    if ( !rocketnet_api_null_guard( stats ) )
    {
        return;
    }

    memset( stats, 0, sizeof( *stats ) );

    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }

    int slot;
    if ( !rn_server_slot( server, client_index, &slot ) )
    {
        return;
    }

    struct rocketnet_server_transport_t * transport = rn_server_transport( server );
    if ( !rocketnet_server_transport_is_client_connected( transport, slot ) )
    {
        return;
    }

    struct rocketnet_server_transport_client_stats_t transport_stats;
    memset( &transport_stats, 0, sizeof( transport_stats ) );

    rocketnet_server_transport_client_stats( transport, slot, &transport_stats );

    stats->packets_sent = transport_stats.packets_sent;
    stats->packets_received = transport_stats.packets_received;
    stats->bytes_sent = transport_stats.bytes_sent;
    stats->bytes_received = transport_stats.bytes_received;
#if ROCKETNET_FIXED_POINT
    stats->rtt = transport_stats.rtt;
    stats->jitter = transport_stats.jitter;
    stats->packet_loss_percent_q16 = transport_stats.packet_loss_q16;
    stats->bandwidth_sent_kbps_q16 = transport_stats.bandwidth_sent_kbps_q16;
    stats->bandwidth_received_kbps_q16 = transport_stats.bandwidth_received_kbps_q16;
    stats->bandwidth_acked_kbps_q16 = transport_stats.bandwidth_acked_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
    stats->rtt_ms = (double) transport_stats.rtt;
    stats->jitter_ms = (double) transport_stats.jitter;
    stats->packet_loss_percent = (double) transport_stats.packet_loss;
    stats->bandwidth_sent_kbps = (double) transport_stats.bandwidth_sent_kbps;
    stats->bandwidth_received_kbps = (double) transport_stats.bandwidth_received_kbps;
    stats->bandwidth_acked_kbps = (double) transport_stats.bandwidth_acked_kbps;
#endif // #if ROCKETNET_FIXED_POINT
}

// ---------------------------------------------------------------------------
// The development network simulator: these calls exist only in a
// development library (ROCKETNET_DEV).
//
// The setting applies at once to a live connection and to a running server:
// the call hands it to the thread that owns the simulator as a config record
// under a tiny mutex, and that thread takes it before its next send. The
// connection's threads do not move. A production library has neither these
// calls nor the simulator's memory.

#if ROCKETNET_DEV

static bool rn_network_simulator_valid( const char * who, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent )
{
    if ( latency_ms < 0 || latency_ms > 60000 || jitter_ms < 0 || jitter_ms > 60000 ||
         packet_loss_percent < 0 || packet_loss_percent > 100 || duplicate_percent < 0 || duplicate_percent > 100 )
    {
        rocketnet_api_misuse_record();

        rocketnet_error( "%s network simulator refused: latency and jitter are 0 .. 60000 ms, loss and duplicate 0 .. 100 percent", who );
        return false;
    }

    return true;
}

void rocketnet_client_network_simulator( struct rocketnet_client_t * client, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent )
{
    if ( !rocketnet_api_null_guard( client ) )
    {
        return;
    }
    if ( !rn_client_reentry_guard( client, "rocketnet_client_network_simulator" ) )
    {
        return;
    }
    if ( !rn_network_simulator_valid( "client", latency_ms, jitter_ms, packet_loss_percent, duplicate_percent ) )
    {
        return;
    }

    client->transport.simulated_latency_ms = latency_ms;
    client->transport.simulated_jitter_ms = jitter_ms;
    client->transport.simulated_loss_percent = packet_loss_percent;
    client->transport.simulated_duplicate_percent = duplicate_percent;
    if ( client->connection )
    {
        (void) rocketnet_client_transport_network_simulator( rocketnet_message_client_transport( client->connection ), latency_ms, jitter_ms, packet_loss_percent, duplicate_percent );
    }
}

void rocketnet_server_network_simulator( struct rocketnet_server_t * server, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent )
{
    if ( !rocketnet_api_null_guard( server ) )
    {
        return;
    }
    if ( !rn_network_simulator_valid( "server", latency_ms, jitter_ms, packet_loss_percent, duplicate_percent ) )
    {
        return;
    }

    server->transport.simulated_latency_ms = latency_ms;
    server->transport.simulated_jitter_ms = jitter_ms;
    server->transport.simulated_loss_percent = packet_loss_percent;
    server->transport.simulated_duplicate_percent = duplicate_percent;

    struct rocketnet_server_transport_t * transport = rn_server_transport( server );
    if ( transport )
    {
        (void) rocketnet_server_transport_network_simulator( transport, latency_ms, jitter_ms, packet_loss_percent, duplicate_percent );
    }
}

#endif // ROCKETNET_DEV
