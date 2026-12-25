-------------------------- MODULE QuicConnections --------------------------
(***************************************************************************)
(* The connections of one core's QUIC server (gateway/core/quic_server.cpp) and  *)
(* what the layer above is told of them. See proofs/tla/README-QuicConnections.md.*)
(*                                                                         *)
(* A place is free or holds a connection, which shakes hands, may open its *)
(* one session, and ends. The layer above learns of it when it begins, may *)
(* refuse it there, may close it at any time, even from inside a call the  *)
(* library is making for it, and is told of its end unless it closed it    *)
(* itself. It keeps names, a place and its generation, and may use one     *)
(* after the connection has gone.                                          *)
(*                                                                         *)
(* NameRule:   "generation" a name is good in its own generation (code)    *)
(*             "place"      while anybody is in the place                  *)
(* CloseRule:  "once"       closing what is closed does nothing (code)     *)
(*             "again"      it is counted again                            *)
(* TellRule:   "others"     an end the layer asked for is not told (code)  *)
(*             "always"     every end is                                   *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS Places, MaxHandshakes, MaxMade, NameRule, CloseRule, TellRule

ASSUME NameRule \in {"generation", "place"} /\ CloseRule \in {"once", "again"} /\ TellRule \in {"others", "always"}

P == 0 .. Places - 1

VARIABLES
    used, handshake, opened, counted, forgotten,    \* of each place: Connection's own flags
    generation,
    free, active,                                   \* freeList, a stack, and activeList, in the order of the timers' scan
    handshakes, sessions, closing,                  \* numHandshakes, numSessions, numClosing
    draining,
    made,           \* ghost: connections so far, numbered from 1
    who,            \* ghost: the connection in each place, 0 for none
    names,          \* ghost: what the layer above was given: [place, generation, connection]
    knows,          \* ghost: the connections it was told of and neither closed nor heard the end of
    wrong           \* ghost: it was told the end of one it does not know

vars == <<used, handshake, opened, counted, forgotten, generation, free, active, handshakes, sessions, closing, draining,
          made, who, names, knows, wrong>>

None == [s \in P |-> FALSE]
B(x) == IF x THEN 1 ELSE 0

Init ==
    /\ used = None /\ handshake = None /\ opened = None /\ counted = None /\ forgotten = None
    /\ generation = [s \in P |-> 0]
    /\ free = [i \in 1 .. Places |-> Places - i] /\ active = <<>>
    /\ handshakes = 0 /\ sessions = 0 /\ closing = 0 /\ draining = FALSE
    /\ made = 0 /\ who = [s \in P |-> 0] /\ names = {} /\ knows = {} /\ wrong = FALSE

\* accept_connection, as far as the call to the layer above and its answer
Accept(yes) ==
    /\ ~draining /\ made < MaxMade /\ free # <<>> /\ handshakes < MaxHandshakes
    /\ LET s == free[Len(free)] IN
       /\ names' = names \cup {[place |-> s, generation |-> generation[s], connection |-> made + 1]}
       /\ IF yes
          THEN /\ used' = [used EXCEPT ![s] = TRUE] /\ handshake' = [handshake EXCEPT ![s] = TRUE]
               /\ opened' = [opened EXCEPT ![s] = FALSE] /\ counted' = [counted EXCEPT ![s] = FALSE]
               /\ forgotten' = [forgotten EXCEPT ![s] = FALSE]
               /\ free' = SubSeq(free, 1, Len(free) - 1) /\ active' = Append(active, s)
               /\ handshakes' = handshakes + 1 /\ who' = [who EXCEPT ![s] = made + 1] /\ knows' = knows \cup {made + 1}
               /\ UNCHANGED generation
          ELSE /\ generation' = [generation EXCEPT ![s] = @ + 1]
               /\ UNCHANGED <<used, handshake, opened, counted, forgotten, free, active, handshakes, who, knows>>
    /\ made' = made + 1
    /\ UNCHANGED <<sessions, closing, draining, wrong>>

\* advance: the handshake is over
Shaken(s) ==
    /\ used[s] /\ handshake[s]
    /\ handshake' = [handshake EXCEPT ![s] = FALSE] /\ handshakes' = handshakes - 1
    /\ UNCHANGED <<used, opened, counted, forgotten, generation, free, active, sessions, closing, draining, made, who, names, knows, wrong>>

\* advance: the client asked for its session and the layer above said yes. It may have closed it in the same breath
Open(s) ==
    /\ used[s] /\ ~handshake[s] /\ ~counted[s]
    /\ opened' = [opened EXCEPT ![s] = ~forgotten[s]] /\ counted' = [counted EXCEPT ![s] = TRUE] /\ sessions' = sessions + 1
    /\ UNCHANGED <<used, handshake, forgotten, generation, free, active, handshakes, closing, draining, made, who, names, knows, wrong>>

Good(n) == IF NameRule = "generation" THEN generation[n.place] = n.generation /\ used[n.place] ELSE used[n.place]

\* quic_server_close
Close(n) ==
    /\ knows' = knows \ {n.connection}
    /\ IF Good(n) /\ (CloseRule = "again" \/ ~forgotten[n.place])
       THEN /\ opened' = [opened EXCEPT ![n.place] = FALSE] /\ forgotten' = [forgotten EXCEPT ![n.place] = TRUE]
            /\ closing' = closing + 1
       ELSE UNCHANGED <<opened, forgotten, closing>>
    /\ UNCHANGED <<used, handshake, counted, generation, free, active, handshakes, sessions, draining, made, who, names, wrong>>

At(q, x) == CHOOSE i \in 1 .. Len(q) : q[i] = x
\* the last takes its place
Without(q, x) == LET i == At(q, x) IN SubSeq([q EXCEPT ![i] = q[Len(q)]], 1, Len(q) - 1)

\* end and free_connection, however it came to it
End(s) ==
    /\ used[s]
    /\ LET tell == TellRule = "always" \/ ~forgotten[s] IN
       /\ wrong' = (wrong \/ (tell /\ who[s] \notin knows))
       /\ knows' = IF tell THEN knows \ {who[s]} ELSE knows
    /\ handshakes' = handshakes - B(handshake[s]) /\ sessions' = sessions - B(counted[s]) /\ closing' = closing - B(forgotten[s])
    /\ used' = [used EXCEPT ![s] = FALSE] /\ handshake' = [handshake EXCEPT ![s] = FALSE]
    /\ opened' = [opened EXCEPT ![s] = FALSE] /\ counted' = [counted EXCEPT ![s] = FALSE] /\ forgotten' = [forgotten EXCEPT ![s] = FALSE]
    /\ generation' = [generation EXCEPT ![s] = @ + 1]
    /\ free' = Append(free, s) /\ active' = Without(active, s) /\ who' = [who EXCEPT ![s] = 0]
    /\ UNCHANGED <<draining, made, names>>

Drain ==
    /\ ~draining /\ draining' = TRUE
    /\ UNCHANGED <<used, handshake, opened, counted, forgotten, generation, free, active, handshakes, sessions, closing, made, who, names, knows, wrong>>

Next ==
    \/ \E yes \in BOOLEAN : Accept(yes)
    \/ \E s \in P : Shaken(s) \/ Open(s) \/ End(s)
    \/ \E n \in names : Close(n)
    \/ Drain

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

Range(q) == {q[i] : i \in 1 .. Len(q)}

\* every place is in one list, once
OneEach ==
    /\ Len(free) + Len(active) = Places
    /\ Range(active) = {s \in P : used[s]} /\ Range(free) = {s \in P : ~used[s]}

Counts ==
    /\ handshakes = Cardinality({s \in P : handshake[s]}) /\ handshakes <= MaxHandshakes
    /\ sessions = Cardinality({s \in P : counted[s]})
    /\ closing = Cardinality({s \in P : forgotten[s]})

\* a name finds the connection it was given for, or nobody
NamesHold == \A n \in names : Good(n) => who[n.place] = n.connection

\* the layer above knows those that live and that it has not closed. It is told each end once, and never one it caused
KnowsAll == knows = {who[s] : s \in {t \in P : used[t] /\ ~forgotten[t]}}
ToldOnce == ~wrong

\* only a connection with a session is sent to: quic_server_seal asks for opened
OpenIsLive == \A s \in P : opened[s] => used[s] /\ counted[s] /\ ~handshake[s] /\ ~forgotten[s]

\* reached: a place's third connection, and one closed before its session opened
WitnessNoReuse == ~(\E s \in P : used[s] /\ generation[s] > 1)
WitnessNeverClosedInOpen == ~(\E s \in P : counted[s] /\ forgotten[s] /\ handshakes > 0)

=============================================================================
