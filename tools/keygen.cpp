/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

    keygen: the server and master key tool (docs/KEYS.md).

        keygen                      a fresh 32-byte key from the OS random
                                    source: a master key, or a server key
        keygen derive <server-id>   the server key derived from the master
                                    key in ROCKETNET_MASTER_KEY (base64) and
                                    the server id (1 to 64 bytes)

    Each prints the key as base64 and as a C byte array. The output is a
    secret: write it to a file only you can read, and never commit it.
*/

#include "rocketnet_base64.h"
#include "rocketnet.h"                  /* rocketnet_generate_key, rocketnet_derive_server_key */
#include "../tests/portable_crt.h"       /* rocketnet_test_getenv: getenv_s on MSVC */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void wipe( void * data, size_t bytes )
{
    volatile uint8_t * p = (volatile uint8_t *) data;
    for ( size_t i = 0; i < bytes; i++ )
    {
        p[i] = 0;
    }
}

static int usage()
{
    fprintf( stderr, "usage: keygen                     print a fresh 32-byte key (a master key or a server key)\n" );
    fprintf( stderr, "       keygen derive <server-id>  print the server key derived from ROCKETNET_MASTER_KEY (base64) and the server id (1 to %d bytes)\n", ROCKETNET_SERVER_ID_MAX_BYTES );
    return 1;
}

static void print_key( const uint8_t * key )
{
    char key_string[64];
    rocketnet_base64_encode_data( key, ROCKETNET_SERVER_KEY_BYTES, key_string, sizeof( key_string ) );

    printf( "key base64 = %s\n\n", key_string );

    printf( "const uint8_t key[] = { " );

    for ( int i = 0; i < ROCKETNET_SERVER_KEY_BYTES; i++ )
    {
        printf( "0x%02x%s", key[i], i != ROCKETNET_SERVER_KEY_BYTES - 1 ? ", " : " };\n" );
    }

    wipe( key_string, sizeof( key_string ) );
}

int main( int argc, char ** argv )
{
    uint8_t key[ROCKETNET_SERVER_KEY_BYTES];

    if ( argc == 1 )
    {
        if ( rocketnet_generate_key( key ) != ROCKETNET_STATUS_OK )
        {
            fprintf( stderr, "error: failed to generate a key\n" );
            return 1;
        }

        print_key( key );
        wipe( key, sizeof( key ) );
        return 0;
    }

    if ( argc != 3 || strcmp( argv[1], "derive" ) != 0 )
    {
        return usage();
    }

    const char * server_id = argv[2];
    const size_t server_id_bytes = strlen( server_id );
    if ( server_id_bytes < 1 || server_id_bytes > ROCKETNET_SERVER_ID_MAX_BYTES )
    {
        fprintf( stderr, "error: the server id must be 1 to %d bytes\n", ROCKETNET_SERVER_ID_MAX_BYTES );
        return 1;
    }

    char master_key_string[128];
    if ( !rocketnet_test_getenv( "ROCKETNET_MASTER_KEY", master_key_string, sizeof( master_key_string ) ) || master_key_string[0] == '\0' )
    {
        wipe( (uint8_t *) master_key_string, sizeof( master_key_string ) );
        fprintf( stderr, "error: ROCKETNET_MASTER_KEY is not set, or is longer than any base64 master key: set it to the master key, base64\n" );
        return 1;
    }

    // one byte of room, so a longer value decodes past ROCKETNET_MASTER_KEY_BYTES and is refused

    uint8_t master_key[ROCKETNET_MASTER_KEY_BYTES + 1];
    const int decoded = rocketnet_base64_decode_data( master_key_string, master_key, sizeof( master_key ) );
    wipe( (uint8_t *) master_key_string, sizeof( master_key_string ) );
    if ( decoded != ROCKETNET_MASTER_KEY_BYTES )
    {
        wipe( master_key, sizeof( master_key ) );
        fprintf( stderr, "error: ROCKETNET_MASTER_KEY is not %d bytes of base64\n", ROCKETNET_MASTER_KEY_BYTES );
        return 1;
    }

    const enum rocketnet_status_t status = rocketnet_derive_server_key( master_key, (const uint8_t *) server_id, (int) server_id_bytes, key );
    wipe( master_key, sizeof( master_key ) );
    if ( status != ROCKETNET_STATUS_OK )
    {
        fprintf( stderr, "error: failed to derive the server key: %s\n", rocketnet_status_name( status ) );
        return 1;
    }

    print_key( key );
    wipe( key, sizeof( key ) );
    return 0;
}
