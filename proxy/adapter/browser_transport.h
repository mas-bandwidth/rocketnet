#pragma once

#ifndef ROCKETNET_PROXY_ADAPTER_BROWSER_TRANSPORT_H
#define ROCKETNET_PROXY_ADAPTER_BROWSER_TRANSPORT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct rn_browser_transport_t rn_browser_transport_t;

// Pass the adapter as the RocketNet client context, set transport to "browser"
// and set step_driven to true. Call both APIs on the same thread.
rn_browser_transport_t * rn_browser_transport_create( void );
// Destroy the RocketNet client before freeing its adapter.
void rn_browser_transport_destroy( rn_browser_transport_t * transport );

// Optional owner for client-side callbacks. The caller owns its lifetime.
void rn_browser_transport_set_owner( rn_browser_transport_t * transport, void * owner );
void * rn_browser_transport_owner( const rn_browser_transport_t * transport );

// Copy one datagram from the connected edge. Returns 1 on acceptance, 0 if
// the queue is full, or -1 if the input is invalid or no connection is open.
int rn_browser_transport_push( rn_browser_transport_t * transport, const uint8_t * data, int bytes );
// Copy one queued datagram for the edge. Returns its length, 0 if empty, or -1
// if the output is invalid or too small. An undersized read preserves the datagram.
int rn_browser_transport_pop( rn_browser_transport_t * transport, uint8_t * data, int capacity );

#ifdef __cplusplus
}
#endif

#endif // ROCKETNET_PROXY_ADAPTER_BROWSER_TRANSPORT_H
