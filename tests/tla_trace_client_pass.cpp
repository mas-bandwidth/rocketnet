/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The trace check of one pass over the clients
// (proofs/tla/README-TraceCheck.md, proofs/tla/RNClientPass.tla,
// proofs/tla/TraceRNClientPass.tla).
//
// The code under test is rocketnet_server_protocol_pass_client and
// rocketnet_server_protocol_pass_ended (sdk/rocketnet_server_protocol.cpp), on
// three connected clients and one batch of sealed packets: in order, skipped,
// late, twice, from behind the replay window, forged, and a goodbye with more
// of that client's packets behind it. Each step is one of:
//
//   arrive    one packet joins the batch: Arrive(c, p). A packet is the low
//             bits its wire shows, the sequence it was sealed with (0 for a
//             forgery) and whether it says goodbye
//   dispatch  the batch is whole: Dispatch
//   pass      rocketnet_server_protocol_pass_client on the client's next
//             packet: Pass(c). Which client is drawn, as threads may take
//             them in any order. The walk hands the code one packet at a time
//             to read the client between two of them; the pass struct goes on
//             from call to call, and a call after a goodbye must leave its
//             packet alone, which is no step
//   gather    rocketnet_server_protocol_pass_ended for each client who said
//             goodbye, then what was left of his chain as the main thread
//             processes it, from an address with no connection: Gather
//
// Read from the server: a client's highest and received from his mapping's
// replay window, connected from his slot, ended from the pass. A verdict is
// "taken" for a packet the code accepted, "forged" for one that did not open
// and "ignored" for the rest, and taken the sequences of the accepted ones.
// The gather removes a mapping, so for a client who left the last window read
// stands. The batch and the chains are the walk's own: the transport chains an
// update's packets (rocketnet_server_open_packets), which
// tests/wide_fill_cases.cpp drives.
//
// The wire carries 32 bits, which TLC's integers do not hold. The walk's
// sequences stay far below half of that, where every number of bits that is
// more than twice the largest reconstructs the same, so Wire is four times
// the largest sequence.
//
// The plant (ROCKETNET_CLIENT_PASS_PLANT) goes on behind a goodbye, as the
// model's StopsAtGoodbye = FALSE does. Its effect is a packet processed after
// one, which the clean code never does.

#if defined( ROCKETNET_TLA_PLANT )
#define ROCKETNET_CLIENT_PASS_PLANT 1
#include "../sdk/rocketnet_server_protocol.cpp"
#endif // #if defined( ROCKETNET_TLA_PLANT )

#include "tla_trace_server.h"
#include "../sdk/rocketnet_replay.h"

#include <algorithm>
#include <string>
#include <vector>

#include "tla_trace_record.h"

#define CP_CLIENTS 3
// what stands behind the goodbye; one more when the walk's length is odd
#define CP_BEHIND 6

struct cp_packet_t
{
    int client;
    int wire;
    int sealed;
    bool bye;
    std::vector<uint8_t> bytes;
};

struct cp_client_t
{
    tla_token_t token;
    struct rocketnet_server_pass_t pass;
    std::vector<int> chain;                 // his packets not yet processed, by their place in the batch
    std::vector<std::string> verdicts;
    std::vector<std::string> taken;
    std::vector<std::string> received;      // of his replay window, when last read
    int highest;
    bool connected;
    int next;                               // the next sequence his client sends
    std::vector<int> skipped;
    std::vector<int> sent;
};

struct cp_walk_t
{
    tla_server_t server;
    cp_client_t clients[CP_CLIENTS];
    std::vector<cp_packet_t> batch;
    std::vector<struct rocketnet_server_open_t> opens;
    std::vector<uint8_t> opened;
    uint64_t acked_ids[ROCKETNET_HISTORY_PACKETS];
    const char * phase;
};

static std::string cp_set( const std::vector<std::string> & values )
{
    std::string text = "{";
    for ( size_t i = 0; i < values.size(); i++ )
    {
        text += ( i > 0 ? ", " : "" ) + values[i];
    }
    return text + "}";
}

static std::string cp_packet_text( const cp_packet_t & packet )
{
    tla_record_t record;
    record.add( "wire", tla_int( packet.wire ) );
    record.add( "sealed", tla_int( packet.sealed ) );
    record.add( "bye", tla_bool( packet.bye ) );
    return record.text();
}

