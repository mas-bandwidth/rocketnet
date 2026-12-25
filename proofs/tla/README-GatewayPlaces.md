# GatewayPlaces

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`proofs/tla/GatewayPlaces.tla` models who has a place on WebTransport, over all cores of the gateway, and how many one address may have (`gateway/core/gateway_core.cpp`, `gateway/core/admission.cpp`).

A client may have many grants, chooses his core, and may say nothing for as long as he likes. So silent players count, and they count over all cores. A school whose network failed comes back from one address all the same: at an address with all its places a silent player of its own makes room, at once on the core that is asked, at the next sweep on another.

| `proofs/tla/GatewayPlaces.tla` | Code |
| --- | --- |
| `Hello`, `Leave` | `Hello`; `Gone`, and every end that is not for somebody else's sake |
| `Join` | `Join` with `TakePlace`: a place, or a wish, or the end of one who gives way |
| `Quiet`, `Speak` | `GivesWay`, by time |
| `Meet` | `Sweep`: `NeighboursWanted`, `MeetNeighbour` |
| `Forget` | a wish older than `ADMISSION_WISH_TIME` |

## What is checked

`MC_GatewayPlaces_code.cfg`, four sessions on two cores from two addresses, every order:

- `AddressHolds`: no address has more places than one may, whatever its players say and wherever they are.
- `PlacesHold`: nor has the gateway.
- `OnlyItsOwn`: nobody loses his place to somebody whose address is full, but a neighbour.

Reversed: silent players do not count (`MC_GatewayPlaces_heard_AddressHolds.cfg`), each core counts its own (`_each_AddressHolds.cfg`), any silent player goes for a full address (`_any_OnlyItsOwn.cfg`). `_code_WitnessNeverAcross.cfg` reaches a wish that only another core can meet.

## Bound to the code

`gateway/test/trace_gateway_places.sh` has TLC follow four walks of two cores and their one `Admission` (`gateway/test/gateway_places_walk.cpp`) through `proofs/tla/GatewayPlacesTrace.tla`, comparing who plays, waits and is silent after each event. A build whose addresses have no limit and one that ends anybody for a full address are stopped at the first event they differ in.

## Not modelled

Who of several goes first, how long is silent, and the game's part in it (`GivesWay`): the walk sets them. Unjoined connections, which only have limits. The door, whose players on WebSockets are counted apart. `gateway/test/gateway_core_test.cpp` and `gateway/door/game_sockets_test.go` test those.
