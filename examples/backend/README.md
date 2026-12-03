# RocketNet backend examples

A client never connects to a RocketNet server by passing a raw IP address to the
client API. Every client connects with a 312-byte connect token v3 (encoded
as exactly 416 characters of base64 in a
`ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES` = 417-byte buffer), and the game's
backend mints that token.

The Go and C# examples issue tokens and keep one seat per authenticated
account. Both expose the same HTTP API. To try a ban while a player is
connected, follow [Bans and whitelists](../../docs/BANS-AND-WHITELISTS.md#run-it).

| Method and route | Request and response |
| --- | --- |
| `PUT /servers/{serverID}` | Register the server's advertised UDP addresses, `{"addresses":[...]}`. The backend derives the server's key from its master key and `serverID` (1 to 64 bytes; [Keys](../../docs/KEYS.md), flow 1). In development mode only (`ROCKETNET_BACKEND_DEVELOPMENT=1`) the body may also carry `"server_key"`, a 32-byte key the host drew, base64 (flow 2); outside it that is `403`. In development mode with no master key, a server that sends no key gets the published development server key. A connect token v2 `public_key` is refused. The example game server sends its bound port after startup. |
| `GET /servers/{serverID}/whitelist` | Return the ids allowed on this server in ascending order, each as eight little-endian bytes. The response type is `application/octet-stream`. An empty list has a zero-length body. |
| `POST /mock/ticket/{userID}` | Issue a short-lived mock sign-in ticket for the requested user. This route exists for local testing. |
| `POST /match` | Send the ticket as the request body. The backend verifies it, derives the account's `client_id`, selects a server, and checks the ban. Once token generation succeeds, it rechecks the ban and records the seat before returning the token. A failed match leaves the previous seat in place. The response is base64 text with `Cache-Control: no-store`. Pass it directly to `rocketnet_client_connect`. |
| `PUT /bans/{provider}/{userID}` | Ban the account. Each subsequent whitelist omits the id, and the backend refuses to issue another token for it. |
| `DELETE /bans/{provider}/{userID}` | Lift the ban. The example retains the user's last seat, so that server's whitelist can include the id again. |

Both backends implement the 312-byte connect token v3 format specified in
[standard/TRANSPORT.md, t6](../../standard/TRANSPORT.md#t6) and implemented in
[`sdk/rocketnet_connect_token.cpp`](../../sdk/rocketnet_connect_token.cpp).
The token is symmetric: there is no signature and no public-key encryption
in it ([Keys](../../docs/KEYS.md)).

- The 248-byte `connect_data` (`offsets 0..247`) starts with the public
  fields (version, protocol id, create and expire timestamps, timeout,
  address flags and addresses, a zero pad) and the 8-byte `server_key_id`
  (`offsets 64..71`), a public hash of the selected server's key. A server
  refuses a token whose key id is not its own key's before any cryptographic
  work.
- The backend seals a 136-byte private block (`client_id`, the 32-byte
  `client_to_server_key` and `server_to_client_key`, 64-byte `user_data`)
  into the 152-byte `sealed_private_block` (`offsets 96..247`) with
  XChaCha20-Poly1305 under the selected server's 32-byte server key, with a
  fresh 24-byte `token_nonce` (`offsets 72..95`) and bytes `0..71` as
  associated data. Only a holder of that server key can mint a token the
  server opens or read the sealed keys, and a change to any public field
  makes the open fail.
- The trailing client section (`offsets 248..311`) carries the client's copy of
  the 32-byte `client_to_server_key` and 32-byte `server_to_client_key`,
  allowing the client to complete the handshake without holding any server
  key or being able to open the server's sealed block.
- The backend gets each server's key by deriving it from its master key and
  the server id (BLAKE2b keyed by the master key over `"RKTNSKEY"` and the
  id; `rocketnet_derive_server_key` in C), or, in development mode, from the
  key the server's host registered.

| Backend | Source | Dependencies |
| --- | --- | --- |
| Go | [go/main.go](go/main.go), [go/users.go](go/users.go), [go/users_http.go](go/users_http.go) | Go standard library, plus `golang.org/x/crypto` (`chacha20poly1305` for XChaCha20-Poly1305, and `blake2b`) |
| C# | [csharp/Backend/](csharp/Backend/) (users in [Users.cs](csharp/Backend/Users.cs)) | ASP.NET Core minimal API, plus `Sodium.Core` |

The C# project targets .NET 10 and uses `Sodium.Core` for token cryptography
(XChaCha20-Poly1305 and BLAKE2b, which .NET does not provide; it wraps
`libsodium`, the same library the C SDK vendors under `sodium/`). **The C# project is a
backend token service only: RocketNet is a C library (`sdk/rocketnet.h`) and has
no C# client API.**

---

<a id="title-owned-integration-seams-development-vs-production"></a>

## Connecting a real game backend

- **Player sign-in.** Replace the ticket verifier constructed by
  `verifyTicketWith` in Go or `Users.VerifyWith` in C#. Have it return
  the provider and user id from a verified ticket. Remove the mock issuer,
  which issues a ticket for any requested account.
- **Server identity.** Authenticate the game server before accepting a
  registration or returning its whitelist. The example accepts registration
  JSON up to 4096 bytes on its local HTTP listener. In a deployment,
  authorize each server for its own `serverID` and protect the channel.
- **Match selection.** The example picks a registered server uniformly at
  random. A game can use its match assignment, region and available capacity.
  Matching the account to a new server moves its one seat.
- **Ban administration.** Authorize operators before accepting ban or unban
  requests. Persist bans and the user hash key across backend restarts.
  The example keeps bans, seats and registrations in memory. If you run
  multiple backend instances, give them the same user hash key and share
  the records used for matches and whitelists. See
  [Running multiple backend instances](../../docs/BANS-AND-WHITELISTS.md#running-multiple-backend-instances).

**Join pacing is title-owned too, and these examples do not do it.**
`POST /match` mints one token per request as it arrives and does not
pace the issue. When many clients join one server at once, the backend is
expected to spread the issue of their tokens over time: the server takes at
most `handshakes_per_update` connection requests (default 16) to the token
open in one update, as its defence against handshake CPU floods, and a refused
request is sent again with a return cookie that lives about 3 seconds, inside
the token's 10-second default timeout. Keep the issue rate to one server below
`handshakes_per_update` times its update rate each second (16 x 60 = 960 a
second at 60 updates a second), spread evenly. How long a mass join takes
depends on your update rate, round trip and loss: measure yours. See
[Production integration](../../docs/PRODUCTION.md#spread-joins-over-time).

---

<a id="step-1-development-build-rocketnet_dev1-and-first-guarded-message-exchange"></a>
<a id="step-2-build-the-sdk-and-examples-for-production-rocketnet_dev0"></a>
<a id="step-3-provision-the-backend-signing-keypair-and-enforce-key-boundaries"></a>
<a id="step-4-start-the-production-server-and-backend-then-register-the-server"></a>
<a id="step-5-authenticate-the-player-mint-a-fresh-connect-token-and-connect-the-c-client"></a>
<a id="step-by-step-walkthrough-from-development-build-to-rocketnet_dev0-production"></a>

## Build and run

The complete [production integration walkthrough](../../docs/PRODUCTION.md)
shows key generation, a production SDK build, backend and server startup, and
a client exchange. Follow it for the manual path. A Release
compiler configuration alone does not set `ROCKETNET_DEV=0`.

For an automated exchange from the repository root:

```sh
cmake -S . -B build-production -DCMAKE_BUILD_TYPE=Release -DROCKETNET_DEV=OFF
cmake --build build-production --target example_backend_server example_backend_client backend_check_token keygen
python3 tools/run_backend_examples.py --build build-production --production
```

The harness needs both Go and the .NET 10 SDK. The backend examples link the
selected `rocketnet` library; `backend_check_token` links `rocketnet_dev` because
it is a fixed-development-server-key test fixture. It cannot inspect a token
sealed to a live production server. The harness supplies its fixture token on
standard input, then tests a separate live server/token/client exchange.

`example_backend_server` registers itself with the backend at
`127.0.0.1:8080` (`--backend <ip:port>`) as `example-<port>`
(`--server-id <id>`), fetches its whitelist every 2 seconds on its own
thread ([whitelist.h](../whitelist.h)), and disconnects any client not on
it after a qualifying fetch. If a fetch fails, the server keeps the last
good list. Six seconds after connection it enforces that list even if it is
stale. See [server behavior during an outage](../../docs/BANS-AND-WHITELISTS.md#the-example-game-server).
It exits once a client has come and gone (`--sessions N`: N clients).
`example_backend_client --stay` stays connected after its echo until the
server disconnects it, and passes only if that happens within `--seconds`.

`example_backend_server` runs a 60 Hz frame. By default every server call is
made on the main thread. With `--game-threads N` it runs a game server's
frame: the main thread joins last frame's split-off half and reads the
messages the last update left, and the second half of the network update
(queue the echoes, send, update) is split off onto another thread to run in
parallel with the main thread until the join next frame. The
[game loop](../../docs/examples/game_loop.md) explains this frame.

Both services listen on `127.0.0.1:8080` by default. Setting
`ROCKETNET_BACKEND_LISTEN_ADDRESS` to a non-loopback address exposes the
unauthenticated routes and emits a warning. The local sample does not become
a production service merely by connecting it to a production SDK build.

Each backend also provides two command-line modes:

- `--keygen` prints a fresh master key as one environment assignment,
  `ROCKETNET_BACKEND_MASTER_KEY=<base64>`, without starting the HTTP listener.
  Follow the protected-file instructions in [Keys](../../docs/KEYS.md).
- `--mint <clientID>` prints one token without starting the HTTP listener.
  Supply `ROCKETNET_BACKEND_SERVER_ID`, the server addresses, and the master
  key through the variables below. It is an operator tool:
  it issues a token without checking a ticket, checking a ban or changing a
  seat. The game server still checks the id against its whitelist.

The long-running service retains its master key to derive server keys for
successive tokens; protect its process and environment. Key-generation mode clears its temporary
master-key buffer after printing, and minting clears temporary session-key
buffers. This does not erase the key output or token held by the caller.

## Path MTU

The link MTU list (`link_mtus` and `num_link_mtus` in the client and server
configs) is the set of link sizes a connection may use, largest first. The
default is the one entry 1500: no probe, and the same packets as a build
without the list. A longer list connects small and probes upward: the
connection starts at the smallest size the list gives, so it joins exactly as
fast as the default, and once connected the client probes the larger sizes
one step at a time, smallest first, raising the connection's packet size to
each one that crosses both ways. The packet size only grows. Probing stops for
good once the connection is at the largest size. When the next size up is
ruled out, the client waits and tries that same size again later, and never
tries a size above it before the connection is at it. If the path does not carry even the smallest size, the client ends in
`ROCKETNET_CLIENT_STATE_MTU_PROBE_FAILED` (-14) instead of hanging.

**Both sides must use the same list.** The server only answers the sizes its
own list gives. Set the list in code, or with `ROCKETNET_CLIENT_LINK_MTUS` and
`ROCKETNET_SERVER_LINK_MTUS`. The backend examples take
`--link-mtus <list>` on both `example_backend_server` and
`example_backend_client`. Given a list, both also raise
`reliable_messages_in_flight` and `packets_in_flight` to 4096, so the list may
reach 576.

```sh
./bin/example_backend_server --link-mtus 1500,1492
ticket="$(curl -fsS -X POST http://127.0.0.1:8080/mock/ticket/alice)"
./bin/example_backend_client --link-mtus 1500,1492 --token "$(curl -fsS --data-binary "$ticket" http://127.0.0.1:8080/match)"
```

Each prints the connection's packet size, the largest unreliable message
that fits in one packet, and the link MTU, when it connects and again each
time the size rises: `rocketnet_client_max_packet_bytes`,
`rocketnet_client_max_unreliable_message_bytes` and
`rocketnet_client_link_mtu`, and on the server
`rocketnet_server_client_max_packet_bytes`,
`rocketnet_server_client_max_unreliable_message_bytes` and
`rocketnet_server_client_link_mtu` for each client. The link MTU is the entry
of the `link_mtus` list the packet size comes from; where entries give the
same size, such as 1500 and 1492 over IPv4, it is the first, largest, of
them, so `--link-mtus 1500,1492` reports 1500. On the three-step list the
client prints `packet_bytes=548 max_unreliable_message_bytes=507
link_mtu=576` at connect and `packet_bytes=1452
max_unreliable_message_bytes=1411 link_mtu=1492` once the probe finds the
path carries it. These calls report the current value, which never falls,
and 0 while not connected, so a game that sizes its unreliable messages from
them can read them again later and get more room.

A packet size is the link MTU less the IP and UDP headers: 28 bytes over IPv4
and 48 over IPv6. It is never above the 1452-byte ceiling. Two entries that
give one family the same size are one candidate, and that size is probed once.

**PPPoE.** Many DSL and fibre home links run PPPoE. Its 8-byte header makes
the link MTU 1492 (1500 less 8).

- **IPv4:** a full packet is 1452 + 28 = 1480 bytes, which fits in 1492. On
  IPv4, the lists 1500 and 1500, 1492 behave identically: one candidate,
  1452, and no probe.
- **IPv6:** a full packet is 1452 + 48 = 1500 bytes, which a 1492 PPPoE path
  drops.

For games with IPv6 players, use `{ 1500, 1492 }`. IPv4 connections are
unchanged. An IPv6 connection starts at 1444; behind PPPoE its 1452 probe is
ruled out and it stays at 1444, trying 1452 again now and then, and on a
full 1500 path it rises to 1452.

**VPNs and tunnels.** Players behind a VPN or tunnel can have much smaller
links. For them, use the three-step list `{ 1492, 1200, 576 }`. It gives IPv4
the sizes 1452, 1172 and 548. IPv6 skips entries below 1280, so it gets 1444
alone. The 548 step needs a larger message window: with the default 1 MiB
message, set `reliable_messages_in_flight` and `packets_in_flight` to 4096 at
both ends, or create refuses the list (`LINK_MTUS_TOO_SMALL_FOR_MESSAGES`).

**How probing works.** Each probe is a pair: a small probe and a large one at
the size being tried, sent together. The first pair goes out in the update the
client connects in, and the next every 0.1 s (or twice the round trip, when
that is longer). A large probe that is lost while its small partner comes back
is a strike against that size: evidence about the size, not loss, so the pace
holds, and four strikes in a row rule the size out and probing waits there.
A pair whose small probe is lost too is loss: it sets the
strikes back to zero and doubles the wait, up to one pair a second. So loss
alone never rules a size out, and there is no time limit while it lasts: the
first pair after the loss clears goes out within about a second. A loss of
large packets only, while the small ones come back, for four pairs in a row
does rule a size out; under 50% loss each way that happens to a size the path
carries 1.6% of the time. So a ruled-out size is tried again: 10, 20 and 30 s
after it was ruled out, then 50, 90, 170 and 330 s, then every 300 s for as
long as the connection lasts, each time with the same pairs and the same four
strikes. A try that gets through raises the size and probing goes on up; the
next size, if it is ruled out, starts its own tries at 10 s. A try that is
ruled out again waits for the next time on the list. When the large reply arrives the client raises its
size at once, confirms, and probes the next size up at once; the server raises
when the confirm arrives. On the three-step list a 1500 path takes two steps:
548, then 1172, then 1452.

**Join cost and time to full size.** Every list joins as the default does: in
10 ms steps on a path with no added delay, the default and the three-step list
both join in 40 ms on every path. The time from connect until both ends reach
1452, measured with the three-step list on a 1500 path with a 50 ms round trip:

| Path | Both ends at 1452 |
| --- | --- |
| no loss | 0.16 s (the client at 0.13 s) |
| 10% loss each way, 50 runs | 0.29 s mean, 1.26 s worst |
| 50% loss each way for the first 10 s, 50 runs | 3.58 s mean, 12.16 s worst; all 50 reach it: one rules 1452 out under the loss and takes it on its first try again, 10 s later, and the other 49 are there by 10.86 s |
| every packet lost for the first 10 s | 10.66 s, 0.66 s after the loss ends |

On a path that carries 1200 but not 1492, both ends are at 1172 0.09 s after
connect; 1452 is then ruled out and probing waits 0.48 s after connect. On a
576 path, 1172 is ruled out, 548 answers, and probing waits 0.46 s after
connect; 1452 is never sent. From there the ruled-out size is tried again on
the schedule above, and is ruled out again each time. A path that does not carry 548 ends in -14 0.88 s
after connect.

**Bandwidth.** A pair is at most 1452 + 34 bytes each way, and a confirm 34
bytes. On a clean path the whole cost is one pair and one confirm for each
step. While pairs
go unanswered the client sends at most one pair a second, about 1.5 KB/s each
way; while the small probes come back it sends up to ten pairs a second, four
for the size ruled out. Waiting to try a size again costs nothing; each try
again is four pairs. On a 1200 link once the tries are 300 s apart, that is
about 1190 bytes a minute up and 27 down. The default list sends none.

## Configuration reference

All backend settings are read from environment variables so no key or deployment
address is hardcoded in source control.

| Variable | Meaning | Default |
| --- | --- | --- |
| `ROCKETNET_BACKEND_MASTER_KEY` | The backend's 32-byte master key, base64, printed by `--keygen` or `./bin/keygen`. Each server's key is derived from it and the server's id; give each server its derived key (`./bin/keygen derive <server-id>`, which reads the master key from `ROCKETNET_MASTER_KEY`) as `ROCKETNET_SERVER_SERVER_KEY`. | none: the backend refuses to start unless `ROCKETNET_BACKEND_DEVELOPMENT=1` |
| `ROCKETNET_BACKEND_DEVELOPMENT` | `1` turns on **development mode** (`0` or unset leaves it off; anything else is refused): servers may register their own keys over the unauthenticated route, and with no master key every token is sealed under the published development server key (refused by `ROCKETNET_DEV=0` servers). Never deploy it. | off |
| `ROCKETNET_BACKEND_SERVER_ID` | Optional initial server's id, 1 to 64 bytes, as `example_backend_server` prints it. When set, the HTTP service registers that server under this id; required for `--mint`. | none |
| `ROCKETNET_BACKEND_SERVER_ADDRESSES` | Optional initial server's UDP address(es): `a.b.c.d:port`, `[ipv6]:port`, or one of each separated by a comma. | `127.0.0.1:40000` when `ROCKETNET_BACKEND_SERVER_ID` is set |
| `ROCKETNET_BACKEND_PROTOCOL_ID` | Game protocol ID (`0x` hex or decimal `uint64`); must be nonzero and match `server_config.protocol_id`. | `0x52434b544e455431` |
| `ROCKETNET_BACKEND_PORT` | Backend HTTP listen port (`1..65535`). | `8080` |
| `ROCKETNET_BACKEND_LISTEN_ADDRESS` | Literal IP for the HTTP listener; non-loopback addresses expose the unauthenticated example routes. | `127.0.0.1` |
| `ROCKETNET_BACKEND_TOKEN_EXPIRE_SECONDS` | Token validity window in seconds (`expire_timestamp - create_timestamp`, `1..4294967295`). | `30` |
| `ROCKETNET_BACKEND_USER_HASH_KEY` | 32-byte secret, base64, that keys the user hash (`client_id`). Keep it fixed: a new key gives every user a new `client_id`, and bans keyed by the old ones stop matching. | A fresh random key at each start, with a warning |
| `ROCKETNET_BACKEND_MOCK_PROVIDER_KEY` | 32-byte secret, base64, that the mock auth provider signs tickets with. | A fresh random key at each start |
| `ROCKETNET_BACKEND_TOKEN_TIMEOUT_SECONDS` | Connection keepalive/handshake timeout in seconds (`1..2147483647`); the server also enforces its configured `max_timeout_seconds`. | `10` |

Both backends refuse to start while a connect token v2 setting,
`ROCKETNET_BACKEND_PRIVATE_KEY` or `ROCKETNET_BACKEND_SERVER_PUBLIC_KEY`, is
set, rather than run without it: unset it and set
`ROCKETNET_BACKEND_MASTER_KEY` instead.

---

## Failure and refusal flows, status codes, and safe recovery actions

HTTP and synchronous client failures have explicit results. Many server-side
handshake checks silently discard a request; the client later observes a
timeout, which alone cannot identify the rejected field or distinguish it
from network loss.

### 1. Server startup refusals (`rocketnet_server_create` / `rocketnet_server_start`)

| Condition | Call that refuses | `rocketnet_status_t` | Safe action |
| --- | --- | --- | --- |
| `server_key` is all zeros and `ROCKETNET_SERVER_SERVER_KEY` is unset | `rocketnet_server_start` | `ROCKETNET_STATUS_MISSING_KEYS` (`-10`) | Give the server its key: derive it from the backend's master key and the server id (`./bin/keygen derive <server-id>`), or draw one with `rocketnet_generate_key` and register it with the backend, and pass `ROCKETNET_SERVER_SERVER_KEY` or `config.server_key`. |
| Production build (`ROCKETNET_DEV=0`) given the published development server key | `rocketnet_server_start` | `ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION` (`-12`) | Replace `ROCKETNET_DEV_SERVER_KEY` with the server's own key, derived or registered as above. |
| Production build (`ROCKETNET_DEV=0`) given the published test packet filter | `rocketnet_server_create` / `rocketnet_client_create` | `ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION` (`-29`) | Set a 4-byte title `packet_filter` (or `ROCKETNET_SERVER_PACKET_FILTER` / `ROCKETNET_CLIENT_PACKET_FILTER`). |
| `config.protocol_id` is `0` | `rocketnet_server_start` | `ROCKETNET_STATUS_INVALID_PROTOCOL_ID` (`-11`) | Set a nonzero 64-bit `protocol_id` matching `ROCKETNET_BACKEND_PROTOCOL_ID`. |

### 2. Backend HTTP refusals

| Route & condition | HTTP status | Safe action |
| --- | --- | --- |
| `POST /match` when no servers have registered | `503 Service Unavailable` | Start a game server (it registers itself via `PUT /servers/{serverID}`) before matching players. |
| `POST /match` with a ticket that is malformed, forged, edited or expired | `401 Unauthorized` | Sign in again with the auth provider and send the fresh ticket. |
| `POST /match` for a banned user | `403 Forbidden` | None for the client: the user is banned. An operator lifts the ban with `DELETE /bans/{provider}/{userID}`. |
| `POST /match` with a body three or more bytes longer than the longest valid ticket | `400 Bad Request` | Send only the ticket. |
| `POST /mock/ticket/{userID}`, `PUT` or `DELETE /bans/{provider}/{userID}` with a user id that is not 1 to 128 bytes of UTF-8, or a provider name that is empty or holds `:` | `400 Bad Request` | Fix the user id or provider name. |
| `GET /servers/{serverID}/whitelist` for a server that is not registered | `404 Not Found` | The game server registers again (`example_backend_server` does this on its own). |
| `PUT /servers/{serverID}` with a `serverID` that is not 1 to 64 bytes (C#: of UTF-8), malformed JSON, `0` or `> 2` addresses, two addresses of the same IP family, port `0`, a hostname (`localhost:40000`) instead of a literal IP, an IPv6 zone (`%en0`), or (development mode) a `server_key` that is not the base64 of 32 bytes or is all zero | `400 Bad Request` | Export the served literal IP addresses (`rocketnet_server_ipv4_address`, `rocketnet_server_ipv6_address`) with nonzero ports under a server id of 1 to 64 bytes. |
| `PUT /servers/{serverID}` with a connect token v2 `public_key` field | `400 Bad Request` | Remove it: a server holds a symmetric server key, which the backend derives from the server id. |
| `PUT /servers/{serverID}` with a `server_key` when the backend is not in development mode | `403 Forbidden` | Register addresses only and let the backend derive the key. A host's own key is registered over TLS 1.3 with X25519MLKEM768 and authentication ([Keys, flow 2](../../docs/KEYS.md#flow-2-generated-by-the-host-and-registered)), which these examples do not provide. |
| `PUT /servers/{serverID}` contains another unknown JSON field | `400 Bad Request` (Go); accepted and ignored (C#) | Send only the documented `addresses` (and, in development mode, `server_key`) fields. Do not rely on the C# backend ignoring additional fields. |
| `PUT /servers/{serverID}` body exceeds 4096 bytes | `400 Bad Request` (Go) / `413 Payload Too Large` (C#) | Keep registration payload within the 4096-byte bound (1–2 literal address strings and at most one base64 server key). |

### 3. Client pre-send token refusals (`rocketnet_client_connect` fails synchronously)

When `rocketnet_client_connect(client, token)` fails before any UDP packet is
sent, it returns a negative `rocketnet_status_t` immediately:

| Condition | `rocketnet_client_connect` return | `rocketnet_client_state(client)` after refusal | Safe client action |
| --- | --- | --- | --- |
| `client` or `token` pointer is `NULL` | `ROCKETNET_STATUS_INVALID_ARGUMENT` (`-6`) | A non-NULL client keeps its previous state; do not query a NULL client | Fix the caller argument; do not enter the connected loop. |
| Token string is empty, not 416 base64 characters (a connect token v2 string of 768 fails here), or invalid base64 (`./bin/example_backend_client --token "not-base64"`) | `ROCKETNET_STATUS_INVALID_CONNECT_TOKEN` (`-15`) | Previous state (DISCONNECTED on a fresh client) | Request a fresh token from the backend and call `rocketnet_client_connect` again. |
| Token decodes to 312 bytes, but `version != 0x1737BC9C`, the zero pad is not zero, `address_flags` invalid, `timeout_seconds <= 0`, or `create_timestamp > expire_timestamp` | `ROCKETNET_STATUS_INVALID_CONNECT_TOKEN` (`-15`) | `ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN` (`-6`) | Check backend token writer configuration; fetch a fresh valid token before retrying. |
| Token's `expire_timestamp <= current_timestamp` before the first packet is sent | `ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED` (`-16`) | `ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED` (`-7`) | Never cache or reuse connect tokens; request a fresh token from the backend immediately before connecting. |
| Production client (`ROCKETNET_DEV=0`) given a token sealed to the published development server key | `ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION` (`-30`) | `ROCKETNET_CLIENT_STATE_DISCONNECTED` (`0`), also on a client retrying from a terminal state | Give the live production server its own server key (derived or registered) and mint a production token under it. |
| Token names a flagged server address with port `0` | `ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO` (`-31`) | `ROCKETNET_CLIENT_STATE_DISCONNECTED` (`0`), also on a client retrying from a terminal state | Register the server's actual bound port (`rocketnet_server_ipv4_address` after `rocketnet_server_start`), never `:0`. |
| Previous connection attempt is still active or its worker thread is still retiring | `ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED` (`-23`) | Current active or retiring state | Call `rocketnet_client_disconnect(client)` and poll `rocketnet_client_disconnected(client)` until `true` before calling `rocketnet_client_connect`. |

### 4. Server-side handshake refusals (`rocketnet_client_connect` returns `OK`, then `rocketnet_client_state < 0`)

Once `rocketnet_client_connect` succeeds (`ROCKETNET_STATUS_OK`), the client
begins the UDP handshake (`ROCKETNET_CLIENT_STATE_REQUESTING_COOKIE` = `1`, then
`ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_REQUEST` = `2`). To avoid
amplification and oracle leaks, the server silently ignores unauthenticated or
mismatched requests and sends an explicit denial only when all slots are full:

| Server-side condition | When checked on server | Client state transition (`rocketnet_client_state_t`) | Safe client & operator action |
| --- | --- | --- | --- |
| **Wrong `protocol_id`** (`ROCKETNET_BACKEND_PROTOCOL_ID` != server `config.protocol_id`), **wrong server key** (the token's server key id is not this server's key's id: the backend derived the key from another server id or master key, or the server was recreated with a new key the backend does not have; counted as `CONNECTION_REQUEST_WRONG_SERVER_KEY`, before any cryptographic work), **unadvertised server address**, or **token expired / >30s future skew on arrival** | Before the cookie gate (dropped unanswered) | `REQUESTING_COOKIE` (`1`) -> `ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT` (`-2`) (or `ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED` `-7` if token expiry arrives first) | Give the server the key the backend holds for its id (`./bin/keygen derive <server-id>` with the backend's master key), register its served `addresses` under that id on every start, align `protocol_id`, and mint a fresh token. |
| **Sealed private block does not open** (a forged token, one sealed under another key with this server's key id written in, or a public field changed after minting; counted as `CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK`), **token already used/claimed by another client address**, or **`client_id` already connected** on the server | After the cookie gate (dropped unanswered) | `SENDING_CONNECTION_REQUEST` (`2`) -> `ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT` (`-3`) (or `ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED` `-7`) | Pass the token to the client unmodified; always mint a fresh, single-use token per connection attempt. |
| **Server is full** (all `config.max_clients` slots are occupied) | After the sealed block opens (answered with a denial) | `SENDING_CONNECTION_REQUEST` (`2`) -> `ROCKETNET_CLIENT_STATE_CONNECTION_DENIED` (`-1`) | Select another server with free capacity in the backend matcher, mint a fresh token for that server, and reconnect. |

**Safe recovery pattern whenever `rocketnet_client_state(client) < 0`:**

1. Stop the failed attempt cleanly by calling `rocketnet_client_disconnect(client)`.
2. Poll `rocketnet_client_disconnected(client)` once per frame (calling
   `rocketnet_client_update` if the client is step-driven) until it returns
   `true`.
3. If reconnecting, request a **brand-new** connect token from the backend
   (`POST /match` with a fresh ticket) and pass it to `rocketnet_client_connect(client, new_token)`.
   If exiting, call `rocketnet_client_destroy(client)`.

---

## Unit and functional verification

The backend unit suites use no sockets and no wall-clock sleeps (`create_timestamp`
is passed explicitly). They reproduce every deterministic vector in
[`standard/vectors/connect_token_v3.json`](../../standard/vectors/connect_token_v3.json),
server key derivations and key ids included,
byte-for-byte, verify IPv4/IPv6 address encoding, open freshly minted tokens the
way a server does, and exercise configuration and registration logic at the
function level. The user tests (`go/users_test.go`, `csharp/Tests/UsersTests.cs`)
check tickets (forged, edited and expired ones get no token), user hashes,
bans, seats and whitelists, and run the ticket, match, ban and whitelist routes
with a fixed clock and no socket (Go through an in-process recorder, C# as
plain functions), asserting their status codes; both backends produce the same
ticket and user hash for the same keys. The registration handlers return
`204`, `400`, and `413`, but the unit suites do not assert those:

```sh
(cd examples/backend/go && go test -v ./...)
(cd examples/backend/csharp && dotnet run --project Tests)
```

The end-to-end functional harness builds and exercises both the Go and C#
backends against `example_backend_server`, `example_backend_client`, and
`backend_check_token`. Each backend's `--keygen` prints a fresh 32-byte
master key (`ROCKETNET_BACKEND_MASTER_KEY`, never written to the test
receipt), and the harness derives each server's key from it with the C
library's `./bin/keygen derive <server-id>`, never with the backend under
test, so a token opens only if the backend derived the same key. The harness first mints a
separate token sealed to the published development server key and passes it on
standard input to `backend_check_token`, with the expected client ID and
protocol ID as arguments. It then starts the backend with an empty registry to
verify HTTP `503`, starts the server (which registers itself), and runs the
ban, whitelist and sharing steps listed in
[Bans and whitelists](../../docs/BANS-AND-WHITELISTS.md#testing): a ban kicks
the client within one whitelist interval plus 0.5 seconds, a shared token or a
second sign-in as the same user gets no second seat, and with the backend gone
the server keeps its last good list and still kicks a client on no list. Passing `--production` requires both `example_backend_server` and
`example_backend_client` to report `mode=production transport=portable`:

```sh
python3 tools/run_backend_examples.py --build build-production --production
```