static void cp_read( cp_walk_t * w, int c )
{
    cp_client_t * client = &w->clients[c];
    const struct rocketnet_encryption_mapping_t * mapping = tla_token_mapping( &w->server, &client->token );
    client->connected = mapping && mapping->control->client_index == c && rocketnet_client_slots_connected( w->server.server.client_slots, c );
    if ( !mapping )
    {
        return;
    }
    client->highest = (int) mapping->replay_session.highest_opened;
    client->received.clear();
    for ( int s = std::max( 1, client->highest - ROCKETNET_REPLAY_WINDOW_BITS + 1 ); s <= client->highest; s++ )
    {
        if ( rocketnet_replay_already_received( &mapping->replay_session, (uint64_t) s ) )
        {
            client->received.push_back( tla_int( s ) );
        }
    }
}

static tla_record_t cp_state( const cp_walk_t * w )
{
    std::vector<std::string> keys, chains, servers, verdicts, batch, ended;
    for ( size_t i = 0; i < w->batch.size(); i++ )
    {
        batch.push_back( "<<" + tla_int( w->batch[i].client + 1 ) + ", " + cp_packet_text( w->batch[i] ) + ">>" );
    }
    for ( int c = 0; c < CP_CLIENTS; c++ )
    {
        const cp_client_t * client = &w->clients[c];
        std::vector<std::string> chain;
        for ( size_t i = 0; i < client->chain.size(); i++ )
        {
            chain.push_back( cp_packet_text( w->batch[(size_t) client->chain[i]] ) );
        }
        tla_record_t server;
        server.add( "highest", tla_int( client->highest ) );
        server.add( "received", cp_set( client->received ) );
        server.add( "taken", tla_sequence( client->taken ) );
        server.add( "connected", tla_bool( client->connected ) );
        keys.push_back( tla_int( c + 1 ) );
        chains.push_back( tla_sequence( chain ) );
        servers.push_back( server.text() );
        verdicts.push_back( tla_sequence( client->verdicts ) );
        if ( client->pass.ended != ROCKETNET_SERVER_PASS_GOES_ON )
        {
            ended.push_back( tla_int( c + 1 ) );
        }
    }
    tla_record_t state;
    state.add( "phase", tla_string( w->phase ) );
    state.add( "batch", tla_sequence( batch ) );
    state.add( "chains", tla_function( keys, chains ) );
    state.add( "server", tla_function( keys, servers ) );
    state.add( "verdicts", tla_function( keys, verdicts ) );
    state.add( "ended", cp_set( ended ) );
    return state;
}

// The next packet of client c, sealed as his client seals it, or a forgery

static cp_packet_t cp_make( cp_walk_t * w, tla_random_t & random, int c, bool bye )
{
    cp_client_t * client = &w->clients[c];
    cp_packet_t packet;
    packet.client = c;
    packet.bye = bye;
    const int kind = bye ? 0 : random.below( 12 );
    if ( kind == 0 || kind > 6 || client->sent.empty() )
    {
        packet.sealed = client->next++;
    }
    else if ( kind == 1 )       // some are lost, or late
    {
        const int skip = 1 + random.below( 3 );
        for ( int i = 0; i < skip; i++ )
        {
            client->skipped.push_back( client->next++ );
        }
        packet.sealed = client->next++;
    }
    else if ( kind == 2 && !client->skipped.empty() )
    {
        const size_t i = (size_t) random.below( (int) client->skipped.size() );
        packet.sealed = client->skipped[i];
        client->skipped.erase( client->skipped.begin() + (long) i );
    }
    else if ( kind == 3 )       // most of a window is lost
    {
        client->skipped.push_back( client->next );
        client->next += ROCKETNET_REPLAY_WINDOW_BITS - 4 + random.below( 8 );
        packet.sealed = client->next++;
    }
    else if ( kind <= 4 )       // again
    {
        packet.sealed = client->sent[(size_t) random.below( (int) client->sent.size() )];
    }
    else
    {
        packet.sealed = 0;
    }
    packet.wire = packet.sealed;
    if ( packet.sealed == 0 )
    {
        packet.wire = std::max( 1, client->next - 4 + random.below( 40 ) );
        packet.bye = random.below( 2 ) != 0;
    }
    else
    {
        client->sent.push_back( packet.sealed );
    }
    packet.bytes.resize( ROCKETNET_RECEIVE_CEILING );
    const uint8_t type = packet.bye ? ROCKETNET_CONNECTION_DISCONNECT_PACKET : ROCKETNET_CONNECTION_PAYLOAD_PACKET;
    const int bytes = tla_token_seal( &w->server, &client->token, packet.bytes.data(), type, (uint64_t) packet.wire, packet.sealed == 0 );
    packet.bytes.resize( (size_t) std::max( bytes, 0 ) );
    return packet;
}

