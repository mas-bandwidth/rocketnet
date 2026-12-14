<a id="using-rocketnet"></a>

# Integrating RocketNet

RocketNet moves opaque byte messages between a client and server. Your game
defines their serialization and drives the public frame loop. Start with
[Getting started](GETTING-STARTED.md) for a runnable connection.

| Integration task | Section |
| --- | --- |
| Initialize, create, connect, and stop | [Startup](#start-and-stop), [endpoint lifecycle](#create-connect-start-stop-and-destroy) |
| Drive each frame | [Frame loop](#frame-loop), [sending](#sending-messages), [receiving](#receiving-messages) |
| Handle pressure and delivery outcomes | [Backpressure](#asking-whether-there-is-room), [receipts](#receipts) |
| Reconnect or shut down | [Connection lifecycle](#connection-lifecycle) |
| Set options and inspect behavior | [Configuration](#configuration), [stats](#counters-and-stats) |
| Plan memory and capacity | [Memory guide](MEMORY.md) |

The [public header](../sdk/rocketnet.h) owns API names, defaults, and contracts.
[Building](BUILDING.md) owns build and linking instructions; [Keys](KEYS.md)
owns key lifetimes; [Production integration](PRODUCTION.md) connects them.
A production library uses `ROCKETNET_DEV=0`; a Release compiler configuration
alone does not remove development features.

Main frame calls target less than 100 microseconds, but that target is not
qualified at 1000 clients. Create and synchronous destruction have separate
lifecycle costs. Read [qualification](TESTING.md) before treating a design goal
or historical benchmark as a deployment guarantee.

## Threads

This section is the threading contract. The header states it in short:
lookup and time calls are thread-safe, and client and server objects are not.

- **The caller owns each client and server object, one thread at a time.**
  Every call on one object (update, receive, start, finish and abort message,
  send packets, receipts, stats, connect, disconnect, start, stop and destroy)
  is made from one thread at a time, never concurrently. Internal I/O locks do
  not make concurrent public calls on an object safe. This is the default and
  needs nothing more.
- **A server may opt in to game threads.** One thread at a time, the main
  thread, makes the server's calls. Between one main thread call and the next,
  game threads may call `rocketnet_server_start_message`,
  `rocketnet_server_finish_client_message` and
  `rocketnet_server_abort_client_message`, each client index from one thread.
  The update may be split in three: `rocketnet_server_update_receive` on the
  main thread, then `rocketnet_server_update_client` on the game threads (one
  call per client index), then `rocketnet_server_update_finish` on the main
  thread after the game threads are joined; between receive and finish nothing
  else is called on the server. The game joins its game threads before the
  main thread's next call. The server checks these rules from its first
  finish or abort client message or its first `update_receive`, in every
  build: a checked call that breaks one does nothing, logs an error and
  asserts in a debug build. The checked calls are the three send calls,
  `update_client`, and the main thread calls that change the server (update,
  the split update's receive and finish, send packets, receive, receipts, a
  client's send rate, the disconnects and stop). The calls that only read the
  server, and `rocketnet_server_destroy`, are not checked: one made while game
  threads send is not refused and not safe, so join the game threads first.
  `rocketnet_server_t` in `sdk/rocketnet.h` gives the whole contract.
- **The caller may move an object between threads** with its own handoff, for
  example a mutex, a queue or a thread join, so that the last call on the old
  thread happens before the first call on the new one. The library adds no
  handoff of its own. A received message's `data` pointer stays valid only
  until the next receive or update on that object, whichever thread makes it.
- **The library's own network threads never call into the game except through
  the documented callbacks.** The allocator functions passed to
  `rocketnet_init` can run on a network thread and must be thread-safe. The log
  function installed with `rocketnet_log_function` runs on the thread that
  logs, which can be a network thread, so it must be thread-safe and must not
  call any rocketnet function. The assert function installed with
  `rocketnet_assert_function` runs on the thread that fires the assert, in
  debug builds only. A client's `state_change_callback` reports each change of
  `rocketnet_client_state` once; it runs on the caller's thread, during
  connect, update, disconnect, destroy and a start message that ends the
  connection, and must not call client functions: a call that changes the
  client (connect, destroy, update, send_packets, disconnect, the message,
  receipt and send rate calls, network_simulator) made from it is refused at
  once, leaves the client as it was, and counts one `api_misuses`. A destroy
  refused this way does not free the client.
- **Process-wide setup is serialized with application work.** Never race
  `rocketnet_init` with `rocketnet_term`, call `rocketnet_term` only while no other
  library call runs, and install the assert function before concurrent
  library calls.

Client connect and server start normally create network workers for I/O and
hand their results to the caller's update; protocol state advances on that
caller thread. A loopback server needs no worker, and development clients can
opt into [step-driven I/O](#step-driven-client).
Disconnect and stop request that those threads end, the completion queries
`rocketnet_client_disconnected` and `rocketnet_server_stopped` report when
they have, and destroy joins them.

## Start and stop

Call `rocketnet_init` once before creating a client or a server, and check its
result. Lifecycle calls such as init, connect, and start return
`enum rocketnet_status_t`; `ROCKETNET_STATUS_OK` (0) is success. Other calls
signal refusal through a handle, boolean, count, or their documented output; `rocketnet_status_name` names a code. A
second init returns `ROCKETNET_STATUS_ALREADY_INITIALIZED` without disturbing
the live library; one that names another allocator also counts as API misuse. A create before init returns NULL, allocates nothing, and writes `ROCKETNET_STATUS_NOT_INITIALIZED` through its status out-parameter. Call
`rocketnet_term` after every client and server is destroyed; termination with
live allocations is refused with `ROCKETNET_STATUS_LIVE_ALLOCATIONS` and
logged, and a repeated termination returns `ROCKETNET_STATUS_NOT_INITIALIZED`. Startup,
shutdown and process-wide logging setup are serialized with application work.

Pass custom allocator functions to `rocketnet_init`. NULL for both is the
system allocator. Passing only one returns `ROCKETNET_STATUS_INVALID_ARGUMENT`. Each API misuse logs one line and increments
the process-wide `api_misuses` count that the client and server stats structs
carry.

Follow each declaration's pointer contract. Optional pointers may be NULL
(for example, a create's status output); required NULL arguments return the
documented refusal. Only the caller errors explicitly listed as API misuse
increment `api_misuses`. Do not infer that every NULL or refused call is misuse.
See [Errors](ERRORS-AND-LOGGING.md).

```c
#include "rocketnet.h"

int main( void )
{
    if ( rocketnet_init( NULL, NULL, NULL ) != ROCKETNET_STATUS_OK )
    {
        return 1;
    }

    /* create clients and servers here */

    return rocketnet_term() == ROCKETNET_STATUS_OK ? 0 : 1;
}
```

Server addresses are `"a.b.c.d:port"` or `"[v6]:port"`. A port of `0` asks the
kernel for an ephemeral port; read the granted port with
`rocketnet_server_port` before minting a connect token. `rocketnet_time` is a
monotonic clock in seconds; use the same clock for every call that takes a
time, and keep it finite and non-decreasing.

The protocol advances using the time passed to `rocketnet_client_update` and
`rocketnet_server_update`, so the game owns simulation time and a test can
hold it still. Background I/O and profiling can still use platform clocks.
Token time is the caller's too: the token checks read
`token_epoch_unix_seconds` (config field, or
`ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS` /
`ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS`) plus the time passed to update.
The server checks a token's create and expire times at each request against
its epoch plus its update time. The client checks only the expire time, once,
at connect, against its epoch plus the time of its most recent update (zero if
it has never been updated). A connect before the client's first update is
checked against the epoch alone, so a game with a configured epoch and a clock
that does not start at zero updates the client at least once before connect,
as a normal frame loop already does. During the handshake the client measures the
token's lifetime on the caller's clock, so a paused caller clock pauses token
expiry. An epoch of 0 reads the host wall clock once (the client at connect,
the server at its first update after start; the server subtracts the caller's
time to establish its epoch); see [Environment](ENVIRONMENT.md). Keep the
token issuer and endpoints in the same time domain.

With an epoch of 0, the server never reads the wall clock again after that
first update until it is stopped and started again. Start the server only after
the host's system time is synchronized (NTP or equivalent), or set
`token_epoch_unix_seconds` explicitly. A server whose first update runs on an
unsynchronized clock keeps that offset; once the offset exceeds the token
lifetime or the creation skew allowance, it refuses connect tokens minted
against the correct time as expired or not yet valid until it is restarted.

## Frame loop

Run the same five steps once per frame, in this order, on the client and on
the server:

1. `rocketnet_client_update` or `rocketnet_server_update` pumps the transport
   and takes in what arrived.
2. Drain the endpoint's one receive queue with `rocketnet_client_receive_messages`
   or `rocketnet_server_receive_messages`, calling it until it returns `NULL`.
   This is required: see [Receiving messages](#receiving-messages).
3. Run the game simulation for the frame.
4. Queue this frame's outgoing messages with start message and finish message.
5. Call `rocketnet_client_send_packets` or `rocketnet_server_send_packets`
   **last**, after all of this frame's messages are queued.

The common mistake is calling `send_packets` early in the frame, or before
queuing (here that is `rocketnet_client_send_packets` or
`rocketnet_server_send_packets`): this frame's messages then wait for the next
frame, adding a frame of latency. Receiving before update does the same:
nothing has been pumped yet, so the messages that arrived wait a frame.
`send_packets` makes queued packet work available to the transport.

Buffered background I/O adds an ownership handoff around those packets. A send
worker may take a packet bank after the caller's `send_packets`, and a receive
worker may publish a packet bank after the caller's `update` has already taken
the available banks. Extra frames under load are an accepted cost of moving
bulk I/O off the frame thread; unnecessary delay of available data remains a
regression. Both directions have bounded work and no fixed public update-count
guarantee. Keep the five-step order unchanged; neither direction promises
same-update message delivery.

The following frame fragment assumes the application supplies `process_message`
and owns the connected client. It omits startup and shutdown; the
[complete example](INTEGRATION-EXAMPLE.md) includes both.

```c
#include "rocketnet.h"

/* the application's own */
void process_message( int channel, enum rocketnet_reliability_t reliability, const uint8_t * data, int bytes );

void client_frame( struct rocketnet_client_t * client, double time )
{
    /* 1. pump the transport and take in what arrived */
    rocketnet_client_update( client, time );

    /* 2. drain the one receive queue */
    const struct rocketnet_message_batch_t * batch = NULL;
    while ( ( batch = rocketnet_client_receive_messages( client ) ) != NULL )
    {
        for ( int i = 0; i < batch->num_messages; i++ )
        {
            process_message( batch->channel[i], batch->reliability[i], batch->data[i], batch->bytes[i] );
        }
    }

    /* 3. run the game simulation for this frame */

    /* 4. queue this frame's outgoing messages */
    uint8_t * out = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 64 );
    if ( out )
    {
        for ( int i = 0; i < 64; i++ )
        {
            out[i] = 0; /* replace with this frame's serialized message */
        }
        rocketnet_client_finish_message( client, 64 );
    }

    /* 5. make this frame's messages available to the transport */
    rocketnet_client_send_packets( client );
}
```

The server runs the same block with `rocketnet_server_update`,
`rocketnet_server_receive_messages`,
`rocketnet_server_start_message`, `rocketnet_server_finish_message` and
`rocketnet_server_send_packets`. Each server batch entry names its
`client_index`. Client batch entries use client index 0.

## Sending messages

The send is start message, check that the returned pointer is non-`NULL`, write
the message once in place inside that branch, and call finish message inside the
same branch: `rocketnet_client_start_message` or `rocketnet_server_start_message`
returns a pointer into the connection's region (or `NULL` when dropped or refused),
and finish message queues the bytes written and returns the serial, nonzero, or
`0` when the send was refused. Calling `rocketnet_client_finish_message` or
`rocketnet_server_finish_message` without a successful outstanding start is an
error: it asserts in a debug build and returns `0` in a release build. Abort
message (`rocketnet_client_abort_message`, `rocketnet_server_abort_message`)
cancels the open start and gives the room back; with no start open it does
nothing.
A client keeps one start message pending at a time. A server keeps at most one
pending per client index, and a server used from one thread keeps one pending
on the whole server at a time. To send one message to every
connected client, loop over the slots with `rocketnet_server_client_connected`
and start message and finish message for each. Every server per-client call
takes an `int` client index; only `rocketnet_server_start_message` takes a
`uint64_t` destination id, a client index today, with ids that have
`ROCKETNET_FLOW_ID_BIT` set reserved for flows: a start to such an id returns
`NULL` and logs `FLOW_ID_RESERVED` (`ROCKETNET_STATUS_FLOW_ID_RESERVED`, which
no call returns). Server finish message and abort
message take no destination: they act on the one start pending on the whole
server. Game threads that each hold a start on their own clients finish and
abort by client index with `rocketnet_server_finish_client_message` and
`rocketnet_server_abort_client_message` (see [Threads](#threads)). A finish whose
`bytes_written` is outside 1 to the bytes started returns `0` and aborts the
pending start, so the next start is never blocked.

Finish or abort every start before updating, sending packets, disconnecting,
or stopping that endpoint. Do not retain the write pointer after finish or
abort. Finishing without an outstanding reservation asserts in a debug build
and returns zero in a release build. These are message API rules; the internal
transport packet-lease API is not needed by an application.

A message is sent only on a connection that is CONNECTED, on the client and on
the server alike: the client while `rocketnet_client_state` is
`ROCKETNET_CLIENT_STATE_CONNECTED`, the server to an index for which
`rocketnet_server_client_connected` is true. A send on any other connection (a
client from create until CONNECTED, or after it disconnects; a server index
below `max_clients` with no CONNECTED client, or a stopped server) is dropped:
start message returns `NULL`, logs nothing and adds 1 to the
`messages_dropped_not_connected` field of the client or server stats. Do not
call finish after a refused start.
The drop is normal, never misuse, and nothing is held for a later send. A game
that sends every frame needs no state check: the same `if ( out )` that covers
the other `NULL` returns covers this one, and the first frame after CONNECTED
carries the current state. A server index at or past `max_clients` is misuse,
counted in the stats' `api_misuses`.

The reliability is one of `ROCKETNET_RELIABILITY_UNRELIABLE`,
`ROCKETNET_RELIABILITY_UNRELIABLE_SEQUENCED`, `ROCKETNET_RELIABILITY_RELIABLE`,
`ROCKETNET_RELIABILITY_RELIABLE_ORDERED`, `ROCKETNET_RELIABILITY_RELIABLE_SEQUENCED`,
`ROCKETNET_RELIABILITY_UNRELIABLE_WITH_ACK_RECEIPT`, `ROCKETNET_RELIABILITY_RELIABLE_WITH_ACK_RECEIPT`
or `ROCKETNET_RELIABILITY_RELIABLE_ORDERED_WITH_ACK_RECEIPT`. Plain UNRELIABLE is one packet up to `ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES` (1,411 bytes);
above 1,411 bytes it promotes to its reliable twin (`ROCKETNET_RELIABILITY_RELIABLE`),
which fragments across packets transparently up to `max_message_bytes`.
`UNRELIABLE_SEQUENCED` similarly promotes to `RELIABLE_SEQUENCED`, and
`UNRELIABLE_WITH_ACK_RECEIPT` to `RELIABLE_WITH_ACK_RECEIPT`, when they exceed
their mode- and channel-specific one-packet limit.
`rocketnet_max_unfragmented_message_bytes( reliability, channel )` returns the
one-packet limit of every mode (the one-record limits of
[standard/MESSAGES.md, m2.1](../standard/MESSAGES.md#m2.1)); it is a pure function,
so size a per-packet game message against it, or against
`ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES` at compile time for UNRELIABLE.
The 1,411 bytes and the one-packet limits are the values at the ceiling
packet size of 1,452 bytes, the default. A connection whose `link_mtus` list
settles on a smaller packet size has a smaller limit:
`rocketnet_client_max_packet_bytes` and
`rocketnet_client_max_unreliable_message_bytes` (on the server,
`rocketnet_server_client_max_packet_bytes` and
`rocketnet_server_client_max_unreliable_message_bytes`) return that
connection's values once it is connected, and `rocketnet_client_link_mtu`
(`rocketnet_server_client_link_mtu`) the list entry that size comes from.

The channel is the ordering channel. RELIABLE_ORDERED,
RELIABLE_ORDERED_WITH_ACK_RECEIPT and the two SEQUENCED types are ordered or
sequenced within it, independently of every other channel, and a channel at or
past the config's `num_channels` refuses them. UNRELIABLE, RELIABLE and the
other two receipt types ignore it, since they are neither ordered nor sequenced:
any channel is accepted for them, never refused, and they are sent on
channel 0 whatever channel was given: the receiver reads channel 0 for them.

A send the connection's region has no room for is refused: `start_message`
returns `NULL`, the refusal is counted for that connection (`send_refused` in
[`struct rocketnet_conditions_t`](#surviving-a-network-outage)), and the
connection stays up, for unreliable sends too. A later start succeeds once the
receiver acknowledges messages and room returns. The send budget governs the wire,
never the queue. Reliable messages wait for budget; unreliable messages over
budget are dropped and counted. Reliable delivery still depends on the
connection remaining alive; see [reliability and receipts](CHANNELS.md).

### Asking whether there is room

`rocketnet_client_can_send_message( client, channel, reliability, max_bytes )`
and `rocketnet_server_can_send_message( server, client_index, channel,
reliability, max_bytes )` check whether the message can reserve queue storage
now. While connection and lifecycle state stay unchanged, a `true` answer
holds until an intervening start or update takes room;
`start_message` is still the authoritative reservation, so always check its
returned pointer.

A `false` answer can mean full message memory, a disconnected endpoint, an
open reservation, or invalid arguments. It may also be pessimistic for a small
unreliable message that can write directly into a transport frame. For valid
arguments, the query changes no state, counts nothing and allocates nothing,
and takes constant time: a message that needs a send store chunk is answered
from the free stack of that size class or its next unused chunk, however many
chunks are held. It does not
promise wire budget, packet capacity, or immediate transmission. Calling start
when message storage is full is refused and counted and never ends the
connection; other causes of `false` follow their own refusal rules.

On `false`, choose whether to defer the message, skip replaceable state, or
coalesce queued application work. Each server slot has separate message memory.
A server index outside `0 .. max_clients - 1` is misuse and answers `false`.

```c
#include "rocketnet.h"

bool queue_state_if_room( struct rocketnet_client_t * client, const uint8_t * state, int bytes )
{
    if ( !rocketnet_client_can_send_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, bytes ) )
    {
        return false;                       /* application policy: hold/defer rather than be refused */
    }

    uint8_t * out = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, bytes );
    if ( out )
    {
        for ( int i = 0; i < bytes; i++ )
        {
            out[i] = state[i];
        }
        return rocketnet_client_finish_message( client, bytes ) != 0;
    }
    return false;
}
```

<a id="not-every-refused-start-spends-a-sequence-number"></a>

Message serials are application handles, not transport session sequence
numbers. The [transport guide](TRANSPORTS.md#bounded-server-payload-sends)
describes the internal packet reservation contract; an application sending
messages does not manage those sequence numbers.

```c
#include "rocketnet.h"

uint32_t queue_state( struct rocketnet_client_t * client, const uint8_t * state, int bytes )
{
    uint8_t * out = rocketnet_client_start_message( client, 0, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, bytes );
    if ( out )
    {
        for ( int i = 0; i < bytes; i++ )
        {
            out[i] = state[i];
        }

        return rocketnet_client_finish_message( client, bytes );
    }
    return 0;
}
```

The config's `send_kbps` and `per_client_send_kbps` set a connection's starting
rate. `rocketnet_client_set_send_kbps` and `rocketnet_server_set_send_kbps`
change a CONNECTED connection's budget at runtime. In the config and in both
calls, `0` is the default rate (`ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS`, 1000, or
`ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS`, 10000), a positive value below
`ROCKETNET_SEND_KBPS_UNLIMITED` caps it, and `ROCKETNET_SEND_KBPS_UNLIMITED`
means no send budget. Each call returns `ROCKETNET_STATUS_OK`, or
`ROCKETNET_STATUS_INVALID_ARGUMENT` for a negative value. A refusal leaves the
rate unchanged. On a connection that is not CONNECTED (a client in a handshake
state, a server slot with no CONNECTED client, a stopped server) each returns
`ROCKETNET_STATUS_OK` and changes nothing. That is not misuse.

## Receiving messages

`rocketnet_client_receive_messages` and `rocketnet_server_receive_messages`
return the next `rocketnet_message_batch_t` from one endpoint-wide queue. A
batch contains up to `ROCKETNET_RECEIVE_BATCH_MESSAGES` (`65536`) entries. Each
entry names `client_index`, `channel`, `reliability`, `bytes`, and `data`; the
client's entries use client index 0. An entry's `reliability` is the mode the
message arrived as: a receipt mode arrives without its receipt (for example
`RELIABLE_WITH_ACK_RECEIPT` as `RELIABLE`), and an unreliable message promoted
for its size arrives as its reliable type. Keep calling until the function returns
`NULL`. A data pointer is valid until the next receive call or the next update
on that endpoint, whichever comes first. Process or copy every entry first;
there is no release call.

The application must take every message before the next update. The transport
has already acknowledged each delivered message to its sender, so a message
left in the queue cannot be kept or delivered again. An update that finds a
message still in the queue treats it as API misuse: it asserts in a debug
build, logs an error, counts in `api_misuses`, and ends that connection. The server
disconnects each client with a message left with
`ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED`, and the client ends its own
connection in `ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED`. Nothing is dropped
silently. Calling receive once per frame is not enough: one update can deliver
more than one batch.

```c
#include "rocketnet.h"

/* the application's own */
void process_message( int client_index, int channel, enum rocketnet_reliability_t reliability,
                      const uint8_t * data, int bytes );

void server_frame( struct rocketnet_server_t * server, int client_index, int channel, double time )
{
    /* 1. pump the transport and take in what arrived */
    rocketnet_server_update( server, time );

    /* 2. drain the one receive queue */
    const struct rocketnet_message_batch_t * batch = NULL;
    while ( ( batch = rocketnet_server_receive_messages( server ) ) != NULL )
    {
        for ( int i = 0; i < batch->num_messages; i++ )
        {
            process_message( batch->client_index[i], batch->channel[i],
                             batch->reliability[i], batch->data[i], batch->bytes[i] );
        }
    }

    /* 3. run the game simulation for this frame */

    /* 4. queue this frame's outgoing messages */
    uint32_t serial = 0;
    uint8_t * out = rocketnet_server_start_message( server, (uint64_t) client_index, channel, ROCKETNET_RELIABILITY_RELIABLE_ORDERED, 4 );
    if ( out )
    {
        /* serialize straight into the started message, then finish with the bytes written */
        uint8_t * p = out;
        *p++ = 1; *p++ = 2; *p++ = 3; *p++ = 4;
        serial = rocketnet_server_finish_message( server, (int) ( p - out ) );
    }
    if ( serial == 0 )
    {
        /* the send was refused: check the connection */
    }

    /* 5. make this frame's messages available to the transport */
    rocketnet_server_send_packets( server );

    struct rocketnet_receipt_t receipts[64];
    int count = rocketnet_server_receipts( server, client_index, receipts, 64 );
    for ( int i = 0; i < count && i < 64; i++ )
    {
        if ( receipts[i].status == ROCKETNET_RECEIPT_STATUS_LOSS )
        {
            /* the send with this serial was lost */
        }
    }
}
```

## Receipts

Every successful finish returns a nonzero serial, but only the three
`*_WITH_ACK_RECEIPT` modes generate receipt outcomes. Reliable receipt modes
report ACKED only. An unreliable receipt mode reports ACKED or LOSS unless
its size promotes it to the reliable path, where it reports ACKED only. ACKED
means transport acknowledgement, not an application-level transaction commit;
LOSS does not prove the receiver never saw the message. See
[receipt semantics](CHANNELS.md#receipts-and-stats).

`rocketnet_client_receipts` and
`rocketnet_server_receipts` copy this update's outcomes into a caller array, up
to its capacity, and return the available count. Iterate only over the smaller
of the returned count and the array capacity. Pass NULL and zero capacity to
query the count without copying. If the buffer is too small, read again into
a larger buffer before the next update. Each entry carries the serial and
a status. A zero-filled receipt reads `ROCKETNET_RECEIPT_STATUS_NONE`. The library
writes `ROCKETNET_RECEIPT_STATUS_ACKED` or `ROCKETNET_RECEIPT_STATUS_LOSS`. Repeated calls see the
same list until the next update. A full receipt ring drops its oldest entry;
the `max_message_receipts` config field sets its size. The outcomes recorded
for a connection remain readable after that connection ends, until its next
update. A receipt-bearing send, reliable or
`ROCKETNET_RELIABILITY_UNRELIABLE_WITH_ACK_RECEIPT`, that is still in flight
when its connection ends gets no terminal outcome.

## Create, connect, start, stop and destroy

`rocketnet_client_create( context, config, &status )` takes the config and a
nullable status out-parameter, and makes a client in `DISCONNECTED`.
It returns a client with `ROCKETNET_STATUS_OK`, or NULL with the specific
refusal status. `rocketnet_client_connect` starts
a connection with a connect token: a client connects with a token, never an
address, and the token names the server, carries the keys and is the
credential. The attempt's clock starts at the next update.
`rocketnet_client_disconnect` ends the connection from any state and returns
the client state to `DISCONNECTED`. This state alone does not prove I/O has
stopped: wait for `rocketnet_client_disconnected` before destroy or reconnect. Connect
accepts `DISCONNECTED` and every negative terminal state. From a terminal state
whose old worker still owns the attempt, it returns
`ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED` and retains that state; poll
`rocketnet_client_disconnected` and retry. Positive handshake states and
`CONNECTED` are refused with `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED`.
A connect from a negative state starts a fresh attempt that carries no key,
replay window, sequence, cookie or message state of the earlier one. A negative
state says how the last attempt or connection ended and stays until disconnect
or the next connect.

`rocketnet_server_create( context, ipv4_address, ipv6_address, config, &status )`
takes the IPv4 and IPv6 addresses to serve, the config and a nullable status
out-parameter. Either address may be NULL, but not both. Each address is the
advertised address: the one clients reach the server at, which a connect token
must name exactly, port included. It is not the bind address: by default every
transport except `xdp` binds the wildcard address of the family on the given
port, and `xdp` attaches to the interface that carries the address. On a
server that serves one family, the config's `bind_ipv4_address` or
`bind_ipv6_address` for that family binds one local address instead (behind
NAT, the private address the public one reaches). A server that serves both
families binds the IPv6 wildcard with dual-stack sockets, and start refuses
either bind field with `ROCKETNET_STATUS_INVALID_ADDRESS` (the environment
forms are ignored there, with a log line). A server
created at `0.0.0.0:40000` advertises `0.0.0.0:40000` and accepts only tokens
that name that address, so pass the address your clients reach. With port 0
the advertised port is the one start binds, so mint tokens with the address
string the running server reports, port included
(`rocketnet_server_ipv4_address`, `rocketnet_server_ipv6_address`), not the
create argument. `rocketnet_server_port` returns that port alone, as a number. It returns a stopped server
with `ROCKETNET_STATUS_OK`, or NULL with the specific refusal status, and binds
nothing. `rocketnet_server_start` binds the
transport and accepts clients; `rocketnet_server_stop` disconnects every
client and requests transport shutdown. Stop is the whole shutdown flush: it
seals each connected client's disconnect packets and hands them to the
transport before telling the transport to stop, so a client that receives a disconnect reads
`ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED`. These notifications are best
effort: packet loss can still leave a client to time out. There is no separate
disconnect-all or send call to make first. `rocketnet_server_stopped` reports
completion without waiting. Until it is true, start is refused; afterward start
can finalize the old run and activate a new transport. Clients are identified by an `int` index,
`0 .. max_clients - 1`, the slot each connection takes.
Each client and server starts with one block that create allocates through the
allocator. `rocketnet_client_required_memory` and
`rocketnet_server_required_memory` report the peak allocator memory over the
whole lifecycle, accounting for the SDK's planned allocations and existing
create-time overlap (including transport allocations at connect and start and
the development link simulator in development builds), plus a fixed 1 MiB
(1,048,576-byte) allowance for caller-allocator overhead. The number is
conservative, not exact. For planned built-in transports with unchanged
configuration and environment overrides, additional caller-allocator metadata
or fragmentation beyond that 1 MiB allowance must be included in the
application's budget, and custom arena sufficiency (with allocations aligned to
`ROCKETNET_ALLOCATION_ALIGNMENT`) must be verified for the actual allocator and
configuration. Operating-system-owned memory and a custom
transport's own allocations are outside this bound. A normal client connect starts
one background network thread. A transport with wait/wake support uses that
thread for bounded batched I/O and hands buffers to the frame thread; the
fallback path uses it as a polling receive worker while sends stay on the frame
thread. The client transport memory plan includes the SDK allocations for that
thread, its socket and wake object, but excludes the operating system's thread
stack reserve and kernel socket queues.
Server quality stats are maintained as packets and acknowledgements are
processed; there is no stats worker thread. After a successful start, stop
requests transport shutdown; `rocketnet_server_stopped` remains false until
transport I/O has exited. On the Linux `xdp` transport, a queue whose TX ring
takes no descriptor for one second while it holds frames (a link whose
carrier dropped, with no error to say so) is given up on: its frames are
counted as send failures and logged, and the stop finishes about one second
after it began, or after that ring last moved.
Destroy normally follows completion and synchronously joins the transport
worker before freeing its storage. An early destroy asserts in a debug build;
in a release build it logs and counts the misuse, requests shutdown and polls
for the worker's exit, sleeping 1 ms between polls, for at most one second,
then joins and frees once complete, or logs and keeps the object if the worker
has not exited.

## Connection lifecycle

A client moves from `ROCKETNET_CLIENT_STATE_DISCONNECTED` through the handshake
states to `ROCKETNET_CLIENT_STATE_CONNECTED`. Every negative value is a state that ended the attempt or the connection, one per way it can end,
and the client stays in it until disconnect resets it or a new connect starts
another attempt. After a connect that returned `ROCKETNET_STATUS_OK`,
`rocketnet_client_disconnected` stays false through any negative state until a
disconnect or the next connect, so reconnect from a negative state by calling
connect directly, and poll `rocketnet_client_disconnected` only after connect
returns `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED`, then retry. Before destroy,
call `rocketnet_client_disconnect` from any state and wait for
`rocketnet_client_disconnected`. Read the state with `rocketnet_client_state`, its name with
`rocketnet_client_state_name`; the state itself is how the connection ended.
`rocketnet_client_index` reports the client's slot on the server, an `int`,
while CONNECTED, and `-1` in any other state.

`rocketnet_client_disconnect` ends the connection: the disconnect is sent and
the state becomes DISCONNECTED. Worker completion is separate and is reported
by `rocketnet_client_disconnected`. On the server,
`rocketnet_server_client_connected` and `rocketnet_server_client_id` identify a
slot and its client, `rocketnet_server_client_user_data` copies the
`ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES` of user data the backend put in that
client's connect token, `rocketnet_server_num_connected_clients` counts them
(`rocketnet_server_max_clients` returns the config's `max_clients`), and
`rocketnet_server_disconnect_client` ends one deliberately;
`rocketnet_server_disconnect_all_clients` ends every connected client, leaves a
client still in the handshake as it is, and keeps the server running. The user data is
readable from connect until the slot is released; release wipes it, and a slot
without a connected client reads zeros and returns false.
`rocketnet_server_client_address` writes the address and port the connected
client sends from, as the server sees them ("a.b.c.d:port" or
"[v6]:port"), into a buffer of `ROCKETNET_MAX_ADDRESS_STRING_BYTES`. With
that buffer it returns true exactly when `rocketnet_server_client_connected`
does. Failure is handled as the server's own address calls handle it: false
and an empty string. The address is for diagnostics, support and logging; to look a
client up or key per-client state, use the client index or
`rocketnet_server_client_id`. Do not ban by it: players change address easily
and many share one, so ban the account's user hash
(`rocketnet_server_client_id`) and enforce it with the whitelist
([Bans and whitelists](BANS-AND-WHITELISTS.md)).
`rocketnet_server_client_connection_id` names the connection in a slot: a
nonzero id, unique for the server's lifetime across slots, stops and starts,
and 0 when the slot is free. A freed slot reads not connected after the update
that frees it, with the ended connection's `rocketnet_server_disconnect_reason`,
and no new client takes it before the next update, so a game that reads every
slot after every update sees `rocketnet_server_client_connected` false between
two connections. A game that reads less often compares each slot's connection
id to see the change and reset per-connection state.
`rocketnet_server_disconnect_reason` reports how a slot's last connection
ended. The reason is an `enum rocketnet_disconnect_reason_t`, named by
`rocketnet_disconnect_reason_name`: `ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED`
when the server ended it, `ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED` when
the client's disconnect packet arrived, `ROCKETNET_DISCONNECT_REASON_TIMED_OUT`
when no packet arrived within the connection timeout, and the message-layer
reasons for the ends a client shares with its own state. The reason stays
until the slot's next connection or the server stops; a slot in which no
connection has ended since start, and every slot of a stopped server, reads
`ROCKETNET_DISCONNECT_REASON_NONE`.
A client whose server disconnected it, stopped, or was destroyed reads
`ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED` once its update accepts the
server's disconnect packet; a reliable timeout (only when
`reliable_message_timeout_ms` is set nonzero), a protocol violation, a config
mismatch, exhausted receive-side message memory (a broken internal bound; a
send never causes it) and an update with a message not received read `ROCKETNET_CLIENT_STATE_RELIABLE_TIMED_OUT`,
`ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION`, `ROCKETNET_CLIENT_STATE_CONFIG_MISMATCH`,
`ROCKETNET_CLIENT_STATE_MESSAGE_MEMORY_EXHAUSTED` and `ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED`. Each stays until
disconnect, or until connect ends it to start the next connection. A NULL
client reads as `ROCKETNET_CLIENT_STATE_DISCONNECTED`, counted as misuse.
`ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION` is also how a handshake ends when
the connection challenge carries a small-order server ephemeral key, which a
conforming server never sends; a later connect starts clean from it.

```c
#include "rocketnet.h"

void end_client( struct rocketnet_client_t * client )
{
    rocketnet_client_disconnect( client );
}

/* Poll once per frame after end_client. */
bool finish_client( struct rocketnet_client_t * client, double time )
{
    rocketnet_client_update( client, time ); /* also advances step-driven shutdown */
    if ( !rocketnet_client_disconnected( client ) )
    {
        return false;
    }
    rocketnet_client_destroy( client );
    return true; /* The client pointer is now invalid. */
}

void end_server_client( struct rocketnet_server_t * server, int client_index )
{
    rocketnet_server_disconnect_client( server, client_index );
}
```

Destroy every client and server before `rocketnet_term`. Request shutdown first,
wait by polling completion from the event loop, then destroy. An early destroy
is API misuse and asserts in a debug build. In a release build it logs one
error naming the skipped completion function, records
the misuse, then requests shutdown, polls for the worker's exit for at most one
second (sleeping 1 ms between polls) and frees once complete; otherwise it logs
and keeps the object. A stalled
worker keeps completion false, so its object and contexts must remain alive.
Destroy is synchronous after completion; allocator hooks and thread-handle
cleanup do not have a strict wall-time guarantee.

<a id="surviving-a-network-outage"></a>

### Surviving a network outage

A connected client survives a total network outage in either or both
directions shorter than T, the connection timeout: the connect token's
`timeout_seconds` (default 10). The two ends keep T separately. The client
runs the token's `timeout_seconds` as it is. The server runs it capped at its
own `max_timeout_seconds` (default 60, settable up to 3600), and that cap is
applied on the server only: the client never learns of it. Mint
`timeout_seconds` at or below the `max_timeout_seconds` of every server a token
can name, so that both ends run one T. With a token above the server's cap, an
outage longer than the cap and shorter than the token's value ends the
connection on the server (`TIMED_OUT`) while the client still counts it as
survivable: the client then reads CONNECTED, sending into a slot the server
has freed, until the token's T of silence ends it there too. This holds when both ends are v1.1.0 or
later, `reliable_message_timeout_ms` is left 0 (the default), and the round
trip is at most 900 ms. Outages of T − 1 seconds at T of 10, 30 and 60 were
tested. An outage that starts just as the server accepts the client, before
the client knows it is connected, costs one extra round trip of margin, and at
a 1000 ms round trip that moment fails. Silence for T still ends the
connection: `ROCKETNET_DISCONNECT_REASON_TIMED_OUT` on the server,
`ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT` on the client.

Each end learns of a timeout only from its own clock. A server that ends a
connection for silence sends no disconnect packet, and it ignores that
client's packets from then on. A client that resumes after a stall of T or
longer of its own (a stopped or starved process) first reads the packets its socket
held from before the end, and each one counts as heard, so it can read
CONNECTED, its sends going unanswered, for up to another T before it
reports `ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT`.

While the other side is not receiving, sends that find no room are refused
(`start_message` returns `NULL`, `can_send_message` returns `false`), each
refusal is counted for that connection, and the connection stays up; what to
do about it is the game's decision
([refused sends](ERRORS-AND-LOGGING.md#53-refused-sends-can_send_message-vs-failed-start_message-full-queues-and-wire-budgets)).
Unreliable messages sent into a dark direction are lost. After the outage,
every `RELIABLE` and `RELIABLE_ORDERED` message the application started and
finished, with their receipt forms, is delivered exactly once, the ordered
ones in send order; a `RELIABLE_SEQUENCED` message is dropped instead when a
newer one on its channel supersedes it or reaches the application first
([CHANNELS.md](CHANNELS.md#reliability)). That holds while the sent-packet map
holds every tracked packet sent between a send and the processing of its
acknowledgement; past that, messages already delivered stay
delivered, but messages waiting for the reliable window wait as long as the
excess lasts, or until `reliable_message_timeout_ms`, when set, ends the
connection ([CHANNELS.md](CHANNELS.md#receipts-and-stats)). The backlog drains at the send budget when
each end updates at least every 100 ms (the send budget holds 100 ms of credit,
or one maximum packet when that is more;
[MESSAGES.md m9.4](../standard/MESSAGES.md#m9.4)); a slower update rate drains it more slowly.

While nothing is acknowledged, the sender holds back: after 1 s with no
reliable message newly acknowledged it resends only the oldest unacknowledged
message, once per resend delay, until an acknowledgement arrives
([MESSAGES.md m9.3](../standard/MESSAGES.md#m9.3)), and a packet whose
acknowledgement waited out the silence gives no round-trip sample, so the
outage does not inflate the resend delay
([MESSAGES.md m9.2](../standard/MESSAGES.md#m9.2)). Only a second in which a
reliable message was waiting for its acknowledgement counts as silence: a
connection that sends less than once a second is not silent between sends.

If you set `reliable_message_timeout_ms`, choose a value well above T: it ends
the connection with `RELIABLE_TIMED_OUT` when the oldest reliable message has
waited that long since it was first sent, outage or not, and a nonzero value
also turns off the hold and the round-trip filter above. A nonzero value
carries no outage guarantee.

During the handshake, two clocks run until the client sends its connection
response, and the first to expire ends the attempt. Silence for T (the
token's `timeout_seconds`, 10 s by default) ends it in that leg's timed-out
state (`ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT` or
`ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT`), so a server that never
answers (a token sealed under another server's key, or for another
`protocol_id`) is reported after T. The token's lifetime (its expire time less
its create time, `expire_seconds`, 30 s by default), counted from connect, ends
it with `ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED`. From the connection
response on, the server may already hold the client connected, so only
silence for T ends the attempt (`ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT`);
with T above the token's lifetime a failed attempt can take up to T to report. The wait for the
other side's CONFIG record has no clock of its own unless
`reliable_message_timeout_ms` is set.

The outage guarantee above is for a connected client; the handshake is not
covered. The server forgets a half-open handshake after
`handshake_deadline_seconds` (5 s by default), and a client that has moved on
to its connection response sends no more connection requests, so a client-to-server outage of
several seconds during the handshake fails that connect attempt: the client
reports `ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT` at T, and the
application connects again.

`rocketnet_client_conditions` and `rocketnet_server_client_conditions` (per
client) fill a `struct rocketnet_conditions_t` with what a game's own policy
needs: seconds since the other side was last heard, seconds since reliable
progress, the reliable message pieces in flight, and the starts refused for no
room (`send_refused`). Pass `sizeof` your struct as the last argument; fields
are only ever appended. Both return `false` and write zeroes when not
connected. An example policy is in
[ERRORS-AND-LOGGING.md](ERRORS-AND-LOGGING.md#a-game-policy-for-a-client-it-cannot-send-to).

## Configuration

The client and the server each take one plain config struct. Fill it with
`rocketnet_client_default_config` or `rocketnet_server_default_config`, set
what the program means, and pass it to create. Always fill the struct with
its default_config call first, as two lines:

```c
struct rocketnet_client_config_t config;
rocketnet_client_default_config( &config );
```

The struct's first field, `config_bytes`, is the size of the struct the
program compiled against, and default_config sets it; a config that skipped it
(`config_bytes` 0, a zeroed struct) is refused with
`ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED` (docs/ABI-EVOLUTION.md).

The server default has no server key, and a server start refuses it until
the key is supplied (`ROCKETNET_STATUS_MISSING_KEYS`), because default keys
are how every deployment of a protocol ends up sharing one identity. The
program sets `protocol_id` and `server_key` into the config after
default_config. For a server, the environment (`ROCKETNET_SERVER_PROTOCOL_ID`,
`ROCKETNET_SERVER_SERVER_KEY`) is the recommended place for them, and
setting them in code works too. The server key is the 32-byte key the backend
seals this server's connect tokens under: derived by the backend from its
master key and the server's id, or drawn by the server's host with
`rocketnet_generate_key` and registered with the backend (KEYS.md). Server
create never makes a key. Always start from `rocketnet_server_default_config`:
create takes any nonzero bytes in that field as the key, including
uninitialized ones. Wipe your own copy of the key once create returns. A client
config holds no keys: the connect token carries them, whether the backend mints
it in code, a tool generates it, or the program reads it from the environment.
For local work a development build copies `ROCKETNET_DEV_SERVER_KEY` into the
server config's `server_key` by hand, and `rocketnet_create_dev_connect_token`
makes a matching local token string, sealed under that key, from the server's
address. A production build compiles both out and refuses the development key
at start with `ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION`.

The precedence at create is **DEFAULT < STRUCT < ENV**: the defaults come
first, the struct you pass is the middle layer, and the environment overlays it
field by field. Applied overrides are logged; key material is redacted. The
fields with no environment form are callbacks (`state_change_callback`
and `time_callback`), `loopback_hub`, the server's `reserved_0`, and `config_bytes`. Byte fields
are base64 of exactly the field's length; integers are decimal; strings are
taken as they are. An environment variable set to the empty string is ignored,
with a log line.

A value that does not parse, or is out of range, **refuses the create with one
error line; nothing is ever clamped**. Create is the one check of a config: there is no
separate validate call. A `config_bytes` larger than the library knows, from a
newer header, is read as far as the library knows; a smaller one, from an older
header, is read as far as it goes and the rest takes the defaults, provided it
ends where one of the struct's fields ends. A size that ends inside a field is
refused with `ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED`. Each create
takes a final status out-parameter (NULL is accepted): it holds
`ROCKETNET_STATUS_OK` with a non-NULL result, or the refusal's code with NULL.

```c
#include "rocketnet.h"

void configure( struct rocketnet_client_config_t * client, struct rocketnet_server_config_t * server )
{
    rocketnet_client_default_config( client );
    client->transport = "portable";
    client->send_kbps = 2000;
    client->num_channels = 8;

    rocketnet_server_default_config( server );
    server->protocol_id = 0x1122334455667788ULL;
    server->max_clients = 64;
    server->transport = "portable"; /* a fallback: production servers use "auto" or a native transport */
    server->num_channels = 8;
}
```

`transport` is an ordered candidate list, comma separated, validated at create
and walked left to right at client `connect` and server `start`. The first
candidate that starts wins, and a list that every candidate refuses fails
loudly. `"auto"` (the default, also NULL or the empty
string) is the platform's recommended order; a one-element list of an available transport is a pin.
The server's `auto` order is `xdp`, `io_uring`, `gso`, `portable` on Linux;
`msgx`, `portable` on macOS; and `iocp`, `rio`, `portable` on Windows, in
development and production builds alike: the most efficient transport first,
`portable` last.
The client's `auto` order is the native client, then `portable`: `gso`,
`portable` on Linux; `msgx`, `portable` on macOS; `iocp`, `portable` on Windows. `portable` is ranked last on every OS, in every build, and is the
fallback when the native transport's create refuses. A
known name this endpoint does not have is skipped with one log line; a name
that is no transport anywhere is a typo and fails loudly. When every name in a
list is skipped for this platform or endpoint, the endpoint falls back to its
`auto` order with a warning. The accessor on each
end reports the transport that won. See [TRANSPORTS.md](TRANSPORTS.md) for the
full registry table and privilege requirements. `loopback` is pin-only (a
list of that one name; in a longer list it is skipped) and also needs the config's `loopback_hub`: a hub from
`rocketnet_loopback_hub_create`, shared by the server and its clients and
destroyed after them; create refuses a `loopback` pin with a `NULL`
hub (`LOOPBACK_HUB_MISSING`).

Every transport serves IPv4, IPv6, or both: `rocketnet_server_create` takes an
IPv4 address and an IPv6 address, either NULL but not both. With both, on the
same port (both 0, or equal), the server binds the IPv6 wildcard on
that port with `IPV6_V6ONLY` off and advertises both named addresses.
`"auto"` tries `xdp` first when both addresses are on one interface. `xdp` on
two interfaces, and `portable` where `IPV6_V6ONLY` cannot be cleared, refuse
with `TRANSPORT_FAMILIES_UNSUPPORTED` and the next transport is tried. A connect
token is accepted when its address of the arrival family is one the server
advertises.

`ROCKETNET_SERVER_IPV4_ADDRESS` and `ROCKETNET_SERVER_IPV6_ADDRESS`, when set,
override the create arguments for every server created, with a log line.

### Environment overrides

[Environment variables](ENVIRONMENT.md) documents parsing, precedence,
freeze points, operator controls, and planner parity. The public
[client and server config declarations](../sdk/rocketnet.h) list each field's
variable, default, range, and cross-field requirements; use those declarations
instead of maintaining a second configuration table in application code.

In particular, both endpoints must agree on `num_channels`,
`reliable_messages_in_flight`, `receive_message_buffer_bytes`, and
`max_message_bytes`. Local queue sizes, receipt capacity, and send budgets
can differ. Set the same title `packet_filter` on both sides so packets reach
the protocol at all.

### Step-driven client

In a development build (`ROCKETNET_DEV=1`), `client_config.step_driven = true`
runs the client with no network thread: `rocketnet_client_update` and
`rocketnet_client_send_packets` do its receive and send work on the caller's
thread. Over the `"loopback"` transport the server needs no thread either, so a
message the client sends with `rocketnet_client_send_packets` arrives in the
server's next `rocketnet_server_update`, and a server message in the client's
next update, all on one thread. Use it for single-thread debugging and for unit
tests on the public API with no threads, sockets or real time; set
`time_callback` to a clock the test owns so receive stamps are deterministic
too. The granted transport must have a non-blocking I/O step (loopback has
one). A production build (`ROCKETNET_DEV=0`) refuses `step_driven` or a
`time_callback` at create with `ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE`.

The fields the header marks "must match on both ends" must be identical on
both ends. The connection verifies them. `max_message_bytes` must not exceed
`receive_message_buffer_bytes`, and create refuses a config that breaks it.
`max_message_bytes` is the one size limit for every reliability type: an
unreliable message too large for one packet is sent as its reliable twin.

### Operator-only environment variables

See [Environment variables](ENVIRONMENT.md) for token clock epochs,
development link simulation, transport memory budgets, logging, and XDP
controls. These settings have different read points; do not assume changing
the process environment reconfigures an existing endpoint.

### Server cost is flat by design

The design requirement is to provision for configured capacity rather than
grow storage as players join. It is not evidence that an idle and a busy server
take identical CPU time: packet work, active messages, and transport scheduling
still need measurement. Size and test at `max_clients` with every slot active.
The [capacity guide](MEMORY.md#qualification-and-scale) separates this
requirement from recorded workload results and the unqualified timing target.

### Server memory footprint

Use [Memory and capacity](MEMORY.md#server-memory-footprint) for required
allocator memory, configuration profiles, and host resource planning.

### Receive buffer sizing

Use [Receive buffer sizing](MEMORY.md#receive-buffer-sizing) before changing
message limits or the number of outstanding receive batches.

## Counters and stats

[ACK confirmation](ACKS.md) is on by default. The client and server can
each disable it. In either mode, use `rocketnet_client_ack_stats` or
`rocketnet_server_client_ack_stats` to measure reliable resends, standalone
ACK packets and ACK block bytes for one connection.

Three calls report general statistics in caller-owned structs.
`rocketnet_client_stats` fills `struct rocketnet_client_stats_t`,
`rocketnet_server_stats` fills `struct rocketnet_server_stats_t`, and
`rocketnet_server_client_stats` fills `struct rocketnet_server_client_stats_t`
for one slot. Public fields, units and meanings are unchanged:

- **Client stats (`rocketnet_client_stats_t`)**: packet, byte, payload, resend,
  duplicate, receipt and budget counts (`packets_sent`, `packets_received`,
  `bytes_sent`, `bytes_received`, `payloads_received`, `messages_resent`,
  `messages_duplicated`, `receipts_acked`, `receipts_lost`, `receipts_dropped`
  and `messages_dropped_over_budget`) are connection-lifetime counters for the
  connection the client currently holds. They start at `0` when each connection
  starts (including a reconnect to the same or a different server) and read `0`
  when no connection is held, including after `rocketnet_client_disconnect`
  while the old connection is still retiring. `messages_dropped_not_connected`
  is the handle-lifetime exception on `rocketnet_client_stats_t`: it stays on
  the client handle and accumulates monotonically across connections until
  `rocketnet_client_destroy`. Client quality and rate fields (`rtt_ms`,
  `jitter_ms`, `packet_loss_percent`, `packets_sent_per_second`,
  `packets_received_per_second`, `bandwidth_sent_kbps` and
  `bandwidth_received_kbps`) share the same current-connection boundary and
  read `0.0` when no connection is held.
- **Server aggregate stats (`rocketnet_server_stats_t`)**: server-wide counts
  (`packets_sent`, `packets_received`, `bytes_sent`, `bytes_received`,
  `connections_accepted`, `connections_denied_full`,
  `handshakes_dropped_over_budget`, `payloads_received`, `messages_resent`,
  `messages_duplicated`, `receipts_acked`, `receipts_lost`, `receipts_dropped`,
  `messages_dropped_over_budget` and `messages_dropped_not_connected`) are
  server-object lifetime totals that start at `0` at `rocketnet_server_create`
  and accumulate monotonically across `rocketnet_server_start` and
  `rocketnet_server_stop` cycles until `rocketnet_server_destroy`. Server
  trailing-second rates (`packets_sent_per_second`,
  `packets_received_per_second`, `bandwidth_sent_kbps` and
  `bandwidth_received_kbps`) cover the whole server while running and read `0.0`
  while the server is stopped.
- **Server per-slot stats (`rocketnet_server_client_stats_t`)**: per-client
  counts (`packets_sent`, `packets_received`, `bytes_sent`, `bytes_received`),
  quality measurements (`rtt_ms`, `jitter_ms`, `packet_loss_percent`) and
  trailing-second bandwidth rates (`bandwidth_sent_kbps`,
  `bandwidth_received_kbps`, `bandwidth_acked_kbps`) cover the slot's current
  connection, reset to `0` when a new connection takes the slot, and read `0`
  when the slot has no connected client or the server is stopped.
- **Process-wide counts**: `api_misuses` and `thread_priority_refusals` on both
  `rocketnet_client_stats_t` and `rocketnet_server_stats_t` are process-wide
  totals and do not reset with a connection or endpoint object.

Client quality stats are computed synchronously when `rocketnet_client_stats`
is called. Server-wide totals are copied from the server's current counters.
Server per-client stats combine current counters with ACK-derived quality
values that are always current: each slot keeps running aggregates that every
send, receive and ack updates in O(1) (the rtt minimum in O(log n)), so RTT,
jitter, loss and bandwidth equal a full recompute over the retained history at
every read, and an idle slot costs nothing. The per-client API call copies
those values; server update does no statistics pass and runs no statistics
thread. Reset clears that slot's quality values immediately.

Watch jitter and loss when conditions worsen; the rtt figure is the minimum
over the retained history, so it cannot track latency upward until every lower
sample has been evicted. A server-side rtt of zero means no sample has arrived
yet, not a zero-millisecond link.

```c
#include "rocketnet.h"

void report_quality( const struct rocketnet_client_t * client, const struct rocketnet_server_t * server, int client_index )
{
    struct rocketnet_client_stats_t client_stats;
    rocketnet_client_stats( client, &client_stats );
    uint64_t packets_sent = client_stats.packets_sent;
    uint64_t receipts_lost = client_stats.receipts_lost;
    double rtt_ms = client_stats.rtt_ms;
    double loss_percent = client_stats.packet_loss_percent;

    struct rocketnet_server_stats_t server_stats;
    rocketnet_server_stats( server, &server_stats );
    uint64_t connections_accepted = server_stats.connections_accepted;

    struct rocketnet_server_client_stats_t slot_stats;
    rocketnet_server_client_stats( server, client_index, &slot_stats );
    double client_rtt_ms = slot_stats.rtt_ms;

    (void) packets_sent;
    (void) receipts_lost;
    (void) rtt_ms;
    (void) loss_percent;
    (void) connections_accepted;
    (void) client_rtt_ms;
}
```
