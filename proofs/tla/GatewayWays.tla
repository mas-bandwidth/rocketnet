---------------------------- MODULE GatewayWays ----------------------------
(***************************************************************************)
(* The ways one admission has through the gateway's door                    *)
(* (gateway/door/places.go: join, taken, drop), with a page that gives up on one way    *)
(* and tries the next, and a network that delivers what it was sent at any *)
(* later time and in any order. See proofs/tla/README-GatewayWays.md.             *)
(*                                                                         *)
(* The game takes a connect token from one socket and refuses it from      *)
(* every other. So it can have the player on one way only, the first whose *)
(* packets reach it.                                                       *)
(*                                                                         *)
(* ChoiceRule, by what the gateway decides which way the player is on:     *)
(*   "game"     the game's first answer to a player (the code)             *)
(*   "request"  the request that came last                                 *)
(*   "packet"   the way whose first packet came last                       *)
(* LateRule, for a request that comes once the game has taken the player:  *)
(*   "refuse"   it is refused (the code)                                   *)
(*   "open"     it opens a way                                             *)
(*   "again"    it is refused, but until then a late one opens a way that  *)
(*              has closed                                                 *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS Ways, ChoiceRule, LateRule

ASSUME ChoiceRule \in {"game", "request", "packet"} /\ LateRule \in {"refuse", "open", "again"}

None == "none"
ASSUME None \notin Ways

VARIABLES
    asked,          \* ways the page has asked for
    requests,       \* under way to the gateway
    packets,        \* ways whose first packet is under way to the gateway
    way,            \* at the gateway, of each way: "unseen", "open" or "over"
    taken,          \* the gateway knows that the game has its player
    place,          \* places held, of all there are
    game,           \* the way whose socket the game has bound the token to
    answered,       \* the game's first answer to its player is under way to the gateway
    robbed          \* ghost: the gateway ended the way the game has its player on, for another's sake

vars == <<asked, requests, packets, way, taken, place, game, answered, robbed>>

Init ==
    /\ asked = {} /\ requests = {} /\ packets = {}
    /\ way = [w \in Ways |-> "unseen"] /\ taken = FALSE /\ place = 0
    /\ game = None /\ answered = FALSE /\ robbed = FALSE

Open(ways) == {w \in Ways : ways[w] = "open"}

\* the page asks for a way, whether or not it has given up on those before, or for one more lane of it. Its first
\* packet follows when the way has opened, and it may give the way up just then
Ask(w) ==
    /\ w \notin requests
    /\ asked' = asked \cup {w} /\ requests' = requests \cup {w}
    /\ UNCHANGED <<packets, way, taken, place, game, answered, robbed>>

Say(w) ==
    /\ way[w] = "open" /\ w \notin packets
    /\ packets' = packets \cup {w}
    /\ UNCHANGED <<asked, requests, way, taken, place, game, answered, robbed>>

\* the gateway ends the others for the sake of w
After(w) == [v \in Ways |-> IF v # w /\ way[v] = "open" THEN "over" ELSE way[v]]
Robs(w) == game # None /\ game # w /\ way[game] = "open"

Held(ways) == IF Open(ways) = {} THEN 0 ELSE 1

\* a request comes: join. ok is what it answers. A way that is open takes one more lane
Arrive(w, ok) ==
    /\ w \in requests /\ requests' = requests \ {w}
    /\ ok = (way[w] = "open" \/ ((way[w] = "unseen" \/ LateRule = "again") /\ (~taken \/ LateRule = "open")))
    /\ LET ways == IF ChoiceRule = "request" /\ way[w] # "open" THEN After(w) ELSE way IN
       way' = IF ok THEN [ways EXCEPT ![w] = "open"] ELSE way
    /\ place' = Held(way')
    /\ robbed' = (robbed \/ (ok /\ way[w] # "open" /\ ChoiceRule = "request" /\ Robs(w)))
    /\ UNCHANGED <<asked, packets, taken, game, answered>>

\* a way's first packet comes, and goes on to the game, which binds the token to the first it sees
Packet(w) ==
    /\ w \in packets /\ packets' = packets \ {w}
    /\ way' = IF ChoiceRule = "packet" /\ way[w] = "open" THEN After(w) ELSE way
    /\ place' = Held(way')
    /\ robbed' = (robbed \/ (ChoiceRule = "packet" /\ way[w] = "open" /\ Robs(w)))
    /\ IF way[w] = "open" /\ game = None
       THEN game' = w /\ answered' = TRUE
       ELSE UNCHANGED <<game, answered>>
    /\ UNCHANGED <<asked, requests, taken>>

\* the game's answer comes on the socket of its way, if that is still there: taken
Answer(w) ==
    /\ answered /\ game = w /\ answered' = FALSE
    /\ IF way[w] = "open"
       THEN /\ taken' = TRUE
            /\ way' = IF ChoiceRule = "game" THEN After(w) ELSE way
       ELSE UNCHANGED <<taken, way>>
    /\ place' = Held(way')
    /\ UNCHANGED <<asked, requests, packets, game, robbed>>

\* a way ends by itself: the browser left it, or the game said nothing for too long. drop and leave
End(w) ==
    /\ way[w] = "open"
    /\ way' = [way EXCEPT ![w] = "over"]
    /\ place' = Held(way')
    /\ UNCHANGED <<asked, requests, packets, taken, game, answered, robbed>>

Next == \E w \in Ways : Ask(w) \/ Say(w) \/ Arrive(w, TRUE) \/ Arrive(w, FALSE) \/ Packet(w) \/ Answer(w) \/ End(w)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

TypeOK ==
    /\ asked \subseteq Ways /\ requests \subseteq asked /\ packets \subseteq asked
    /\ way \in [Ways -> {"unseen", "open", "over"}] /\ place \in 0 .. 1 /\ game \in Ways \cup {None}

\* nothing that comes late ends the way the game has its player on
PlayerStays == ~robbed

\* once the gateway knows him, his is the only way: a late request holds nothing
OneWay == taken => Open(way) \subseteq {game}

\* however many ways are open, one admission has one place, and none when it has no way
OnePlace == place = Held(way)

\* a way that has closed is not opened again
StaysClosed == [][\A w \in Ways : way[w] = "over" => way'[w] = "over"]_vars

\* reached: three ways at once, and a request that comes after the player is taken
WitnessNeverAll == Open(way) # Ways
WitnessNeverLate == ~(taken /\ way[game] = "open" /\ requests # {})

=============================================================================
