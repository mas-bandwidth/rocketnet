# RocketNet v1.5.0

Build a game client for the browser with Emscripten and connect it to a native UDP server. The [browser guide](../proxy/README.md) covers the WebAssembly library, Go gateway, local echo demo and backend registration. The gateway listens on loopback and supports WebTransport, striped WebSockets and HTTP polling.

Existing applications keep double seconds, millisecond RTT and jitter, and the default ABI 2 library. No clock migration is required.

## Choose one clock per game

For an integer clock, configure a separate build with `-DROCKETNET_FIXED_POINT=ON`. CMake propagates `ROCKETNET_FIXED_POINT=1` to consumers. For direct SDK builds set it to 1 in every translation unit, including the application. The header defaults to 0. Select the same mode for all clients and servers. There is no mode negotiation.

- In fixed mode `rocketnet_time_t` is signed Q32.32 seconds. Pass the same units to updates, sleeps and the time callback. For a 60 Hz simulation, compute the timestamp from the tick index using whole seconds plus the remainder, for example `(tick / 60) * ROCKETNET_TIME_ONE + (tick % 60) * ROCKETNET_TIME_ONE / 60`. Use a signed 64-bit tick index starting at zero. The maximum caller sample is 2^29 seconds.
- Fixed statistics use `rtt` and `jitter` in Q32.32 seconds. Conditions use `since_heard` and `since_progress`, with minus one second for absent data. The rate, bandwidth and percentage fields with a `_q16` suffix use signed Q48.16. One unit is `ROCKETNET_FIXED_ONE`.
- Fixed libraries have distinct filenames. Install into a separate prefix. Recompile all consumers when changing mode. The native examples and benchmark tools use the default clock.

## Server and integration changes

- Reserve extra buffered send capacity at startup with `ROCKETNET_SERVER_PAYLOAD_RING_PACKETS` (0 to 32768). Zero keeps the existing sizing policy. The fixed build also exposes `payload_ring_packets` in its server config. The default public config keeps its original layout.
- `rocketnet_verify_connect_token` authenticates a token without opening a socket. The caller checks its protocol and validity interval.
- The SDK includes Android thread affinity support and a development-only network lookup override for socket-free tests.
