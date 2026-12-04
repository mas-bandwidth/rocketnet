# RocketNet v1.4.0

Changes since the `v1.3.2` tag. This is a breaking release: the connect token format, the wire
protocol version and the library ABI all change. Clients, game servers and backends must be
upgraded together.

## Why this release

On 2 December 2026 the NSA published an advisory that the cryptographer Filippo Valsorda read as a
sign that 256-bit elliptic curves may be weaker against classical (non-quantum) attack than has
been assumed. We do not claim those curves are broken. But until now the RocketNet connect token rested on
exactly those curves: the backend signed every token with Ed25519 and sealed its secrets to the
server's X25519 public key. If those curves ever fall, a forged backend signature would mint
tokens for every server of a title, and a recorded connection request would give up the session
keys inside it.

We decided not to wait to find out. As a precaution, v1.4.0 takes elliptic curves out of the
connect token entirely. **Connect token v3** is symmetric only: each server has its own 256-bit
key, and the token's secrets are sealed under it with XChaCha20-Poly1305. The token format now
rests on a 256-bit symmetric key and a standard AEAD, and on no elliptic curve. Older connect tokens
are refused, so there is no downgrade path back to the curve-based format.

## What connect token v3 is

- **One key per server.** Every game server holds a 32-byte server key of its own. The backend
  either derives it from a 32-byte master key and the server's id (keyed BLAKE2b), or the
  server's host generates it and registers it with the backend.
- **One seal, one check.** The backend seals the token's private block with XChaCha20-Poly1305
  under the key of the one server the token names, with every public field of the token
  (version, protocol id, times, timeout, addresses, server key id) as associated data. The server
  opens it with its own key. That single open proves the token came from a holder of the server
  key, that no public field was changed, and is the only way to read the per-connection keys
  inside.
- **No signature and no public-key encryption in the token path.** The Ed25519 signature, the
  X25519 sealed box and the backend keypair are gone.
- **A leaked server key is contained.** A server holds only its own key, so a compromised server
  can mint tokens for itself and open the tokens minted for it, and nothing for any other server.
  A token minted for server A fails to open on server B.
- **The handshake keeps its ephemeral exchange.** The client and server still run an ephemeral
  X25519 exchange per connection attempt, which gives forward secrecy against a later server-key
  leak, and packets are still ChaCha20-Poly1305. The handshake and session keys are derived by
  keyed BLAKE2b under the two token keys. On the game wire those keys travel only inside the
  sealed block; the client receives them in its token from your backend. So a recorded session
  is only as safe as the channel that delivered the token: if your client-to-backend TLS uses
  only X25519, a recording of both could still be opened by a curve break. Serve tokens over TLS
  1.3 with X25519MLKEM768 too.
- **Player-hosted and listen servers need a registration endpoint.** A host draws a fresh key
  with `rocketnet_generate_key` for its server, and your backend must accept that key over TLS
  1.3 with the hybrid post-quantum key exchange X25519MLKEM768 (no other group), plus the
  player's own backend login. RocketNet and the example backends do not provide this channel.
  The key mints only for that host's own server. A listen server's own local client, in the same
  process, can still be given a token minted in process with no backend.

