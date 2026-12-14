#include "browser_transport.h"
#include "rocketnet.h"
#include "sodium.h"

#include <emscripten.h>

#include <cstdio>
#include <cstring>
#include <ctime>

namespace
{
    constexpr int LinkMtu = 1100;
    constexpr int DeadlineMs = 3000;
    constexpr int UnreliableIntervalMs = 200;
    constexpr uint8_t UnreliablePayload[] = { 'r', 'n', '-', 'u', 1 };
    constexpr uint8_t ReliablePayload[] = { 'r', 'n', '-', 'r', 1 };

    struct Echo
    {
        rn_browser_transport_t * adapter = nullptr;
        rocketnet_client_t * client = nullptr;
        bool initialized = false;
        bool reliableQueued = false;
        bool reliableEcho = false;
        bool unreliableEcho = false;
        bool closing = false;
        int nextUnreliableMs = 0;
        int previousMs = 0;
        int result = 1;
    };

    Echo echo;
    uint8_t datagram[1500];
    static_assert( sizeof( datagram ) >= ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES );

    rocketnet_time_t caller_time( void * )
    {
        return echo.previousMs * ROCKETNET_TIME_ONE / 1000;
    }

    void cleanup()
    {
        if ( echo.client )
        {
            if ( !rocketnet_client_disconnected( echo.client ) )
            {
                rocketnet_client_disconnect( echo.client );
                rocketnet_client_update( echo.client, caller_time( nullptr ) );
                if ( !rocketnet_client_disconnected( echo.client ) )
                {
                    std::fputs( "RocketNet echo: client did not finish disconnecting\n", stderr );
                    return;
                }
            }
            rocketnet_client_destroy( echo.client );
        }
        if ( echo.adapter )
        {
            rn_browser_transport_destroy( echo.adapter );
        }
        if ( echo.initialized )
        {
            rocketnet_term();
        }
        echo = {};
    }

    bool check_status( rocketnet_status_t status, const char * operation )
    {
        if ( status == ROCKETNET_STATUS_OK )
        {
            return true;
        }
        std::fprintf( stderr, "RocketNet echo: %s failed (%s)\n", operation, rocketnet_status_name( status ) );
        return false;
    }

    bool create_client()
    {
        if ( echo.initialized || !check_status( rocketnet_init( nullptr, nullptr, nullptr ), "initialize" ) )
        {
            return false;
        }
        echo.initialized = true;
        echo.adapter = rn_browser_transport_create();
        rocketnet_client_config_t config;
        if ( !echo.adapter || !check_status( rocketnet_client_default_config( &config ), "default config" ) )
        {
            cleanup();
            return false;
        }

        const std::time_t now = std::time( nullptr );
        if ( now <= 0 )
        {
            cleanup();
            return false;
        }
        config.transport = "browser";
        std::memset( config.packet_filter, 0x5a, sizeof( config.packet_filter ) );
        config.step_driven = true;
        config.time_callback = caller_time;
        config.token_epoch_unix_seconds = static_cast<uint64_t>( now );
        config.num_link_mtus = 1;
        config.link_mtus[0] = LinkMtu;
        config.max_message_bytes = 64 * 1024;

        rocketnet_status_t status;
        echo.client = rocketnet_client_create( echo.adapter, &config, &status );
        if ( !check_status( status, "create client" ) || !echo.client )
        {
            cleanup();
            return false;
        }
        return true;
    }

    int connect_from_scratch()
    {
        const auto status = rocketnet_client_connect( echo.client, reinterpret_cast<const char *>( datagram ) );
        sodium_memzero( datagram, sizeof( datagram ) );
        if ( status == ROCKETNET_STATUS_OK )
        {
            return 1;
        }
        cleanup();
        return 0;
    }

    bool send( int channel, rocketnet_reliability_t reliability, const uint8_t * payload, int bytes )
    {
        uint8_t * message = rocketnet_client_start_message( echo.client, channel, reliability, bytes );
        if ( !message )
        {
            return false;
        }
        std::memcpy( message, payload, bytes );
        return rocketnet_client_finish_message( echo.client, bytes ) != 0;
    }

