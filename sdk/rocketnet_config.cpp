/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_config.h"
#include "rocketnet_platform.h"
#include "rocketnet_wire.h"
#include "rocketnet_link_mtu.h"
#include "rocketnet_base64.h"
#include "rocketnet_allocator.h"
#include "rocketnet_send_budget.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>

#include <sodium.h>

// test_xdp and test_iocp define ROCKETNET_CONFIG_PARSE_ONLY and compile this
// file for rocketnet_config_parse_int_value only. They do not link the driver
// registry, so the rest of this translation unit stays out of those builds.
// This is a build shape (it removes code), not a development switch.
#if !defined( ROCKETNET_CONFIG_PARSE_ONLY )

// ----------------------------------------------------------------
//              the tables, expanded into everything derived
// ----------------------------------------------------------------

// the default configs: the DEFAULT layer of default < struct < env, written
// from the tables so a field's default lives in exactly one place

#define ROCKETNET_CONFIG_DEFAULT_INT( name, def, min, max, flags )      config->name = (def);
#define ROCKETNET_CONFIG_DEFAULT_UINT64( name, def, flags )             config->name = (def);
#define ROCKETNET_CONFIG_DEFAULT_BYTES( name, size, def, flags )        { static const uint8_t rocketnet_default_##name[size] = def; memcpy( config->name, rocketnet_default_##name, size ); }
#define ROCKETNET_CONFIG_DEFAULT_STRING( name, capacity, def, flags )   snprintf( config->name, capacity, "%s", def );

// the link MTU list (sdk/rocketnet_link_mtu.h), the one field of each
// transport config that is not a table row: an int array and its count have
// no table kind, so the two configs carry it hand-written beside their
// tables, here, in the descriptors and in the layout check below. The
// default is the one entry 1500, a build without the list

ROCKETNET_STATIC_ASSERT( ROCKETNET_MAX_LINK_MTUS == ROCKETNET_LINK_MTU_MAX_ENTRIES, "rocketnet.h's link MTU list holds the entries the list arithmetic takes" );

#define ROCKETNET_CONFIG_DEFAULT_LINK_MTUS()                                        \
    config->link_mtus[0] = ROCKETNET_LINK_MTU_MAX;                                  \
    config->num_link_mtus = 1;

void rocketnet_client_transport_default_config_current( struct rocketnet_client_transport_config_t * config )
{
    memset( config, 0, sizeof( *config ) );
    ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_DEFAULT_INT, ROCKETNET_CONFIG_DEFAULT_UINT64, ROCKETNET_CONFIG_DEFAULT_BYTES, ROCKETNET_CONFIG_DEFAULT_STRING )
    ROCKETNET_CONFIG_DEFAULT_LINK_MTUS()
}

void rocketnet_client_transport_default_config( struct rocketnet_client_transport_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return;
    }

    rocketnet_client_transport_default_config_current( config );
}

void rocketnet_server_transport_default_config_current( struct rocketnet_server_transport_config_t * config )
{
    memset( config, 0, sizeof( *config ) );
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_DEFAULT_INT, ROCKETNET_CONFIG_DEFAULT_UINT64, ROCKETNET_CONFIG_DEFAULT_BYTES, ROCKETNET_CONFIG_DEFAULT_STRING )
    ROCKETNET_CONFIG_DEFAULT_LINK_MTUS()
}

void rocketnet_server_transport_default_config( struct rocketnet_server_transport_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return;
    }

    rocketnet_server_transport_default_config_current( config );
}

void rocketnet_message_default_config( struct rocketnet_message_config_t * config )
{
    if ( !rocketnet_api_null_guard( config ) )
    {
        return;
    }

    rocketnet_assert( config );

    memset( config, 0, sizeof( struct rocketnet_message_config_t ) );
    ROCKETNET_MESSAGE_CONFIG_TABLE( ROCKETNET_CONFIG_DEFAULT_INT, ROCKETNET_CONFIG_DEFAULT_UINT64, ROCKETNET_CONFIG_DEFAULT_BYTES, ROCKETNET_CONFIG_DEFAULT_STRING )
}

// the field descriptors: the walkable form of each table, one entry per
// declared field, offsets taken from the real structs

#define ROCKETNET_CONFIG_DESC_INT( name, def, min, max, flags )         { #name, ROCKETNET_CONFIG_KIND_INT,    (int) offsetof( ROCKETNET_CONFIG_DESC_STRUCT, name ), (int) sizeof(int),      (int64_t) (min), (int64_t) (max), (flags) },
#define ROCKETNET_CONFIG_DESC_UINT64( name, def, flags )                { #name, ROCKETNET_CONFIG_KIND_UINT64, (int) offsetof( ROCKETNET_CONFIG_DESC_STRUCT, name ), (int) sizeof(uint64_t), 0, 0, (flags) },
#define ROCKETNET_CONFIG_DESC_BYTES( name, size, def, flags )           { #name, ROCKETNET_CONFIG_KIND_BYTES,  (int) offsetof( ROCKETNET_CONFIG_DESC_STRUCT, name ), (size), 0, 0, (flags) },
#define ROCKETNET_CONFIG_DESC_STRING( name, capacity, def, flags )      { #name, ROCKETNET_CONFIG_KIND_STRING, (int) offsetof( ROCKETNET_CONFIG_DESC_STRUCT, name ), (capacity), 0, 0, (flags) },

// the link MTU list's row: the entries and the count after them, one field
// of the env surface (ROCKETNET_<SIDE>_LINK_MTUS)
#define ROCKETNET_CONFIG_DESC_LINK_MTUS                                 { "link_mtus", ROCKETNET_CONFIG_KIND_INT_LIST, (int) offsetof( ROCKETNET_CONFIG_DESC_STRUCT, link_mtus ), (int) ( sizeof( int ) * ( ROCKETNET_MAX_LINK_MTUS + 1 ) ), ROCKETNET_LINK_MTU_MIN, ROCKETNET_LINK_MTU_MAX, 0 },

#define ROCKETNET_CONFIG_DESC_STRUCT struct rocketnet_client_transport_config_t

static const struct rocketnet_config_field_t rocketnet_client_config_fields[] = {
    ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_DESC_INT, ROCKETNET_CONFIG_DESC_UINT64, ROCKETNET_CONFIG_DESC_BYTES, ROCKETNET_CONFIG_DESC_STRING )
        ROCKETNET_CONFIG_DESC_LINK_MTUS
#if ROCKETNET_DEV
    { "step_driven", ROCKETNET_CONFIG_KIND_UINT64, (int) offsetof( struct rocketnet_client_transport_config_t, step_driven ), (int) sizeof( uint64_t ), 0, 1, 0 },
#endif // #if ROCKETNET_DEV
};

#undef ROCKETNET_CONFIG_DESC_STRUCT
#define ROCKETNET_CONFIG_DESC_STRUCT struct rocketnet_server_transport_config_t