The full rationale and key handling are in [KEYS.md](KEYS.md); the wire layout is
[TRANSPORT.md t6 Connect token](../standard/TRANSPORT.md#t6). The connect token state machine is
modelled in TLA+ (`proofs/tla/RNConnectToken.tla`) and the code's traces are checked against it.

## Wire and compatibility

- The protocol version is now `0x1737BC9C` (was `0x065014D9`). v1.4.0 endpoints do not
  interoperate with v1.3.x or earlier endpoints in either direction.
- A connect token v2 is refused: its 768-character string fails the length check, and a token of
  the right length with any other version fails the version check.
- The token is 312 bytes (was 576), its string 416 base64 characters
  (`ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES` is 417 with the NUL, was 769), and the connection
  request 318 bytes (was 518).
- A server refuses a token whose server key id is not its own key's before any cryptographic work
  (counter `CONNECTION_REQUEST_WRONG_SERVER_KEY`), and one whose sealed block does not open
  (`CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK`): a forgery, a token for another server's
  key, or a public field changed after minting.

## API and ABI

**The soname is now `librocketnet.so.2`.** Functions from 1.3 were removed and one signature
changed, so anything built against 1.3 must be rebuilt against 1.4.

- **Server config.** `server_key[ROCKETNET_SERVER_KEY_BYTES]` (environment
  `ROCKETNET_SERVER_SERVER_KEY`, base64, logged redacted) replaces `backend_public_key`
  (`ROCKETNET_SERVER_BACKEND_PUBLIC_KEY`) and `server_secret_key`. An all-zero key is refused at
  start with `ROCKETNET_STATUS_MISSING_KEYS`. Server create no longer generates a key: the backend
  that mints for a server must already hold its key.
- **Connect token config.** `server_key` replaces `backend_secret_key` and `server_public_key`.
- **`rocketnet_create_dev_connect_token` loses its `server_public_key` argument.** It now seals
  under the published development key `ROCKETNET_DEV_SERVER_KEY`, so the server's config must
  hold that key. It is compiled out of production builds, as before.
- **New:** `rocketnet_generate_key`, `rocketnet_derive_server_key`, `ROCKETNET_SERVER_KEY_BYTES`,
  `ROCKETNET_MASTER_KEY_BYTES`, `ROCKETNET_SERVER_ID_MAX_BYTES` (64), and
  `ROCKETNET_DEV_SERVER_KEY`, compiled out of production builds (`ROCKETNET_DEV=0`), which also
  refuse its bytes with `ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION`.
- **Removed:** `rocketnet_generate_backend_keypair`, `rocketnet_generate_server_keypair`,
  `rocketnet_server_public_key`, `ROCKETNET_BACKEND_PUBLIC_KEY_BYTES`,
  `ROCKETNET_BACKEND_SECRET_KEY_BYTES`, `ROCKETNET_SERVER_PUBLIC_KEY_BYTES`,
  `ROCKETNET_SERVER_SECRET_KEY_BYTES` and the four old development key macros.
- **Struct layout.** Both config structs keep their v1.3 sizes and every field offset:
  `server_key` takes the removed key's place, and reserved slots (`reserved_0` in both structs,
  plus `reserved_1` in the token config) fill the rest. Leave them zero. [ABI-EVOLUTION.md](ABI-EVOLUTION.md) has
  the field-by-field table.
- **Counters.** Still 315 counters, same ids and names.
  `CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY` and `CONNECTION_REQUEST_SEALED_MISMATCH` are
  retired and always zero. `CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT` keeps its released name and
  counts requests refused because their source spent its failed-open budget.

## Backends and tools

- **`keygen`** prints a fresh 32-byte key (use it as a master key or a server key).
  `keygen derive <server-id>` prints the server key derived from the master key in
  `ROCKETNET_MASTER_KEY`.
- **The Go and C# example backends** mint connect token v3. They derive each server's key from
  `ROCKETNET_BACKEND_MASTER_KEY`; `--keygen` prints a master key. With
  `ROCKETNET_BACKEND_DEVELOPMENT=1` they also run on the published development key and accept a
  host-generated key at `PUT /servers/{id}`, which has no authentication and is for development
  only. Both refuse to start while the connect token v2 settings `ROCKETNET_BACKEND_PRIVATE_KEY` or
  `ROCKETNET_BACKEND_SERVER_PUBLIC_KEY` are set.
- **Test vectors.** `standard/vectors/connect_token_v3.json` replaces `connect_token_v2.json`. The
  SDK, the Go backend and the C# backend match it byte for byte; a backend in another language
  can check itself against it.

## Upgrading from v1.3

1. Make a master key once per title (`keygen`, or a backend's `--keygen`) and give it to the
   backend only. Never ship it in a client.
2. Give each game server a stable, unique id (1 to 64 bytes; reusing an id reuses the key). Derive
   its key (`keygen derive <server-id>`, or `rocketnet_derive_server_key` in your backend) and
   deliver it as `server_key` or `ROCKETNET_SERVER_SERVER_KEY`, over the channel that carries the
   server's other secrets. `keygen derive` reads the master key from `ROCKETNET_MASTER_KEY`; set
   it to the same value as the example backends' `ROCKETNET_BACKEND_MASTER_KEY`.
3. For player-hosted servers, generate the key on the host with `rocketnet_generate_key` and
   register it with your backend over TLS 1.3 with X25519MLKEM768 and the player's login. Serve
   client tokens over the same kind of TLS.
4. In server code, replace `backend_public_key`, `server_secret_key` and
   `ROCKETNET_SERVER_BACKEND_PUBLIC_KEY` with `server_key` and `ROCKETNET_SERVER_SERVER_KEY`.
   Remove calls to `rocketnet_server_public_key`: the backend already holds the key it mints for.
5. In the backend, mint with the token config's `server_key` set to the target server's key, or
   run an upgraded Go or C# example backend.
6. In development, put `ROCKETNET_DEV_SERVER_KEY` in the server's `server_key` and drop the key
   argument from `rocketnet_create_dev_connect_token`.
7. Size token string buffers with `ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES`.
8. Rebuild everything that includes `rocketnet.h` against v1.4.0 (`librocketnet.so.2`), and ship
   clients, servers and backends together.

Only a client in the same process as the server (singleplayer, and a listen server's own host
client) may be given a token minted in process. Every other client gets its token from the
backend.
