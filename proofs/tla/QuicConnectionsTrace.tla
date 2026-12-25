------------------------ MODULE QuicConnectionsTrace ------------------------
(***************************************************************************)
(* Holds a run of the code (gateway/test/quic_connections_walk.cpp) to       *)
(* QuicConnections: each event is a step of the model, and after the last  *)
(* step of each call every flag, list and count of the code is the         *)
(* model's. A run that differs stops the check at the event that does.     *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, QuicConnectionsTraceData

CONSTANTS Places, MaxHandshakes, MaxMade, NameRule, CloseRule, TellRule

VARIABLES used, handshake, opened, counted, forgotten, generation, free, active, handshakes, sessions, closing, draining,
          made, who, names, knows, wrong, cursor

M == INSTANCE QuicConnections

traceVars == <<used, handshake, opened, counted, forgotten, generation, free, active, handshakes, sessions, closing, draining,
               made, who, names, knows, wrong, cursor>>

Flags(s) == IF used[s] THEN <<M!B(handshake[s]), M!B(opened[s]), M!B(counted[s]), M!B(forgotten[s])>> ELSE <<>>

Matches(e) ==
    /\ [i \in 1 .. Places |-> Flags(i - 1)] = e.places /\ [i \in 1 .. Places |-> generation[i - 1]] = e.generation
    /\ free = e.free /\ active = e.active
    /\ handshakes = e.handshakes /\ sessions = e.sessions /\ closing = e.closing

Init == M!Init /\ cursor = 1 /\ Trace[1].op = "init" /\ Matches(Trace[1])

Step(e) ==
    \/ e.op = "accept" /\ M!Accept(e.yes)
    \/ e.op = "shaken" /\ M!Shaken(e.place)
    \/ e.op = "open" /\ M!Open(e.place)
    \/ e.op = "close" /\ \E n \in names : n.connection = e.connection /\ M!Close(n)
    \/ e.op = "end" /\ M!End(e.place)
    \/ e.op = "drain" /\ M!Drain

Next ==
    \/ /\ cursor < Len(Trace)
       /\ \E e \in {Trace[cursor + 1]} : Step(e) /\ (e.last => Matches(e)')       \* bound, so that the prime is not the cursor's too
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

OneEach == M!OneEach
Counts == M!Counts
NamesHold == M!NamesHold
KnowsAll == M!KnowsAll
ToldOnce == M!ToldOnce
OpenIsLive == M!OpenIsLive

=============================================================================
