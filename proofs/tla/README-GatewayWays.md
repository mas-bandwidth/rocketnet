# GatewayWays

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`proofs/tla/GatewayWays.tla` models the ways one admission has through the door (`gateway/door/places.go`): many WebSockets, or one. The page tries one after another, and the network delivers what it was sent at any later time and in any order.

The game takes a connect token from one socket and refuses it from every other (`rocketnet_used_token_history_check`). So it can have the player on one way only, and its first packet of a type that only a player is sent tells the door which.

| `proofs/tla/GatewayWays.tla` | Code |
| --- | --- |
| `Ask`, `Say` | the page |
| `Arrive` | `join`: one more lane of a way that is open, or a new way. `openLocked` refuses an admission whose player the game has taken |
| `Packet` | the first packet of a way, relayed to the game, which binds the token |
| `Answer` | `heard` and `taken`: the other ways end |
| `End` | `drop` and `leave` |
| `taken`, `place` | `admission.taken`, and `len(g.slots)` for this admission |

## What is checked

`MC_GatewayWays_code.cfg`, both ways, every order:

- `PlayerStays`: nothing that comes late ends the way the game has its player on.
- `OneWay`: once the game has taken him, his is the only way. A late request holds nothing.
- `OnePlace`: an admission has one place, however many of its ways are open, and none when it has none.
- `StaysClosed`: a way that has closed is not opened again by a lane that was on its way.

Reversed: the request that comes last decides (`MC_GatewayWays_request_PlayerStays.cfg`; then a player is ended by a request that his page has given up on), the way whose first packet comes last decides (`_packet_PlayerStays.cfg`), a late request is let in (`_late_OneWay.cfg`), a lane opens its closed way again (`_again_StaysClosed.cfg`; the fuzz target found an early version of the code doing that).

## Bound to the code

`gateway/test/trace_gateway_ways.sh` has TLC follow a walk of the code (`TestWaysWalk`) through `proofs/tla/GatewayWaysTrace.tla`, comparing the ways open, the place and the answer to each request. A build that lets a late request in, and one that opens a closed way again, are stopped at the first one. `FuzzAdmission` (`gateway/door/fuzz_test.go`) has four browsers do the same at once, with the lock and the lanes.

## Not modelled

WebTransport, which another program carries (`rocketnet_gateway_core`) with places of its own: an admission is good for one session there (`proofs/tla/README-GatewaySessions.md`), and neither program ends the other's. How long the game may take to answer, and which lanes of a way are open.
