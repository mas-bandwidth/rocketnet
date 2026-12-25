/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The trace check of takeover, a client that comes back into its own place
// (proofs/tla/README-TraceCheck.md, proofs/tla/RNTakeover.tla,
// proofs/tla/TraceRNTakeover.tla).
//
// The code under test is the server's half of the handshake and its sweep
// (sdk/rocketnet_server_protocol.cpp) with takeover_silence set: three clients
// with TK_TOKENS connect tokens each on a server of two places, one second an
// update. Every packet is a real one, sealed and opened. Each step is one of:
//
//   request  a token that has no connection and no handshake asks to connect,
//            with the cookie the server gave it: Request(t) when the server
//            sends a challenge, Refuse(t) when it denies or ignores it
//   respond  its client answers the challenge, perhaps not for the first time:
//            Respond(t), whose state says whether it connected, made an old
//            connection give way, or neither
//   heard    a keep-alive packet of a connection, accepted: Heard(t)
//   sweep    rocketnet_server_protocol_update, and then a second passes: Sweep
//
// A token is <<client, number>>. The tokens of a client come into use one
// after the other, and earlier ones are tried again. Four in a row are used
// from one address, and the third client's addresses are the first one's: a
// client comes back from its old connection's address, or from another, and
// finds a stranger at its address.
//
// Read from the server: asked and live from each token's mapping (its
// handshake deadline, token_was_fresh and slot), heard from its
// last_receive_time, bound from the used-token history, kept from the kept
// places. promised is the history of what should be kept, so it is what the
// server keeps, robbed is never true, and thrown is computed here from the
// silence of the connection that gave way, before it did, unless its own
// timeout was over.
//
// The plant (ROCKETNET_TAKEOVER_PLANT) keeps a place until now. Its effect is
// a kept place that is over when it is given, which the clean code never has.

#if defined( ROCKETNET_TLA_PLANT )
#define ROCKETNET_TAKEOVER_PLANT 1
#include "../sdk/rocketnet_server_protocol.cpp"
#endif // #if defined( ROCKETNET_TLA_PLANT )

#include "tla_trace_server.h"

#include <algorithm>
#include <string>
#include <vector>

#include "tla_trace_record.h"

#define TK_CLIENTS 3
#define TK_TOKENS 16
#define TK_TOKENS_AN_ADDRESS 4      // RNTakeover.tla At, "walk"
#define TK_SLOTS 2
#define TK_SILENCE 1
#define TK_DEADLINE 2
#define TK_TIMEOUT 4
#define TK_START 100

struct tk_walk_t
{
    tla_server_t server;
    tla_token_t tokens[TK_CLIENTS][TK_TOKENS];
    int now;
    std::vector<std::string> thrown;        // each entry as text, with its token's name first
    std::vector<std::string> thrown_token;
};

static rocketnet_time_t tk_time( int now )
{
    return ROCKETNET_TIME_SECONDS( TK_START + now );
}

// whole seconds since the start: every time in the walk is one

static int tk_seconds( rocketnet_time_t time )
{
#if ROCKETNET_FIXED_POINT
    return (int) ( time >> 32 ) - TK_START;
#else
    return (int) time - TK_START;
#endif // #if ROCKETNET_FIXED_POINT
}

static uint64_t tk_client_id( int client )
{
    return 0xAAAA0000 + (uint64_t) client;
}

static std::string tk_name( int client, int number )
{
    return "<<" + tla_int( client + 1 ) + ", " + tla_int( number + 1 ) + ">>";
}

static std::string tk_set( const std::vector<std::string> & values )
{
    std::string text = "{";
    for ( size_t i = 0; i < values.size(); i++ )
    {
        text += ( i > 0 ? ", " : "" ) + values[i];
    }
    return text + "}";
}

static bool tk_bound( const tk_walk_t * w, const tla_token_t * t )
{
    struct rocketnet_address_t nobody;
    memset( &nobody, 0, sizeof( nobody ) );
    return rocketnet_used_token_history_check( w->server.server.used_token_history, t->identifier, &nobody, ROCKETNET_TEST_CREATE_TS ) == 0;
}

