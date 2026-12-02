/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/
#include "sealed_token_harness.h"
#include <string.h>

static void test_token_verify_budget_tracks_hosts()
{
    const char * hosts[] = { "198.51.100.7:10000", "[2001:db8::7]:10000" };

    for ( int family = 0; family < 2; ++family )
    {
        struct rocketnet_token_verify_budget_t budget;
        memset( &budget, 0, sizeof( budget ) );

        struct rocketnet_address_t source;
        rocketnet_unit_check( rocketnet_address_parse( &source, hosts[family] ) );

        for ( int i = 0; i < ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET; ++i )
        {
            source.port = (uint16_t) ( 10000 + i );
            rocketnet_unit_check( rocketnet_token_verify_budget_allow( &budget, &source, 1000 ) );

            rocketnet_token_verify_budget_record_failure( &budget, &source, 1000 );
        }

        source.port = 20000;
        rocketnet_unit_check( !rocketnet_token_verify_budget_allow( &budget, &source, 1000 ) );

        struct rocketnet_address_t other;
        rocketnet_unit_check( rocketnet_address_parse( &other, family ? "[2001:db8::8]:20000" : "198.51.100.8:20000" ) );
        rocketnet_unit_check( rocketnet_token_verify_budget_allow( &budget, &other, 1000 ) );
        rocketnet_unit_check( rocketnet_token_verify_budget_allow( &budget, &source,
                                                                       1000 + ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS ) );
    }
}

REGISTER_UNIT_TEST( test_token_verify_budget_tracks_hosts );

static void test_token_verify_budget_window_restarts_on_backwards_clock()
{
    // a host clock stepped back (an NTP step, a VM resume) starts a fresh
    // window: a recorded failure refuses its source for at most the window
    // length of clock movement in either direction
    // (proofs/tla/RNSecurityTables.tla FloodWindowBounded).

    struct rocketnet_token_verify_budget_t budget;
    memset( &budget, 0, sizeof( budget ) );

    struct rocketnet_address_t source;
    rocketnet_unit_check( rocketnet_address_parse( &source, "198.51.100.7:10000" ) );

    for ( int i = 0; i < ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET; ++i )
    {
        rocketnet_unit_check( rocketnet_token_verify_budget_allow( &budget, &source, 1000 ) );

        rocketnet_token_verify_budget_record_failure( &budget, &source, 1000 );
    }

    rocketnet_unit_check( !rocketnet_token_verify_budget_allow( &budget, &source, 1000 ) );
    rocketnet_unit_check( rocketnet_token_verify_budget_allow( &budget, &source, 900 ) );
    rocketnet_unit_check( budget.window_start == 900 );
    rocketnet_unit_check( budget.failure_count == 0 );
}

REGISTER_UNIT_TEST( test_token_verify_budget_window_restarts_on_backwards_clock );

// One source takes one slot however often it fails, so the table holds as
// many sources as it has slots: S fails twice, 62 others once each, and B,
// the 64th source, is still remembered. With the global budget then spent
// (S fails again until 90), B is refused. The table full, a 65th source is
// counted but not remembered and writes nothing past the table. The next
// window forgets every source: S is verified again once the new window's
// budget is spent by others.

struct rn_token_verify_budget_guarded_t
{
    struct rocketnet_token_verify_budget_t budget;
    uint8_t guard[64];
};

static void token_verify_budget_source( struct rocketnet_address_t * address, int index )
{
    memset( address, 0, sizeof( *address ) );
    address->type = ROCKETNET_ADDRESS_IPV4;
    address->data.ipv4[0] = 10;
    address->data.ipv4[1] = (uint8_t) ( index >> 8 );
    address->data.ipv4[2] = (uint8_t) index;
    address->data.ipv4[3] = 1;
    address->port = 40000;
}

