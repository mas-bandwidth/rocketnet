------------------------------- MODULE WaysTrace -------------------------------
(***************************************************************************)
(* Holds gateway/web/choice.mjs to proofs/tla/Ways.tla.  gateway/web/ways-walk.mjs      *)
(* drives it through many joins, each beginning with "start".  Every other *)
(* record is an action of the model and must leave it where the code was.  *)
(***************************************************************************)
EXTENDS Integers, Sequences, WaysTraceData

CONSTANTS Way, Base, Window, Penalty, Trips, Mute, AtOnce, Better, Ends, Next1

VARIABLES barren, st, cost, over, joined, lost, looked, open, cursor

M == INSTANCE Ways
traceVars == << barren, st, cost, over, joined, lost, looked, open, cursor >>

Order == << "webtransport", "websocket" >>
TraceBase == [ w \in Way |-> IF w = "webtransport" THEN 0 ELSE 5000 ]
TraceWindow == [ w \in Way |-> 1 ]
Place(w) == CHOOSE i \in 1..Len(Order) : Order[i] = w

Fresh(rec) ==
    /\ barren' = rec.barren /\ st' = [ w \in Way |-> "asked" ] /\ cost' = [ w \in Way |-> 0 ] /\ over' = 0
    /\ joined' = "none" /\ lost' = FALSE /\ looked' = FALSE /\ open' = [ asked |-> {}, over |-> 0 ]

\* the end of a window has no record of its own: the next look past it carries it
LookAt(n) ==
    /\ joined = "none" /\ ~lost
    /\ LET a    == M!Is("answered")
           rest == M!Is("asked")
           may  == { w \in a : n >= Window[w] \/ rest = {} \/ \A v \in rest : M!Least(v) > M!Least(w) }
       IN  /\ joined' = IF may = {} THEN "none" ELSE M!Best(may)
           /\ lost' = (a = {} /\ rest \subseteq Mute)
           /\ open' = IF may # {} THEN [ asked |-> rest, over |-> n ] ELSE open
    /\ over' = n /\ looked' = TRUE /\ UNCHANGED << barren, st, cost >>

Step(rec) ==
    /\ CASE rec.op = "start"    -> Fresh(rec)
         [] rec.op = "answered" -> M!Answered(rec.way, rec.cost)
         [] rec.op = "failed"   -> M!Failed(rec.way)
         [] rec.op = "look"     -> IF rec.over = over THEN M!Look ELSE rec.over > over /\ LookAt(rec.over)
         [] OTHER -> FALSE
    /\ \A w \in Way : st'[w] = rec.st[Place(w)]
    /\ joined' = rec.joined /\ lost' = rec.lost

Init == M!Init /\ barren = "none" /\ cursor = 0
Next ==
    IF cursor < Len(Trace) THEN Step(Trace[cursor + 1]) /\ cursor' = cursor + 1
    ELSE UNCHANGED traceVars
Spec == Init /\ [][Next]_traceVars

JoinedAnswered == M!JoinedAnswered
BestJoined     == M!BestJoined
BetterFirst    == M!BetterFirst
NeverHeldUp    == M!NeverHeldUp
WindowIsAll    == M!WindowIsAll
LostMeansNone  == M!LostMeansNone
NoneMeansLost  == M!NoneMeansLost
=============================================================================
