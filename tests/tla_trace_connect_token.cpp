/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The trace check of the version 3 connect token's admission rule
// (proofs/tla/README-TraceCheck.md, proofs/tla/RNConnectToken.tla,
// proofs/tla/TraceRNConnectToken.tla; standard/TRANSPORT.md t6.4, t6.6).
//
// The code under test is sdk/rocketnet_connect_token.cpp: the writer
// (rocketnet_write_connect_token, the model's Mint and AttackerMint) and the
// server's token checks in their t6.4 order, version
// (rocketnet_connect_data_version_is_current), pad
// (rocketnet_connect_data_pad_is_zero), key id
// (rocketnet_connect_data_names_server_key) and the open
// (rocketnet_open_connect_token), the model's Admit or Refuse. The server
// (sdk/rocketnet_server_protocol.cpp) runs these same calls, with its cheap
// rungs, cookie and budgets between them; those are other layers' models.
//
// Two servers, s1 and s2, hold keys derived with rocketnet_derive_server_key
// from one test master key and their server ids; s2's key is in the
// attacker's hands (Compromised). Before the walk the derivation is checked
// to give each server its own key and key id, and the same key for the same
// id (t6.6 rule 5, the model's KeyOf; MCRNConnectTokenBrokenSharedKey.cfg is
// the defect): a shared key fails the walk.
//
// The walk is the backend, the attacker and the servers. Each step is one of:
// - mint: the backend mints a token for a server with one of two public
//   field values (Fields: the expiry; every other public field is the same
//   in every token), Mint(s, f);
// - attacker_mint: the attacker mints with the compromised key,
//   AttackerMint(c, f);
// - present: a server checks a presentation of a seal the attacker holds
//   (every seal minted, and the version 2 tokens of the previous deployment:
//   the old version constant and a sealed block no version 3 key opens) under
//   public bytes of the walk's choice: as minted, or rewritten after sealing
//   (the expiry, the version, the key id), to its own server or another.
//   Admit(s, t) when the code's checks pass, Refuse(s, t) when one fails.
//
// The model's state is the environment's knowledge (what the backend minted,
// the seals on the wire, what the servers admitted, the next nonce); the code
// holds no state between calls. What binds the code is each act, read from
// the code's own results, and each token's public bytes, read back from the
// bytes the writer wrote (rocketnet_read_connect_data: its version, expiry
// and key id, mapped to the model's ver, f and kid). A seal's sk and sad are
// what the walk sealed with: the key it passed, and the public bytes the
// writer put under the seal. The nonce n is the model's mint counter, which
// names the seal. A version 2 seal is the walk's own random bytes (no writer
// of version 2 exists any more).
//
// A pair the walk admitted is never presented to the same server again with
// the same bytes: the model admits a pair once (the replay table is another
// layer's), so the walk turns such a presentation into a version 2 rewrite,
// which every build refuses at the version check.
//
// Time is an argument: every token's timestamps are constants of the walk.
// No socket, no clock, no network. The token nonce is the writer's own
// random draw; the trace records no byte of it, so two runs of a seed write
// the same trace.
//
// The plant (ROCKETNET_CONNECT_TOKEN_PLANT, tla_trace_plant_connect_token)
// is the defect MCRNConnectTokenBrokenNoAD.cfg names: the seal and the open
// use no associated data. A token whose expiry was rewritten after minting
// then opens on its own server. The walk reports (PLANT-AT) each admitted
// presentation whose public bytes are not the ones under its seal, the
// record where that shows; the clean code never admits one.

#if defined( ROCKETNET_TLA_PLANT )
#define ROCKETNET_CONNECT_TOKEN_PLANT 1
#include "../sdk/rocketnet_connect_token.cpp"
#endif // #if defined( ROCKETNET_TLA_PLANT )

#include <algorithm>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "../sdk/rocketnet.h"
#include "../sdk/rocketnet_connect_token.h"
#include "../sdk/rocketnet_internal.h"
#include "tla_trace_record.h"

// the instance: the model's own (MCRNConnectToken.cfg), two servers, the
// second compromised, two expiry values, with more mints
#define CT_SERVERS 2
#define CT_COMPROMISED 1
#define CT_FIELDS 2
// the most tokens minted in one walk (the model's MaxMints): the wire then
// holds the four version 2 seals and these
#define CT_MAX_MINTS 8

// the version constant of the version 2 token, which the version 3 server refuses
#define CT_VERSION_2 0x065014D9

