----------------------------- MODULE RNTakeover -----------------------------
(***************************************************************************)
(* A client that lost its connection comes back into its own place         *)
(* (rocketnet_server_set_takeover, sdk/rocketnet_server_protocol.cpp).     *)
(*                                                                         *)
(* A connection is the token it was made with: a token carries one client  *)
(* id and, once a response bound it, one address, so a token is used from  *)
(* one address only (RNSecurityTables.tla). Request and Respond are the    *)
(* server's answers to a client, Heard is a packet of a live connection    *)
(* and Sweep is the end of an update, and time. A client id's old          *)
(* connection gives way only to a response, only of a token that was not   *)
(* bound before its request, and only when it has been silent. It gives    *)
(* way by being heard last a whole Timeout ago, so this update's sweep ends *)
(* it unless a packet of its own comes first. The place is then kept for   *)
(* that id until the handshake would have ended. Refuse is a request that  *)
(* gets no challenge.                                                      *)
(*                                                                         *)
(* At is the address a token is used from. The server finds what it has of *)
(* an address by the address, so a client that comes back from the address *)
(* of its old connection is a second handshake there: its record waits     *)
(* beside the connection's, which stays as it was until the response.      *)
(* Only the connection's own client may wait beside it. Without a          *)
(* connection, a request with a fresh token replaces the handshake that    *)
(* was in flight from its address.                                         *)
(*                                                                         *)
(* README-RNTakeover.md.                                                   *)
(*                                                                         *)
(* Reversed witnesses, each a switch that must fail the invariant named:   *)
(*   WaitForSilence = FALSE  HeardKeeps     (a second window throws out    *)
(*                                           the player who is playing)    *)
(*   OnlyResponses = FALSE   ProvenOnly     (a request, which proves no    *)
(*                                           keys, throws somebody out)    *)
(*   FreshOnly = FALSE       FreshTakes     (an old token takes the place  *)
(*                                           back)                         *)
(*   KeepsPlace = FALSE      NobodySlipsIn  (a stranger takes the place)   *)
(*   CountsFreed = FALSE     OwnPlace       (a place kept for another, not *)
(*                                           yet left, denies him his own) *)
(*   WaitsBeside = FALSE     ProvenOnly     (a request takes the record of *)
(*                                           the connection at its address)*)
(*   OwnAddress = FALSE      OneForAddress  (a stranger waits beside a     *)
(*                                           connection that is not his)   *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS Clients,          \* client ids
          TokensEach,       \* tokens a client may be given
          Slots,
          Silence,          \* takeover_silence
          Deadline,         \* handshake_deadline_seconds
          Timeout,          \* a connection's own
          MaxTime,
          Addresses,        \* where the tokens are used from
          WaitForSilence, OnlyResponses, FreshOnly, KeepsPlace, CountsFreed, WaitsBeside, OwnAddress

ASSUME Silence <= Timeout

Tokens == Clients \X (1 .. TokensEach)
Id(t) == t[1]
\* the address a token is used from. "walk" is the trace check's (tests/tla_trace_takeover.cpp), whose clients are numbers
At(t) == CASE Addresses = "each" -> t
           [] Addresses = "client" -> t[1]
           [] Addresses = "one" -> 0
           [] Addresses = "walk" -> <<t[1] % 2, (t[2] - 1) \div 4>>

VARIABLES now,
          asked,            \* of each token with a mapping but no slot: when it gives up, and whether it was fresh
          live,             \* tokens that hold a slot
          heard,            \* when each of them was last heard
          kept,             \* client ids that a place is kept for, and until when
          bound,            \* tokens whose response has come
          promised,         \* history: kept as it should be, whatever KeepsPlace says
          robbed,           \* history: somebody was let in to a place promised to another
          thrown            \* history: of each connection that gave way: token, silence, to a response, to a fresh token

vars == <<now, asked, live, heard, kept, bound, promised, robbed, thrown>>

Holder(c) == { t \in live : Id(t) = c }
\* rocketnet_encryption_map_find, and rocketnet_encryption_map_beside
LiveAt(t) == { x \in live : At(x) = At(t) }
AskedAt(t) == { x \in DOMAIN asked : At(x) = At(t) }
Without(f, d) == [ x \in DOMAIN f \ d |-> f[x] ]
With(f, x, v) == [ y \in DOMAIN f \cup {x} |-> IF y = x THEN v ELSE f[y] ]
\* rocketnet_server_silent_holder
Silent(old) == \A t \in old : ~WaitForSilence \/ now - heard[t] >= Silence
\* rocketnet_server_places_for
PlacesFor(c) == Slots - Cardinality(live) -
    Cardinality({ k \in DOMAIN kept : k # c /\ kept[k] > now /\ (CountsFreed => Holder(k) = {}) })

Init == /\ now = 0 /\ asked = <<>> /\ live = {} /\ heard = <<>> /\ kept = <<>>
        /\ bound = {} /\ promised = <<>> /\ robbed = FALSE /\ thrown = {}

\* one whose time was over before gives nothing up
GiveWay(t, old, response, fresh) ==
    /\ heard' = [ x \in live |-> IF x \in old THEN now - Timeout ELSE heard[x] ]
    /\ kept' = IF KeepsPlace THEN With(kept, Id(t), now + Deadline) ELSE kept
    /\ promised' = With(promised, Id(t), now + Deadline)
    /\ thrown' = thrown \cup { <<o, now - heard[o], response, fresh>> : o \in { x \in old : now - heard[x] < Timeout } }

CanRequest(t) ==
    LET old == Holder(Id(t))
    IN /\ IF old = {} THEN PlacesFor(Id(t)) > 0 ELSE (FreshOnly => t \notin bound) /\ Silent(old)
       /\ IF OwnAddress THEN LiveAt(t) \subseteq old ELSE Silent(LiveAt(t))
       /\ AskedAt(t) = {} \/ t \notin bound

Request(t) ==
    /\ t \notin DOMAIN asked /\ t \notin live
    /\ CanRequest(t)
    /\ asked' = With(Without(asked, AskedAt(t)), t, [until |-> now + Deadline, fresh |-> t \notin bound])
    /\ LET old == Holder(Id(t)) IN
       IF ~WaitsBeside /\ LiveAt(t) # {}
       THEN /\ live' = live \ LiveAt(t)
            /\ heard' = Without(heard, LiveAt(t))
            /\ thrown' = thrown \cup { <<o, now - heard[o], FALSE, TRUE>> : o \in LiveAt(t) }
            /\ UNCHANGED <<kept, promised>>
       ELSE /\ IF ~OnlyResponses /\ old # {} THEN GiveWay(t, old, FALSE, TRUE) ELSE UNCHANGED <<heard, kept, promised, thrown>>
            /\ UNCHANGED live
    /\ UNCHANGED <<now, bound, robbed>>

\* the same request when it may not have a place: ignored, or denied
Refuse(t) ==
    /\ t \notin DOMAIN asked /\ t \notin live
    /\ ~CanRequest(t)
    /\ UNCHANGED vars

Respond(t) ==
    /\ t \in DOMAIN asked
    /\ bound' = bound \cup {t}
    /\ LET old == Holder(Id(t)) IN
       IF old # {}
       THEN /\ IF (FreshOnly => asked[t].fresh) /\ Silent(old)
               THEN GiveWay(t, old, TRUE, asked[t].fresh)
               ELSE UNCHANGED <<heard, kept, promised, thrown>>
            /\ UNCHANGED <<asked, live, robbed>>
       ELSE IF PlacesFor(Id(t)) <= 0
       THEN UNCHANGED <<asked, live, heard, kept, promised, robbed, thrown>>        \* denied
       ELSE /\ live' = live \cup {t}
            /\ heard' = With(heard, t, now)
            /\ asked' = Without(asked, {t})
            /\ robbed' = (robbed \/ Slots - Cardinality(live) <= Cardinality({ k \in DOMAIN promised : k # Id(t) /\ promised[k] > now /\ Holder(k) = {} }))
            /\ promised' = Without(promised, {Id(t)})
            /\ kept' = Without(kept, {Id(t)})
            /\ UNCHANGED thrown
    /\ UNCHANGED now

\* a packet of a connection. It may come in the very update that would have ended it
Heard(t) ==
    /\ t \in live
    /\ heard' = [heard EXCEPT ![t] = now]
    /\ thrown' = { x \in thrown : x[1] # t }
    /\ UNCHANGED <<now, asked, live, kept, bound, promised, robbed>>

\* rocketnet_server_protocol_update, and time
Sweep ==
    /\ now < MaxTime
    /\ now' = now + 1
    /\ LET gone == { t \in live : now - heard[t] >= Timeout }
           Over(f) == { c \in DOMAIN f : f[c] <= now \/ \E t \in live \ gone : Id(t) = c }
       IN /\ live' = live \ gone
          /\ heard' = Without(heard, gone)
          /\ kept' = Without(kept, Over(kept))
          /\ promised' = Without(promised, Over(promised))
    /\ asked' = Without(asked, { t \in DOMAIN asked : asked[t].until <= now })
    /\ UNCHANGED <<bound, robbed, thrown>>

Next == Sweep \/ \E t \in Tokens : Request(t) \/ Refuse(t) \/ Respond(t) \/ Heard(t)
Spec == Init /\ [][Next]_vars

TypeOK == live \subseteq Tokens /\ DOMAIN heard = live
NeverTooMany == Cardinality(live) <= Slots
OneEach == \A c \in Clients : Cardinality(Holder(c)) <= 1
\* the server never has two connections, nor two handshakes, for one address
OneForAddress == /\ \A s, t \in live : At(s) = At(t) => s = t
                 /\ \A s, t \in DOMAIN asked : At(s) = At(t) => s = t
HeardKeeps == \A x \in thrown : x[2] >= Silence
ProvenOnly == \A x \in thrown : x[3]
FreshTakes == \A x \in thrown : x[4]
NobodySlipsIn == ~robbed
\* whoever a place is kept for is not denied, once it is free
OwnPlace == KeepsPlace => \A c \in DOMAIN kept : (kept[c] > now /\ Holder(c) = {}) => PlacesFor(c) > 0
=============================================================================
