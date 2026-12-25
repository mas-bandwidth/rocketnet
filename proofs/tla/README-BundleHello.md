# BundleHello

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`tla/BundleHello.tla` models the hello between one core of the browser gateway and the game server (`gateway/core/server_bundle.h`). Bundles carry many players' packets in one datagram. An end reads them only with its bundle port set, so each sends them only while it knows that the other does. Both ends are in the model. Either may stop at any time and start as something else: without the port, or in another version.

| `tla/BundleHello.tla` | Code |
| --- | --- |
| `Ask` | `GatewayCore::SayHello` in `gateway/core/gateway_core.cpp` |
| `Hear` | `GatewayCore::HeardHello`, `server_bundle_confirms` |
| `Refused`, `Late` | `GatewayCore::LoseServer`, when the port refuses and after `SERVER_BUNDLE_LOST_SECONDS` |
| `Answer`, and `Hear` for the server | the game server's end. It answers each hello once a tick at most and never speaks first |

## What is checked

`MC_BundleHello_code.cfg` (hellos take up to a unit of time and overtake each other) and `_code_instant.cfg` (they do not):

- `OnlyToReaders`: bundles go only to an end that reads them, or did until so lately that it has not been missed yet.
- `HeardUs`: an end is confirmed only by a hello that carries this very run, in this version. So what we send arrives there and is understood.
- `NoneUnset`: an end without the port sends none.

Reversed: confirmed by any hello (`MC_BundleHello_any_HeardUs.cfg`), and never given up (`_never_OnlyToReaders.cfg`).

## Bound to the code

`gateway/test/trace_bundle_hello.sh` has the gateway's end hear a server that says anything at any time (`gateway/test/bundle_hello_walk.cpp`). TLC follows it through `tla/BundleHelloTrace.tla` and compares, after each event, whether it sends bundles and whom it last heard. A build that never gives the server up is stopped three seconds after the last hello. The trace module takes `End = "server"` for the other end's own walk.

## Not modelled

How often the gateway asks, and what is in a bundle. `gateway/test/gateway_core_test.cpp` tests both.