// the public fields every token shares; the expiry is CT_CREATE + CT_EXPIRE_STEP * f
#define CT_PROTOCOL_ID ( (uint64_t) 0x1122334455667788ULL )
#define CT_CREATE ( (uint64_t) 1000000 )
#define CT_EXPIRE_STEP ( (uint64_t) 100 )
#define CT_TIMEOUT 10

// the seal tail of the connect data: the token nonce and the sealed block,
// bytes 72 to 247
#define CT_TAIL_BYTES ( ROCKETNET_CONNECT_DATA_BYTES - ROCKETNET_CONNECT_DATA_OFFSET_NONCE )

// a seal the attacker holds: the model's [n, sk, sad] and its bytes
struct ct_seal_t
{
    int n;          // the mint that made it, 0 for a version 2 seal
    int sk;         // the server whose key sealed it, -1 for a version 2 seal
    int sad_ver;    // the public bytes under the seal: version,
    int sad_f;      // expiry value,
    int sad_kid;    // and key id (a server)
    uint8_t tail[CT_TAIL_BYTES];
};

// a token as the model writes it: public bytes ver, f, kid, and its seal
struct ct_token_t
{
    int ver;
    int f;
    int kid;
    int n;
    int sk;
    int sad_ver;
    int sad_f;
    int sad_kid;
};

static std::string ct_server( int s )
{
    char name[16];
    snprintf( name, sizeof( name ), "s%d", s + 1 );
    return tla_string( name );
}

static std::string ct_sad( int ver, int f, int kid )
{
    std::vector<std::string> sad;
    sad.push_back( tla_int( ver ) );
    sad.push_back( tla_int( f ) );
    sad.push_back( ct_server( kid ) );
    return tla_sequence( sad );
}

static std::string ct_seal_text( const ct_seal_t & seal )
{
    tla_record_t record;
    record.add( "n", tla_int( seal.n ) );
    record.add( "sk", seal.sk < 0 ? tla_string( "v2" ) : ct_server( seal.sk ) );
    record.add( "sad", ct_sad( seal.sad_ver, seal.sad_f, seal.sad_kid ) );
    return record.text();
}

static std::string ct_token_text( const ct_token_t & token )
{
    tla_record_t record;
    record.add( "ver", tla_int( token.ver ) );
    record.add( "f", tla_int( token.f ) );
    record.add( "kid", ct_server( token.kid ) );
    record.add( "n", tla_int( token.n ) );
    record.add( "sk", token.sk < 0 ? tla_string( "v2" ) : ct_server( token.sk ) );
    record.add( "sad", ct_sad( token.sad_ver, token.sad_f, token.sad_kid ) );
    return record.text();
}

static std::string ct_pair_text( int s, const ct_token_t & token )
{
    std::vector<std::string> pair;
    pair.push_back( ct_server( s ) );
    pair.push_back( ct_token_text( token ) );
    return tla_sequence( pair );
}

// a set: its elements sorted and each once, so equal sets are written alike
static std::string ct_set( std::vector<std::string> elements )
{
    std::sort( elements.begin(), elements.end() );
    elements.erase( std::unique( elements.begin(), elements.end() ), elements.end() );
    std::string text = "{";
    for ( size_t i = 0; i < elements.size(); i++ )
    {
        text += ( i > 0 ? ", " : "" ) + elements[i];
    }
    return text + "}";
}

struct ct_walk_t
{
    uint8_t key[CT_SERVERS][ROCKETNET_SERVER_KEY_BYTES];
    uint8_t key_id[CT_SERVERS][ROCKETNET_SERVER_KEY_ID_BYTES];
    std::vector<std::string> minted;     // [srv, tok] texts
    std::vector<ct_seal_t> wire;
    std::vector<std::string> accepted;   // <<server, token>> texts
    int next;
};

static tla_record_t ct_state( const ct_walk_t & walk )
{
    std::vector<std::string> wire;
    for ( size_t i = 0; i < walk.wire.size(); i++ )
    {
        wire.push_back( ct_seal_text( walk.wire[i] ) );
    }
    tla_record_t state;
    state.add( "minted", ct_set( walk.minted ) );
    state.add( "wire", ct_set( wire ) );
    state.add( "accepted", ct_set( walk.accepted ) );
    state.add( "next", tla_int( walk.next ) );
    return state;
}