static tla_record_t tk_state( const tk_walk_t * w )
{
    std::vector<std::string> asked, asked_values, live, heard, bound, kept, kept_values;
    for ( int c = 0; c < TK_CLIENTS; c++ )
    {
        for ( int k = 0; k < TK_TOKENS; k++ )
        {
            const tla_token_t * t = &w->tokens[c][k];
            const struct rocketnet_encryption_mapping_t * mapping = tla_token_mapping( &w->server, t );
            if ( mapping && mapping->control->client_index == -1 )
            {
                tla_record_t value;
                value.add( "until", tla_int( tk_seconds( mapping->control->handshake_deadline ) ) );
                value.add( "fresh", tla_bool( mapping->token_was_fresh != 0 ) );
                asked.push_back( tk_name( c, k ) );
                asked_values.push_back( value.text() );
            }
            else if ( mapping )
            {
                live.push_back( tk_name( c, k ) );
                heard.push_back( tla_int( tk_seconds( mapping->control->last_receive_time ) ) );
            }
            if ( tk_bound( w, t ) )
            {
                bound.push_back( tk_name( c, k ) );
            }
        }
    }
    const struct rocketnet_server_protocol_t * server = &w->server.server;
    for ( int i = 0; i < server->num_kept_places; i++ )
    {
        kept.push_back( tla_int( (int64_t) ( server->kept_client_ids[i] - tk_client_id( 0 ) ) + 1 ) );
        kept_values.push_back( tla_int( tk_seconds( server->kept_until[i] ) ) );
    }

    tla_record_t state;
    state.add( "now", tla_int( w->now ) );
    state.add( "asked", tla_function( asked, asked_values ) );
    state.add( "live", tk_set( live ) );
    state.add( "heard", tla_function( live, heard ) );
    state.add( "kept", tla_function( kept, kept_values ) );
    state.add( "bound", tk_set( bound ) );
    state.add( "promised", tla_function( kept, kept_values ) );
    state.add( "robbed", tla_bool( false ) );
    state.add( "thrown", tk_set( w->thrown ) );
    return state;
}

