// Native developer fixture for the browser RocketNet transport smoke test.
#include "rocketnet.h"

#include <csignal>
#include <cstdio>
#include <cstring>

#if !ROCKETNET_DEV
#error The RocketNet echo fixture requires a development SDK build.
#endif

extern char ** environ;

namespace
{
    constexpr char address[] = "127.0.0.1:40100";
    constexpr uint64_t protocol_id = 0x524E4543484F0001ULL;
    constexpr int max_echo_bytes = 512;
    constexpr rocketnet_time_t tick = ROCKETNET_TIME_ONE / 1000;
    volatile std::sig_atomic_t stop_requested = 0;

    void request_stop( int )
    {
        stop_requested = 1;
    }

    bool check( rocketnet_status_t status, const char * operation )
    {
        if ( status == ROCKETNET_STATUS_OK )
        {
            return true;
        }
        std::fprintf( stderr, "%s: %s\n", operation, rocketnet_status_name( status ) );
        return false;
    }

    bool echo_messages( rocketnet_server_t * server )
    {
        while ( const auto * batch = rocketnet_server_receive_messages( server ) )
        {
            for ( int i = 0; i < batch->num_messages; ++i )
            {
                const auto reliability = batch->reliability[i];
                const int channel = batch->channel[i];
                const int bytes = batch->bytes[i];
                const bool echo_channel =
                    ( channel == 0 && reliability == ROCKETNET_RELIABILITY_UNRELIABLE ) ||
                    ( channel == 1 && reliability == ROCKETNET_RELIABILITY_RELIABLE_ORDERED );
                if ( !echo_channel || bytes < 1 || bytes > max_echo_bytes )
                {
                    continue;
                }

                const auto client = static_cast<uint64_t>( batch->client_index[i] );
                auto * reply = rocketnet_server_start_message( server, client, channel, reliability, bytes );
                if ( !reply )
                {
                    return false;
                }
                std::memcpy( reply, batch->data[i], static_cast<size_t>( bytes ) );
                if ( !rocketnet_server_finish_message( server, bytes ) )
                {
                    return false;
                }
            }
        }
        return true;
    }
} // namespace

int main()
{
    // The SDK reads environment overrides at create, including the bind address.
    constexpr char server_env_prefix[] = "ROCKETNET_SERVER_";
    for ( char ** entry = environ; *entry; ++entry )
    {
        if ( std::strncmp( *entry, server_env_prefix, sizeof( server_env_prefix ) - 1 ) == 0 )
        {
            std::fputs( "The echo fixture requires the default SDK server environment.\n", stderr );
            return 1;
        }
    }

    rocketnet_server_config_t config;
    if ( !check( rocketnet_server_default_config( &config ), "server defaults" ) )
    {
        return 1;
    }
    const uint8_t dev_key[ROCKETNET_SERVER_KEY_BYTES] = ROCKETNET_DEV_SERVER_KEY;
    std::memcpy( config.server_key, dev_key, sizeof( dev_key ) );
    config.protocol_id = protocol_id;
    config.max_clients = 4;
    config.bind_ipv4_address = "127.0.0.1";
    config.transport = "portable";
    std::memset( config.packet_filter, 0x5a, sizeof( config.packet_filter ) );
    // Match the browser profile and fit the default reliable window at MTU 1100.
    config.max_message_bytes = 64 * 1024;
    config.link_mtus[0] = 1100;
    config.num_link_mtus = 1;

    if ( !check( rocketnet_init( nullptr, nullptr, nullptr ), "SDK init" ) )
    {
        return 1;
    }
    rocketnet_status_t status;
    auto * server = rocketnet_server_create( nullptr, address, nullptr, &config, &status );
    if ( !server )
    {
        check( status, "server create" );
        rocketnet_term();
        return 1;
    }

    std::signal( SIGINT, request_stop );
    std::signal( SIGTERM, request_stop );
    bool ok = check( rocketnet_server_start( server ), "server start" );
    if ( ok )
    {
        rocketnet_server_update( server, rocketnet_time() );
        std::printf( "RocketNet dev echo ready on %s (link MTU 1100)\n", address );
        std::fflush( stdout );
        while ( !stop_requested )
        {
            if ( !echo_messages( server ) )
            {
                std::fputs( "Could not queue a RocketNet echo.\n", stderr );
                ok = false;
                break;
            }
            rocketnet_server_send_packets( server );
            rocketnet_sleep( tick );
            rocketnet_server_update( server, rocketnet_time() );
        }

        rocketnet_server_stop( server );
        while ( !rocketnet_server_stopped( server ) )
        {
            rocketnet_sleep( tick );
        }
    }
    rocketnet_server_destroy( server );
    return check( rocketnet_term(), "SDK termination" ) && ok ? 0 : 1;
}
