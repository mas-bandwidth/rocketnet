/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// A production build (ROCKETNET_DEV=0) refuses a server whose config carries
// the published development server key, recognized by its key id: anyone can
// mint a token the server accepts under the published key, a full
// authentication bypass, and open every token sealed under it. The refusal
// comes before any socket opens. The key itself is not in a production build;
// the test vectors carry it.
//
// A development build accepts what this checks is refused, so the case is
// registered in the production unit suite only.

#include "test_unit_registry.h"
#include "unit_shutdown.h"

#include "rocketnet_internal.h"
#include "rocketnet_config.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_test_vectors.h"
#include "loopback_hub.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !ROCKETNET_DEV

#define check rocketnet_unit_check

// a production key, a protocol id and a packet filter of the caller's own, so
// the development-key check is the only refusal the config can reach. The
// transport is the in-memory loopback (with the test hub), so a refusal that
// regressed would create a server here and fail the check, never bind a
// real socket.
static void production_config( struct rocketnet_server_transport_config_t * config )
{
    rocketnet_server_transport_default_config_current( config );
    memset( config->packet_filter, 0x5A, sizeof( config->packet_filter ) );
    memset( config->server_key, 0x44, sizeof( config->server_key ) );
    config->protocol_id = 1;
    snprintf( config->transport, sizeof( config->transport ), "%s", "loopback" );
    config->loopback_hub = rocketnet_test_loopback_hub();
}

// a create the case expected refused: NULL; one that was not is destroyed
// before the check fails, so the case leaves nothing behind
static bool dev_keys_refused( struct rocketnet_server_transport_t * server )
{
    if ( server )
    {
        rn_test_server_transport_stop_and_destroy( server );
        return false;
    }
    return true;
}

static void test_dev_keys_refused_in_production()
{
    // the development server key

    {
        struct rocketnet_server_transport_config_t config;
        production_config( &config );
        memcpy( config.server_key, rocketnet_test_server_key, sizeof( config.server_key ) );
        uint8_t key_id[ROCKETNET_SERVER_KEY_ID_BYTES];
        rocketnet_server_key_id( key_id, config.server_key );
        check( rocketnet_server_key_id_is_dev( key_id ) );
        int status = -1;
        check( dev_keys_refused( rocketnet_server_transport_create_current_internal( NULL, "127.0.0.1:12345", &config, 1000.0, &status ) ) );
        check( status == ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION );
    }
}

REGISTER_UNIT_TEST( test_dev_keys_refused_in_production );

// The refusal comes after the transport's own block is allocated, so the
// refused create must return it: a counting allocator sees nothing left live
// after each refusal (with a status pointer, and with none, which the refusal
// must not write through).

struct dev_keys_allocator_t
{
    int live;
    int calls;
};

static void * dev_keys_allocate( void * context, size_t bytes )
{
    dev_keys_allocator_t * state = (dev_keys_allocator_t *) context;
    ++state->calls;
    void * pointer = malloc( bytes );
    if ( pointer )
    {
        ++state->live;
    }

    return pointer;
}

static void dev_keys_release( void * context, void * pointer )
{
    dev_keys_allocator_t * state = (dev_keys_allocator_t *) context;
    --state->live;
    free( pointer );
}

static void test_dev_keys_refusal_leaves_nothing_live()
{
    dev_keys_allocator_t state = { 0, 0 };

    // the worker starts initialized: terminate, install the counting
    // allocator, and initialize with its state as the context
    check( rocketnet_test_loopback_hub_release() );
    check( rocketnet_term_internal() == ROCKETNET_STATUS_OK );
    int status = -1;
    check( rocketnet_init_internal( &state, dev_keys_allocate, dev_keys_release, &status ) );
    check( status == ROCKETNET_STATUS_OK );

    // the loopback hub the configs name comes from the counting allocator
    // too; it is made by the first config, before any live count is read
    rocketnet_test_loopback_hub_context( &state );

    for ( int with_status = 0; with_status <= 1; ++with_status )
    {
        struct rocketnet_server_transport_config_t config;
        production_config( &config );
        memcpy( config.server_key, rocketnet_test_server_key, sizeof( config.server_key ) );

        const int live = state.live;
        const int calls = state.calls;
        status = -1;
        check( dev_keys_refused( rocketnet_server_transport_create_current_internal( &state, "127.0.0.1:12345", &config, 1000.0, with_status ? &status : NULL ) ) );
        check( status == ( with_status ? (int) ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION : -1 ) );
        check( state.calls > calls );
        check( state.live == live );
    }

    // a clean term, then the default allocator back for the worker's own term
    check( rocketnet_test_loopback_hub_release() );
    check( rocketnet_term_internal() == ROCKETNET_STATUS_OK );
    check( state.live == 0 );
    check( rocketnet_allocator_internal( rocketnet_default_malloc_function, rocketnet_default_free_function ) == ROCKETNET_STATUS_OK );
}

REGISTER_UNIT_TEST( test_dev_keys_refusal_leaves_nothing_live );

#endif // #if !ROCKETNET_DEV