static int trace_takeover( uint64_t seed, int steps, const char * out )
{
    tk_walk_t * w = new tk_walk_t();
    tla_random_t random = { seed };
    tla_report_t report;
    std::vector<tla_record_t> records;
    bool ok = tla_server_create( &w->server, TK_SLOTS, TK_CLIENTS * TK_TOKENS, 4 * TK_CLIENTS * TK_TOKENS );
    struct rocketnet_server_protocol_t * server = &w->server.server;
    server->takeover_silence = ROCKETNET_TIME_SECONDS( TK_SILENCE );
    server->handshake_deadline_seconds = ROCKETNET_TIME_SECONDS( TK_DEADLINE );
    for ( int c = 0; c < TK_CLIENTS; c++ )
    {
        for ( int k = 0; k < TK_TOKENS; k++ )
        {
            char address[64];
            snprintf( address, sizeof( address ), "198.51.100.%d:%d", 60 + c % 2, 1000 + k / TK_TOKENS_AN_ADDRESS );
            ok = ok && tla_token_create( &w->tokens[c][k], tk_client_id( c ), address, TK_TIMEOUT );
        }
    }
    if ( ok )
    {
        rocketnet_server_protocol_update( server, tk_time( 0 ) );
        records.push_back( tla_step( "init", "init", "<<>>", tk_state( w ) ) );
    }

    while ( ok && (int) records.size() <= steps )
    {
        const int step = (int) records.size() - 1;
        const int c = random.below( TK_CLIENTS );
        const int k = std::max( 0, std::min( TK_TOKENS - 1, step * TK_TOKENS / steps + 1 - random.below( 3 ) ) );
        tla_token_t * t = &w->tokens[c][k];
        struct rocketnet_encryption_mapping_t * mapping = tla_token_mapping( &w->server, t );
        const bool live = mapping && mapping->control->client_index != -1;
        const std::string name = tk_name( c, k );
        const char * op = "";
        const char * act = "";
        std::string args = tla_sequence( std::vector<std::string>( 1, name ) );
        bool planted = false;

        const int choice = random.below( 9 );
        if ( choice < 3 && !mapping )
        {
            const int outcome = tla_token_request( &w->server, t, tk_time( w->now ) );
            op = "request";
            act = outcome == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE ? "Request" : "Refuse";
            ok = outcome == ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE || outcome == ROCKETNET_SERVER_PROCESS_SEND_DENIED || outcome == ROCKETNET_SERVER_PROCESS_IGNORED;
        }
        else if ( choice >= 3 && choice < 6 && mapping && !live )
        {
            // who holds the client's place, and how long it has been silent
            int holder = -1;
            int silent = 0;
            for ( int i = 0; i < TK_TOKENS; i++ )
            {
                const struct rocketnet_encryption_mapping_t * other = tla_token_mapping( &w->server, &w->tokens[c][i] );
                if ( other && other->control->client_index != -1 )
                {
                    holder = i;
                    silent = w->now - tk_seconds( other->control->last_receive_time );
                }
            }
            const bool fresh = mapping->token_was_fresh != 0;
            const uint64_t refused = w->server.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED];
            (void) tla_token_respond( &w->server, t, tk_time( w->now ) );
            const bool held = w->server.counters.values[ROCKETNET_COUNTER_CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED] != refused;
            for ( int i = 0; held && i < server->num_kept_places; i++ )
            {
                if ( server->kept_client_ids[i] != tk_client_id( c ) )
                {
                    continue;
                }
                planted = tk_seconds( server->kept_until[i] ) <= w->now;
                if ( holder != -1 && fresh && silent >= TK_SILENCE && silent < TK_TIMEOUT )
                {
                    const std::string entry = "<<" + tk_name( c, holder ) + ", " + tla_int( silent ) + ", TRUE, TRUE>>";
                    if ( std::find( w->thrown.begin(), w->thrown.end(), entry ) == w->thrown.end() )
                    {
                        w->thrown.push_back( entry );
                        w->thrown_token.push_back( tk_name( c, holder ) );
                    }
                }
            }
            op = "respond";
            act = "Respond";
        }
        else if ( choice == 6 && live )
        {
            uint8_t packet[ROCKETNET_RECEIVE_CEILING];
            const int bytes = tla_token_seal( &w->server, t, packet, ROCKETNET_CONNECTION_KEEP_ALIVE_PACKET, ++t->sequence, false );
            ok = tla_server_process( &w->server, &t->address, packet, bytes, tk_time( w->now ) ) == ROCKETNET_SERVER_PROCESS_ACCEPTED;
            for ( size_t i = w->thrown.size(); i-- > 0; )
            {
                if ( w->thrown_token[i] == name )
                {
                    w->thrown.erase( w->thrown.begin() + (long) i );
                    w->thrown_token.erase( w->thrown_token.begin() + (long) i );
                }
            }
            op = "heard";
            act = "Heard";
        }
        else if ( choice == 7 )
        {
            rocketnet_server_protocol_update( server, tk_time( w->now ) );
            w->now++;
            op = "sweep";
            act = "Sweep";
            args = "<<>>";
        }
        else
        {
            continue;
        }
        report.act( act );
        records.push_back( tla_step( op, act, args, tk_state( w ) ) );
        if ( planted )
        {
            report.planted( (int) records.size() );
        }
    }
    tla_server_destroy( &w->server );
    delete w;
    if ( !ok )
    {
        fprintf( stderr, "tla_trace takeover: the server gave an answer no step has, after %d records\n", (int) records.size() );
        return 1;
    }

    char constants[512];
    snprintf( constants, sizeof( constants ),
              "    Clients = {1, 2, 3}\n    TokensEach = %d\n    Slots = %d\n    Silence = %d\n    Deadline = %d\n    Timeout = %d\n    MaxTime = %d\n"
              "    WaitForSilence = TRUE\n    OnlyResponses = TRUE\n    FreshOnly = TRUE\n    KeepsPlace = TRUE\n    CountsFreed = TRUE\n"
              "    WaitsBeside = TRUE\n    OwnAddress = TRUE\n    Addresses = \"walk\"\n",
              TK_TOKENS, TK_SLOTS, TK_SILENCE, TK_DEADLINE, TK_TIMEOUT, steps );
    report.print();
    return tla_write_trace( out, "MCTraceTakeover", seed, "TraceRNTakeover", "", constants, records ) ? 0 : 1;
}

TLA_TRACE_LAYER( "takeover", trace_takeover );