static bool cp_setup( cp_walk_t * w )
{
    const rocketnet_time_t now = ROCKETNET_TIME_SECONDS( 100 );
    if ( !tla_server_create( &w->server, CP_CLIENTS, 8, 64 ) )
    {
        return false;
    }
    rocketnet_server_protocol_update( &w->server.server, now );
    for ( int c = 0; c < CP_CLIENTS; c++ )
    {
        cp_client_t * client = &w->clients[c];
        char address[64];
        snprintf( address, sizeof( address ), "198.51.100.%d:1000", 60 + c );
        if ( !tla_token_create( &client->token, 0xAAAA0000 + (uint64_t) c, address, 10 ) ||
             tla_token_request( &w->server, &client->token, now ) != ROCKETNET_SERVER_PROCESS_SEND_CHALLENGE ||
             tla_token_respond( &w->server, &client->token, now ) != ROCKETNET_SERVER_PROCESS_SEND_KEEP_ALIVE )
        {
            return false;
        }
        client->next = 1;
        client->pass.counters = w->server.counters.values;
        client->pass.acked_ids = w->acked_ids;
        client->pass.acked_capacity = ROCKETNET_HISTORY_PACKETS;
        cp_read( w, c );
        if ( !client->connected || client->highest != 0 )
        {
            return false;
        }
    }
    return true;
}