static const struct rocketnet_config_field_t rocketnet_server_config_fields[] = {
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_DESC_INT, ROCKETNET_CONFIG_DESC_UINT64, ROCKETNET_CONFIG_DESC_BYTES, ROCKETNET_CONFIG_DESC_STRING )
        ROCKETNET_CONFIG_DESC_LINK_MTUS
};

#undef ROCKETNET_CONFIG_DESC_STRUCT
#define ROCKETNET_CONFIG_DESC_STRUCT struct rocketnet_message_config_t

static const struct rocketnet_config_field_t rocketnet_message_config_field_table[] = {
    ROCKETNET_MESSAGE_CONFIG_TABLE( ROCKETNET_CONFIG_DESC_INT, ROCKETNET_CONFIG_DESC_UINT64, ROCKETNET_CONFIG_DESC_BYTES, ROCKETNET_CONFIG_DESC_STRING )
};

#undef ROCKETNET_CONFIG_DESC_STRUCT

// the layout check: rocketnet.h writes each config struct out field by field,
// for a reader; the tables are the declarations everything above derives
// from. Each struct is built again from its table here, and every table row
// must name a public field at the same offset with the same size, and the two
// structs must have the same size, so the header and the tables cannot drift.

#define ROCKETNET_CLIENT_CONFIG_STRUCT_UINT64( name, def, flags )                                           \
    void (*state_change_callback)( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state );                 \
    rocketnet_time_t (*time_callback)( void * context );                                                              \
    uint64_t name;

