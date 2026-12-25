# Ways

RocketNet. Copyright 2026 Más Bandwidth LLC. Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.

`tla/Ways.tla` models which way a browser joins the game. The page probes WebTransport and WebSockets together while its admission is on the way, and joins once, on the best.

| TLA+ | Code |
| --- | --- |
| `Answered`, `Failed`, `Look` | `Choice.answered`, `failed`, `decide` (`gateway/web/choice.mjs`) |
| `Base`, `Penalty` | `COST`, `NOTHING_CAME` |
| `Window`, `WindowEnds` | `WINDOW`: a way is settled for only past its own window. That one is over is a fact about time, which the world may change at will |
| `barren` | the way that joined the time before and brought no picture (`gateway/web/ways.mjs`, `nothingCame`) |

## What the machine checks

- `NeverHeldUp`: once WebTransport has answered the page joins. It never waits for a lesser way (`MC_Ways_waits_NeverHeldUp.cfg`).
- `BetterFirst`: before its window ends no lesser way is joined while a better one may yet answer (`MC_Ways_first_BetterFirst.cfg`).
- `WindowIsAll`: past the last window whoever has answered carries the join. Blocked UDP costs up to three seconds when the WebSocket probe answers (`MC_Ways_forever_WindowIsAll.cfg`). `SomeWayJoins` is the same as a liveness property.
- `BestJoined`, `JoinedAnswered`: the way joined had answered, and nothing that had answered and could be settled for cost less. A join that fails goes to the next (`MC_Ways_stuck_JoinedAnswered.cfg`).
- `LostMeansNone`, `NoneMeansLost`: it gives up when every way has refused, or all but WebTransport, whose silence may last for ever. `ways.mjs` then opens each with its pass, the next when the one before has failed or hung (`firstOpen`): a gateway that echoes nothing can still carry a game. Pending probes also give way to direct attempts while the admission is still fresh. A failed join can retry. The page reports SIGNAL LOST during setup only when the browser lacks both WebTransport and WebSocket.

Abstract: a round trip is a small number. What a way does to the packets on it is measured, not modelled (`gateway/README.md`).

## Trace

`gateway/web/ways-walk.mjs` drives the real `Choice` through 450 joins: ways that answer, are refused or are never heard of, admissions that come early and late, joins that fail. `tla/WaysTrace.tla` compares every way's state, the way joined and whether it gave up. `gateway/test/trace_ways.sh` (CI job `tlc-trace-ways`) accepts it and rejects four mutants: `waits`, `first`, `forever`, `stuck`.
