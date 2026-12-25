# QuicConnections

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`proofs/tla/QuicConnections.tla` models the connections of one core's QUIC server (`gateway/core/quic_server.cpp`): which place holds one, what its flags say, what is counted, and what the layer above (`gateway/core/gateway_core.h`, through `QuicLibrary`) is told. `proofs/tla/GatewaySessions.tla` is that layer's own model.

| `proofs/tla/QuicConnections.tla` | Code in `gateway/core/quic_server.cpp` |
| --- | --- |
| `Accept` | `accept_connection`, to the answer of `events.begin` |
| `Shaken`, `Open` | `advance`: the handshake is over, and `events.open` said 200 |
| `Close` | `quic_server_close`, at any time, from inside a call too, with a name of any age |
| `End` | `end` and `free_connection`, from a client's goodbye, an error, silence, a deadline, or after a `Close` |
| `Good` | the place and generation a session's name is made of |
| `free`, `active` | `freeList`, a stack, and `activeList`, whose last takes the place of one that ends |

## What is checked

`MC_QuicConnections_code2.cfg` (2 places, 7 connections) and `_code3.cfg` (3 places, 6 connections):

- `OneEach`: every place is free or in use, once.
- `Counts`: handshakes, sessions and closing connections are counted right, so the limits hold.
- `NamesHold`: a name finds the connection it was given for, or nobody.
- `KnowsAll`, `ToldOnce`: the layer above knows every connection it has not closed, hears each end once, and none that it caused.
- `OpenIsLive`: only a connection with an open session is sent to.

Reversed: names without a generation (`MC_QuicConnections_place_NamesHold.cfg`), a second close that counts again (`_again_Counts.cfg`), every end told (`_always_ToldOnce.cfg`).

## Bound to the code

`gateway/test/trace_quic_connections.sh` runs real clients against the real server (`gateway/test/quic_connections_walk.cpp`): handshakes, goodbyes, silence, refusals, closes from inside and with old names. TLC follows each walk through `proofs/tla/QuicConnectionsTrace.tla` and compares every flag, generation, list and count after each call. A build that counts a second close, which the code did until this model was written, is stopped at its first miscount.

## Not modelled

The QUIC protocol, which is ngtcp2's, the table of connection ids, whether a new client must prove its address, how fast handshakes may come, and when silence ends a connection. `gateway/test/quic_server_test.cpp` tests them.
