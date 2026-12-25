--------------------------- MODULE GatewayPlaces ---------------------------
(***************************************************************************)
(* Who has a place on WebTransport, over all cores of the gateway, and how *)
(* many one address may have (gateway/core/gateway_core.cpp: Hello, Join,  *)
(* EndOne, Sweep; gateway/core/admission.cpp: TakePlace, WantNeighbour,    *)
(* MeetNeighbour). See proofs/tla/README-GatewayPlaces.md.                 *)
(*                                                                         *)
(* A client chooses his core and may say nothing for as long as he likes.  *)
(* An address with all its places makes room for the next only by itself:  *)
(* a silent player of its own goes, on the core that is asked at once, on  *)
(* another at its next sweep.                                              *)
(*                                                                         *)
(* CountRule, the players of an address that count:                        *)
(*   "all"      every one (the code)                                       *)
(*   "heard"    those who are not silent                                   *)
(* CoreRule:                                                               *)
(*   "together" those on every core (the code)                             *)
(*   "each"     those on the core that is asked                            *)
(* RoomRule, who goes when the address is full:                            *)
(*   "own"      a silent player of that address (the code)                 *)
(*   "any"      any silent player                                          *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS Sessions, Cores, Addresses, Players, PerAddress, CountRule, CoreRule, RoomRule

ASSUME CountRule \in {"all", "heard"} /\ CoreRule \in {"together", "each"} /\ RoomRule \in {"own", "any"}
ASSUME Players >= 1 /\ PerAddress >= 1

None == "none"
ASSUME None \notin Addresses

VARIABLES
    state,          \* of each session: "new", "hello", "playing" or "gone"
    core, from,     \* where it is and whence it came, None before it says hello
    silent,         \* it gives way
    wishes,         \* addresses that wait for one of their own to go
    wronged         \* ghost: somebody went for a stranger whose address was full

vars == <<state, core, from, silent, wishes, wronged>>

Init ==
    /\ state = [s \in Sessions |-> "new"] /\ core = [s \in Sessions |-> None] /\ from = [s \in Sessions |-> None]
    /\ silent = [s \in Sessions |-> FALSE] /\ wishes = {} /\ wronged = FALSE

Playing == {s \in Sessions : state[s] = "playing"}
Of(a) == {s \in Playing : from[s] = a}

Counted(a, c) == {s \in Of(a) : (CountRule = "all" \/ ~silent[s]) /\ (CoreRule = "together" \/ core[s] = c)}

Hello(s, c, a) ==
    /\ state[s] = "new"
    /\ state' = [state EXCEPT ![s] = "hello"]
    /\ core' = [core EXCEPT ![s] = c] /\ from' = [from EXCEPT ![s] = a]
    /\ UNCHANGED <<silent, wishes, wronged>>

\* A join and what it answers. gone is the one who makes room, or s itself for nobody. A full address asks its own; a full
\* gateway asks anybody on this core
Join(s, ok, gone) ==
    /\ state[s] = "hello"
    /\ LET a == from[s]
           full == Cardinality(Counted(a, core[s])) >= PerAddress
           yields == {p \in Playing : core[p] = core[s] /\ silent[p] /\ (full /\ RoomRule = "own" => from[p] = a)}
           need == full \/ Cardinality(Playing) >= Players
       IN
       /\ ok = (~need \/ yields # {})
       /\ gone \in IF need /\ yields # {} THEN yields ELSE {s}
       /\ state' = IF ok THEN [state EXCEPT ![gone] = "gone", ![s] = "playing"] ELSE state
       /\ wishes' = IF ~ok /\ full THEN wishes \cup {a} ELSE wishes
       /\ wronged' = (wronged \/ (ok /\ full /\ gone # s /\ from[gone] # a))
    /\ UNCHANGED <<core, from, silent>>

Quiet(s) == state[s] = "playing" /\ ~silent[s] /\ silent' = [silent EXCEPT ![s] = TRUE] /\ UNCHANGED <<state, core, from, wishes, wronged>>
Speak(s) == state[s] = "playing" /\ silent[s] /\ silent' = [silent EXCEPT ![s] = FALSE] /\ UNCHANGED <<state, core, from, wishes, wronged>>
Leave(s) == state[s] \in {"hello", "playing"} /\ state' = [state EXCEPT ![s] = "gone"] /\ UNCHANGED <<core, from, silent, wishes, wronged>>

\* a sweep of a core meets a wish of another
Meet(s) ==
    /\ state[s] = "playing" /\ silent[s] /\ from[s] \in wishes
    /\ state' = [state EXCEPT ![s] = "gone"] /\ wishes' = wishes \ {from[s]}
    /\ UNCHANGED <<core, from, silent, wronged>>

\* nobody asks any more
Forget(a) == a \in wishes /\ wishes' = wishes \ {a} /\ UNCHANGED <<state, core, from, silent, wronged>>

Next ==
    \/ \E s \in Sessions, c \in Cores, a \in Addresses : Hello(s, c, a)
    \/ \E s, gone \in Sessions, ok \in BOOLEAN : Join(s, ok, gone)
    \/ \E s \in Sessions : Quiet(s) \/ Speak(s) \/ Leave(s) \/ Meet(s)
    \/ \E a \in Addresses : Forget(a)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

TypeOK ==
    /\ state \in [Sessions -> {"new", "hello", "playing", "gone"}] /\ wishes \subseteq Addresses
    /\ core \in [Sessions -> Cores \cup {None}] /\ from \in [Sessions -> Addresses \cup {None}]

\* no address has more places than one may, whatever its players say and wherever they are
AddressHolds == \A a \in Addresses : Cardinality(Of(a)) <= PerAddress

PlacesHold == Cardinality(Playing) <= Players

\* a full address costs nobody else a place
OnlyItsOwn == ~wronged

\* reached: a full address with a wish, and a silent player of its own on another core than who waits
WitnessNeverAcross ==
    ~(\E s, p \in Sessions : state[s] = "hello" /\ from[s] \in wishes /\ p \in Of(from[s]) /\ silent[p] /\ core[p] # core[s])

=============================================================================