// the server a key id names, or -1
static int ct_server_of_key_id( const ct_walk_t & walk, const uint8_t * key_id )
{
    for ( int s = 0; s < CT_SERVERS; s++ )
    {
        if ( memcmp( walk.key_id[s], key_id, ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 )
        {
            return s;
        }
    }
    return -1;
}

// the connect data of a presentation: public bytes ver, f and the key id of
// server kid, over a held seal's nonce and sealed block
static void ct_connect_data( const ct_walk_t & walk, int ver, int f, int kid, const uint8_t * tail, uint8_t * connect_data )
{
    struct rocketnet_connect_data_t fields;
    memset( &fields, 0, sizeof( fields ) );
    fields.version = ver == 3 ? ROCKETNET_WIRE_VERSION : CT_VERSION_2;
    fields.protocol_id = CT_PROTOCOL_ID;
    fields.create_timestamp = CT_CREATE;
    fields.expire_timestamp = CT_CREATE + CT_EXPIRE_STEP * (uint64_t) f;
    fields.timeout_seconds = CT_TIMEOUT;
    fields.address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    const uint8_t ipv4[6] = { 10, 0, 0, 1, 0x40, 0x9c };
    memcpy( fields.ipv4_address, ipv4, sizeof( ipv4 ) );
    memcpy( fields.server_key_id, walk.key_id[kid], ROCKETNET_SERVER_KEY_ID_BYTES );
    rocketnet_write_connect_data( &fields, connect_data );
    memcpy( connect_data + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, tail, CT_TAIL_BYTES );
}

// Mint(s, f) or AttackerMint(c, f): the writer seals a token under server s's
// key; its public bytes are read back from what it wrote. Returns false when
// the writer fails or wrote bytes the model has no name for.
static bool ct_mint( ct_walk_t & walk, tla_random_t & random, int s, int f, ct_seal_t * seal_out, ct_token_t * token_out )
{
    struct rocketnet_connect_data_t fields;
    memset( &fields, 0, sizeof( fields ) );
    fields.version = ROCKETNET_WIRE_VERSION;
    fields.protocol_id = CT_PROTOCOL_ID;
    fields.create_timestamp = CT_CREATE;
    fields.expire_timestamp = CT_CREATE + CT_EXPIRE_STEP * (uint64_t) f;
    fields.timeout_seconds = CT_TIMEOUT;
    fields.address_flags = ROCKETNET_ADDRESS_FLAG_IPV4;
    const uint8_t ipv4[6] = { 10, 0, 0, 1, 0x40, 0x9c };
    memcpy( fields.ipv4_address, ipv4, sizeof( ipv4 ) );

    struct rocketnet_connect_token_private_t private_fields;
    memset( &private_fields, 0, sizeof( private_fields ) );
    private_fields.client_id = (uint64_t) walk.next;
    for ( int i = 0; i < ROCKETNET_KEY_BYTES; i++ )
    {
        private_fields.client_to_server_key[i] = (uint8_t) random.below( 256 );
        private_fields.server_to_client_key[i] = (uint8_t) random.below( 256 );
    }

    uint8_t token[ROCKETNET_CONNECT_TOKEN_BYTES];
    if ( !rocketnet_write_connect_token( &fields, &private_fields, walk.key[s], token ) )
    {
        fprintf( stderr, "tla_trace connect-token: rocketnet_write_connect_token failed\n" );
        return false;
    }

    struct rocketnet_connect_data_t written;
    rocketnet_read_connect_data( &written, token );
    const int ver = written.version == ROCKETNET_WIRE_VERSION ? 3 : written.version == CT_VERSION_2 ? 2
                                                                                                    : -1;
    const int kid = ct_server_of_key_id( walk, written.server_key_id );
    const uint64_t expire = written.expire_timestamp;
    int written_f = -1;
    for ( int g = 1; g <= CT_FIELDS; g++ )
    {
        if ( expire == CT_CREATE + CT_EXPIRE_STEP * (uint64_t) g )
        {
            written_f = g;
        }
    }
    if ( ver < 0 || kid < 0 || written_f < 0 || !rocketnet_connect_data_pad_is_zero( token ) )
    {
        fprintf( stderr, "tla_trace connect-token: the writer wrote public bytes the model has no name for\n" );
        return false;
    }

    ct_seal_t seal;
    seal.n = walk.next;
    seal.sk = s;
    seal.sad_ver = ver;
    seal.sad_f = written_f;
    seal.sad_kid = kid;
    memcpy( seal.tail, token + ROCKETNET_CONNECT_DATA_OFFSET_NONCE, CT_TAIL_BYTES );

    ct_token_t minted;
    minted.ver = ver;
    minted.f = written_f;
    minted.kid = kid;
    minted.n = seal.n;
    minted.sk = s;
    minted.sad_ver = ver;
    minted.sad_f = written_f;
    minted.sad_kid = kid;

    *seal_out = seal;
    *token_out = minted;
    return true;
}

// t6.6 rule 5: every server its own key and key id, the same key for the same id
static bool ct_derive_keys( ct_walk_t & walk )
{
    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES];
    for ( int i = 0; i < ROCKETNET_MASTER_KEY_BYTES; i++ )
    {
        master_key[i] = (uint8_t) ( 0xA0 + i );
    }
    for ( int s = 0; s < CT_SERVERS; s++ )
    {
        char server_id[16];
        snprintf( server_id, sizeof( server_id ), "server-%d", s + 1 );
        uint8_t again[ROCKETNET_SERVER_KEY_BYTES];
        if ( rocketnet_derive_server_key( master_key, (const uint8_t *) server_id, (int) strlen( server_id ), walk.key[s] ) != ROCKETNET_STATUS_OK ||
             rocketnet_derive_server_key( master_key, (const uint8_t *) server_id, (int) strlen( server_id ), again ) != ROCKETNET_STATUS_OK ||
             memcmp( again, walk.key[s], sizeof( again ) ) != 0 )
        {
            fprintf( stderr, "tla_trace connect-token: rocketnet_derive_server_key failed or is not a function of its id\n" );
            return false;
        }
        rocketnet_server_key_id( walk.key_id[s], walk.key[s] );
    }
    for ( int a = 0; a < CT_SERVERS; a++ )
    {
        for ( int b = 0; b < a; b++ )
        {
            if ( memcmp( walk.key[a], walk.key[b], ROCKETNET_SERVER_KEY_BYTES ) == 0 ||
                 memcmp( walk.key_id[a], walk.key_id[b], ROCKETNET_SERVER_KEY_ID_BYTES ) == 0 )
            {
                fprintf( stderr, "tla_trace connect-token: two servers share a key or a key id (t6.6 rule 5)\n" );
                return false;
            }
        }
    }
    return true;
}

