# RocketNet browser echo fixture

Build from the RocketNet root with Emscripten 4.0.23 active:

```sh
emcmake cmake -G Ninja -S proxy/wasm -B build/rocketnet-wasm -DCMAKE_BUILD_TYPE=Release
cmake --build build/rocketnet-wasm --target rocketnet_echo
```

For your own game, use `add_subdirectory` on this directory from your Emscripten project and link to `rocketnet_wasm`. Set `ROCKETNET_DEV=OFF` for a production client. This also defaults `ROCKETNET_BUILD_BROWSER_ECHO` to OFF.

The demo output is `build/rocketnet-wasm/rocketnet.mjs` and `build/rocketnet-wasm/rocketnet.wasm`. Serve them together. The module's default export is an asynchronous factory. The static SDK target is `rocketnet_wasm`, which links vendored sodium and registers the browser transport.

The local echo server uses UDP at `127.0.0.1:40100` with a 1100-byte link MTU and a 64 KiB maximum message size. The browser fetches its development connect token from the backend. Run against the matching development echo server.

| Module export | Contract |
| --- | --- |
| `_rn_begin_with_token(bytes)` | Initialize and start with the backend's token copied into scratch, excluding its NUL terminator. Returns 1 on success or 0 on failure and wipes scratch in either case. |
| `_rn_buffer()` | Return the numeric offset of the 1500-byte scratch region in `HEAPU8`. |
| `_rn_push(bytes)` | Enqueue one incoming datagram from scratch. Returns 1 accepted, 0 queue full, or -1 invalid. |
| `_rn_step(elapsedMs)` | Step with nondecreasing whole milliseconds from a monotonic clock. Returns 1 while running, 2 after both echoes and disconnect, or -1 on failure. |
| `_rn_pop()` | Copy the next outgoing datagram into scratch. Returns its byte length, 0 when empty, or -1 on error. |
| `_rn_end()` | Release the fixture. Call after draining the outgoing queue. |

Copy the backend token into scratch and call `_rn_begin_with_token` before pumping datagrams. Empty tokens, tokens containing NUL, and lengths outside the SDK's limit are refused. Copy each outgoing datagram out of scratch before the next call. Fetch the current `HEAPU8` view after calls that can grow memory. Drain outgoing datagrams after every step, including the one that reports success. The reliable-ordered payload is queued once so RocketNet owns retransmission. The unreliable payload is retried every 200 ms until reflected.

The SDK's config and packet lease layout checks require 64-bit C++ pointers. `MEMORY64=2` preserves that ABI and lowers linear-memory accesses to Wasm32. Browser I/O uses the caller-stepped mode with no worker threads.
