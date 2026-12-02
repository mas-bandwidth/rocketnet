<a id="structured-errors-ffi-logging-and-runtime-counters"></a>

# Troubleshooting, errors, and logging

Start with the failed operation and its result. A synchronous status, a client
state observed during updates, a server disconnect reason, and a statistics
counter describe different events. Keep the status returned by the failing
call; a successful create status cannot explain a later failed connect.

| Symptom | Recovery guide |
| --- | --- |
| Create returns NULL, or connect/start refuses | [Create, connect, and start](#51-create-connect-and-start-refusals) |
| Connect accepted, but the handshake never completes | [Tokens, filters, and transport mismatches](#52-token-filter-transport-mismatch-and-handshake-failures) |
| Cannot queue a message | [Backpressure and send refusals](#53-refused-sends-can_send_message-vs-failed-start_message-full-queues-and-wire-budgets) |
| Connection ends with MESSAGE_NOT_RECEIVED | [Drain and buffer lifetime](#54-receive-drain-misuse-message_not_received-and-batch-lifetime) |
| Reconnect refuses or the client has a negative state | [Reconnect](#55-reconnect-negative-client-states-and-session-isolation) |
| Disconnect/stop has not finished | [Shutdown and context lifetime](#56-pending-disconnectstop-and-safe-destroy-allocator-and-context-lifetime) |

The [public header](../sdk/rocketnet.h) defines every result and callback
contract. After the recovery guide, this page explains the reporting, logging,
and counter interfaces. [ABI evolution](ABI-EVOLUTION.md) covers binary compatibility.

<a id="5-troubleshooting-guide"></a>

## Troubleshooting

This section maps public status codes (`rocketnet_status_t`), client states
(`rocketnet_client_state_t`), disconnect reasons
(`rocketnet_disconnect_reason_t`), and statistics counters
(`rocketnet_client_stats_t`, `rocketnet_server_stats_t`,
`rocketnet_server_client_stats_t`) to their root causes and bounded recovery
actions.

<a id="51-create-connect-and-start-refusals"></a>

### Create, Connect, and Start Refusals

When `rocketnet_client_create` or `rocketnet_server_create` returns `NULL`
(writing the reason to `*status`), or `rocketnet_client_connect` /
`rocketnet_server_start` returns a negative `rocketnet_status_t`, inspect the
status code and the accompanying `ERROR` log line:

| Status code (`rocketnet_status_name`) | Where returned | Root cause | Bounded recovery action |
| --- | --- | --- | --- |
| `NOT_INITIALIZED` | `create`, `term` | `rocketnet_init` was not called before `create` / `term`. A create before init increments `api_misuses`. | Call `rocketnet_init()` once at process startup before creating any endpoint, and `rocketnet_term()` once after all endpoints are destroyed. |
| `CONFIG_NOT_INITIALIZED` | `create` (`required_memory` returns `0`) | `config->config_bytes` is `0` or smaller than `sizeof(size_t)`, or is smaller than the struct and ends inside a field rather than where one of its fields ends (see [sized configs](ABI-EVOLUTION.md)). | Initialize with `rocketnet_client_default_config(&cfg)` / `rocketnet_server_default_config(&cfg)` (or the light function) before modifying fields. |
| `CONFIG_ENV_INVALID` | `create` (`required_memory` returns `0`) | A `ROCKETNET_*` environment variable failed strict syntax parsing (whitespace, `+` prefix, non-decimal characters, integer overflow, or wrong base64 key/filter length). | Read the `ERROR` line naming the variable, fix or unset it (`docs/ENVIRONMENT.md`), and recreate the endpoint. Empty variables are ignored and logged. |
| `CONFIG_OUT_OF_RANGE` | `create` (`required_memory` returns `0`) | A field is outside its public-header range or violates a cross-field invariant (`max_message_bytes > receive_message_buffer_bytes`, `packets_in_flight < reliable_messages_in_flight`, or, in a production library (`ROCKETNET_DEV=0`), a nonzero `ROCKETNET_CLIENT_SIMULATED_DROP_EVERY_NTH`, `ROCKETNET_SERVER_SIMULATED_DROP_EVERY_NTH`, `ROCKETNET_CLIENT_SIMULATED_REVERSE_WINDOW` or `ROCKETNET_SERVER_SIMULATED_REVERSE_WINDOW`). The `ROCKETNET_DEV_` simulator variables are not read by a production library at all: they are ignored, with no log line and no refusal ([ENVIRONMENT.md](ENVIRONMENT.md)). | Read the field and rule from the `ERROR` line and adjust the configuration using [`docs/LOAD.md`](LOAD.md). Values are never silently clamped. |
| `INVALID_ADDRESS` | `rocketnet_server_create`, `rocketnet_server_start`, `rocketnet_create_connect_token`, `rocketnet_create_dev_connect_token` | Create: `ipv4_address` or `ipv6_address` (or its environment override) could not be parsed as its address family (`a.b.c.d:port` or `[v6]:port`). Start: the transport could not bind or use the address. The token minters: a server address does not parse. A string with no port (`a.b.c.d`, `[v6]`) is not refused: it parses as port `0`, which a server takes as a request for an ephemeral port and which no connect token can name. | Pass a valid address string with port for at least one family. |
| `INVALID_PROTOCOL_ID` | `rocketnet_server_start` | The server config's `protocol_id` is `0`, in either build. | Set the title's nonzero `protocol_id` (or `ROCKETNET_SERVER_PROTOCOL_ID`), the same value the backend puts in its connect tokens. |
| `PLATFORM_INIT_FAILED` | `rocketnet_init` | The platform's socket layer did not start; the library stays uninitialized. | Correct the platform setup, then call `rocketnet_init` again. |
| `FLOW_ID_RESERVED` | no call returns it | `rocketnet_server_start_message` was given a destination id with `ROCKETNET_FLOW_ID_BIT` set; the start returns `NULL` and the `ERROR` line names this status. | Pass a client index. |
| `TRANSPORT_PORT_ZERO_UNSUPPORTED` | `rocketnet_server_start` | The address specifies port `0` on a server transport that cannot discover the kernel-assigned port (such as `xdp`). | Bind an explicit UDP port (`1 .. 65535`) or include a transport that discovers its assigned port. |
| `CONNECT_TOKEN_PORT_ZERO` | `rocketnet_client_connect` | The token advertises a server address with port `0`. | Fix the token issuer so each advertised address carries the server's bound non-zero port. |
| `OUT_OF_MEMORY`, `MUTEX_CREATE_FAILED`, `THREAD_CREATE_FAILED` | `OUT_OF_MEMORY`: `create`, `connect`, `start`; `MUTEX_CREATE_FAILED`: `connect`, `start`; `THREAD_CREATE_FAILED`: `connect`, when the OS refuses the thread (a refused allocation is `OUT_OF_MEMORY`) | The caller allocator returned `NULL` or the OS refused a mutex or thread. | Provision the full `rocketnet_*_required_memory` result and verify OS thread/descriptor support (`ulimit -u`, `ulimit -n`). Do not retry in an unbounded loop. |

<a id="52-token-filter-transport-mismatch-and-handshake-failures"></a>

### Token, Filter, Transport Mismatch, and Handshake Failures

1. **Production build guards (`ROCKETNET_DEV=0`)**:
   - `ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION`: returned at
     `rocketnet_client_create` and `rocketnet_server_create` (and causes
     `rocketnet_*_required_memory` to return `0`) when `config.packet_filter`
     is set to the published four-byte test filter
     (`b7:59:01:00`) in a production library
     (`ROCKETNET_DEV=0`). That is the default value, so a config that is never
     given a title filter is refused; an all-zero filter is not the test
     filter and is not refused by this rule.
     **Action**: set a non-test four-byte `packet_filter` in `config.packet_filter`
     (or `ROCKETNET_CLIENT_PACKET_FILTER` / `ROCKETNET_SERVER_PACKET_FILTER`)
     identically on both client and server before calling
     `rocketnet_*_required_memory` or `rocketnet_*_create`.
   - `ROCKETNET_STATUS_MISSING_KEYS`: `config.server_key` is all-zero
     when `rocketnet_server_start` validates the server's key.
     **Action**: give the server its 32-byte server key, the key the backend
     seals its connect tokens under, in `config.server_key` or, base64, in
     `ROCKETNET_SERVER_SERVER_KEY` ([KEYS.md](KEYS.md)).
   - `ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION` and
     `ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION`: a production
     build (`ROCKETNET_DEV=0`) refused the published development server key
     (`ROCKETNET_DEV_SERVER_KEY`, as the server config's `server_key` at start
     or a token config's `server_key` at token creation) or a connect token
     sealed under it.
     **Action**: give each server a production server key, derived by the
     backend from its master key or generated by the server's host and
     registered with the backend ([KEYS.md](KEYS.md)), and mint connect tokens
     under that key.
2. **Connect token refusals (`INVALID_CONNECT_TOKEN`, `CONNECT_TOKEN_EXPIRED`)**:
   - If `rocketnet_client_connect` returns `ROCKETNET_STATUS_INVALID_CONNECT_TOKEN`
     or `ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED`, inspect
     `rocketnet_client_state(client)`. A decoded token refused by the transport
     sets the corresponding negative terminal state; a malformed base64 token
     string is rejected before an attempt starts and preserves the prior state.
   - **Action**: never re-submit the same invalid or expired token. Request a
     fresh connect token from the backend and verify that client and server
     wall clocks (or `ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS` and
     `ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS`) are synchronized. With a
     configured client epoch, connect checks expiry at the time of the
     client's most recent update (zero if it has never been updated), so a
     client whose clock does not start at zero is updated once before connect.
3. **Transport list and host capability failures (`INVALID_TRANSPORT_LIST`, `TRANSPORT_NOT_BUILT`, `TRANSPORT_FAMILIES_UNSUPPORTED`, `TRANSPORT_BIND_REFUSED`, `NO_TRANSPORT_FOUND`)**:
   - `INVALID_TRANSPORT_LIST`: `config.transport` (or
     `ROCKETNET_*_TRANSPORT`) contains an unknown transport name, an empty
     comma-separated token, or mixes `"auto"` with other names (`"auto"` must
     stand alone).
   - `TRANSPORT_NOT_BUILT`: a pinned `"xdp"` was not compiled into the
     binary (`docs/LINUX.md`).
   - `TRANSPORT_FAMILIES_UNSUPPORTED`: the selected transport cannot
     serve the configured IPv4/IPv6 family combination.
   - `TRANSPORT_BIND_REFUSED`: the platform refused the bind of at least
     one transport (another socket holds the address and port, or this host
     cannot bind the address) and no other candidate, except the xdp
     transport, failed for a reason of its own ([the rule](#21-status-code-enum-rocketnet_status_t)
     below).
   - `NO_TRANSPORT_FOUND`: every candidate in the resolved
     transport list failed host preflight, its socket setup, or the operator
     transport memory budget (`ROCKETNET_*_MEMORY_BUDGET_BYTES`, which checks
     `allocator_bytes + umem_bytes` per candidate, not the create-time block),
     and no narrower status above names the failure.
   - **Action**: inspect the `WARN` / `ERROR` log lines emitted by each
     candidate during `start` or `connect`. When troubleshooting `xdp` on
     Linux, preserve the pinned geometry: 4,096-byte frames, a 16,384-entry send
     queue, 32,768-entry receive queue and fill set, a 65,536-entry fill ring,
     and 98,304 UMEM frames per queue. Use only the supported runtime controls
     (`num_xdp_threads`, `num_os_cpus`, and
     `ROCKETNET_GATEWAY_ETHERNET_ADDRESS`). The XDP data plane requires
     effective UID 0; Linux capabilities alone do not satisfy that preflight.
     Then verify provisioning (`CAP_NET_ADMIN`, `CAP_BPF`, `RLIMIT_MEMLOCK`),
     NIC queue count, and memory budget, or include
     `"io_uring,gso,portable"` / `"auto"` so the server can fall back cleanly.
4. **Handshake stage timeouts, denials, and protocol/config mismatches**:
   - Observe `rocketnet_client_state(client)` on each frame after
     `rocketnet_client_update(client, time)` and compare with
     `rocketnet_server_stats(server, &s)`:
     - `ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT` (`-2`): the client sent
       cookie requests (`REQUESTING_COOKIE`) and received no reply for the
       token's timeout. (When the token's lifetime is not longer than its
       timeout, the attempt ends in `CONNECT_TOKEN_EXPIRED` instead; the
       default token config's lifetime is the longer.) The server sends
       nothing back for a request it refuses before the cookie. Check:
       (a) server is running (`rocketnet_server_running(server) == true`) and
       reachable at the address and UDP port named in the token; (b) the
       token's address for the family the client sends on is exactly, port
       included, the server's advertised address for that family: the address
       given to `rocketnet_server_create` (or its environment override), with
       port `0` replaced by the port the server was given at start. Read it
       after `rocketnet_server_start` with `rocketnet_server_ipv4_address` /
       `rocketnet_server_ipv6_address` and mint tokens for that string; these
       are the addresses tokens are checked against, not bind addresses. A
       server created at `0.0.0.0` or at a private address refuses a token
       that names its public or NAT address, so create the server with the
       address clients send to; (c)
       `packet_filter` bytes match on client and server (a mismatch causes the
       server prefilter to drop incoming packets silently); (d) `protocol_id`
       in the token matches `server_config.protocol_id`; (e) the token is sealed
       under this server's key: the server compares the token's server key id
       with its own before the cookie and ignores a token minted for another
       server key (at the `DEBUG` log level: `token is sealed under a
       different server key`), so check that the backend minted it with the
       `server_key` this server was created with;
       and (f) the token is not expired, and was not created more than 30
       seconds ahead, by the server's token clock: the server checks both
       with its own clock, whatever the client's says.
     - `ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT` (`-3`): the client
       accepted a cookie and its connection requests went unanswered. The
       client cannot check a cookie's authenticity, so this proves nothing on
       its own; but in a normal exchange the cookie came from the server,
       which sends one only after every check above has passed. Check that
       the token opens under the server's key: the server opens the token's
       sealed private block only after the cookie, and a token that does not
       open (a forgery, or a token whose public fields were changed after
       minting) is ignored silently (at the `DEBUG` log level: `could not open
       sealed private block`). Then check the causes below.
     - `ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT` (`-3`) or
       `ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT` (`-4`): check
       `s.handshakes_dropped_over_budget` in `rocketnet_server_stats_t` (which
       increments when a connection request waits past the server's
       `handshakes_per_update` budget; raise it if a mass join times out) and
       check path MTU / packet loss. A connect token already in use by a live
       connection from another address, or a token whose `client_id` is
       already connected, is refused silently and also ends here: the server
       sends nothing back, `connections_denied_full` does not count it, the
       connected client is unaffected, and the new client reports
       `CONNECTION_REQUEST_TIMED_OUT` (or `CONNECTION_RESPONSE_TIMED_OUT` when
       the first connection was admitted during its handshake) only after T.
       Give each connection its own token and `client_id`, or wait for the
       first connection to end.
     - `ROCKETNET_CLIENT_STATE_CONNECTION_DENIED` (`-1`): the server explicitly
       rejected the connection because all `max_clients` slots are occupied.
       Check `s.connections_denied_full` in `rocketnet_server_stats_t`.
     - `ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN` (`-6`): `rocketnet_client_connect`
       refused the decoded token (it also returned
       `ROCKETNET_STATUS_INVALID_CONNECT_TOKEN`; see item 2). Request a new token.
     - `ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED` (`-7`): the token was
       already expired at connect (`rocketnet_client_connect` returned
       `ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED`), or the token's lifetime (its
       expire time less its create time) elapsed, counted from connect, before
       the client sent its connection response. Request a fresh token, and check
       that the server answers within that lifetime
       ([handshake clocks](USAGE.md#surviving-a-network-outage)).
     - `ROCKETNET_CLIENT_STATE_CONFIG_MISMATCH` (`-11`) /
       `ROCKETNET_DISCONNECT_REASON_CONFIG_MISMATCH`: client and server
       configurations disagree on protocol geometry (such as `num_channels`).
       Align `rocketnet_client_config_t` and `rocketnet_server_config_t`.

<a id="53-refused-sends-can_send_message-vs-failed-start_message-full-queues-and-wire-budgets"></a>

### Refused Sends, `can_send_message` vs. Failed `start_message`, Full Queues, and Wire Budgets

A send never ends a connection. When the send side is full, `start_message`
refuses the message and the connection stays up; what to do about repeated
refusals is the game's decision:

1. **What `start_message` does on a full send region**:
   - Each connection operates inside a fixed, pre-allocated connection region
     (`connection_bytes`, [`docs/LOAD.md`](LOAD.md)).
   - Any send (reliable, or unreliable that finds no room in the send region)
     that finds no message memory is refused: `start_message` returns `NULL`,
     the refusal is counted in that connection's `send_refused`
     (`struct rocketnet_conditions_t`, below), and the connection stays up.
     Message memory is the connection's send descriptor pool
     (`send_queue_messages`) and send store (`send_message_buffer_bytes`). A
     refusal changes nothing a later start depends on: a start succeeds again
     once the receiver acknowledges messages and room returns
     ([MESSAGES.md m1.7](../standard/MESSAGES.md#m1.7)).
   - The reliable window (`reliable_messages_in_flight`), the sent-packet ring
     (`packets_in_flight`) and the send budget (`send_kbps` /
     `per_client_send_kbps`) never refuse a start. A message they hold back
     waits in the send region with its descriptor and bytes until acks free
     room, so messages that accumulate faster than ACKs arrive (for example
     while the other side is unreachable) fill the region, and from then on
     starts that find no room are refused.
   - `MESSAGE_MEMORY_EXHAUSTED` (client state `-12`) no longer comes from a
     send: it means the receive side broke its own bound (a delivery table
     with no room), which a correct build does not reach.
2. **How `can_send_message` predicts a refusal**:
   - `rocketnet_client_can_send_message(client, channel, reliability, max_bytes)`
     and `rocketnet_server_can_send_message(server, client_index, channel, reliability, max_bytes)`
     return `true` if `start_message` with the same `channel`, `reliability`
     and `max_bytes` would be given room now, and `false` if it would not: the
     message memory is full, or the start would be dropped or refused (not
     connected, a message already open, a bad argument).
   - For valid arguments the call changes no state, counts nothing and
     allocates nothing. It takes constant time: a message that needs a send
     store chunk is answered from the free stack of that size class or its
     next unused chunk, however many chunks are held. It does not reserve wire bandwidth or
     guarantee immediate transmission.
   - Only start and update take room, so a `true` answer holds until the next
     of either on that single-thread-owned object.
   - A `false` answer may be pessimistic for a small unreliable message:
     `start_message` can write it straight into a transport frame without
     message memory.
   - When `can_send_message` returns `false`, the connection remains
     connected, and so it does if the start is made anyway: that start is
     refused and counted.
3. **Other reasons `start_message` returns `NULL` (and how they are counted)**:
   - **Endpoint or slot not connected**: calling `start_message` when the
     client is not `ROCKETNET_CLIENT_STATE_CONNECTED`, when the server is
     stopped, or when `client_index` (`0 .. max_clients - 1`) has no connected
     client returns `NULL` quietly without logging or counting `api_misuses`,
     and increments `messages_dropped_not_connected` in
     `rocketnet_client_stats_t` / `rocketnet_server_stats_t`.
   - **Unreliable send over wire budget**: a fitting unreliable start may use
     the preallocated queue when it cannot spend budget immediately. If an
     unreliable packet cannot spend budget when sealed, it is dropped and
     `messages_dropped_over_budget` increments without disconnecting the
     session. Reliable messages wait for budget instead of being dropped.
   - **Refused send arguments**: an invalid channel, reliability, or size, a
     second start while one is open, or an invalid `bytes_written` is logged
     and refused but is not counted in `api_misuses`. A NULL object or a server
     destination outside `0 .. max_clients - 1` (including
     `ROCKETNET_FLOW_ID_BIT`) is API misuse. See the complete list in the public
     header's "API misuse" section.
4. **Safe action path for sends**:
   - Gate discretionary or bursty sends with `can_send_message` before calling
     `start_message`.
   - Always check the `uint8_t *` pointer returned by `start_message`. If it is
     `NULL`, do **not** write payload bytes and do **not** call
     `finish_message`: calling `finish_message` without a live reservation
     (including after `start_message` returned `NULL` or after a disconnect or
     slot reset cancelled the reservation) asserts in a debug build and returns
     `0` safely in a release build. When a reservation is open, a
     `finish_message` with `bytes_written < 1` or `bytes_written > max_bytes`
     aborts the open start, logs an `ERROR`, and returns `0`.
   - If `can_send_message` returns `false` or `start_message` returns `NULL`,
     **never retry in a tight same-frame loop**: queue space and send budgets
     only replenish when a subsequent frame runs `update` (advancing monotonic
     `time` and processing ACKs) and `send_packets`. Defer the message to a
     later tick, coalesce state updates, or adjust `send_queue_messages`,
     `send_message_buffer_bytes`, `reliable_messages_in_flight`, `packets_in_flight`,
     `packets_per_update`, `unreliable_messages_per_update`, and
     `send_kbps` / `per_client_send_kbps` ([`docs/LOAD.md`](LOAD.md)).

<a id="a-game-policy-for-a-client-it-cannot-send-to"></a>

5. **A game policy for a client it cannot send to**:
   - The library refuses and reports; it does not end a connection for
     refusals or for a stall shorter than the connection timeout (see
     [surviving a network outage](USAGE.md#surviving-a-network-outage)). A game
     that wants a stricter rule reads `struct rocketnet_conditions_t` with
     `rocketnet_server_client_conditions` (per client) or
     `rocketnet_client_conditions` and decides for itself.
   - `send_refused` counts the starts refused on that connection for no room;
     `seconds_since_progress` is the time since a reliable message was last
     acknowledged (counted from the oldest waiting message's first send when
     that is later), or `-1` when no reliable message is waiting;
     `seconds_since_heard` is the time since the last packet accepted from the
     other side, and `reliable_in_flight` the reliable message pieces from the
     oldest unacknowledged to the newest numbered. A message's pieces are all
     numbered when its first piece is planned for sending, so a large message
     counts every piece at once, sent or not. Both getters return `false`
     and write zeroes when that connection is not connected.
   - A freed slot reads not connected after the update that frees it, and no
     new client takes it before the next update, so a game that reads each
     slot once after every update sees `false` between two connections.
     A game that reads less often keeps its count per connection, keyed by
     `rocketnet_server_client_connection_id`.
   - This server drops a client it has been unable to send to for 5 s: its
     starts to that client are being refused and nothing it sent has been
     acknowledged for 5 s.

```c
#include "rocketnet.h"

/* refused_seen[i]: send_refused at the previous frame for the connection connection_seen[i] in slot i */
void drop_unreachable_clients( struct rocketnet_server_t * server, uint64_t * connection_seen, uint64_t * refused_seen, int max_clients )
{
    for ( int i = 0; i < max_clients; i++ )
    {
        /* keyed by connection, so it holds however often it is called: start over when the connection changes */
        const uint64_t connection = rocketnet_server_client_connection_id( server, i );
        if ( connection != connection_seen[i] )
        {
            connection_seen[i] = connection;
            refused_seen[i] = 0;
        }
        struct rocketnet_conditions_t conditions;
        if ( !rocketnet_server_client_conditions( server, i, &conditions, (int) sizeof( conditions ) ) )
        {
            refused_seen[i] = 0;
            continue;
        }
        bool refusing = conditions.send_refused > refused_seen[i];
        refused_seen[i] = conditions.send_refused;
        if ( refusing && conditions.seconds_since_progress >= 5.0 )
        {
            rocketnet_server_disconnect_client( server, i );    /* the game's policy, not the library's */
            refused_seen[i] = 0;
        }
    }
}
```

<a id="54-receive-drain-misuse-message_not_received-and-batch-lifetime"></a>

### Receive-Drain Misuse (`MESSAGE_NOT_RECEIVED`) and Batch Lifetime

1. **Root cause of `MESSAGE_NOT_RECEIVED`**:
   - During `rocketnet_client_update` / `rocketnet_server_update`, incoming
     messages are placed into the endpoint-wide delivery queue.
   - Each call to `rocketnet_client_receive_messages` or
     `rocketnet_server_receive_messages` releases the message views held by the
     previous batch and fills `rocketnet_message_batch_t` with up to
     `ROCKETNET_RECEIVE_BATCH_MESSAGES` messages, returning `NULL` when
     the queue is empty.
   - If the caller does not drain `receive_messages` until it returns `NULL`
     before the next `update` call (for example, calling `receive_messages`
     only once when more than one batch arrived, or skipping the
     receive step during a frame), the next `update` detects held undrained
     messages, logs an `ERROR`, increments `api_misuses`,
     and disconnects the offending connection with
     `ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED` (client state
     `ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED`, `-13`).
2. **Safe action path**:
   - Follow the five-step frame order on every tick:
     1. `update(endpoint, time)`
     2. `while ((batch = receive_messages(endpoint)) != NULL) { ... }`
     3. game simulation
     4. `can_send_message` -> `start_message` -> write -> `finish_message` (or `abort_message`)
     5. `send_packets(endpoint)`
   - Never retain `batch` or `batch->data[i]` pointers past the next
     `receive_messages`, `update`, `disconnect`, `stop`,
     or `destroy` call; copy any payload bytes that must outlive the current
     batch iteration.
   - Check `receipts_dropped` in `rocketnet_client_stats_t` /
     `rocketnet_server_stats_t`; if positive, increase `max_message_receipts`
     so receipt events between frames do not overflow the receipt ring.

<a id="55-reconnect-negative-client-states-and-session-isolation"></a>

### Reconnect, Negative Client States, and Session Isolation

1. **Observing negative terminal states (`rocketnet_client_state_t < 0`)**:
   - When a client handshake fails or an established connection terminates
     (`SERVER_DISCONNECTED`, `RELIABLE_TIMED_OUT`, `PROTOCOL_VIOLATION`,
     `CONFIG_MISMATCH`, `MESSAGE_MEMORY_EXHAUSTED`, `MESSAGE_NOT_RECEIVED`,
     `CONNECT_TOKEN_EXPIRED`, `INVALID_CONNECT_TOKEN`, `CONNECTION_TIMED_OUT`,
     `CONNECTION_RESPONSE_TIMED_OUT`, `CONNECTION_REQUEST_TIMED_OUT`,
     `COOKIE_REQUEST_TIMED_OUT`, `CONNECTION_DENIED`; `RELIABLE_TIMED_OUT`
     happens only when `reliable_message_timeout_ms` is set nonzero, and
     `MESSAGE_MEMORY_EXHAUSTED` only from the receive side's broken bound, never
     from a send),
     `rocketnet_client_state(client)` remains in that negative state across
     subsequent `rocketnet_client_update` calls until the caller explicitly
     calls `rocketnet_client_disconnect(client)` (which resets the state to
     `ROCKETNET_CLIENT_STATE_DISCONNECTED`, `0`) or starts a new connection
     with `rocketnet_client_connect(client, new_token)`.
2. **Handling `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED` during reconnect**:
   - Calling `rocketnet_client_connect` while `rocketnet_client_state(client) > ROCKETNET_CLIENT_STATE_DISCONNECTED`
     (an active handshake or `CONNECTED` session) is an API misuse: it logs an
     `ERROR`, increments `api_misuses`, and returns
     `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED`.
   - Calling `rocketnet_client_connect` from a **negative** terminal state (or
     after `rocketnet_client_disconnect`) is valid, but if the previous
     connection's background transport worker has not yet finished exiting
     (`rocketnet_client_disconnected(client) == false`),
     `rocketnet_client_connect` initiates retirement of the old worker, keeps
     the negative public state visible, wipes the temporary token buffer, and
     returns `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED` without counting
     `api_misuses`.
   - **Safe reconnect sequence**:
     1. Obtain a **fresh** connect token from the backend (a connect token is
        single-use once consumed by a server).
     2. Call `rocketnet_client_disconnect(client)` and on each normal game
        frame run `rocketnet_client_update(client, time)` until
        `rocketnet_client_disconnected(client)` returns `true`.
     3. Once `rocketnet_client_disconnected(client)` is `true`, call
        `rocketnet_client_connect(client, fresh_token)`. Never spin in a
        blocking same-frame retry loop on `CLIENT_NOT_DISCONNECTED`.
3. **Generational isolation and lazy server slot reset**:
   - **Client side**: when `rocketnet_client_disconnect(client)` runs and moves
     the old connection to retirement, `rocketnet_client_stats` immediately
     reads `0` for session counters
     (`packets_sent`, `packets_received`, `bytes_sent`, `bytes_received`,
     `payloads_received`, `messages_resent`, `messages_duplicated`,
     `receipts_acked`, `receipts_lost`, `receipts_dropped`, and
     `messages_dropped_over_budget`) as well as RTT, jitter, packet loss, and
     trailing rates, while `messages_dropped_not_connected` remains visible.
     When `rocketnet_client_disconnected(client)` becomes `true` and the next
     `rocketnet_client_connect` runs, only `messages_dropped_not_connected` is
     carried forward on the client handle; the retired connection's session
     counters are not folded into handle totals, the old connection's message
     and transport objects are destroyed, and the new session is built fresh
     inside the client's one allocation with zeroed session counters and new
     keys, sequence numbers, and reliability windows.
   - **Server side**: when a client disconnects or is kicked via
     `rocketnet_server_disconnect_client(server, client_index)`,
     `rocketnet_server_client_connected(server, client_index)` immediately
     reads `false` and `rocketnet_server_disconnect_reason(server, client_index)`
     reports the terminal `rocketnet_disconnect_reason_t`
     (`ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED` for a kick,
     `ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED` (`-8`) for the client's
     own disconnect, `ROCKETNET_DISCONNECT_REASON_TIMED_OUT` (`-7`) for a
     client that went silent past its connection timeout, or a message-layer
     reason). At the start of the
     next `rocketnet_server_update`, before that slot index can be assigned to
     any incoming connection, the server lazily resets the
     slot's connection region and per-slot statistics
     (`rocketnet_server_client_stats_t`), ensuring zero state or packet leakage
     between sessions.

<a id="56-pending-disconnectstop-and-safe-destroy-allocator-and-context-lifetime"></a>

### Pending Disconnect/Stop and Safe Destroy, Allocator, and Context Lifetime

1. **Asynchronous shutdown and completion polling (`rocketnet_client_disconnected`, `rocketnet_server_stopped`)**:
   - `rocketnet_client_disconnect(client)` and `rocketnet_server_stop(server)`
     request shutdown without blocking the game thread.
   - While shutdown is in progress:
     - `rocketnet_client_disconnected(client)` / `rocketnet_server_stopped(server)`
       returns `false`;
     - `rocketnet_server_start(server)` refuses to restart with
       `ROCKETNET_STATUS_SERVER_NOT_STOPPED`.
   - Continue advancing the frame loop (`rocketnet_client_update(client, time)`
     for retiring client transports) and poll
     `rocketnet_client_disconnected(client)` or `rocketnet_server_stopped(server)`
     until it returns `true` before calling `rocketnet_client_destroy(client)`,
     `rocketnet_server_destroy(server)`, or `rocketnet_server_start(server)`.
2. **Why early `destroy` is refused and retains memory if a worker is still live**:
   - Calling `rocketnet_client_destroy` when `!rocketnet_client_disconnected(client)`
     or `rocketnet_server_destroy` when `!rocketnet_server_stopped(server)`
     triggers a debug `rocketnet_assert`, increments `api_misuses`, logs an
     `ERROR`, requests the shutdown itself, and steps the transport and polls
     for the worker's exit, sleeping 1 ms between polls, for at most one
     second. A worker that exits in that time is
     joined and the object freed.
   - If the transport worker thread has still not exited when that second
     ends, **`destroy` intentionally leaves the allocation alive and returns
     without calling `rocketnet_free`** (`"the worker has not exited; the client/server is kept, not freed"`). Freeing an arena while a background
     worker thread still holds pointers into it would cause a use-after-free
     or memory corruption.
3. **Preserving endpoint, allocator, and callback context ownership through `destroy` and `rocketnet_term`**:
   - Keep the endpoint handle, the `context` pointer passed to `create` /
     `rocketnet_init`, the custom allocator backing store, the
     `state_change_callback` context, and the `rocketnet_log_function` context
     valid and in scope until:
     1. `rocketnet_client_disconnected(client)` / `rocketnet_server_stopped(server)`
        returns `true`;
     2. `rocketnet_client_destroy(client)` / `rocketnet_server_destroy(server)`
        returns; and
     3. `rocketnet_term()` returns `ROCKETNET_STATUS_OK`.
   - If `rocketnet_term()` returns `ROCKETNET_STATUS_LIVE_ALLOCATIONS`,
     one or more endpoints were not destroyed (or an early `destroy` retained a
     still-running worker). Do not tear down or unmap the custom allocator heap
     when `LIVE_ALLOCATIONS` is returned; always complete the documented
     `disconnect`/`stop` -> poll `disconnected`/`stopped` -> `destroy` ->
     `rocketnet_term` sequence first.

<a id="1-the-state"></a>

## Public failure reporting

<a id="11-public-lifecycle-and-creation-entry-points"></a>

### Lifecycle and creation entry points

The public header is `sdk/rocketnet.h`. A game initializes the library, fills a
client or server config, creates one client or server, and checks the result.
Refusals have the return behavior documented by each declaration in
`sdk/rocketnet.h`; only the specific caller errors listed under “API misuse”
there increment the process-wide `api_misuses` field. A refusal is not
automatically a misuse, and not every refusal logs an error. For example,
invalid send arguments return `NULL` or `0` and log, but do not increment
`api_misuses`. A message send on a connection that is not CONNECTED is a normal
drop: start returns `NULL`, logs nothing, and increments
`messages_dropped_not_connected`, never the misuse count. Do not call finish
after that refused start; finishing without a live reservation is a separate
application error.

| Public Entry Point | Return on Refusal |
| :--- | :--- |
| `rocketnet_init( context, malloc_fn, free_fn )` | the status code: `INVALID_ARGUMENT` for one allocator function without the other, `ALREADY_INITIALIZED`, `LIVE_ALLOCATIONS` only when another thread calls into the library while init installs a different allocator, `PLATFORM_INIT_FAILED` or `CRYPTO_INIT_FAILED` |
| `rocketnet_term( void )` | the status code: `NOT_INITIALIZED` or `LIVE_ALLOCATIONS`; nothing changes |
| `rocketnet_client_default_config( config )` | `INVALID_ARGUMENT` for a NULL config, counted; `CONFIG_NOT_INITIALIZED` is never returned, because the inline call sets `config_bytes` first |
| `rocketnet_client_required_memory( config )` | `0` for a refused config, a `config_bytes` too small included |
| `rocketnet_client_create( context, config, status )` | `NULL` with one error line; `status` holds the refusal's code (`NOT_INITIALIZED`, `CONFIG_NOT_INITIALIZED`, `INVALID_ARGUMENT`, `CONFIG_ENV_INVALID`, `CONFIG_OUT_OF_RANGE`, `INVALID_TRANSPORT_LIST`, `LOOPBACK_HUB_MISSING`, `LOOPBACK_HUB_MISMATCH`, `TEST_PACKET_FILTER_IN_PRODUCTION`, `OUT_OF_MEMORY`), or `OK` with the handle |
| `rocketnet_client_connect( client, token )` | the status code: `CLIENT_NOT_DISCONNECTED`, `INVALID_CONNECT_TOKEN`, `CONNECT_TOKEN_EXPIRED`, or a transport's code |
| `rocketnet_server_default_config( config )` | `INVALID_ARGUMENT` for a NULL config, counted |
| `rocketnet_server_required_memory( config )` | `0` for a refused config, a `config_bytes` too small included |
| `rocketnet_server_create( context, ipv4_address, ipv6_address, config, status )` | `NULL` with one error line; `status` holds the refusal's code (the client's codes, plus `INVALID_ADDRESS` for an address that does not parse or names the wrong family), or `OK` with the handle |
| `rocketnet_server_start( server )` | the status code: `SERVER_NOT_STOPPED`, or the transport's code (`NO_TRANSPORT_FOUND`, `MISSING_KEYS`, ...) |
| `rocketnet_client_update( client, time )` / `rocketnet_server_update( server, time )` | nothing (`void`); a refused time is counted as API misuse and logged |
| `rocketnet_create_dev_connect_token`, `*_set_send_kbps` | the status code; see each declaration in `sdk/rocketnet.h` |

The client and server create paths read `config_bytes`, validate the config,
apply the environment overrides (`ROCKETNET_CLIENT_*`, `ROCKETNET_SERVER_*`,
with precedence DEFAULT < CONFIG STRUCT < ENVIRONMENT), and make the one
allocation through the allocator; client connect and server start start the
selected transport. Create is the one check of a config: there is no separate
validate call. The detailed transport create failure branches belong to the
internal transport layer; a game sees the public
create result, status and any documented log line. Only failures named in the
public API-misuse list increment the misuse count.

For client `send_kbps` and server `per_client_send_kbps`, zero selects the
documented default. `ROCKETNET_SEND_KBPS_UNLIMITED` means no send budget on
that connection. Negative values are refused as described by
the config fields and `*_set_send_kbps` declarations in `sdk/rocketnet.h`.

Internal helper names in this reference describe SDK implementation paths;
applications call only declarations in [rocketnet.h](../sdk/rocketnet.h).

<a id="2-status-codes"></a>

## Status code reference

<a id="21-status-code-enum-rocketnet_status_t"></a>

### Status codes and return forms

Status codes follow these rules:

1. `ROCKETNET_STATUS_OK = 0` is the sole success value.
2. Every failure code is negative, from `-1` to `-40`. `-9` is not a code
   and `-22` is reserved; no call returns either. `status < 0` means the call
   failed.
3. There is no count value. `rocketnet_status_name` maps each code by value.
   It returns a static ASCII identifier, for example `"INVALID_CONNECT_TOKEN"`,
   and `"UNKNOWN"` for any other value, never `NULL` and without asserting.

The complete enum and numeric values live in [rocketnet.h](../sdk/rocketnet.h).
Use symbolic constants in code and `rocketnet_status_name` in diagnostics.
The tables here explain recovery; they do not duplicate the enum declaration.

Lifecycle calls use `enum rocketnet_status_t`. Other operations use their
documented handle, boolean, count, or output result:
`rocketnet_init` reports `INVALID_ARGUMENT`, `ALREADY_INITIALIZED`,
`LIVE_ALLOCATIONS`, `PLATFORM_INIT_FAILED` or `CRYPTO_INIT_FAILED`.
`rocketnet_term` reports `NOT_INITIALIZED` or `LIVE_ALLOCATIONS`. The client and server create
calls return a handle or `NULL`, write the code through the status
out-parameter, and log one `ERROR` line with the reason: `NOT_INITIALIZED`,
`CONFIG_NOT_INITIALIZED`, `INVALID_ARGUMENT`, `CONFIG_ENV_INVALID`,
`CONFIG_OUT_OF_RANGE`, `INVALID_TRANSPORT_LIST`,
`LOOPBACK_HUB_MISSING`, `LOOPBACK_HUB_MISMATCH`,
`TEST_PACKET_FILTER_IN_PRODUCTION`, `LINK_MTUS_EMPTY`,
`LINK_MTUS_NOT_DESCENDING`, `LINK_MTUS_TOO_LARGE`, `LINK_MTUS_TOO_SMALL`,
`LINK_MTUS_TOO_SMALL_FOR_MESSAGES`, `INVALID_ADDRESS` (server) or
`OUT_OF_MEMORY`. Server create also returns `CRYPTO_INIT_FAILED`, with no
error line, when its key could not be generated or derived. Client connect and server start
return the token and transport codes: `CLIENT_NOT_DISCONNECTED`,
`INVALID_CONNECT_TOKEN`, `CONNECT_TOKEN_EXPIRED`, `CONNECT_TOKEN_PORT_ZERO`, `SERVER_NOT_STOPPED`,
`NO_TRANSPORT_FOUND`, `TRANSPORT_FAMILIES_UNSUPPORTED`, `TRANSPORT_NOT_BUILT`,
`TRANSPORT_BIND_REFUSED`, `MISSING_KEYS`,
`TRANSPORT_PORT_ZERO_UNSUPPORTED`, `MUTEX_CREATE_FAILED` and
`THREAD_CREATE_FAILED`. Server start reports a
transport whose thread the platform refused as `NO_TRANSPORT_FOUND`;
`THREAD_CREATE_FAILED` comes from client connect when the operating system
refuses its network thread. An allocation refused anywhere in connect or start,
the thread's record included, is `OUT_OF_MEMORY`.
`ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED` is -26: a transport returns it
when it cannot serve both named families, and start returns it when every
candidate that opened refused for that reason.
`ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED` is -27: a config whose
`config_bytes` is 0 or smaller than the field itself, one that skipped its
default_config call, is refused with it before any other check, and so is a
`config_bytes` smaller than the struct that ends inside a field rather than
where one of its fields ends
(`docs/ABI-EVOLUTION.md`). Its string is `CONFIG_NOT_INITIALIZED`
(`rocketnet_status_name`).
`ROCKETNET_STATUS_TRANSPORT_NOT_BUILT` is -28: start returns it
when every candidate that opened refused because it is compiled out of this
build, the `xdp` server transport in a Linux build configured with
`ROCKETNET_XDP=OFF` or without a clang that has the BPF target, libbpf or
libxdp (`docs/LINUX.md`). Its string is
`TRANSPORT_NOT_BUILT`.
`ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION` is -29: a production build
(`ROCKETNET_DEV=0`) refuses the published test packet filter at client and
server create. `ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION` is -30: a
production client refuses, at connect, a token sealed under the published
development server key. `ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO` is -31:
every client refuses, at connect, a token that names a server address with
port 0, on every platform. No server can be reached at port 0: macOS refuses
the socket connect, and Linux and Windows accept it and the packets reach no
server. The client stays `DISCONNECTED`, and connect logs one `ERROR` line.
`ROCKETNET_STATUS_LOOPBACK_HUB_MISSING` is -32: client and server create
refuse a transport list that names `loopback` when the config's
`loopback_hub` is `NULL`. `ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH` is -33:
create and `rocketnet_loopback_hub_destroy` refuse a hub whose magic, version
or layout id differ from this library's, one made by another build.
`ROCKETNET_STATUS_LOOPBACK_HUB_IN_USE` is -34:
`rocketnet_loopback_hub_destroy` refuses while a server or client endpoint is
registered with the hub, keeps the hub, logs one `ERROR` line and counts API
misuse. `ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED` is -35: server
start returns it when the platform refused the bind of at least one transport
(another socket holds the address and port, or the address is not one this host
can bind) and no other transport tried, except the xdp transport, failed for a
reason of its own. A transport reports it when the platform refuses its bind
with EADDRINUSE, EADDRNOTAVAIL or EACCES (WSAEADDRINUSE, WSAEADDRNOTAVAIL or
WSAEACCES on Windows): the portable socket, gso, io_uring, iocp and rio
transports. The iocp transport with several workers and the rio transport with
several lanes also report it when their exclusive probe of an explicit port, or
the SIO_CPU_AFFINITY that shares the port among them, is refused for any reason
but want of memory. The xdp transport binds no datagram socket and never reports it, and
its own refusal does not stop the others' bind refusal from naming the start. A
transport skipped for the memory budget is not counted. A server whose port
another socket holds, with neither bind field set, now reads this status where it
read `NO_TRANSPORT_FOUND`. When no transport was refused its bind and
every transport that was tried refused the address as invalid (the xdp transport
does, for an address it cannot serve), start returns `INVALID_ADDRESS`.

The link MTU list (`link_mtus` and `num_link_mtus` in the client and server
configs, `ROCKETNET_CLIENT_LINK_MTUS` and `ROCKETNET_SERVER_LINK_MTUS`) is
checked at client and server create, each refusal one `ERROR` line naming
the rule, in this order:

| Status | Value | The list create refuses |
|---|---|---|
| `ROCKETNET_STATUS_LINK_MTUS_EMPTY` | -36 | `num_link_mtus` is 0, negative, or above `ROCKETNET_MAX_LINK_MTUS` (8) |
| `ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING` | -37 | an entry is not below the one before it (an equal entry included) |
| `ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE` | -38 | an entry is above 1500 |
| `ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL` | -39 | the smallest entry is below 546, the smallest IPv4 link that carries the connection request |
| `ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES` | -40, the last code | one `max_message_bytes` message needs more fragments than `reliable_messages_in_flight` at the block stride of the smallest entry's packet size (1152 bytes down to a 1237-byte IPv4 link, 1024 down to 1109, 480 at 576) |

**Action**: list the link MTUs largest first, each once, from 546 to 1500,
the same list on both ends; for a small smallest entry raise
`reliable_messages_in_flight` (and `packets_in_flight` with it) or lower
`max_message_bytes`. The default list, the one entry 1500, never refuses.
A variable that does not parse as a comma list of up to eight integers is
`CONFIG_ENV_INVALID`.

<a id="22-reporting"></a>

### Reporting

Init and term return a status code directly. The client and server
create calls return a handle or `NULL` and write the refusal's code through the
final status out-parameter; their refusals are logged. A create before init is
counted in the process-wide `api_misuses` stat; other create refusals are not
automatically counted as misuse. `rocketnet_status_name` names any code.

<a id="3-logging"></a>

## Logging

<a id="31-one-log-sink"></a>

### One log sink

The library has one log sink, installed with `rocketnet_log_function`.
Every log line is formatted once into a 1024-byte stack buffer and handed to
the installed callback, or to the default sink (stdout) when none is
installed. The level is `enum rocketnet_log_level_t`, set with
`rocketnet_log_level`;
`rocketnet_log_level_name` names a level by its enum (`"NONE"`, `"ERROR"`,
`"WARN"`, `"INFO"`, `"DEBUG"`, `"SPAM"`), and `"UNKNOWN"` for a value outside
the enum. `rocketnet_quiet( true )` suppresses every line and
`rocketnet_quiet( false )` resumes them, without changing the level.
Both settings are read before any formatting, so a suppressed line costs no
formatting.

<a id="32-callback-signature-and-contract"></a>

### Callback signature and contract

```c
typedef void (*rocketnet_log_function_t)(
    void * context, enum rocketnet_log_level_t level, const char * message, size_t length );

ROCKETNET_EXPORT void rocketnet_log_function(
    rocketnet_log_function_t function, void * context );
```

1. **Parameters**:
   - `context`: opaque pointer passed to `rocketnet_log_function` (may be `NULL`).
   - `level`: `ROCKETNET_LOG_LEVEL_ERROR` (`1`) .. `ROCKETNET_LOG_LEVEL_SPAM` (`5`).
   - `message`: non-NULL pointer to a formatted UTF-8 / ASCII stack buffer
     (`char buffer[1024]`). `message[length]` is guaranteed to be `'\0'`, with
     no trailing newline added by the SDK.
   - `length`: exact byte length in `[0, 1023]`, excluding the terminating
     `'\0'`. When `vsnprintf` truncates an overlong message (`n >= 1024`),
     `length` is clamped to `1023` (`sizeof(buffer) - 1`).
2. **Lifetime and threading contract**:
   - `message` borrows a stack buffer in the logging frame and is valid **only
     for the synchronous duration of the callback call**. Callbacks that retain
     messages past return must copy `[message, message + length)`.
   - The callback may be invoked on the main thread, on any game fill thread
     between `update` and `send_packets`, or on a transport receive
     thread. Callbacks must be thread-safe, must not call any
     rocketnet function, and must not unwind via C++
     exceptions or `longjmp`.
   - The `(callback, context)` pair is installed as one unit, so a line never
     reaches one callback with another registration's context.

<a id="33-dispatch"></a>

### Dispatch

Each log line goes through the same steps:

1. **Filter before formatting**: when `rocketnet_quiet( true )` is in effect,
   or the line's level is above the level set with `rocketnet_log_level`, the
   line is dropped before it is formatted.
2. **Format once**: the line is formatted once into the 1024-byte buffer, and
   `length` is clamped as above.
3. **Dispatch**: the installed `callback(context, level, message, length)` is
   invoked, or the default sink, which prints the formatted line to stdout
   after a timestamp and the level name, followed by a newline.
4. **Last registration wins**: a non-NULL callback replaces the active sink;
   passing `NULL` restores the default sink.

<a id="34-refused-thread-priority-calls"></a>

### Refused thread priority calls

The library's network-thread priority calls (`TRANSPORTS.md`, Server network threads and their
priority) check each result. A refused
call (`pthread_setschedparam` nonzero, `pthread_setaffinity_np` nonzero on the
XDP thread, `SetThreadPriority` FALSE, `timeBeginPeriod` or `timeEndPeriod`
not `TIMERR_NOERROR`) adds one to a process-wide count, read from the
`thread_priority_refusals` field of the client and server stats structs, and never fails a create or
`rocketnet_init`. The first refusal of each call kind logs one warning, and
that kind never logs again in the process:

```
thread priority: pthread_setschedparam SCHED_RR 1 refused (errno 1 EPERM); the thread runs at its default priority
```

The error is named by its number and its `errno.h` name, never by `strerror`
text: glibc's `strerror` calls the system allocator on every call, and this
line's refusal is taken at every client connect of an unprivileged process.
Every failure line in the code a Linux build compiles names its error this
way (`tools/check_no_strerror.py` refuses a `strerror` there); a number the
library has no name for prints as `errno <n> ?`. The macOS-only lines (the
msgx transport and pump) keep `strerror` text.

The other kinds read `thread priority: SetThreadPriority THREAD_PRIORITY_TIME_CRITICAL refused (error <n>); ...`, `thread affinity: pthread_setaffinity_np cpu <n> refused (...); the thread runs on any cpu`,
`timer period: timeBeginPeriod 1 refused (error <n>); the timer keeps its default period` and `timer period: timeEndPeriod 1 refused (...)`. The count
is updated with a relaxed atomic from whichever thread made the call, so a
worker thread never writes a transport's counters. An unprivileged Linux
process is refused `SCHED_RR`; the count and the one line are how a game sees
that its network threads run at the default priority.

---

<a id="4-counters"></a>

## Counters

<a id="41-the-stats-surface-a-game-uses"></a>

### The stats surface a game uses

A game reads counts and measurements through three calls in `sdk/rocketnet.h`,
each filling a caller struct with the current stats:
`rocketnet_client_stats` (`struct rocketnet_client_stats_t`),
`rocketnet_server_stats` (`struct rocketnet_server_stats_t`) and
`rocketnet_server_client_stats` (`struct rocketnet_server_client_stats_t`, one
slot). The client and server structs also carry the process-wide `api_misuses`
and `thread_priority_refusals` counts. A NULL stats pointer is a counted no-op;
a NULL client or server fills only the process-wide fields and zeroes the rest.
These structs, and the per-connection `struct rocketnet_conditions_t`
([above](#a-game-policy-for-a-client-it-cannot-send-to)), are what a game
can read. The SDK's own internal counters have no public read call.

Client packet, byte, payload, resend, duplicate, receipt and budget counts
describe only the connection the client currently holds. They start at zero
for each connection and read as zero without one, including after disconnect
while the ended connection is still retiring. Rates, RTT, jitter and loss have
the same session boundary. `messages_dropped_not_connected` is the exception:
it is a client-handle diagnostic and remains monotonic across connections.
Server aggregate counts are lifetime totals across starts and stops and begin
at zero at object creation. Process-wide `api_misuses` and
`thread_priority_refusals` do not reset with an object. Client and server rates
cover the trailing second and read as zero without an active connection or
while the server is stopped. Per-slot statistics describe the current
connection and reset when a slot is reused.

`rocketnet_client_receipts` and `rocketnet_server_receipts` copy outcomes from
the most recent update. Re-reading does not consume them; the copied entries
remain stable until the next update. If the ring fills, it drops the oldest
outcomes and increments `receipts_dropped`. A smaller output capacity copies
only the first entries that fit. A zero-filled receipt is NONE; ACKED and LOSS
are reported outcomes. See the function declarations in `sdk/rocketnet.h` for
NULL, free-slot and stopped-server behavior.

---