static void test_token_verify_budget_one_slot_per_source()
{
    struct rn_token_verify_budget_guarded_t guarded;
    memset( &guarded, 0, sizeof( guarded ) );
    struct rocketnet_token_verify_budget_t * budget = &guarded.budget;

    struct rocketnet_address_t s, b, extra;
    token_verify_budget_source( &s, 1000 );
    token_verify_budget_source( &b, 2000 );
    token_verify_budget_source( &extra, 3000 );

    rocketnet_token_verify_budget_record_failure( budget, &s, 1000 );
    rocketnet_token_verify_budget_record_failure( budget, &s, 1000 );
    for ( int i = 0; i < ROCKETNET_TOKEN_VERIFY_TABLE_SLOTS - 2; ++i )
    {
        struct rocketnet_address_t other;
        token_verify_budget_source( &other, i );
        rocketnet_token_verify_budget_record_failure( budget, &other, 1000 );
    }
    rocketnet_token_verify_budget_record_failure( budget, &b, 1000 );
    rocketnet_token_verify_budget_record_failure( budget, &extra, 1000 );

    while ( budget->failure_count < ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET )
    {
        rocketnet_token_verify_budget_record_failure( budget, &s, 1000 );
    }

    rocketnet_unit_check( !rocketnet_token_verify_budget_allow( budget, &s, 1000 ) );
    rocketnet_unit_check( !rocketnet_token_verify_budget_allow( budget, &b, 1000 ) );
    rocketnet_unit_check( rocketnet_token_verify_budget_allow( budget, &extra, 1000 ) );
    for ( int i = 0; i < (int) sizeof( guarded.guard ); ++i )
    {
        rocketnet_unit_check( guarded.guard[i] == 0 );
    }

    // the next window: others spend its budget, S has not failed in it

    const uint64_t next = 1000 + ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS;
    while ( budget->failure_count < ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET || budget->window_start != next )
    {
        rocketnet_token_verify_budget_record_failure( budget, &b, next );
    }
    rocketnet_unit_check( rocketnet_token_verify_budget_allow( budget, &s, next ) );
    rocketnet_unit_check( !rocketnet_token_verify_budget_allow( budget, &b, next ) );
}

REGISTER_UNIT_TEST( test_token_verify_budget_one_slot_per_source );

// The budget on the request path (t6.4 check 4, t12 rule 9): every token that
// does not open is charged to its source. One host sends forged tokens (its
// own key id, sealed under another key) from a new port each time; each runs
// the open, fails it and is counted COULD_NOT_OPEN_SEALED_BLOCK until the
// window budget is spent. Its next request, forged or valid, is refused at
// the budget rung, before the open (counted TOKEN_VERIFY_LIMIT, and in a
// development build no open runs). A host that has not failed is still opened
// and challenged. The retired signature and sealed-mismatch counters stay
// zero throughout.

static void test_token_verify_budget_failed_opens_debit_the_source()
{
    struct sealed_token_server_t test;
    sealed_token_server_setup( &test, rocketnet_test_server_key );

    struct sealed_token_spec_t forged;
    sealed_token_spec_forged( &forged, 9 );
    uint8_t forged_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( &forged, forged_data );

    struct rocketnet_address_t source;
    rocketnet_unit_check( rocketnet_address_parse( &source, "198.51.100.7:10000" ) );

    for ( int i = 0; i < ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET; ++i )
    {
        source.port = (uint16_t) ( 10000 + i );
        rocketnet_unit_check( sealed_token_send( &test, &source, forged_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
        rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == (uint64_t) ( i + 1 ) );
        rocketnet_unit_check( test.server.token_verify_budget.failure_count == (uint32_t) ( i + 1 ) );
    }
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] == 0 );

    // the budget is spent and this host has failed: refused before the open

#if ROCKETNET_DEV
    rocketnet_crypto_tally_reset();
#endif // #if ROCKETNET_DEV

    source.port = 20000;
    rocketnet_unit_check( sealed_token_send( &test, &source, forged_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] == 1 );
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK] == ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET );

    struct sealed_token_spec_t valid;
    sealed_token_spec_default( &valid, 10 );
    uint8_t valid_data[ROCKETNET_CONNECT_DATA_BYTES];
    sealed_token_mint( &valid, valid_data );

    source.port = 20001;
    rocketnet_unit_check( sealed_token_send( &test, &source, valid_data ) == ROCKETNET_SERVER_PROCESS_IGNORED );
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT] == 2 );

#if ROCKETNET_DEV
    rocketnet_unit_check( rocketnet_crypto_tally_get().token_open == 0 );
#endif // #if ROCKETNET_DEV

    // a host with no recorded failure is still opened

    struct rocketnet_address_t honest;
    rocketnet_unit_check( rocketnet_address_parse( &honest, "198.51.100.8:20000" ) );
    rocketnet_unit_check( sealed_token_send( &test, &honest, valid_data ) == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE );
    rocketnet_unit_check( test.counters.values[ROCKETNET_COUNTER_CONNECTION_REQUEST_SENT_CHALLENGE] == 1 );

    sealed_token_check_retired_counters_zero( &test );
    sealed_token_server_teardown( &test );
}

REGISTER_UNIT_TEST( test_token_verify_budget_failed_opens_debit_the_source );
