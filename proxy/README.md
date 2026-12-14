# RocketNet browser transport

The browser runs the C++ RocketNet client in WebAssembly. A separate Go
process forwards whole datagrams to a fixed game server through one
UDP socket per connected group. The endpoints handle message delivery and
retransmission. The echo demo shows the whole path on one machine.

## Connection setup

1. The browser requests a connect token from the backend. The `rnfixture`
   build co-locates a development issuer with the loopback gateway. The
   issuer registers short-lived transport handles before returning the token.
   The ordinary Go build accepts registrations through an optional private
   Unix socket and refuses unregistered connections.
2. The browser derives the same handles and passes the token to RocketNet.
   Each transport uses a separate handle. A WebSocket handle carries one
   admission per requested lane. The development handles expire after 30 seconds.
   Backend handles use the assignment's original expiry. Treat them as sensitive. Keep query strings out of logs. Never send
   the connect token in a URL.
3. The gateway refuses missing, unknown or expired admission before a
   WebTransport session, WebSocket upgrade or UDP reservation. The network
   stack still performs connection setup and HTTP parsing. The native
   server independently validates the RocketNet connection.
4. Automatic mode tries WebTransport datagrams, then up to 64 WebSockets.
   It starts eight attempts every 25 ms and compacts successful sockets in lane order after all attempts settle
   or four seconds elapse. Upload packet k uses k modulo the live count.
   A lost lane shrinks the set. A slow lane can drop its own packets.
   One connected socket carries replies. If none connect, retry one fresh
   socket, then poll over HTTP. Losing every established lane ends the session.

WebTransport uses a pinned, ephemeral certificate on loopback. Use `-https` for an HTTPS page and WSS with the local certificate. Both listeners bind to 127.0.0.1 on ephemeral ports. This is a local gateway. A public deployment needs a trusted origin and certificate, reachable HTTP and HTTP/3 endpoints, and resource limits appropriate for the host.

## Integrate a game

1. Build the [WebAssembly SDK](wasm/README.md) with `-DROCKETNET_DEV=OFF`. Link your game to `rocketnet_wasm`. Set the same packet filter, protocol, clock mode and link MTU on both ends. The demo uses an MTU of 1100 bytes.
2. Follow [BrowserEcho.cpp](wasm/BrowserEcho.cpp) to create a browser adapter, pass it as the client context and select `browser` with `step_driven = true`. Run the adapter and the client on one thread. Provide a monotonic receive clock in the same units and epoch as updates.
3. Obtain the connect token from your backend. Register the four handles below before delivering it. Replace the demo's development request in [demo.mjs](web/demo.mjs) with your backend request. Use [edgeProofs](web/edge.mjs) on the exact base64 bytes. Pass the token to RocketNet and the handles to `openEdge`.
4. Push incoming datagrams into the adapter. On each frame update the client, process game messages, send packets and drain the adapter's outgoing queue through the edge. Drain the last disconnect packets before closing. Destroy the client before its adapter.

## Private backend registration on Unix

Build without fixture tags. From this directory, start the gateway with
an empty private directory and the numeric UDP address of the game server.

```sh
go build -o gateway .
grant_dir=$(mktemp -d)
export GAME_BROWSER_GRANT_SOCKET="$grant_dir/grant.sock"
./gateway -https -game 127.0.0.1:40100
```

Give the backend process the same socket path. Both processes run as the
same user. Keep the directory outside the served site, owned by that user
and mode 0700. The gateway requires an absolute socket path, creates a
0600 socket, refuses existing paths and removes its socket on normal exit.
Without the environment variable the private listener stays off. Enabling
it requires `-https` and a build without the development issuer.

Only the Unix listener accepts `PUT /grant` with JSON containing four
transport handles (`wt`, `multi` for 64 lanes, `single`, `http`), the
absolute Unix expiry in seconds (`expires`) and the configured UDP address
(`server`). Use the canonical numeric IP and port, with brackets around
IPv6. Successful registration returns HTTP 204. The proxy receives no
raw token or signing key. The UDP destination stays fixed until restart.
Fixture builds always use 127.0.0.1:40100.

The backend can reproduce each handle by hashing the ASCII prefix
`rn-proxy-v1/<kind>/<count>/` followed by the exact base64 token without
a trailing NUL. Encode the first 16 bytes of SHA-256 as lowercase hex.
Use `wt/1`, `ws/64`, `ws/1` and `http/1` for the four fields respectively.
See [admission.go](admission.go) for the implementation.

## Reproduce on Linux

Use Go 1.26, CMake, Ninja, a native C++ compiler, Emscripten 4.0.23 and Node with Playwright and Chromium. Run from the repository root. Use a fresh build directory. For fixed mode pass `-DROCKETNET_FIXED_POINT=ON` to both CMake configurations, add `CGO_CFLAGS=-DROCKETNET_FIXED_POINT=1` to the fixture build and link `librocketnet_dev_fixed.a`.

```sh
root="$PWD"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DROCKETNET_BUILD_BROWSER_ECHO=ON -DROCKETNET_XDP=OFF -DROCKETNET_IO_URING=OFF
cmake --build build --target rn_echo
emcmake cmake -S proxy/wasm -B build-rn-web -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rn-web --target rocketnet_echo
run="$root/build-rn-web/run"
mkdir -p "$run"
cd proxy
go test -race .
go vet .
node --test web/*.test.mjs
CGO_LDFLAGS="$root/build/librocketnet_dev.a -lstdc++ -lm -ldl" go build -tags rnfixture -o "$run/gateway" .
cp -R web test "$run/"
cp "$root"/build-rn-web/rocketnet.mjs "$root"/build-rn-web/rocketnet.wasm "$run/web/"
cp "$root/bin/rn_echo" "$run/"
cd "$run"
node test/browser.cjs
```

For manual checks, start `./rn_echo` and `./gateway` in separate terminals
from the run directory. Open the printed localhost URL and choose a transport.
The fixed echo destination is 127.0.0.1 port 40100. Run the Go suite and the
browser suite separately because both use that port.

## Capacity

The current configuration allows 1,000 active UDP sockets and 4,000 pending
grants, enough for all four transport choices for 1,000 players. Socket
lanes for one player share a UDP socket. The Go process may allocate.
Refused requests must leave no session state. The per-refusal allocation
measurement is diagnostic.

`TestGatewayPlayerLimit` checks bounds and expiry without opening 1,000
connections. The native echo fixture still accepts four clients. Measure live load, packet age, loss and resource use in your own deployment.
