# RocketNet requirements

RocketNet is a low-level client/server UDP transport and message library for a
single server with up to 1,000 connected players. The public surface is a C ABI
in `sdk/rocketnet.h`; no C++ type crosses it.

## Public integration

- Messages are opaque byte buffers. Serialization and game simulation belong
  to the caller.
- Public calls perform bounded work. Create and the main frame calls are
  intended to be unnoticeable in a game profiler. Client disconnect and server stop request shutdown without waiting for workers.
  Their completion queries must return promptly; destroy requires completion
  and synchronously joins and frees. A stuck worker leaves completion pending.
- Ordinary memory, whether allocated at create or during a documented runtime
  lifecycle, uses the caller allocator. Capacity and failure are bounded and
  reported; no component may hide an allocation outside those hooks.
- The caller supplies monotonic time to update and follows the five-step frame
  order documented in `AGENTS.md` and `USAGE.md`.
- The API reports specific create, lifecycle and configuration refusals through
  `rocketnet_status_t` and exposes stats structs for runtime outcomes.
- Each public config starts with `config_bytes`, set by its default_config
  call, so the struct can grow at its end; it has documented defaults and
  strict validation at create.

## Connection and security

- A client connects with a connect token minted by the application's backend
  and sealed under the 32-byte server key of the one server it names. Each
  server shares its own key with the backend and with no other server; the
  token uses no signature and no public-key encryption.
- A token fits in one 1,500-byte MTU packet and names one server with one IPv4
  address, one IPv6 address, or one of each.
- The network path between client and server must carry a 1500-byte MTU:
  full-size packets, 1452 bytes of UDP payload, are sent with Don't-Fragment
  set, so a narrower path connects but loses them.
- A server may serve IPv4, IPv6 or both. The request must arrive on a family and
  advertised address present in the token.
- One active token is bound to one source address and one live connection. One
  client id occupies at most one live server slot.
- Session traffic is authenticated and encrypted with per-connection keys,
  and includes replay protection.
- Development builds accept the published development server key, which a
  program sets into its server config explicitly, and provide a development
  token helper. A production start requires an application-supplied
  `server_key` and protocol id. The server generates no key of its own.
- The backend derives each server's key from its master key and the server's
  id, or a player-hosted server's host generates its key and registers it
  with the backend over TLS, so player-hosted servers remain possible without
  a key shared across servers.

## Messages

- The eight `rocketnet_reliability_t` modes cover unreliable, sequenced,
  reliable, ordered and receipt-bearing delivery across up to 32 channels in
  the default build; `ROCKETNET_MAX_CHANNELS` sets the compile-time ceiling.
- Sending uses reserve, write and finish or abort. Receiving drains one
  endpoint-wide `rocketnet_message_batch_t` queue with no release call.
- Fragmentation and reassembly carry messages up to the configured maximum
  within fixed storage.
- Reliable work is retained until delivery or the end of its connection: silence
  for the connection timeout, or the reliable timeout when the game sets one
  (it is off by default). A send that finds no room is refused and counted,
  and never ends the connection. Unreliable
  work may be dropped only at documented bounded resources and is counted.
- Receipt serials report terminal ACK or loss for receipt-bearing messages.
  A connection ended by an explicit disconnect (client) or kick (server), or
  by the message layer at the end of an update or between updates, keeps
  the outcomes recorded for it readable until the next update begins or, on
  the client, a connect ends it, whichever comes first. A connection the
  transport ends inside an update, or that an update ends for a message not
  received, reports no outcomes from that update on: outcomes recorded
  since the previous update are dropped. A receipt-bearing send,
  reliable or unreliable, that is still in flight when its connection ends
  gets no terminal outcome.

## Platforms and transports

- Linux, macOS and Windows are supported.
- Runtime transport selection uses `transport`: automatic order, one pinned
  name, or an explicit ordered list. A pin to an available transport fails
  loudly when it refuses; a list that names no transport this endpoint has
  uses `auto` with a warning.
- Linux includes portable UDP plus GSO, io_uring and AF_XDP server transports
  when their build and host requirements are available.
- macOS includes portable and msgx transports. Windows includes portable,
  IOCP and RIO server transports where available.
- Socket transports support multiple server instances distinguished by address
  and port. A transport documents any stronger interface or privilege
  ownership requirement.
- The caller can supply allocation, logging and assertion hooks. Ordinary
  memory uses the caller allocator.

## Configuration, memory planning, and scale qualification

- Neither `rocketnet_*_default_config` nor `rocketnet_*_light_config` is a
  universally suitable preset for every game. Callers size channels, message
  arenas, reliable windows, per-update packet and
  unreliable budgets, compile-time caps, and runtime memory budgets to match
  their game's concrete tick rate, payload distribution, and player count using
  the tradeoffs and formulas documented in [`docs/LOAD.md`](LOAD.md) and
  [`docs/ENVIRONMENT.md`](ENVIRONMENT.md).
- Callers query deterministic worst-case allocator requirements through
  `rocketnet_client_required_memory` and `rocketnet_server_required_memory`
  (or `LOAD_PLAN_ONLY=1 ./bin/load <clients> <seconds>` and
  `bin/transport_memory`) and account
  separately for OS and kernel resources outside the user-space allocator
  (thread stacks, AF_XDP page-aligned UMEM and kernel rings, `io_uring` mapped
  rings, and kernel socket buffers).
- The default compile-time `ROCKETNET_MAX_CLIENTS` ceiling (`1000`) and the
  recorded 1,000-client results in
  [`docs/runs/lan-1000-proof.md`](runs/lan-1000-proof.md)
  ([Linux gso and io_uring](runs/lan-1000-proof-linux.md),
  [AF_XDP](runs/lan-1000-proof-xdp.md)) (1,000 clients
  for 600 s, 300 s for AF_XDP, against Linux `gso`, `io_uring`, and AF_XDP
  copy-mode servers and a macOS `msgx` server; minimum per-client rates of
  276–283 kbps) and
  [`docs/QUALIFICATION-v1.0.0-preview-2.md`](QUALIFICATION-v1.0.0-preview-2.md)
  (60-second non-timing correctness rungs at 1–1,000 clients)
  apply only under those records' exact message profile, tick rate, and
  deployment assumptions. Above 1,000 players, callers research, stabilize, and
  qualify their own configuration, memory budget, and host/NIC deployment; no
  arbitrary client count or validated-above-1000 guarantee is provided.
- Operational diagnostics and recovery follow the public status, state, and
  counter contracts in [`docs/ERRORS-AND-LOGGING.md`](ERRORS-AND-LOGGING.md),
  preserving refusal and drop semantics without infinite retry loops, unchecked
  message completion, early context destruction, or forced shutdown.

## Scope and qualification boundary

The SDK contains the public client/server API, secure connection,
message reliability, runtime transports, examples, short functional gates and
formal models for its bounded state machines. Server subscription flows,
backend-wide identity coordination and rotating keyed prefilters are not current
SDK features. Soak, load and profiling tools exist, but their presence does not
qualify a workload. Use the exact source, configuration, duration and hardware
in the [recorded results](TESTING.md#recorded-results), and retain the
[qualification limits](TESTING.md#qualification-limits) when describing scale
or performance.