static int trace_client_pass( uint64_t seed, int steps, const char * out )
{
    const rocketnet_time_t now = ROCKETNET_TIME_SECONDS( 100 );
    tla_random_t random = { seed };
    tla_report_t report;
    std::vector<tla_record_t> records;
    cp_walk_t * w = new cp_walk_t();
    w->phase = "fill";
    if ( !cp_setup( w ) )
    {
        fprintf( stderr, "tla_trace client-pass: the clients did not connect\n" );
        tla_server_destroy( &w->server );
        delete w;
        return 1;
    }
    records.push_back( tla_step( "init", "init", "<<>>", cp_state( w ) ) );

    // every packet but those behind the goodbye takes two steps, its arrival
    // and its pass, so the gather is the walk's last

    const int behind = CP_BEHIND + steps % 2;
    const int before = ( steps - 2 - behind ) / 2 - 1;
    const int leaver = random.below( CP_CLIENTS );
    for ( int i = 0; i < before + 1 + behind; i++ )
    {
        const bool bye = i == before;
        const int c = i >= before ? leaver : random.below( CP_CLIENTS );
        const cp_packet_t packet = cp_make( w, random, c, bye );
        w->clients[c].chain.push_back( (int) w->batch.size() );
        w->batch.push_back( packet );
        report.act( "Arrive" );
        records.push_back( tla_step( "arrive", "Arrive", "<<" + tla_int( c + 1 ) + ", " + cp_packet_text( packet ) + ">>", cp_state( w ) ) );
    }

    w->phase = "pass";
    report.act( "Dispatch" );
    records.push_back( tla_step( "dispatch", "Dispatch", "<<>>", cp_state( w ) ) );
    w->opened.resize( w->batch.size() * ROCKETNET_RECEIVE_CEILING );
    w->opens.resize( w->batch.size() );
    for ( size_t i = 0; i < w->batch.size(); i++ )
    {
        struct rocketnet_server_open_t * open = &w->opens[i];
        memset( open, 0, sizeof( *open ) );
        open->packet_data = w->batch[i].bytes.data();
        open->packet_bytes = (int) w->batch[i].bytes.size();
        open->opened = w->opened.data() + i * ROCKETNET_RECEIVE_CEILING;
        open->mapping_index = rocketnet_encryption_map_find( w->server.server.encryption_map, &w->clients[w->batch[i].client].token.address );
        open->next = -1;
        open->shape_valid = true;
    }

    bool over[CP_CLIENTS] = { false };
    while ( (int) records.size() <= steps )
    {
        bool left = false;
        for ( int c = 0; c < CP_CLIENTS; c++ )
        {
            left = left || ( !over[c] && !w->clients[c].chain.empty() );
        }
        if ( left )
        {
            const int c = random.below( CP_CLIENTS );
            cp_client_t * client = &w->clients[c];
            if ( over[c] || client->chain.empty() )
            {
                continue;
            }
            const int i = client->chain[0];
            const bool said_goodbye = client->pass.ended != ROCKETNET_SERVER_PASS_GOES_ON;
            const struct rocketnet_encryption_mapping_t * mapping = tla_token_mapping( &w->server, &client->token );
            const uint64_t failures = mapping->integrity_failures;
            rocketnet_server_protocol_pass_client( &w->server.server, w->opens.data(), i, now, &client->pass );
            const struct rocketnet_server_open_t * open = &w->opens[(size_t) i];
            if ( !open->done )
            {
                over[c] = true;     // his chain has ended: no step
                continue;
            }
            client->chain.erase( client->chain.begin() );
            if ( open->outcome == ROCKETNET_SERVER_PROCESS_ACCEPTED )
            {
                client->verdicts.push_back( tla_string( "taken" ) );
                client->taken.push_back( tla_int( open->payload ? (int64_t) open->payload_sequence : w->batch[(size_t) i].sealed ) );
            }
            else
            {
                client->verdicts.push_back( tla_string( mapping->integrity_failures != failures ? "forged" : "ignored" ) );
            }
            cp_read( w, c );
            report.act( "Pass" );
            records.push_back( tla_step( "pass", "Pass", tla_sequence( std::vector<std::string>( 1, tla_int( c + 1 ) ) ), cp_state( w ) ) );
            if ( said_goodbye )
            {
                report.planted( (int) records.size() );
            }
            continue;
        }

        for ( int c = 0; c < CP_CLIENTS; c++ )
        {
            rocketnet_server_protocol_pass_ended( &w->server.server, c, w->clients[c].pass.ended );
        }
        for ( int c = 0; c < CP_CLIENTS; c++ )
        {
            cp_client_t * client = &w->clients[c];
            for ( size_t k = 0; k < client->chain.size(); k++ )
            {
                const cp_packet_t & packet = w->batch[(size_t) client->chain[k]];
                const int outcome = tla_server_process( &w->server, &client->token.address, packet.bytes.data(), (int) packet.bytes.size(), now );
                client->verdicts.push_back( tla_string( outcome == ROCKETNET_SERVER_PROCESS_IGNORED ? "ignored" : "taken" ) );
            }
            client->chain.clear();
            cp_read( w, c );
        }
        w->phase = "done";
        report.act( "Gather" );
        records.push_back( tla_step( "gather", "Gather", "<<>>", cp_state( w ) ) );
        break;
    }

    int largest = 1;
    std::vector<int> numbers( 1, 0 );
    for ( size_t i = 0; i < w->batch.size(); i++ )
    {
        largest = std::max( largest, w->batch[i].wire );
        if ( std::find( numbers.begin(), numbers.end(), w->batch[i].wire ) == numbers.end() )
        {
            numbers.push_back( w->batch[i].wire );
        }
    }
    std::vector<std::string> number_values;
    for ( size_t i = 0; i < numbers.size(); i++ )
    {
        number_values.push_back( tla_int( numbers[i] ) );
    }
    char constants[1024];
    snprintf( constants, sizeof( constants ),
              "    Clients = {1, 2, 3}\n    W = %d\n    Wire = %d\n    Numbers = %s\n    MaxBatch = %d\n"
              "    StopsAtGoodbye = TRUE\n    KeepsOrder = TRUE\n    OwnWindow = TRUE\n    FreesSlots = TRUE\n    OnlyAuthentic = TRUE\n",
              ROCKETNET_REPLAY_WINDOW_BITS, 4 * largest, cp_set( number_values ).c_str(), (int) w->batch.size() );
    tla_server_destroy( &w->server );
    delete w;
    report.print();
    return tla_write_trace( out, "MCTraceClientPass", seed, "TraceRNClientPass", "", constants, records ) ? 0 : 1;
}

TLA_TRACE_LAYER( "client-pass", trace_client_pass );
