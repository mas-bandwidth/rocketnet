# GatewaySessions

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`proofs/tla/GatewaySessions.tla` models the sessions of one gateway core (`gateway/core/gateway_core.h`): who is in which slot, seat and socket, and what a late word from the QUIC library or the game server can still reach.

| `proofs/tla/GatewaySessions.tla` | Code |
| --- | --- |
| `Hello`, `Join`, `End`, `Drain` | the functions of the same name in `gateway/core/gateway_core.cpp`. `End` is reached from `Gone`, `Close`, `Sweep`, and `TakePlace`, when somebody gives way to one who joins |
| `Good` | `Find`: a session's number is its slot and its generation |
| `freeSlots`, `freeSeats` | `m_freeSlots`, `m_freeSeats`: stacks |
| `resting`, `first`, `count`, `Rest` | `m_resting`, `m_firstResting`, `m_numResting`, `GatewayConfig.socket_rest` |
| `spent` | `Admission::Admit`. `Join` asks `Check` first and spends the grant only when there is room |
| `Memory` | how long the game server remembers a silent client: `CONNECTION_TIMEOUT_SECONDS`, 10 s. The rest is 12 s |

## What is checked

`MC_GatewaySessions_code3.cfg` (2 seats, 1 hello, 3 sockets) and `_code4.cfg` (3 seats, 4 sockets):

- `OneEach`: every slot, seat and socket is in one place.
- `NumbersHold`: a number finds the session it was given for, or nobody.
- `NoStray`: nothing the server may still send one player finds another in its socket.
- `SpentOnce`: a grant lets in one player.
- `RestInOrder`: the first socket in the ring is the longest rested, so it is the only one to look at.
- `NoJoinInDrain`: nobody joins once the drain has begun.

Reversed: numbers without a generation (`MC_GatewaySessions_slot_NumbersHold.cfg`), sockets used again at once (`_norest_NoStray.cfg`), grants that are not spent (`_keep_SpentOnce.cfg`).

## Bound to the code

`gateway/test/trace_gateway_sessions.sh` has TLC follow walks of the code (`gateway/test/gateway_sessions_walk.cpp`) through `proofs/tla/GatewaySessionsTrace.tla`, comparing every slot, seat, socket, stack and ring place after each event. One join in three, once somebody plays, comes with the grant he plays on: a request that his browser gave up on and the network delivers later. It is refused, and the walk names a session ended by it with an event that the model does not have. A build without the rest is stopped at the first player who leaves, and fails the unit test.

## Not modelled

When a session ends for its silence or its age, joins refused while a core is dropping what it has for players, who is the quietest when several may give way, and the grant's deadline. How many places an address has over all cores, and that a full one costs nobody else his, is `proofs/tla/README-GatewayPlaces.md`. `gateway/test/gateway_core_test.cpp` and `gateway/test/admission_test.cpp` test them. The relay holds no state, so it has no model.