    bool receive()
    {
        while ( const auto * batch = rocketnet_client_receive_messages( echo.client ) )
        {
            for ( int i = 0; i < batch->num_messages; ++i )
            {
                if ( batch->channel[i] == 0 && batch->reliability[i] == ROCKETNET_RELIABILITY_UNRELIABLE &&
                     batch->bytes[i] == sizeof( UnreliablePayload ) &&
                     std::memcmp( batch->data[i], UnreliablePayload, sizeof( UnreliablePayload ) ) == 0 )
                {
                    echo.unreliableEcho = true;
                }
                else if ( batch->channel[i] == 1 && batch->reliability[i] == ROCKETNET_RELIABILITY_RELIABLE_ORDERED &&
                          batch->bytes[i] == sizeof( ReliablePayload ) &&
                          std::memcmp( batch->data[i], ReliablePayload, sizeof( ReliablePayload ) ) == 0 )
                {
                    echo.reliableEcho = true;
                }
                else
                {
                    std::fprintf( stderr, "RocketNet echo: unexpected message (channel %d, reliability %d, bytes %d)\n",
                                  batch->channel[i], batch->reliability[i], batch->bytes[i] );
                    return false;
                }
            }
        }
        return true;
    }
}

extern "C" EMSCRIPTEN_KEEPALIVE int rn_begin_with_token( int bytes )
{
    if ( bytes <= 0 || bytes >= ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES ||
         std::memchr( datagram, 0, bytes ) || !create_client() )
    {
        sodium_memzero( datagram, sizeof( datagram ) );
        return 0;
    }
    datagram[bytes] = 0;
    return connect_from_scratch();
}

extern "C" EMSCRIPTEN_KEEPALIVE int rn_step( int elapsedMs )
{
    if ( !echo.client )
    {
        return -1;
    }
    if ( echo.result != 1 )
    {
        return echo.result;
    }
    if ( elapsedMs < echo.previousMs || elapsedMs > DeadlineMs )
    {
        std::fprintf( stderr, "RocketNet echo: clock or deadline failed (state %d, reliable %d, unreliable %d)\n",
                      rocketnet_client_state( echo.client ), echo.reliableEcho, echo.unreliableEcho );
        return echo.result = -1;
    }
    echo.previousMs = elapsedMs;

    rocketnet_client_update( echo.client, caller_time( nullptr ) );
    if ( echo.closing )
    {
        if ( rocketnet_client_disconnected( echo.client ) )
        {
            echo.result = 2;
        }
        return echo.result;
    }
    const auto state = rocketnet_client_state( echo.client );
    if ( state <= ROCKETNET_CLIENT_STATE_DISCONNECTED )
    {
        std::fprintf( stderr, "RocketNet echo: client state %d\n", state );
        return echo.result = -1;
    }
    if ( state == ROCKETNET_CLIENT_STATE_CONNECTED )
    {
        if ( !receive() )
        {
            return echo.result = -1;
        }
        if ( !echo.reliableQueued )
        {
            echo.reliableQueued = send( 1, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, ReliablePayload, sizeof( ReliablePayload ) );
        }
        if ( !echo.unreliableEcho && elapsedMs >= echo.nextUnreliableMs )
        {
            send( 0, ROCKETNET_RELIABILITY_UNRELIABLE, UnreliablePayload, sizeof( UnreliablePayload ) );
            echo.nextUnreliableMs = elapsedMs + UnreliableIntervalMs;
        }
    }
    rocketnet_client_send_packets( echo.client );
    if ( echo.reliableEcho && echo.unreliableEcho )
    {
        rocketnet_client_disconnect( echo.client );
        echo.closing = true;
    }
    return echo.result;
}

extern "C" EMSCRIPTEN_KEEPALIVE uint32_t rn_buffer()
{
    // MEMORY64=2 uses a 64-bit C++ pointer with a 32-bit linear-memory index.
    return static_cast<uint32_t>( reinterpret_cast<uintptr_t>( datagram ) );
}

extern "C" EMSCRIPTEN_KEEPALIVE int rn_push( int bytes )
{
    if ( !echo.adapter || bytes <= 0 || bytes > sizeof( datagram ) )
    {
        return -1;
    }
    return rn_browser_transport_push( echo.adapter, datagram, bytes );
}

extern "C" EMSCRIPTEN_KEEPALIVE int rn_pop()
{
    return echo.adapter ? rn_browser_transport_pop( echo.adapter, datagram, sizeof( datagram ) ) : 0;
}

extern "C" EMSCRIPTEN_KEEPALIVE void rn_end()
{
    cleanup();
}
