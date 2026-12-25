/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "test_unit_registry.h"
#include "suite_runner.h"

#include "../sdk/rocketnet_internal.h"
#include "../sdk/rocketnet_server_socket.h"
#include "../sdk/rocketnet_driver.h"

// The xdp server's receive delivery (sdk/rocketnet_receive_delivery_check.h,
// proofs/tla/RNReceiveHandoff.tla DeliveredByNextCall): every receive call
// returns every datagram a worker pass staged before the call began, so no
// client input waits an extra server update. The worker's passes and main's
// calls are stepped on this thread in a fixed order on a one-queue fixture
// with no kernel resources: no socket, no worker thread, no clock.

#if defined( __linux__ ) && ROCKETNET_XDP && ROCKETNET_DEV

static void test_receive_delivery_xdp()
{
    rocketnet_unit_check( rocketnet_server_socket_test_receive_delivery() );
}

REGISTER_UNIT_TEST( test_receive_delivery_xdp );

// a queue the call reaches after its budget ended returns nothing but
// still moves its roles on, and is served first at the next call
static void test_receive_budget_spent_xdp()
{
    rocketnet_unit_check( rocketnet_server_socket_test_receive_budget_spent() );
}

REGISTER_UNIT_TEST( test_receive_budget_spent_xdp );

// a queue whose last datagram ends the budget exactly is where the budget
// ended: a later queue still holding datagrams is served first at the next
// call, however often the earlier queue fills the budget exactly
static void test_receive_budget_exact_xdp()
{
    rocketnet_unit_check( rocketnet_server_socket_test_receive_budget_exact() );
}

REGISTER_UNIT_TEST( test_receive_budget_exact_xdp );

// what the worker received that main never took is counted once, at the stop,
// through the xdp table's receive_drop_totals: the feed of RECEIVE_DROPPED_STOPPED
static void test_stop_counts_xdp()
{
    const rocketnet_transport_definition_t * xdp = rocketnet_transport_definition( ROCKETNET_TRANSPORT_XDP );
    rocketnet_unit_check( xdp && xdp->backend && xdp->backend->server );
    rocketnet_unit_check( rocketnet_server_socket_test_stop_counts( xdp->backend->server ) );
}

REGISTER_UNIT_TEST( test_stop_counts_xdp );

#endif // #if defined( __linux__ ) && ROCKETNET_XDP && ROCKETNET_DEV
