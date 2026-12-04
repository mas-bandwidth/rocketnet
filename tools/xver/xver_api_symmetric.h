/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    tools/xver/xver.c's keys and connect tokens for the symmetric API of
    connect token v3, v1.4.0 and later: the server holds the published
    development server key, and the client mints its development connect
    token sealed under that same key, so the client needs nothing from the
    server. xver.c includes this file when the tree's rocketnet.h defines
    ROCKETNET_SERVER_KEY_BYTES.
*/

#pragma once

#ifndef ROCKETNET_TOOLS_XVER_XVER_API_SYMMETRIC_H
#define ROCKETNET_TOOLS_XVER_XVER_API_SYMMETRIC_H

#define XVER_API_NAME "symmetric"

static void xver_api_server_config( struct rocketnet_server_config_t * config )
{
    static const uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES] = ROCKETNET_DEV_SERVER_KEY;
    memcpy( config->server_key, server_key, sizeof( server_key ) );
}

// the key the client needs, as hex: none, the client already holds the
// published development server key
static void xver_api_server_key_hex( struct rocketnet_server_t * server, char * out, size_t capacity )
{
    (void) server;
    if ( capacity >= 2 )
    {
        out[0] = '-';
        out[1] = '\0';
    }
}

// mint a development connect token for address. key_hex is the server's
// "SRV key" value, which this API does not use: a curve-API server (v1.3.x
// or earlier) prints its public key there, and the token minted here, sealed
// under the development server key, is one that server cannot read, so the
// request still goes on the wire for that server to refuse
static enum rocketnet_status_t xver_api_dev_token( const char * address, const char * key_hex, int timeout_seconds, uint64_t client_id, uint64_t protocol_id, char * token )
{
    (void) key_hex;
    return rocketnet_create_dev_connect_token( address, NULL, 300, timeout_seconds, client_id, protocol_id, (uint64_t) time( NULL ), NULL, token );
}

#endif // ROCKETNET_TOOLS_XVER_XVER_API_SYMMETRIC_H
