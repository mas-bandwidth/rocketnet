--------------------------------- MODULE Ways ---------------------------------
(***************************************************************************)
(* Which way a browser joins the game: gateway/web/choice.mjs.  The page asks *)
(* WebTransport and WebSockets together and joins   *)
(* once, on the best, when its admission is here.                          *)
(*                                                                         *)
(* Look is Choice.decide.  The page looks after every answer, every        *)
(* failure and when the window ends, but only once it holds its admission: *)
(* answers that come before that cost nothing.  Time is one fact: how many *)
(* of the windows are over.  A way is settled for only past its own.       *)
(*                                                                         *)
(* Reversed witnesses (each flag FALSE is a bug class):                    *)
(*   AtOnce    the best way waits for the lesser ones                      *)
(*   Better    a lesser way is taken while a better one may yet answer     *)
(*   Ends      a way that never answers holds up the join for ever         *)
(*   Next      a join that fails leaves the page with no way               *)
(***************************************************************************)
EXTENDS Integers

CONSTANTS
    Way,
    Base,           \* choice.mjs COST: what a way costs on a round trip of nothing
    Penalty,        \* NOTHING_CAME: it joined the time before and brought no picture
    Trips,          \* round trips explored
    Window,         \* choice.mjs WINDOW: 1 once the probe window has elapsed
    Mute,           \* datagrams: a network that blocks them says nothing
    AtOnce, Better, Ends, Next1

None == "none"

VARIABLES
    barren,         \* the way that brought no picture the time before, or None
    st, cost, over,
    joined, lost,
    looked,         \* ghost: the page has looked since the last thing that happened
    open            \* ghost: the ways still asked when it chose, and whether the window was over

vars == << barren, st, cost, over, joined, lost, looked, open >>

Is(s) == { w \in Way : st[w] = s }
Least(w) == Base[w] + (IF w = barren THEN Penalty ELSE 0)
\* the best of S.  Equal ones go to the lower base, as the page's order of ways does
Best(S) == CHOOSE w \in S : \A v \in S : cost[w] < cost[v] \/ (cost[w] = cost[v] /\ Base[w] <= Base[v])

Init ==
    /\ barren \in Way \cup {None}
    /\ st = [ w \in Way |-> "asked" ] /\ cost = [ w \in Way |-> 0 ] /\ over = 0
    /\ joined = None /\ lost = FALSE /\ looked = FALSE /\ open = [ asked |-> {}, over |-> 0 ]

Answered(w, c) ==
    /\ st[w] = "asked" /\ st' = [ st EXCEPT ![w] = "answered" ] /\ cost' = [ cost EXCEPT ![w] = c ]
    /\ looked' = FALSE /\ UNCHANGED << barren, over, joined, lost, open >>
\* it did not open, or the join on it did not
Failed(w) ==
    /\ st[w] \in {"asked", "answered"} /\ st' = [ st EXCEPT ![w] = "failed" ]
    /\ joined' = IF joined = w /\ Next1 THEN None ELSE joined
    /\ looked' = FALSE /\ UNCHANGED << barren, cost, over, lost, open >>
WindowEnds ==
    /\ over < 1 /\ over' = over + 1 /\ looked' = FALSE
    /\ UNCHANGED << barren, st, cost, joined, lost, open >>
Look ==
    /\ joined = None /\ ~lost
    /\ LET a    == Is("answered")
           rest == Is("asked")
           free(w) == AtOnce /\ \A v \in rest : ~Better \/ Least(v) > Least(w)
           may  == { w \in a : (over >= Window[w] /\ Ends) \/ rest = {} \/ free(w) }
       IN  /\ joined' = IF may = {} THEN None ELSE Best(may)
           /\ lost' = (a = {} /\ rest \subseteq Mute)
           /\ open' = IF may # {} THEN [ asked |-> rest, over |-> over ] ELSE open
    /\ looked' = TRUE /\ UNCHANGED << barren, st, cost, over >>

Next ==
    \/ \E w \in Way, t \in Trips : Answered(w, Least(w) + t)
    \/ \E w \in Way : (st[w] = "asked" \/ joined = w) /\ Failed(w)
    \/ WindowEnds
    \/ Look

Spec == Init /\ [][Next]_vars
\* the clock runs and the page looks; nothing says that a way must ever answer
FairSpec == Spec /\ WF_vars(WindowEnds) /\ WF_vars(Look /\ ~looked)

-----------------------------------------------------------------------------
TypeOK ==
    /\ st \in [ Way -> {"asked", "answered", "failed"} ] /\ over \in 0..1 /\ lost \in BOOLEAN /\ looked \in BOOLEAN
    /\ joined \in Way \cup {None}

JoinedAnswered == joined # None => st[joined] = "answered"
\* the way joined was the best that had answered and may be settled for: one that answers later costs a new
\* game connection, and is left
BestJoined     == joined # None =>
                      \A w \in Is("answered") : cost[joined] <= cost[w] \/ w \in open.asked
                                               \/ (open.over < Window[w] /\ \E v \in open.asked : Least(v) <= Least(w))
\* while a better way may yet answer, only the end of its window makes the page settle for less
BetterFirst    == joined # None /\ open.over < Window[joined] => \A w \in open.asked : Least(w) > Least(joined)
\* the best way that there is never waits for a lesser one: a clean link joins as it always did
NeverHeldUp    == looked /\ joined = None => \A w \in Is("answered") :
                      w = barren \/ \E v \in Way \ {w} : Base[v] < Base[w]
\* past the last window whoever has answered carries the join
WindowIsAll    == looked /\ over = 1 /\ Is("answered") # {} => joined # None
\* it gives up only when every way has refused, but for the one that cannot say so
LostMeansNone  == lost => Way \ Is("failed") \subseteq Mute
NoneMeansLost  == looked /\ Is("failed") = Way => lost
\* some way answered and does not fail: the page plays
SomeWayJoins   == (Is("answered") # {}) ~> (joined # None \/ lost \/ Is("answered") = {})

\* reachability: each is an invariant a correct model must violate
WitnessNeverSettles == ~(joined # None /\ open.over > 0 /\ \E w \in open.asked : Least(w) < Least(joined))
WitnessNeverNext    == ~(joined # None /\ Is("failed") # {})
WitnessNeverSlow    == ~(joined # None /\ \E w \in Is("answered") : Base[w] < Base[joined] /\ w # barren /\ w \notin open.asked)
WitnessNeverBarren  == ~(joined # None /\ barren # None /\ Is("answered") = Way /\ Base[barren] < Base[joined])
WitnessNeverLost    == ~lost
=============================================================================
