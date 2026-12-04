/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    tools/xver/xver.c's keys and connect tokens for the curve-based API,
    v1.0.0 to v1.3.x: the server holds the published development backend
    public key and has a key pair of its own, and the client mints its
    development connect token sealed to that server's public key, which the
    driver reads from the server's "SRV key <hex>" line and hands the client.
    xver.c includes this file when the tree's rocketnet.h defines
    ROCKETNET_SERVER_PUBLIC_KEY_BYTES (and not ROCKETNET_SERVER_KEY_BYTES).
*/

#pragma once

#ifndef ROCKETNET_TOOLS_XVER_XVER_API_CURVE_H
#define ROCKETNET_TOOLS_XVER_XVER_API_CURVE_H

#define XVER_API_NAME "curve"

static void xver_api_server_config( struct rocketnet_server_config_t * config )
{
    static const uint8_t backend_key[ROCKETNET_BACKEND_PUBLIC_KEY_BYTES] = ROCKETNET_DEV_BACKEND_PUBLIC_KEY;
    memcpy( config->backend_public_key, backend_key, sizeof( backend_key ) );
}

// the key the client needs, as hex: this server's public key
static void xver_api_server_key_hex( struct rocketnet_server_t * server, char * out, size_t capacity )
{
    static const char hex_digits[] = "0123456789abcdef";
    uint8_t key[ROCKETNET_SERVER_PUBLIC_KEY_BYTES];
    rocketnet_server_public_key( server, key );
    if ( capacity < 2 * ROCKETNET_SERVER_PUBLIC_KEY_BYTES + 1 )
    {
        out[0] = '\0';
        return;
    }
    for ( int i = 0; i < ROCKETNET_SERVER_PUBLIC_KEY_BYTES; i++ )
    {
        out[2 * i] = hex_digits[key[i] >> 4];
        out[2 * i + 1] = hex_digits[key[i] & 15];
    }
    out[2 * ROCKETNET_SERVER_PUBLIC_KEY_BYTES] = '\0';
}

// the value of one hex digit, or -1
static int xver_api_hex_digit( char c )
{
    if ( c >= '0' && c <= '9' )
    {
        return c - '0';
    }
    if ( c >= 'a' && c <= 'f' )
    {
        return c - 'a' + 10;
    }
    if ( c >= 'A' && c <= 'F' )
    {
        return c - 'A' + 10;
    }
    return -1;
}

// mint a development connect token for address. key_hex is the server's
// "SRV key" value; "-" is a server of the symmetric API (v1.4.0 and later),
// which has no public key and cannot open this token: the token is sealed to
// the X25519 base point instead, a valid public key nobody holds, so the
// request still goes on the wire for that server to refuse
static enum rocketnet_status_t xver_api_dev_token( const char * address, const char * key_hex, int timeout_seconds, uint64_t client_id, uint64_t protocol_id, char * token )
{
    uint8_t key[ROCKETNET_SERVER_PUBLIC_KEY_BYTES];
    memset( key, 0, sizeof( key ) );
    if ( strcmp( key_hex, "-" ) == 0 )
    {
        key[0] = 9;
    }
    else
    {
        if ( strlen( key_hex ) != 2 * ROCKETNET_SERVER_PUBLIC_KEY_BYTES )
        {
            return ROCKETNET_STATUS_INVALID_ARGUMENT;
        }
        for ( int i = 0; i < ROCKETNET_SERVER_PUBLIC_KEY_BYTES; i++ )
        {
            const int high = xver_api_hex_digit( key_hex[2 * i] );
            const int low = xver_api_hex_digit( key_hex[2 * i + 1] );
            if ( high < 0 || low < 0 )
            {
                return ROCKETNET_STATUS_INVALID_ARGUMENT;
            }
            key[i] = (uint8_t) ( high * 16 + low );
        }
    }
    return rocketnet_create_dev_connect_token( address, NULL, key, 300, timeout_seconds, client_id, protocol_id, (uint64_t) time( NULL ), NULL, token );
}

#endif // ROCKETNET_TOOLS_XVER_XVER_API_CURVE_H
