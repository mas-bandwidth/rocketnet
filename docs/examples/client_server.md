# Client and server

Use this flow to connect a development client and server in separate
processes over UDP. The server shares its address, and the published
development server key stands in for the key the game's backend would seal
the server's tokens under.

## Connection flow

The server process:

1. Calls `rocketnet_server_default_config`, sets its nonzero `protocol_id`, and
   copies `ROCKETNET_DEV_SERVER_KEY` into
   `rocketnet_server_config_t.server_key`. A deployment's server takes its own
   server key from its backend instead; see [Keys](../KEYS.md).
2. Calls `rocketnet_server_create`. Create copies the key; the server's copy
   is wiped at destroy.
3. Calls `rocketnet_server_start`, then reads the served address (the address
   the server was created to serve, with the port it bound) with
   `rocketnet_server_ipv4_address`.
4. Makes that address available to the development client by an
   application-defined local channel, the key file. The key file carries no
   key: the client mints under the published development key.
5. Runs a 60 Hz frame and echoes each message. By default (`--game-threads 1`)
   every server call is made on the main thread, one thread at a time, in the
   integration guide's order: `rocketnet_server_update` first, then
   `rocketnet_server_receive_messages` drains what that update received, the
   main thread queues the echoes, and `rocketnet_server_send_packets` comes
   last.
   With `--game-threads N` it runs a game server's frame: the main thread
   joins last frame's split-off half and reads the messages into the frame's
   state, and the second half of the network update (queue the echoes with
   `rocketnet_server_start_message` and `rocketnet_server_finish_client_message`,
   send, then update in three calls) is split off onto another thread to run
   in parallel with the main thread until the join next frame. Two frames of
   state are swapped at the frame boundary. The [game loop](game_loop.md)
   explains this frame.

The client-side development token helper:

1. Passes the server's served address, token lifetime, timeout, client id,
   protocol id, current Unix timestamp, and optional user data to
   `rocketnet_create_dev_connect_token`, which seals the token under
   `ROCKETNET_DEV_SERVER_KEY`.
2. Receives an opaque NUL-terminated base64 string in a
   `ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES` buffer.
3. Passes that string directly to `rocketnet_client_connect`; it does not parse
   or modify the token.

`ROCKETNET_DEV_SERVER_KEY` and
`rocketnet_create_dev_connect_token` exist only in the development library. A
production server (`ROCKETNET_DEV=0`) refuses the development key, a
production client refuses development tokens, and both refuse the default test
`packet_filter`. In production, the game's backend holds each server's key
(derived from its master key, or registered by the server's host), mints
tokens for the title's `protocol_id` sealed under the key of the server it
names, and returns the same kind of opaque token string
([Session](../SESSION.md), [Keys](../KEYS.md)). The public
`rocketnet_generate_key`, `rocketnet_derive_server_key`, and
`rocketnet_create_connect_token` APIs support a C/C++ backend in production
builds. Keep the master key and server keys on that backend and the servers,
never in the shipped game client. A Release compiler build alone does not
disable development APIs.

## Running the two programs

Use sample sources and a library built against the same public header.

From the repository root, after the normal build, start the server and then the
client in separate terminals:

```sh
./bin/example_client_server_server
./bin/example_client_server_client
```

The server binds port `40000` by default, or `--port <n>` when supplied (the
`ROCKETNET_EXAMPLE_PORT` environment variable sets it too). It writes its
address to the key file `client_server.keys`, which the client
reads, so the client takes no port argument. Run both from the same working
directory:

```sh
./bin/example_client_server_server --port 41234
./bin/example_client_server_client
```

The message exchange is: the client connects,
sends one reliable-ordered message (preflight checks room with
`rocketnet_client_can_send_message`, then checks the non-`NULL` pointer from
`rocketnet_client_start_message` before calling
`rocketnet_client_finish_message` inside that branch), drains
`rocketnet_client_receive_messages` until `NULL` to receive the server's echo,
disconnects, polls `rocketnet_client_disconnected` before destroy,
and reports failures with a nonzero exit status. Use `--wrong-protocol` to create the development token with a different protocol id and check
that the connection is refused. See [docs/GETTING-STARTED.md](../GETTING-STARTED.md)
for the step-by-step walkthrough of these two files.

<a id="public-calls-in-the-final-flow"></a>

Sources: [server](../../examples/client_server_server.c) and
[client](../../examples/client_server_client.c). Shared ownership and threading
rules are in the [integration guide](../USAGE.md).
