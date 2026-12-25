-------------------------- MODULE GatewayWaysTrace --------------------------
(***************************************************************************)
(* Holds a run of the code (TestWaysWalk, gateway/door/                    *)
(* ways_test.go) to GatewayWays: each event is a step of the model, and    *)
(* the ways open, the place held and the answer to a request are the       *)
(* model's. "new" begins with another admission. A run that differs stops  *)
(* the check at the event that does.                                       *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, GatewayWaysTraceData

CONSTANTS Ways, ChoiceRule, LateRule

VARIABLES asked, requests, packets, way, taken, place, game, answered, robbed, cursor

M == INSTANCE GatewayWays

traceVars == <<asked, requests, packets, way, taken, place, game, answered, robbed, cursor>>

Matches(e) ==
    /\ \A w \in Ways : (way'[w] = "open") = (\E i \in 1 .. Len(e.open) : e.open[i] = w)
    /\ place' = e.place /\ taken' = e.taken

New ==
    /\ asked' = {} /\ requests' = {} /\ packets' = {}
    /\ way' = [w \in Ways |-> "unseen"] /\ taken' = FALSE /\ place' = 0
    /\ game' = M!None /\ answered' = FALSE /\ robbed' = FALSE

Init == M!Init /\ cursor = 0

Step(e) ==
    \/ e.op = "new" /\ New
    \/ e.op = "ask" /\ M!Ask(e.way)
    \/ e.op = "say" /\ M!Say(e.way)
    \/ e.op = "arrive" /\ M!Arrive(e.way, e.ok)
    \/ e.op = "packet" /\ M!Packet(e.way)
    \/ e.op = "answer" /\ M!Answer(e.way)
    \/ e.op = "end" /\ M!End(e.way)

Next ==
    \/ /\ cursor < Len(Trace)
       /\ Step(Trace[cursor + 1])
       /\ Matches(Trace[cursor + 1])
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

TypeOK == M!TypeOK
PlayerStays == M!PlayerStays
OneWay == M!OneWay
OnePlace == M!OnePlace

=============================================================================