static int trace_connect_token( uint64_t seed, int steps, const char * out )
{
    if ( !rocketnet_crypto_acquire() )
    {
        fprintf( stderr, "tla_trace connect-token: crypto init failed\n" );
        return 1;
    }

    ct_walk_t walk;
    walk.next = 1;
    if ( !ct_derive_keys( walk ) )
    {
        rocketnet_crypto_release();
        return 1;
    }

    tla_random_t random = { seed };
    std::vector<tla_record_t> records;
    tla_report_t report;

    // the version 2 tokens of the previous deployment, one per server and
    // expiry value (the model's V2Tokens): the old version, the server's key
    // id, and a sealed block no version 3 key opens
    for ( int s = 0; s < CT_SERVERS; s++ )
    {
        for ( int f = 1; f <= CT_FIELDS; f++ )
        {
            ct_seal_t seal;
            seal.n = 0;
            seal.sk = -1;
            seal.sad_ver = 2;
            seal.sad_f = f;
            seal.sad_kid = s;
            for ( int i = 0; i < CT_TAIL_BYTES; i++ )
            {
                seal.tail[i] = (uint8_t) random.below( 256 );
            }
            walk.wire.push_back( seal );
        }
    }

    records.push_back( tla_step( "init", "init", "<<>>", ct_state( walk ) ) );
    for ( int step = 0; step < steps; step++ )
    {
        const int roll = random.below( 12 );
        if ( roll < 3 && walk.next <= CT_MAX_MINTS )
        {
            // the backend, or now and then the attacker with the compromised key
            const bool attacker = roll == 0;
            const int s = attacker ? CT_COMPROMISED : random.below( CT_SERVERS );
            const int f = 1 + random.below( CT_FIELDS );
            ct_seal_t seal;
            ct_token_t token;
            if ( !ct_mint( walk, random, s, f, &seal, &token ) )
            {
                rocketnet_crypto_release();
                return 1;
            }
            walk.wire.push_back( seal );
            if ( !attacker )
            {
                walk.minted.push_back( "[srv |-> " + ct_server( s ) + ", tok |-> " + ct_token_text( token ) + "]" );
            }
            walk.next++;
            const char * act = attacker ? "AttackerMint" : "Mint";
            report.act( act );
            std::vector<std::string> args;
            args.push_back( ct_server( s ) );
            args.push_back( tla_int( f ) );
            records.push_back( tla_step( attacker ? "attacker_mint" : "mint", act, tla_sequence( args ), ct_state( walk ) ) );
            continue;
        }

        // a presentation: a held seal, mostly one minted under version 3
        std::vector<int> fresh;
        for ( size_t i = 0; i < walk.wire.size(); i++ )
        {
            if ( walk.wire[i].sk >= 0 )
            {
                fresh.push_back( (int) i );
            }
        }
        const int pick = ( !fresh.empty() && random.below( 4 ) != 0 ) ? fresh[(size_t) random.below( (int) fresh.size() )]
                                                                      : random.below( (int) walk.wire.size() );
        const ct_seal_t seal = walk.wire[(size_t) pick];

        ct_token_t token;
        token.ver = seal.sad_ver;
        token.f = seal.sad_f;
        token.kid = seal.sad_kid;
        token.n = seal.n;
        token.sk = seal.sk;
        token.sad_ver = seal.sad_ver;
        token.sad_f = seal.sad_f;
        token.sad_kid = seal.sad_kid;

        // to the server the token names, or any; as sealed, or rewritten
        const int s = random.below( 2 ) == 0 ? seal.sad_kid : random.below( CT_SERVERS );
        const int rewrite = random.below( 6 );
        if ( rewrite == 3 )
        {
            token.f = 1 + ( token.f - 1 + 1 + random.below( CT_FIELDS - 1 ) ) % CT_FIELDS;
        }
        else if ( rewrite == 4 )
        {
            token.ver = token.ver == 3 ? 2 : 3;
        }
        else if ( rewrite == 5 )
        {
            token.kid = random.below( CT_SERVERS );
        }

        // the model admits a pair once: a pair admitted before goes again as
        // a version 2 rewrite
        if ( std::find( walk.accepted.begin(), walk.accepted.end(), ct_pair_text( s, token ) ) != walk.accepted.end() )
        {
            token.ver = 2;
        }

        uint8_t connect_data[ROCKETNET_CONNECT_DATA_BYTES];
        ct_connect_data( walk, token.ver, token.f, token.kid, seal.tail, connect_data );

        // t6.4 in order: version, pad, key id, the open
        struct rocketnet_connect_token_private_t opened;
        const bool admitted = rocketnet_connect_data_version_is_current( connect_data ) &&
                              rocketnet_connect_data_pad_is_zero( connect_data ) &&
                              rocketnet_connect_data_names_server_key( connect_data, walk.key_id[s] ) &&
                              rocketnet_open_connect_token( &opened, connect_data, walk.key[s] ) != 0;
        if ( admitted )
        {
            walk.accepted.push_back( ct_pair_text( s, token ) );
        }
        const char * act = admitted ? "Admit" : "Refuse";
        report.act( act );
        std::vector<std::string> args;
        args.push_back( ct_server( s ) );
        args.push_back( ct_token_text( token ) );
        records.push_back( tla_step( "present", act, tla_sequence( args ), ct_state( walk ) ) );

        // the planted effect, where it shows: a token admitted whose public
        // bytes are not the ones under its seal
        if ( admitted && ( token.ver != seal.sad_ver || token.f != seal.sad_f || token.kid != seal.sad_kid ) )
        {
            report.planted( (int) records.size() );
        }
    }

    rocketnet_crypto_release();

    report.print();

    std::vector<std::string> servers;
    for ( int s = 0; s < CT_SERVERS; s++ )
    {
        servers.push_back( ct_server( s ) );
    }
    std::vector<std::string> field_values;
    for ( int f = 1; f <= CT_FIELDS; f++ )
    {
        field_values.push_back( tla_int( f ) );
    }
    std::vector<std::string> compromised( 1, ct_server( CT_COMPROMISED ) );
    const std::string constants = "    Servers = " + ct_set( servers ) + "\n    Compromised = " + ct_set( compromised ) +
                                  "\n    Fields = " + ct_set( field_values ) + "\n    MaxMints = " + tla_int( CT_MAX_MINTS ) +
                                  "\n    Plant = " + tla_string( "none" ) + "\n";
    return tla_write_trace( out, "MCTraceConnectToken", seed, "TraceRNConnectToken", "", constants, records ) ? 0 : 1;
}

TLA_TRACE_LAYER( "connect-token", trace_connect_token );