struct rocketnet_client_transport_config_table_t
{
    ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE_V1( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CLIENT_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    uint64_t step_driven;
    ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE_V2( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE_V3( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CLIENT_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    struct rocketnet_loopback_hub_t * loopback_hub;
    int link_mtus[ROCKETNET_MAX_LINK_MTUS];
    int num_link_mtus;
#if UINTPTR_MAX == UINT64_MAX
    uint32_t revision_3_padding;
#endif
    int low_bandwidth;
};

#undef ROCKETNET_CLIENT_CONFIG_STRUCT_UINT64

struct rocketnet_server_transport_config_table_t
{
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE_V1( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    struct rocketnet_loopback_hub_t * loopback_hub;
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE_V2( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE_V3( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE_V4( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    int link_mtus[ROCKETNET_MAX_LINK_MTUS];
    int num_link_mtus;
#if UINTPTR_MAX == UINT32_MAX
    uint32_t revision_9_padding;
#endif
    ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE_V5( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
    uint32_t revision_10_padding;
    int low_bandwidth;
};

struct rocketnet_message_config_table_t
{
    ROCKETNET_MESSAGE_CONFIG_TABLE( ROCKETNET_CONFIG_STRUCT_INT, ROCKETNET_CONFIG_STRUCT_UINT64, ROCKETNET_CONFIG_STRUCT_BYTES, ROCKETNET_CONFIG_STRUCT_STRING )
};

#define ROCKETNET_CONFIG_LAYOUT_FIELD( name )                                                                                       \
    static_assert( offsetof( ROCKETNET_CONFIG_LAYOUT_PUBLIC, name ) == offsetof( ROCKETNET_CONFIG_LAYOUT_TABLE, name ) &&            \
                   sizeof( ( (ROCKETNET_CONFIG_LAYOUT_PUBLIC *) 0 )->name ) == sizeof( ( (ROCKETNET_CONFIG_LAYOUT_TABLE *) 0 )->name ), \
                   "the rocketnet.h config field " #name " matches its table row" );
#define ROCKETNET_CONFIG_LAYOUT_INT( name, def, min, max, flags )       ROCKETNET_CONFIG_LAYOUT_FIELD( name )
#define ROCKETNET_CONFIG_LAYOUT_UINT64( name, def, flags )              ROCKETNET_CONFIG_LAYOUT_FIELD( name )
#define ROCKETNET_CONFIG_LAYOUT_BYTES( name, size, def, flags )         ROCKETNET_CONFIG_LAYOUT_FIELD( name )
#define ROCKETNET_CONFIG_LAYOUT_STRING( name, capacity, def, flags )    ROCKETNET_CONFIG_LAYOUT_FIELD( name )

#define ROCKETNET_CONFIG_LAYOUT_PUBLIC struct rocketnet_client_transport_config_t
#define ROCKETNET_CONFIG_LAYOUT_TABLE struct rocketnet_client_transport_config_table_t
ROCKETNET_CLIENT_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_LAYOUT_INT, ROCKETNET_CONFIG_LAYOUT_UINT64, ROCKETNET_CONFIG_LAYOUT_BYTES, ROCKETNET_CONFIG_LAYOUT_STRING )
ROCKETNET_CONFIG_LAYOUT_FIELD( low_bandwidth )
ROCKETNET_CONFIG_LAYOUT_FIELD( state_change_callback )
ROCKETNET_CONFIG_LAYOUT_FIELD( time_callback )
ROCKETNET_CONFIG_LAYOUT_FIELD( step_driven )
ROCKETNET_CONFIG_LAYOUT_FIELD( loopback_hub )
ROCKETNET_CONFIG_LAYOUT_FIELD( link_mtus )
ROCKETNET_CONFIG_LAYOUT_FIELD( num_link_mtus )
static_assert( offsetof( ROCKETNET_CONFIG_LAYOUT_PUBLIC, num_link_mtus ) == offsetof( ROCKETNET_CONFIG_LAYOUT_PUBLIC, link_mtus ) + sizeof( int ) * ROCKETNET_MAX_LINK_MTUS, "the client link MTU count follows its entries" );
static_assert( offsetof( struct rocketnet_client_transport_config_t, step_driven ) + sizeof( uint64_t ) == ROCKETNET_CLIENT_TRANSPORT_CONFIG_BYTES_1_PRE_SIMULATOR, "client revision 1 ends at step_driven" );
static_assert( offsetof( struct rocketnet_client_transport_config_t, simulated_loss_percent ) == ROCKETNET_CLIENT_TRANSPORT_CONFIG_BYTES_1_PRE_SIMULATOR, "client revision 2 appends after revision 1" );
static_assert( sizeof( ROCKETNET_CONFIG_LAYOUT_PUBLIC ) == sizeof( ROCKETNET_CONFIG_LAYOUT_TABLE ), "the rocketnet.h client transport config matches its table" );
#undef ROCKETNET_CONFIG_LAYOUT_PUBLIC
#undef ROCKETNET_CONFIG_LAYOUT_TABLE

#define ROCKETNET_CONFIG_LAYOUT_PUBLIC struct rocketnet_server_transport_config_t
#define ROCKETNET_CONFIG_LAYOUT_TABLE struct rocketnet_server_transport_config_table_t
ROCKETNET_SERVER_TRANSPORT_CONFIG_TABLE( ROCKETNET_CONFIG_LAYOUT_INT, ROCKETNET_CONFIG_LAYOUT_UINT64, ROCKETNET_CONFIG_LAYOUT_BYTES, ROCKETNET_CONFIG_LAYOUT_STRING )
ROCKETNET_CONFIG_LAYOUT_FIELD( low_bandwidth )
ROCKETNET_CONFIG_LAYOUT_FIELD( loopback_hub )
ROCKETNET_CONFIG_LAYOUT_FIELD( link_mtus )
ROCKETNET_CONFIG_LAYOUT_FIELD( num_link_mtus )
static_assert( offsetof( ROCKETNET_CONFIG_LAYOUT_PUBLIC, num_link_mtus ) == offsetof( ROCKETNET_CONFIG_LAYOUT_PUBLIC, link_mtus ) + sizeof( int ) * ROCKETNET_MAX_LINK_MTUS, "the server link MTU count follows its entries" );
static_assert( sizeof( ROCKETNET_CONFIG_LAYOUT_PUBLIC ) == sizeof( ROCKETNET_CONFIG_LAYOUT_TABLE ), "the rocketnet.h server transport config matches its table" );
#undef ROCKETNET_CONFIG_LAYOUT_PUBLIC
#undef ROCKETNET_CONFIG_LAYOUT_TABLE

#define ROCKETNET_CONFIG_LAYOUT_PUBLIC struct rocketnet_message_config_t
#define ROCKETNET_CONFIG_LAYOUT_TABLE struct rocketnet_message_config_table_t
ROCKETNET_MESSAGE_CONFIG_TABLE( ROCKETNET_CONFIG_LAYOUT_INT, ROCKETNET_CONFIG_LAYOUT_UINT64, ROCKETNET_CONFIG_LAYOUT_BYTES, ROCKETNET_CONFIG_LAYOUT_STRING )
static_assert( sizeof( ROCKETNET_CONFIG_LAYOUT_PUBLIC ) == sizeof( ROCKETNET_CONFIG_LAYOUT_TABLE ), "the rocketnet.h message config matches its table" );
#undef ROCKETNET_CONFIG_LAYOUT_PUBLIC
#undef ROCKETNET_CONFIG_LAYOUT_TABLE

const struct rocketnet_config_field_t * rocketnet_message_config_fields( int * num_fields )
{
    rocketnet_assert( num_fields );
    *num_fields = (int) ( sizeof( rocketnet_message_config_field_table ) / sizeof( rocketnet_message_config_field_table[0] ) );
    return rocketnet_message_config_field_table;
}

int rocketnet_message_validate_config( const struct rocketnet_message_config_t * config )
{
    // the message config's validation (docs/LOAD.md Table 3): the table's ranges,
    // then the cross rules, each refusal a log line naming the rule. Refuses,
    // never clamps. Allocation-free, safe before init: the sizing functions an
    // application calls before connecting run it.

    return rocketnet_message_validate_config_internal( config, NULL );
}

int rocketnet_message_validate_config_internal( const struct rocketnet_message_config_t * config, int * status )
{
    // docs/ERRORS-AND-LOGGING.md 2.1: every refusal of the message config is
    // CONFIG_OUT_OF_RANGE, and an accepted config is OK.

    struct rocketnet_message_config_t defaults;
    if ( !config )
    {
        rocketnet_message_default_config( &defaults );
        config = &defaults;
    }

    int num_fields = 0;
    const struct rocketnet_config_field_t * fields = rocketnet_message_config_fields( &num_fields );
    if ( !rocketnet_config_validate( "message", config, fields, num_fields ) )
    {
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    const int W = config->reliable_messages_in_flight;
    const int B = config->receive_message_buffer_bytes;
    const int F = ROCKETNET_MESSAGE_FRAGMENT_BYTES;
    const int fragments = ( config->max_message_bytes + F - 1 ) / F;

    // the count bound and the ring index by number % W (6.1, 6.2)

    if ( ( W & ( W - 1 ) ) != 0 )
    {
        rocketnet_error( "message config reliable_messages_in_flight %d is not a power of two", W );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // ring placements are multiples of 16 (4)

    if ( B % 16 != 0 )
    {
        rocketnet_error( "message config receive_message_buffer_bytes %d is not a multiple of 16", B );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // a message that can never fit the receive ring could never be admitted (6.2 liveness)

    if ( config->max_message_bytes > B )
    {
        rocketnet_error( "message config max_message_bytes %d is above receive_message_buffer_bytes %d", config->max_message_bytes, B );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // a block takes one number per fragment, all inside the window (8)

    if ( fragments > W )
    {
        rocketnet_error( "message config max_message_bytes %d needs %d fragments, above reliable_messages_in_flight %d", config->max_message_bytes, fragments, W );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // the sent-packet map holds one entry per packet that carries reliable
    // numbers or unreliable receipt serials; a packet with neither takes no
    // entry. W numbers can be in flight one to a packet inside one round
    // trip, so a map smaller than W evicts entries whose acks are still on
    // the way and the numbers they carried are resent; P >= W is the floor.
    // An entry is evicted only by the P-th tracked packet written after it
    // (acked entries behind a live head keep their places), so no entry goes
    // with its ack on the way while P covers every tracked packet, reliable
    // and receipt-only, resends included, written between a send and the
    // processing of its ack. Past that a reliable entry's numbers are resent
    // and a receipt entry reports LOSS early (6.4, standard/MESSAGES.md m9.1;
    // proofs/tla/RNSentMap.tla NoLiveEviction, MCRNSentMapReceiptEviction.cfg;
    // proofs/tla/RNReceipts.tla EvictMap; docs/roadmap.sexp
    // sent-map-receipts-give-way).

    if ( config->packets_in_flight < W )
    {
        rocketnet_error( "message config packets_in_flight %d is below reliable_messages_in_flight %d", config->packets_in_flight, W );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // the initial timeout must sit inside the configured resend delay range

    if ( config->message_resend_delay_min_ms > config->message_resend_delay_max_ms )
    {
        rocketnet_error( "message config message_resend_delay_min_ms %d is above message_resend_delay_max_ms %d", config->message_resend_delay_min_ms, config->message_resend_delay_max_ms );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    if ( config->message_resend_delay_initial_ms < config->message_resend_delay_min_ms || config->message_resend_delay_initial_ms > config->message_resend_delay_max_ms )
    {
        rocketnet_error( "message config message_resend_delay_initial_ms %d is outside message_resend_delay_min_ms %d to message_resend_delay_max_ms %d", config->message_resend_delay_initial_ms, config->message_resend_delay_min_ms, config->message_resend_delay_max_ms );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // 0 turns the reliable timeout off (the default); a nonzero value is
    // 1000 or more and reserves four initial resend delays

    const int first_delay_ms = config->message_resend_delay_initial_ms;
    if ( config->reliable_message_timeout_ms != 0 &&
         ( config->reliable_message_timeout_ms < 1000 || (int64_t) config->reliable_message_timeout_ms < (int64_t) ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS * (int64_t) first_delay_ms ) )
    {
        rocketnet_error( "message config reliable_message_timeout_ms %d is below 1000 or fits fewer than %d sends of message_resend_delay_initial_ms %d",
                         config->reliable_message_timeout_ms, ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS, config->message_resend_delay_initial_ms );
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    // the resend reserve the region sizes for the send rate and the longest
    // resend delay: past 32-bit descriptor, chunk or span sizes, the region
    // layout refuses it, so validation refuses it too

    rn_region_reserve_sizes_t reserve_sizes;
    if ( !rn_region_reserve_sizes( config, &reserve_sizes ) )
    {
        if ( status )
        {
            *status = ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE;
        }
        return 0;
    }

    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    return 1;
}

const struct rocketnet_config_field_t * rocketnet_client_transport_config_fields( int * num_fields )
{
    rocketnet_assert( num_fields );
    *num_fields = (int) ( sizeof( rocketnet_client_config_fields ) / sizeof( rocketnet_client_config_fields[0] ) );
    return rocketnet_client_config_fields;
}

const struct rocketnet_config_field_t * rocketnet_server_transport_config_fields( int * num_fields )
{
    rocketnet_assert( num_fields );
    *num_fields = (int) ( sizeof( rocketnet_server_config_fields ) / sizeof( rocketnet_server_config_fields[0] ) );
    return rocketnet_server_config_fields;
}

// ----------------------------------------------------------------
//                          the env engine
// ----------------------------------------------------------------

#if ROCKETNET_DEV
bool rocketnet_config_env_var_name( const char * field_name, char * buffer, int buffer_size )
{
    // the public name of a config field's env var: ROCKETNET_<FIELD>, the row's
    // own name uppercased.

    rocketnet_assert( field_name );
    rocketnet_assert( buffer );

    const char * prefix = "ROCKETNET_";
    const int prefix_length = (int) strlen( prefix );
    const int name_length = (int) strlen( field_name );

    if ( prefix_length + name_length + 1 > buffer_size )
    {
        return false;
    }

    memcpy( buffer, prefix, (size_t) prefix_length );

    for ( int i = 0; i < name_length; i++ )
    {
        buffer[prefix_length + i] = (char) toupper( (unsigned char) field_name[i] );
    }

    buffer[prefix_length + name_length] = '\0';

    return true;
}
#endif // #if ROCKETNET_DEV

bool rocketnet_config_env_var_name_for( const char * transport_name, const char * field_name, char * buffer, int buffer_size )
{
    // the per-endpoint derivation: ROCKETNET_<TRANSPORT>_<FIELD>, both parts
    // uppercased. the transport name is short ("server", "client"), so the
    // prefix is assembled first and the same field walk appends the field.

    rocketnet_assert( transport_name );
    rocketnet_assert( field_name );
    rocketnet_assert( buffer );

    char prefix[64];
    const int written = snprintf( prefix, sizeof( prefix ), "ROCKETNET_%s_", transport_name );
    if ( written <= 0 || written >= (int) sizeof( prefix ) )
    {
        return false;
    }

    for ( int i = 0; prefix[i] != '\0'; i++ )
    {
        prefix[i] = (char) toupper( (unsigned char) prefix[i] );
    }

    const int prefix_length = (int) strlen( prefix );
    const int name_length = (int) strlen( field_name );

    if ( prefix_length + name_length + 1 > buffer_size )
    {
        return false;
    }

    memcpy( buffer, prefix, (size_t) prefix_length );

    for ( int i = 0; i < name_length; i++ )
    {
        buffer[prefix_length + i] = (char) toupper( (unsigned char) field_name[i] );
    }

    buffer[prefix_length + name_length] = '\0';

    return true;
}

#endif // #if !defined( ROCKETNET_CONFIG_PARSE_ONLY )

static bool rocketnet_config_numeric_charset( const char * value, bool allow_negative )
{
    // strict full-string numeric parses: the whole value or a loud failure,
    // never a prefix silently accepted. the charset is checked BEFORE the
    // strto* call, because strtoll/strtoull quietly skip leading whitespace
    // and accept '+' and '-' spellings the strict form refuses -- validating
    // after the fact would let " 5" and "+5" ride through.

    const char * cursor = value;
    if ( allow_negative && *cursor == '-' )
    {
        cursor++;
    }

    if ( *cursor == '\0' )
    {
        return false;
    }

    for ( ; *cursor != '\0'; cursor++ )
    {
        if ( *cursor < '0' || *cursor > '9' )
        {
            return false;
        }
    }

    return true;
}

static bool rocketnet_config_parse_int( const char * value, int * out )
{
    if ( !rocketnet_config_numeric_charset( value, true ) )
    {
        return false;
    }

    char * end = NULL;
    errno = 0;
    long long parsed = strtoll( value, &end, 10 );
    if ( end == value || *end != '\0' || errno == ERANGE )
    {
        return false;
    }

    if ( parsed < INT32_MIN || parsed > INT32_MAX )
    {
        return false;
    }

    *out = (int) parsed;

    return true;
}

bool rocketnet_config_parse_int_value( const char * value, int * out )
{
    return rocketnet_config_parse_int( value, out );
}

#if !defined( ROCKETNET_CONFIG_PARSE_ONLY )

static bool rocketnet_config_parse_uint64( const char * value, uint64_t * out )
{
    if ( !rocketnet_config_numeric_charset( value, false ) )
    {
        return false;
    }

    char * end = NULL;
    errno = 0;
    unsigned long long parsed = strtoull( value, &end, 10 );
    if ( end == value || *end != '\0' || errno == ERANGE )
    {
        return false;
    }

    *out = (uint64_t) parsed;

    return true;
}

bool rocketnet_config_parse_int_list_value( const char * value, int * out, int max_entries, int * num_out )
{
    // each entry the strict integer parse, between single commas: an empty
    // entry (",1200", "1492,,1200", "1200,") or one past max_entries refuses
    // the whole value, and out is written only for a value that parses

    rocketnet_assert( value );
    rocketnet_assert( out );
    rocketnet_assert( num_out );

    int entries[64];
    if ( max_entries < 1 || max_entries > (int) ( sizeof( entries ) / sizeof( entries[0] ) ) )
    {
        return false;
    }

    int count = 0;
    const char * cursor = value;

    while ( true )
    {
        const char * comma = strchr( cursor, ',' );
        const size_t length = comma ? (size_t) ( comma - cursor ) : strlen( cursor );

        char entry[16];
        if ( length == 0 || length >= sizeof( entry ) || count >= max_entries )
        {
            return false;
        }

        memcpy( entry, cursor, length );
        entry[length] = '\0';

        if ( !rocketnet_config_parse_int( entry, &entries[count] ) )
        {
            return false;
        }

        count++;

        if ( !comma )
        {
            break;
        }

        cursor = comma + 1;
    }

    memcpy( out, entries, sizeof( int ) * (size_t) count );
    *num_out = count;

    return true;
}

static void rocketnet_config_field_to_string( const void * config, const struct rocketnet_config_field_t * field, char * buffer, int buffer_size )
{
    // stringify a field's current value for the displaced-value log line.
    // secret fields never reach this; the caller redacts first.

    const uint8_t * base = (const uint8_t *) config + field->offset;

    switch ( field->kind )
    {
        case ROCKETNET_CONFIG_KIND_INT:
        {
            int value;
            memcpy( &value, base, sizeof( value ) );
            snprintf( buffer, (size_t) buffer_size, "%d", value );
        }
        break;

        case ROCKETNET_CONFIG_KIND_UINT64:
        {
            uint64_t value;
            memcpy( &value, base, sizeof( value ) );
            snprintf( buffer, (size_t) buffer_size, "%" PRIu64, value );
        }
        break;

        case ROCKETNET_CONFIG_KIND_BYTES:
        {
            if ( rocketnet_base64_encode_data( base, (size_t) field->size, buffer, (size_t) buffer_size ) <= 0 )
            {
                snprintf( buffer, (size_t) buffer_size, "(unprintable)" );
            }
        }
        break;

        case ROCKETNET_CONFIG_KIND_STRING:
        {
            snprintf( buffer, (size_t) buffer_size, "%.*s", field->size, (const char *) base );
        }
        break;

        case ROCKETNET_CONFIG_KIND_INT_LIST:
        {
            // the entries in use as the variable spells them; a count
            // outside the field is printed as the count alone

            // the list is the config's own int array and its count, in host
            // order: read in place, never as bytes

            const int max_entries = field->size / (int) sizeof( int ) - 1;
            const int * list = reinterpret_cast<const int *>( base );
            const int count = list[max_entries];
            if ( count < 0 || count > max_entries )
            {
                (void) snprintf( buffer, (size_t) buffer_size, "(%d entries)", count );
                break;
            }

            buffer[0] = '\0';
            for ( int i = 0; i < count; i++ )
            {
                const size_t used = strlen( buffer );
                (void) snprintf( buffer + used, (size_t) buffer_size - used, "%s%d", i > 0 ? "," : "", list[i] );
            }
        }
        break;

        default:
        {
            snprintf( buffer, (size_t) buffer_size, "(unknown kind)" );
        }
        break;
    }
}

bool rocketnet_config_apply_env_uint64( const char * transport_name, const char * field_name, uint64_t * out )
{
    rocketnet_assert( transport_name );
    rocketnet_assert( field_name );
    rocketnet_assert( out );

    char env_name[128];
    if ( !rocketnet_config_env_var_name_for( transport_name, field_name, env_name, sizeof( env_name ) ) )
    {
        rocketnet_error( "%s config field name \"%s\" does not fit an env var name", transport_name, field_name );
        return false;
    }

    char value[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    const int found = rocketnet_platform_getenv( env_name, value, sizeof( value ) );
    if ( found < 0 )
    {
        rocketnet_error( "%s config could not parse %s as an unsigned 64 bit integer: longer than %d characters", transport_name, env_name, (int) sizeof( value ) - 1 );
        return false;
    }

    if ( found == 0 )
    {
        return true;
    }

    if ( value[0] == '\0' )
    {
        rocketnet_info( "%s config ignores empty %s (set a value, or unset the variable)", transport_name, env_name );
        return true;
    }

    // the value the override displaces, kept before the parse so the
    // override line names what it replaced: the same audit trail the
    // table pass writes (rocketnet_config_apply_env_value)

    const uint64_t displaced = *out;

    uint64_t parsed = 0;
    if ( !rocketnet_config_parse_uint64( value, &parsed ) )
    {
        rocketnet_error( "%s config could not parse %s=\"%s\" as an unsigned 64 bit integer", transport_name, env_name, value );
        return false;
    }

    *out = parsed;

    rocketnet_info( "%s config override %s=%s (displaces %" PRIu64 ")", transport_name, env_name, value, displaced );

    return true;
}

// The decode staging seam, compiled into the unit suite's hook library only
// (ROCKETNET_DEV): the BYTES case below hands its base64
// staging to the hook on both of its exits, after the staging is done with,
// so a unit case reads what a secret field's staging still holds
// (test_unit_secrets_wiped.cpp).
#if ROCKETNET_DEV
void ( *rocketnet_config_decode_staging_hook )( const uint8_t * staging, int bytes ) = NULL;
#define ROCKETNET_CONFIG_DECODE_STAGING_SEEN( staging, bytes ) do { if ( rocketnet_config_decode_staging_hook ) { rocketnet_config_decode_staging_hook( staging, bytes ); } } while ( 0 )
#else
#define ROCKETNET_CONFIG_DECODE_STAGING_SEEN( staging, bytes ) do {} while ( 0 )
#endif // #if ROCKETNET_DEV

static bool rocketnet_config_apply_env_value( const char * transport_name, void * config, const struct rocketnet_config_field_t * field,
                                              const char * env_name, const char * value )
{
    // one field's env value, set and non-empty in value. The caller wipes value
    // afterwards, on every exit, since a secret field's value is a secret.

    const bool secret = ( field->flags & ROCKETNET_CONFIG_SECRET ) != 0;

    char displaced[192];
    if ( secret )
    {
        snprintf( displaced, sizeof( displaced ), "(redacted)" );
    }
    else
    {
        rocketnet_config_field_to_string( config, field, displaced, sizeof( displaced ) );
    }

    uint8_t * base = (uint8_t *) config + field->offset;

    switch ( field->kind )
    {
        case ROCKETNET_CONFIG_KIND_INT:
        {
            int parsed;
            if ( !rocketnet_config_parse_int( value, &parsed ) )
            {
                // the failing value is never echoed for a secret field
                // -- a mistyped secret is still a secret

                rocketnet_error( "%s config could not parse %s=\"%s\" as an integer", transport_name, env_name, secret ? "(redacted)" : value );
                return false;
            }

            memcpy( base, &parsed, sizeof( parsed ) );
        }
        break;

        case ROCKETNET_CONFIG_KIND_UINT64:
        {
            uint64_t parsed;
            if ( !rocketnet_config_parse_uint64( value, &parsed ) )
            {
                rocketnet_error( "%s config could not parse %s=\"%s\" as an unsigned 64 bit integer", transport_name, env_name, secret ? "(redacted)" : value );
                return false;
            }

            memcpy( base, &parsed, sizeof( parsed ) );
        }
        break;

        case ROCKETNET_CONFIG_KIND_BYTES:
        {
            uint8_t decoded[256];
            if ( field->size > (int) sizeof( decoded ) )
            {
                // a real check, not an assert compiled out of release:
                // a table field wider than the decode staging refuses
                // rather than truncating

                rocketnet_error( "%s config field \"%s\" is wider than the decode staging (%d > %d)", transport_name, field->name, field->size, (int) sizeof( decoded ) );
                return false;
            }

            const int decoded_bytes = rocketnet_base64_decode_data( value, decoded, (size_t) field->size );
            const bool decoded_whole = decoded_bytes == field->size;
            if ( decoded_whole )
            {
                memcpy( base, decoded, (size_t) field->size );
            }

            // the staging holds the decoded bytes, a secret key's among
            // them, on the parse and on a refused decode alike: wiped
            // before either exit

            sodium_memzero( decoded, sizeof( decoded ) );
            ROCKETNET_CONFIG_DECODE_STAGING_SEEN( decoded, field->size );

            if ( !decoded_whole )
            {
                rocketnet_error( "%s config could not parse %s as base64 of exactly %d bytes", transport_name, env_name, field->size );
                return false;
            }
        }
        break;

        case ROCKETNET_CONFIG_KIND_STRING:
        {
            if ( (int) strlen( value ) >= field->size )
            {
                rocketnet_error( "%s config %s value is too long (%d character maximum)", transport_name, env_name, field->size - 1 );
                return false;
            }

            snprintf( (char *) base, (size_t) field->size, "%s", value );
        }
        break;

        case ROCKETNET_CONFIG_KIND_INT_LIST:
        {
            // the entries, then the count after them; entries past the
            // count keep what they held, as the struct form leaves them

            const int max_entries = field->size / (int) sizeof( int ) - 1;
            int entries[ROCKETNET_MAX_LINK_MTUS];
            int count = 0;
            if ( max_entries > (int) ( sizeof( entries ) / sizeof( entries[0] ) ) || !rocketnet_config_parse_int_list_value( value, entries, max_entries, &count ) )
            {
                rocketnet_error( "%s config could not parse %s=\"%s\" as a list of 1 to %d integers joined by commas", transport_name, env_name, secret ? "(redacted)" : value, max_entries );
                return false;
            }

            int * list = reinterpret_cast<int *>( base );
            memcpy( list, entries, sizeof( int ) * (size_t) count );
            list[max_entries] = count;
        }
        break;

        default:
        {
            rocketnet_error( "%s config field \"%s\" has an unknown kind %d", transport_name, field->name, field->kind );
            return false;
        }
    }

    // the override, logged loudly with what it displaced: the audit
    // trail that keeps the default < struct < env layering honest

    rocketnet_info( "%s config override %s=%s (displaces %s)", transport_name, env_name, secret ? "(redacted)" : value, displaced );

    return true;
}

bool rocketnet_config_apply_env( const char * transport_name, void * config, const struct rocketnet_config_field_t * fields, int num_fields )
{
    rocketnet_assert( transport_name );
    rocketnet_assert( config );
    rocketnet_assert( fields );

    for ( int i = 0; i < num_fields; i++ )
    {
        const struct rocketnet_config_field_t * field = &fields[i];
        if ( ( field->flags & ROCKETNET_CONFIG_NO_ENV ) != 0 )
        {
            continue;
        }

        char env_name[128];
        if ( !rocketnet_config_env_var_name_for( transport_name, field->name, env_name, sizeof( env_name ) ) )
        {
            rocketnet_error( "%s config field name \"%s\" does not fit an env var name", transport_name, field->name );
            return false;
        }

        char value[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
        const int found = rocketnet_platform_getenv( env_name, value, sizeof( value ) );
        if ( found == 0 )
        {
            continue;
        }

        if ( found < 0 )
        {
            rocketnet_error( "%s config %s value is too long (%d character maximum)", transport_name, env_name, (int) sizeof( value ) - 1 );
            return false;
        }

        if ( value[0] == '\0' )
        {
            rocketnet_info( "%s config ignores empty %s (set a value, or unset the variable)", transport_name, env_name );
            continue;
        }

        const bool applied = rocketnet_config_apply_env_value( transport_name, config, field, env_name, value );
        sodium_memzero( value, sizeof( value ) );
        if ( !applied )
        {
            return false;
        }
    }

    return true;
}

bool rocketnet_config_warn_retired_server_env( void )
{
    char value[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    const int found = rocketnet_platform_getenv( "ROCKETNET_SERVER_NUM_XDP_QUEUES", value, sizeof( value ) );
    sodium_memzero( value, sizeof( value ) );
    if ( found == 0 )
    {
        return false;
    }

    rocketnet_warn( "server config: ROCKETNET_SERVER_NUM_XDP_QUEUES is no longer read and has no effect. Each transport has its own network thread count: "
                    "ROCKETNET_SERVER_NUM_XDP_THREADS, ROCKETNET_SERVER_NUM_GSO_WORKERS, ROCKETNET_SERVER_NUM_IO_URING_WORKERS, "
                    "ROCKETNET_SERVER_NUM_RIO_LANES, ROCKETNET_SERVER_NUM_IOCP_COMPLETION_WORKERS, ROCKETNET_SERVER_NUM_IOCP_SEND_THREADS, "
                    "ROCKETNET_SERVER_NUM_MSGX_TRANSMIT_WORKERS (docs/ENVIRONMENT.md)" );
    return true;
}

bool rocketnet_config_validate( const char * transport_name, const void * config, const struct rocketnet_config_field_t * fields, int num_fields )
{
    rocketnet_assert( transport_name );
    rocketnet_assert( config );
    rocketnet_assert( fields );

    for ( int i = 0; i < num_fields; i++ )
    {
        const struct rocketnet_config_field_t * field = &fields[i];

        const uint8_t * base = (const uint8_t *) config + field->offset;

        switch ( field->kind )
        {
            case ROCKETNET_CONFIG_KIND_INT:
            {
                int value;
                memcpy( &value, base, sizeof( value ) );
                if ( value == 0 && ( field->flags & ROCKETNET_CONFIG_ZERO_MEANS_DEFAULT ) != 0 )
                {
                    break;
                }

                if ( (int64_t) value < field->min_value || (int64_t) value > field->max_value )
                {
                    rocketnet_error( "%s config %s %d is out of range (%" PRId64 " to %" PRId64 "%s)", transport_name, field->name, value,
                                     field->min_value, field->max_value,
                                     ( field->flags & ROCKETNET_CONFIG_ZERO_MEANS_DEFAULT ) != 0 ? ", or zero for the default" : "" );
                    return false;
                }
            }
            break;

            case ROCKETNET_CONFIG_KIND_UINT64:
            {
                // a row whose max is above its min has that range (the
                // step_driven row's 0 .. 1); a 0 .. 0 row takes any value

                if ( field->max_value > field->min_value )
                {
                    uint64_t value;
                    memcpy( &value, base, sizeof( value ) );
                    if ( value < (uint64_t) field->min_value || value > (uint64_t) field->max_value )
                    {
                        rocketnet_error( "%s config %s %" PRIu64 " is out of range (%" PRId64 " to %" PRId64 ")", transport_name, field->name, value, field->min_value, field->max_value );
                        return false;
                    }
                }
            }
            break;

            case ROCKETNET_CONFIG_KIND_BYTES:
            case ROCKETNET_CONFIG_KIND_INT_LIST:
            {
                // any value of the full width is structurally valid;
                // semantic checks (keys present, and so on) stay with the
                // transport that owns the meaning. The link MTU list's checks
                // each have their own status (rocketnet_config_link_mtus_status),
                // run by the creates on the resolved config, not this range walk
            }
            break;

            case ROCKETNET_CONFIG_KIND_STRING:
            {
                bool terminated = false;
                for ( int j = 0; j < field->size; j++ )
                {
                    if ( base[j] == '\0' )
                    {
                        terminated = true;
                        break;
                    }
                }

                if ( !terminated )
                {
                    rocketnet_error( "%s config %s is not a terminated string", transport_name, field->name );
                    return false;
                }
            }
            break;

            default:
            {
                rocketnet_error( "%s config field \"%s\" has an unknown kind %d", transport_name, field->name, field->kind );
                return false;
            }
        }
    }

    return true;
}

int rocketnet_config_link_mtus_status( const char * endpoint, const int * link_mtus, int num_link_mtus )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( link_mtus );

    switch ( rocketnet_link_mtus_check( link_mtus, num_link_mtus ) )
    {
        case ROCKETNET_LINK_MTUS_VALID:
            return ROCKETNET_STATUS_OK;

        case ROCKETNET_LINK_MTUS_EMPTY:
            rocketnet_error( "%s config num_link_mtus %d is outside 1 .. %d", endpoint, num_link_mtus, ROCKETNET_MAX_LINK_MTUS );
            return ROCKETNET_STATUS_LINK_MTUS_EMPTY;

        case ROCKETNET_LINK_MTUS_NOT_DESCENDING:
            rocketnet_error( "%s config link_mtus is not largest first, each entry below the one before it", endpoint );
            return ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING;

        case ROCKETNET_LINK_MTUS_TOO_LARGE:
            rocketnet_error( "%s config link_mtus entry %d is above %d", endpoint, link_mtus[0], ROCKETNET_LINK_MTU_MAX );
            return ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE;

        default:
            rocketnet_error( "%s config link_mtus entry %d is below %d, the smallest IPv4 link that carries the connection request", endpoint, link_mtus[num_link_mtus - 1], ROCKETNET_LINK_MTU_MIN );
            return ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL;
    }
}

int rocketnet_config_link_mtus_message_status( const char * endpoint, const int * link_mtus, int num_link_mtus, const struct rocketnet_message_config_t * message )
{
    rocketnet_assert( endpoint );
    rocketnet_assert( link_mtus );
    rocketnet_assert( message );

    // a block takes one window number per fragment (rocketnet_message_validate_config_internal's
    // rule 8), each fragment one block stride of the smallest packet size the list gives

    const int packet_bytes = rocketnet_link_mtus_smallest_packet_bytes( link_mtus, num_link_mtus );
    const int stride = rocketnet_link_mtu_block_stride( packet_bytes );
    const int fragments = (int) ( ( (int64_t) message->max_message_bytes + stride - 1 ) / stride );

    if ( fragments > message->reliable_messages_in_flight )
    {
        rocketnet_error( "%s config max_message_bytes %d needs %d fragments of %d bytes at the %d-byte packets of link MTU %d, above reliable_messages_in_flight %d",
                         endpoint, message->max_message_bytes, fragments, stride, packet_bytes, link_mtus[num_link_mtus - 1], message->reliable_messages_in_flight );
        return ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES;
    }

    return ROCKETNET_STATUS_OK;
}

bool rocketnet_public_link_simulator_development( void )
{
    return ROCKETNET_DEV != 0;
}

bool rocketnet_development_values_refused( void )
{
#if ROCKETNET_DEV
    return false;
#else
    return true;
#endif // #if ROCKETNET_DEV
}

bool rocketnet_config_packet_filter_refused( const char * side, const uint8_t * filter )
{
    rocketnet_assert( side );
    rocketnet_assert( filter );

    static const uint8_t test_filter[ROCKETNET_FILTER_VALUE_BYTES] = ROCKETNET_TEST_FILTER_VALUE;
    if ( !rocketnet_development_values_refused() || memcmp( filter, test_filter, sizeof( test_filter ) ) != 0 )
    {
        return false;
    }

    rocketnet_error( "%s packet_filter is the published test filter; a production build (ROCKETNET_DEV=0) refuses it: set your own in the config or ROCKETNET_%s_PACKET_FILTER", side, side[0] == 'c' ? "CLIENT" : "SERVER" );
    return true;
}

bool rocketnet_config_validate_public_link_simulator( const char * transport_name, const void * config, const struct rocketnet_config_field_t * fields, int num_fields, bool development )
{
    rocketnet_assert( transport_name );
    rocketnet_assert( config );
    rocketnet_assert( fields );

    if ( development )
    {
        return true;
    }

    static const char * simulator_names[] = {
        "simulated_loss_percent",
        "simulated_latency_ms",
        "simulated_jitter_ms",
        "simulated_duplicate_percent",
        "simulated_drop_every_nth",
        "simulated_reverse_window"
    };

    for ( int i = 0; i < num_fields; i++ )
    {
        const struct rocketnet_config_field_t * field = &fields[i];
        if ( field->kind != ROCKETNET_CONFIG_KIND_INT )
        {
            continue;
        }

        bool simulator_field = false;
        for ( int j = 0; j < (int) ( sizeof( simulator_names ) / sizeof( simulator_names[0] ) ); j++ )
        {
            if ( strcmp( field->name, simulator_names[j] ) == 0 )
            {
                simulator_field = true;
                break;
            }
        }

        if ( !simulator_field )
        {
            continue;
        }

        int value;
        memcpy( &value, (const uint8_t *) config + field->offset, sizeof( value ) );
        if ( value != 0 )
        {
            rocketnet_error( "%s config %s %d is development only: the public link simulator is not available in a production library", transport_name, field->name, value );
            return false;
        }
    }

    return true;
}

// ----------------------------------------------------------------
//                        the transport list
// ----------------------------------------------------------------

static int rocketnet_transport_id_from_name( const char * name, int name_length )
{
    for ( int i = 0; i < ROCKETNET_NUM_TRANSPORTS; i++ )
    {
        if ( (int) strlen( rocketnet_transport_name( i ) ) == name_length && memcmp( rocketnet_transport_name( i ), name, (size_t) name_length ) == 0 )
        {
            return i;
        }
    }

    return -1;
}

bool rocketnet_transport_order_parse( const char * value, const int * available, int num_available, struct rocketnet_transport_order_t * transport_order, bool server )
{
    rocketnet_assert( available );
    rocketnet_assert( num_available > 0 );
    rocketnet_assert( num_available <= ROCKETNET_MAX_TRANSPORT_CANDIDATES );
    rocketnet_assert( transport_order );

    memset( transport_order, 0, sizeof( struct rocketnet_transport_order_t ) );

    // auto -- explicitly, or as the zero value -- expands to the
    // platform's recommended order for this endpoint

    bool is_auto = value == NULL;
    if ( !is_auto )
    {
        // trimmed whole-value comparison so " auto " and "" behave

        const char * start = value;
        while ( *start == ' ' || *start == '\t' )
        {
            start++;
        }

        const char * end = start + strlen( start );
        while ( end > start && ( end[-1] == ' ' || end[-1] == '\t' ) )
        {
            end--;
        }

        if ( end == start || ( end - start == 4 && memcmp( start, "auto", 4 ) == 0 ) )
        {
            is_auto = true;
        }
    }

    if ( is_auto )
    {
        // pin-only transports are never chosen by auto; a pin selects them

        for ( int i = 0; i < num_available; i++ )
        {
            if ( rocketnet_transport_pin_only( available[i], server ) )
            {
                continue;
            }

            if ( transport_order->num_candidates >= ROCKETNET_MAX_TRANSPORT_CANDIDATES )
            {
                rocketnet_error( "transport list \"%s\" has too many candidates (%d maximum)", value ? value : "auto", ROCKETNET_MAX_TRANSPORT_CANDIDATES );
                return false;
            }

            transport_order->candidates[transport_order->num_candidates++] = available[i];
        }

        return true;
    }

    // a pin-only transport is applicable only as the sole name of a list
    // (standard/TRANSPORT.md t2.4); in a longer list it is skipped (rule 4)

    const bool sole_name = strchr( value, ',' ) == NULL;
    const char * cursor = value;

    while ( true )
    {
        const char * comma = strchr( cursor, ',' );
        const char * token_end = comma ? comma : cursor + strlen( cursor );

        const char * name = cursor;
        while ( name < token_end && ( *name == ' ' || *name == '\t' ) )
        {
            name++;
        }

        const char * name_end = token_end;
        while ( name_end > name && ( name_end[-1] == ' ' || name_end[-1] == '\t' ) )
        {
            name_end--;
        }

        const int name_length = (int) ( name_end - name );

        if ( name_length == 0 )
        {
            rocketnet_error( "empty transport name in transport list \"%s\" (valid names: %s)", value, rocketnet_transport_names() );
            return false;
        }

        if ( name_length == 4 && memcmp( name, "auto", 4 ) == 0 )
        {
            rocketnet_error( "\"auto\" must stand alone, not ride a transport list (\"%s\")", value );
            return false;
        }

        const int transport = rocketnet_transport_id_from_name( name, name_length );
        if ( transport < 0 )
        {
            rocketnet_error( "unknown transport \"%.*s\" in transport list \"%s\" (valid names: %s)", name_length, name, value, rocketnet_transport_names() );
            return false;
        }

        bool transport_available = false;
        for ( int i = 0; i < num_available; i++ )
        {
            if ( available[i] == transport )
            {
                transport_available = true;
                break;
            }
        }

        const bool pin_only_in_list = transport_available && !sole_name && rocketnet_transport_pin_only( transport, server );
        if ( pin_only_in_list )
        {
            transport_available = false;
        }

        if ( transport_available )
        {
            if ( transport_order->num_candidates >= ROCKETNET_MAX_TRANSPORT_CANDIDATES )
            {
                rocketnet_error( "transport list \"%s\" has too many candidates (%d maximum)", value, ROCKETNET_MAX_TRANSPORT_CANDIDATES );
                return false;
            }

            transport_order->candidates[transport_order->num_candidates++] = transport;
        }
        else
        {
            // known transport, absent here: ignored so one fleet-wide
            // config line deploys unmodified to heterogeneous boxes. the
            // skip list is bounded like the candidate list -- overflowing
            // it silently would under-name the exhausted report.

            if ( transport_order->num_skipped >= ROCKETNET_MAX_TRANSPORT_CANDIDATES )
            {
                rocketnet_error( "transport list \"%s\" has too many skipped names (%d maximum)", value, ROCKETNET_MAX_TRANSPORT_CANDIDATES );
                return false;
            }

            transport_order->skipped[transport_order->num_skipped++] = transport;
            if ( pin_only_in_list )
            {
                rocketnet_info( "transport %.*s is pin-only: applicable only as the sole name of a list, not in \"%s\". skipped", name_length, name, value );
            }
            else
            {
                rocketnet_info( "transport %.*s is not available here. skipped", name_length, name );
            }
        }

        if ( !comma )
        {
            break;
        }

        cursor = comma + 1;
    }

    // a list whose every name was skipped names no transport for this endpoint
    // at all -- a fleet-wide line read by an endpoint it was not addressing
    // (ROCKETNET_SERVER_TRANSPORT=gso and ROCKETNET_CLIENT_TRANSPORT=gso on a box that also runs a client). bricking
    // that endpoint would break the one-line-deploys-everywhere guarantee
    // the ignore rule exists for, so the endpoint falls to its own auto
    // order, loudly. a list with at least one applicable candidate keeps
    // full pin semantics: those candidates and only those, refusal is
    // failure. (ruled on review, inside the ignore rule.)

    if ( transport_order->num_candidates == 0 )
    {
        char auto_names[128];
        auto_names[0] = '\0';
        for ( int i = 0; i < num_available; i++ )
        {
            if ( rocketnet_transport_pin_only( available[i], server ) )
            {
                continue;
            }

            const size_t used = strlen( auto_names );
            snprintf( auto_names + used, sizeof( auto_names ) - used, "%s%s", used > 0 ? "," : "", rocketnet_transport_name( available[i] ) );
        }

        rocketnet_warn( "transport list \"%s\" names no transport for this endpoint on this platform. using auto (%s)", value, auto_names );

        // pin-only transports are never chosen by auto; a pin selects them

        for ( int i = 0; i < num_available; i++ )
        {
            if ( rocketnet_transport_pin_only( available[i], server ) )
            {
                continue;
            }

            if ( transport_order->num_candidates >= ROCKETNET_MAX_TRANSPORT_CANDIDATES )
            {
                rocketnet_error( "transport list \"%s\" has too many candidates (%d maximum)", value, ROCKETNET_MAX_TRANSPORT_CANDIDATES );
                return false;
            }

            transport_order->candidates[transport_order->num_candidates++] = available[i];
        }
    }

    return true;
}

#endif // #if !defined( ROCKETNET_CONFIG_PARSE_ONLY )
