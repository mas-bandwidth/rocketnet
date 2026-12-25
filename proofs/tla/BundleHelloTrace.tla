-------------------------- MODULE BundleHelloTrace --------------------------
(***************************************************************************)
(* Holds a run of one end of the hello to BundleHello. End says which: the *)
(* gateway's is gateway/test/bundle_hello_walk.cpp. The other end is whatever*)
(* the walk makes up, so a hello it hears is put on the wire first. Each   *)
(* event tells whether the end now sends bundles, and what it last heard.  *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, BundleHelloTraceData

CONSTANTS Lost, Flight, MaxTime, MaxRuns, MaxWire, ConfirmRule, LoseRule, End

VARIABLES clock, run, set, version, heard, confirmed, since, asked, wire, runs, reads, cursor

M == INSTANCE BundleHello

Rest == <<clock, run, set, version, heard, confirmed, since, asked, runs, reads>>
traceVars == <<Rest, wire, cursor>>

Init == M!Init /\ cursor = 1 /\ Trace[1].op = "init"

\* the other end said it, whoever that is
Put(e) == [to |-> End, version |-> e.version, run |-> e.run, heard |-> e.heard, sent |-> clock]

Step(e) ==
    \/ e.op = "start" /\ M!Start(End, TRUE, M!Ours)
    \/ e.op = "put" /\ wire' = {Put(e)} /\ UNCHANGED Rest
    \/ e.op = "hear" /\ \E m \in wire : M!Hear(m)
    \/ e.op = "refused" /\ IF confirmed["gateway"] THEN M!Refused ELSE UNCHANGED <<Rest, wire>>
    \/ e.op = "tick" /\ M!Tick

Matches(e) == confirmed[End] = e.sends /\ heard[End] = e.last /\ run[End] = e.own

Next ==
    \/ /\ cursor < Len(Trace)
       /\ \E e \in {Trace[cursor + 1]} : Step(e) /\ Matches(e)'
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

NoneUnset == M!NoneUnset

=============================================================================
