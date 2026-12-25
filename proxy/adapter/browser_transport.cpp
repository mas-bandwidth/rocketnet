#include "browser_transport.h"

#include "rocketnet_address.h"
#include "rocketnet_driver.h"
#include "rocketnet_wire.h"

#include <cstring>
#include <new>

// How many incoming packets are kept between two updates of the client. Raise it for a server that sends a burst of more
// than this in one tick: what does not fit is lost, as on a full link

#ifndef ROCKETNET_BROWSER_INCOMING_PACKETS
#define ROCKETNET_BROWSER_INCOMING_PACKETS 128
#endif // #ifndef ROCKETNET_BROWSER_INCOMING_PACKETS

namespace
{
    struct Datagram
    {
        int size;
        uint8_t data[ROCKETNET_RECEIVE_CEILING];
    };

    template <int queue_capacity> struct Queue
    {
        Datagram packets[queue_capacity];
        int head = 0;
        int count = 0;

        bool push( const uint8_t * data, int bytes )
        {
            if ( count == queue_capacity )
            {
                return false;
            }

            Datagram & packet = packets[( head + count ) % queue_capacity];
            packet.size = bytes;
            std::memcpy( packet.data, data, static_cast<size_t>( bytes ) );
            ++count;
            return true;
        }

        // The SDK receive path reports the original wire size on truncation.
        int pop( uint8_t * data, int capacity, bool allow_truncation )
        {
            if ( count == 0 )
            {
                return 0;
            }

            const Datagram & packet = packets[head];
            if ( packet.size > capacity && !allow_truncation )
            {
                return -1;
            }

            const int copy_bytes = packet.size < capacity ? packet.size : capacity;
            std::memcpy( data, packet.data, static_cast<size_t>( copy_bytes ) );
            head = ( head + 1 ) % queue_capacity;
            --count;
            return packet.size;
        }
    };
}

struct rn_browser_transport_t
{
    Queue<ROCKETNET_BROWSER_INCOMING_PACKETS> incoming;
    Queue<128> outgoing;
    rocketnet_address_t server{};
    uint64_t send_failures = 0;
    bool attached = false;
    void * owner = nullptr;
};

rn_browser_transport_t * rn_browser_transport_create( void )
{
    return new ( std::nothrow ) rn_browser_transport_t;
}

void rn_browser_transport_destroy( rn_browser_transport_t * transport )
{
    if ( transport && !transport->attached )
    {
        delete transport;
    }
}

void rn_browser_transport_set_owner( rn_browser_transport_t * transport, void * owner )
{
    if ( transport && !transport->attached )
    {
        transport->owner = owner;
    }
}

void * rn_browser_transport_owner( const rn_browser_transport_t * transport )
{
    return transport ? transport->owner : nullptr;
}

int rn_browser_transport_push( rn_browser_transport_t * transport, const uint8_t * data, int bytes )
{
    if ( !transport || !transport->attached || !data || bytes <= 0 || bytes > ROCKETNET_RECEIVE_CEILING )
    {
        return -1;
    }

    return transport->incoming.push( data, bytes ) ? 1 : 0;
}

int rn_browser_transport_pop( rn_browser_transport_t * transport, uint8_t * data, int capacity )
{
    if ( !transport || !data || capacity <= 0 )
    {
        return -1;
    }

    return transport->outgoing.pop( data, capacity, false );
}

namespace
{
    void * open( void * context, const rocketnet_client_transport_io_config_t * config, rocketnet_address_t * bind )
    {
        auto * transport = static_cast<rn_browser_transport_t *>( context );
        if ( !transport || transport->attached || config->transport->step_driven != 1 )
        {
            return nullptr;
        }

        // The edge owns the real UDP port. This one labels the SDK's virtual
        // bind and does not leave the browser.
        if ( bind->port == 0 )
        {
            bind->port = 49152;
        }

        transport->incoming.count = 0;
        transport->outgoing.count = 0;
        transport->send_failures = 0;
        transport->attached = true;
        return transport;
    }

    void close( void * instance )
    {
        auto * transport = static_cast<rn_browser_transport_t *>( instance );
        transport->attached = false;
        transport->incoming.count = 0;
    }

    bool connect( void * instance, const rocketnet_address_t * server )
    {
        auto * transport = static_cast<rn_browser_transport_t *>( instance );
        transport->server = *server;
        return true;
    }

    void send( void * instance, const rocketnet_address_t * to, const uint8_t * data, int bytes )
    {
        auto * transport = static_cast<rn_browser_transport_t *>( instance );
        if ( !rocketnet_address_equal( to, &transport->server ) ||
             bytes <= 0 || bytes > ROCKETNET_RECEIVE_CEILING ||
             !transport->outgoing.push( data, bytes ) )
        {
            ++transport->send_failures;
        }
    }

    int receive( void * instance, rocketnet_address_t * from, uint8_t * data, int capacity )
    {
        auto * transport = static_cast<rn_browser_transport_t *>( instance );
        const int bytes = transport->incoming.pop( data, capacity, true );
        if ( bytes > 0 )
        {
            *from = transport->server;
        }
        return bytes;
    }

    int receive_batch( void * instance, rocketnet_address_t * from, uint8_t * data, int stride, int * sizes, int max_packets )
    {
        int count = 0;
        while ( count < max_packets )
        {
            const int bytes = receive( instance, from + count, data + static_cast<size_t>( count ) * static_cast<size_t>( stride ), stride );
            if ( bytes == 0 )
            {
                break;
            }
            sizes[count++] = bytes;
        }
        return count;
    }

    uint64_t send_failures( void * instance )
    {
        return static_cast<rn_browser_transport_t *>( instance )->send_failures;
    }

    const rocketnet_client_transport_io_operations_t operations = {
        open,
        close,
        send,
        receive,
        nullptr, // sends consume one datagram at a time
        receive_batch,
        nullptr, // browser callbacks drive the step
        nullptr,
        send_failures,
        connect,
        nullptr,
        nullptr
    };
}

extern const rocketnet_transport_backend_t rocketnet_browser_transport = { nullptr, &operations };
