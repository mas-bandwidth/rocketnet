------------------------ MODULE GatewayPlacesTrace -------------------------
(***************************************************************************)
(* Holds a run of the code (gateway/test/gateway_places_walk.cpp: two      *)
(* cores and their one Admission) to GatewayPlaces: each event is a step   *)
(* of the model, and who plays, waits and is silent is the model's. A run  *)
(* that differs stops the check at the event that does.                    *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, GatewayPlacesTraceData

CONSTANTS Sessions, Cores, Addresses, Players, PerAddress, CountRule, CoreRule, RoomRule

VARIABLES state, core, from, silent, wishes, wronged, cursor

M == INSTANCE GatewayPlaces

traceVars == <<state, core, from, silent, wishes, wronged, cursor>>

Matches(e) == [s \in Sessions |-> state[s]] = e.state
MatchesNext(e) ==
    /\ [s \in Sessions |-> state'[s]] = e.state
    /\ \A s \in Sessions : state'[s] = "playing" => silent'[s] = e.silent[s]

Init == /\ M!Init /\ cursor = 1 /\ Trace[1].op = "init" /\ Matches(Trace[1])

Step(e) ==
    \/ e.op = "hello" /\ M!Hello(e.s, e.core, e.from)
    \/ e.op = "join" /\ M!Join(e.s, e.ok, e.gone)
    \/ e.op = "quiet" /\ M!Quiet(e.s)
    \/ e.op = "speak" /\ M!Speak(e.s)
    \/ e.op = "leave" /\ M!Leave(e.s)
    \/ e.op = "meet" /\ M!Meet(e.s)
    \* somebody else waits for a place on a full gateway, and any silent player may go for him
    \/ e.op = "room" /\ (M!Meet(e.s) \/ (silent[e.s] /\ M!Leave(e.s)))
    \* time passes: Forget, for every wish
    \/ e.op = "tick" /\ wishes' = {} /\ UNCHANGED <<state, core, from, silent, wronged>>

Next ==
    \/ /\ cursor < Len(Trace)
       /\ Step(Trace[cursor + 1])
       /\ MatchesNext(Trace[cursor + 1])
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

TypeOK == M!TypeOK
AddressHolds == M!AddressHolds
PlacesHold == M!PlacesHold
OnlyItsOwn == M!OnlyItsOwn

=============================================================================
