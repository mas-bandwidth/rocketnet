------------------------ MODULE GatewaySessionsTrace ------------------------
(***************************************************************************)
(* Holds a run of the code (gateway/test/gateway_sessions_walk.cpp) to       *)
(* GatewaySessions: each event is a step of the model, and every slot,     *)
(* seat, socket, stack and ring place the code reports is the model's. A   *)
(* run that differs stops the check at the event that does.                *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, GatewaySessionsTraceData

CONSTANTS Players, Hellos, Sockets, Grants, Rest, Memory, MaxTime, MaxSessions, NumberRule, RestRule, SpendRule

VARIABLES clock, state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent, draining,
          sessions, who, numbers, admitted, server, cursor

M == INSTANCE GatewaySessions

traceVars == <<clock, state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent, draining,
               sessions, who, numbers, admitted, server, cursor>>

N == Players + Hellos

Matches(e) ==
    /\ [i \in 1 .. N |-> state[i - 1]] = e.state /\ [i \in 1 .. N |-> generation[i - 1]] = e.generation
    /\ [i \in 1 .. N |-> seat[i - 1]] = e.seat /\ [i \in 1 .. N |-> socket[i - 1]] = e.socket
    /\ freeSlots = e.freeSlots /\ freeSeats = e.freeSeats
    /\ first = e.first /\ count = e.count
    /\ [i \in 1 .. count |-> resting[(first + i - 1) % Sockets].socket] = e.resting
    /\ [i \in 1 .. count |-> resting[(first + i - 1) % Sockets].until] = e.until

MatchesNext(e) ==
    /\ [i \in 1 .. N |-> state'[i - 1]] = e.state /\ [i \in 1 .. N |-> generation'[i - 1]] = e.generation
    /\ [i \in 1 .. N |-> seat'[i - 1]] = e.seat /\ [i \in 1 .. N |-> socket'[i - 1]] = e.socket
    /\ freeSlots' = e.freeSlots /\ freeSeats' = e.freeSeats
    /\ first' = e.first /\ count' = e.count
    /\ [i \in 1 .. count' |-> resting'[(first' + i - 1) % Sockets].socket] = e.resting
    /\ [i \in 1 .. count' |-> resting'[(first' + i - 1) % Sockets].until] = e.until

Init == /\ M!Init /\ cursor = 1 /\ Trace[1].op = "init" /\ Matches(Trace[1])

\* a join with a number that finds nobody, or somebody who plays, changes nothing
Refused(e) ==
    /\ e.status = 403
    /\ \A n \in numbers : n.session = e.session => ~(M!Good(n) /\ state[n.slot] = "hello")
    /\ UNCHANGED <<clock, state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent, draining,
                   sessions, who, numbers, admitted, server>>

Step(e) ==
    \/ e.op = "hello" /\ M!Hello
    \/ e.op = "join" /\ \E n \in numbers : n.session = e.session /\ M!Join(n, e.grant, e.status)
    \/ e.op = "join" /\ Refused(e)
    \/ e.op = "end" /\ M!End(e.slot)
    \/ e.op = "tick" /\ M!Tick(e.d)
    \/ e.op = "drain" /\ M!Drain

Next ==
    \/ /\ cursor < Len(Trace)
       /\ Step(Trace[cursor + 1])
       /\ MatchesNext(Trace[cursor + 1])
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

TypeOK == M!TypeOK
OneEach == M!OneEach
NumbersHold == M!NumbersHold
NoStray == M!NoStray
SpentOnce == M!SpentOnce
RestInOrder == M!RestInOrder

=============================================================================
