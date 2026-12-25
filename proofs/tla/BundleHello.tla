---------------------------- MODULE BundleHello ----------------------------
(***************************************************************************)
(* The hello between one core of the browser gateway and the game server   *)
(* (gateway/core/server_bundle.h): when each may send bundles, many players'       *)
(* packets in one datagram, which the other can only read if its own       *)
(* bundle port is set. See proofs/tla/README-BundleHello.md.                      *)
(*                                                                         *)
(* Each end is down, or up in a run of its own, with the port set or not,  *)
(* in a version. The gateway asks, the server only answers. Either may     *)
(* stop and start at any time, as something else. A hello may be lost, and *)
(* arrives within Flight of being sent, in any order.                      *)
(*                                                                         *)
(* ConfirmRule: "run"   confirmed by a hello that carries our run (code)   *)
(*              "any"   by any hello of this version                       *)
(* LoseRule:    "time"  lost after Lost without one (code)                 *)
(*              "never" kept until another says otherwise                  *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS
    Lost, Flight,
    MaxTime, MaxRuns,
    MaxWire,        \* hellos on their way at once
    ConfirmRule, LoseRule

ASSUME ConfirmRule \in {"run", "any"} /\ LoseRule \in {"time", "never"} /\ Lost > 0 /\ Flight >= 0

Ends == {"gateway", "server"}
Other(e) == IF e = "gateway" THEN "server" ELSE "gateway"
Ours == 1       \* the version. Another build may speak 2

VARIABLES
    clock,
    run,        \* of each end, 0 while it is down
    set,        \* its bundle port is set
    version,
    heard,      \* the run it last heard, 0 for none
    confirmed,  \* it sends bundles
    since,      \* when a hello last confirmed the other
    asked,      \* the server has a hello to answer
    wire,       \* hellos on their way: [to, version, run, heard, sent]
    runs,       \* ghost: so far
    reads       \* ghost: when each end last was one that reads the other's bundles, -1 for never

vars == <<clock, run, set, version, heard, confirmed, since, asked, wire, runs, reads>>

Init ==
    /\ clock = 0 /\ run = [e \in Ends |-> 0] /\ set = [e \in Ends |-> FALSE] /\ version = [e \in Ends |-> Ours]
    /\ heard = [e \in Ends |-> 0] /\ confirmed = [e \in Ends |-> FALSE] /\ since = [e \in Ends |-> 0]
    /\ asked = FALSE /\ wire = {} /\ runs = 0 /\ reads = [e \in Ends |-> -1]

Reading(e) == run[e] # 0 /\ set[e]

\* an end stops, and starts as anything. What it knew is gone
Stop(e) ==
    /\ run[e] # 0
    /\ run' = [run EXCEPT ![e] = 0] /\ set' = [set EXCEPT ![e] = FALSE] /\ heard' = [heard EXCEPT ![e] = 0]
    /\ confirmed' = [confirmed EXCEPT ![e] = FALSE] /\ version' = [version EXCEPT ![e] = Ours] /\ since' = [since EXCEPT ![e] = 0]
    /\ asked' = (asked /\ e # "server")
    /\ reads' = IF set[e] THEN [reads EXCEPT ![e] = clock] ELSE reads
    /\ UNCHANGED <<clock, wire, runs>>

Start(e, port, v) ==
    /\ run[e] = 0 /\ runs < MaxRuns
    /\ runs' = runs + 1 /\ run' = [run EXCEPT ![e] = runs + 1]
    /\ set' = [set EXCEPT ![e] = port] /\ version' = [version EXCEPT ![e] = v]
    /\ UNCHANGED <<clock, heard, confirmed, since, asked, wire, reads>>

Hello(e) == [to |-> Other(e), version |-> version[e], run |-> run[e], heard |-> heard[e], sent |-> clock]

\* GatewayCore::SayHello
Ask ==
    /\ Reading("gateway") /\ Cardinality(wire) < MaxWire
    /\ wire' = wire \cup {Hello("gateway")}
    /\ UNCHANGED <<clock, run, set, version, heard, confirmed, since, asked, runs, reads>>

Answer ==
    /\ Reading("server") /\ asked /\ Cardinality(wire) < MaxWire
    /\ wire' = wire \cup {Hello("server")} /\ asked' = FALSE
    /\ UNCHANGED <<clock, run, set, version, heard, confirmed, since, runs, reads>>

Confirms(e, m) == m.version = version[e] /\ (ConfirmRule = "any" \/ m.heard = run[e])

\* GatewayCore::HeardHello, and the server's. An end without the port, or that is down, reads nothing
Hear(m) ==
    LET e == m.to IN
    /\ Reading(e)
    /\ wire' = wire \ {m}
    /\ heard' = [heard EXCEPT ![e] = m.run]
    /\ confirmed' = [confirmed EXCEPT ![e] = Confirms(e, m)]
    /\ since' = [since EXCEPT ![e] = IF Confirms(e, m) THEN clock ELSE @]
    /\ asked' = (asked \/ e = "server")
    /\ UNCHANGED <<clock, run, set, version, runs, reads>>

Drop(m) ==
    /\ wire' = wire \ {m}
    /\ UNCHANGED <<clock, run, set, version, heard, confirmed, since, asked, runs, reads>>

\* GatewayCore::LoseServer when the port refuses: nobody is there
Refused ==
    /\ confirmed["gateway"] /\ run["server"] = 0
    /\ confirmed' = [confirmed EXCEPT !["gateway"] = FALSE]
    /\ UNCHANGED <<clock, run, set, version, heard, since, asked, wire, runs, reads>>

Late(e, at) == LoseRule = "time" /\ confirmed[e] /\ at - since[e] >= Lost

Tick ==
    /\ clock < MaxTime
    /\ \A m \in wire : clock + 1 - m.sent <= Flight        \* it has arrived by then, or is lost
    /\ clock' = clock + 1
    /\ confirmed' = [e \in Ends |-> confirmed[e] /\ ~Late(e, clock + 1)]
    /\ reads' = [e \in Ends |-> IF Reading(e) THEN clock + 1 ELSE reads[e]]
    /\ UNCHANGED <<run, set, version, heard, since, asked, wire, runs>>

Next ==
    \/ Ask \/ Answer \/ Refused \/ Tick
    \/ \E e \in Ends : Stop(e) \/ \E port \in BOOLEAN, v \in {Ours, Ours + 1} : Start(e, port, v)
    \/ \E m \in wire : Hear(m) \/ Drop(m)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

\* Bundles go only to an end that reads them, or did until so short a time ago: a restart without the port is noticed
\* within Lost, plus the time of a hello on its way
OnlyToReaders == \A e \in Ends : confirmed[e] => Reading(Other(e)) \/ (reads[Other(e)] >= 0 /\ clock - reads[Other(e)] < Lost + Flight)

\* an end without the port sends none
NoneUnset == \A e \in Ends : confirmed[e] => Reading(e)

\* An end is confirmed only by one that has read a hello of this very run, in this version: so what we send does arrive
\* there, and is understood
HeardUs == [][\A e \in Ends : (~confirmed[e] /\ confirmed'[e]) =>
                 \E m \in wire \ wire' : m.to = e /\ m.heard = run[e] /\ m.version = version[e]]_vars

\* reached: both ends at it, and again after a restart
WitnessNeverBoth == ~(confirmed["gateway"] /\ confirmed["server"])
WitnessNeverAgain == ~(confirmed["gateway"] /\ confirmed["server"] /\ runs > 2)

=============================================================================
