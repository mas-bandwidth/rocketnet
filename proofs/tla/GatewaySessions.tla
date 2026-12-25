-------------------------- MODULE GatewaySessions --------------------------
(***************************************************************************)
(* The sessions of one gateway core (gateway/core/gateway_core.h) with their     *)
(* index arithmetic: slots, seats, the sockets to the game server and the  *)
(* ring they rest in, and the grants that let a player in. See             *)
(* proofs/tla/README-GatewaySessions.md.                                          *)
(*                                                                         *)
(* A slot is free, or holds a connection that has said hello, or a player. *)
(* The QUIC library knows a session by a number, the slot and its          *)
(* generation, and may use it after the core has ended the session. The    *)
(* game server knows a player by the socket, and may send to it for up to  *)
(* Memory after the player has gone.                                       *)
(*                                                                         *)
(* NumberRule:                                                             *)
(*   "generation"  a number is good only in its own generation (the code)  *)
(*   "slot"        a number is good while anybody is in the slot           *)
(* RestRule:                                                               *)
(*   "rest"        a socket waits Rest before it is used again (the code)  *)
(*   "none"        it is used again at once                                *)
(* SpendRule:                                                              *)
(*   "spend"       a grant is spent by the join it admits (the code)       *)
(*   "keep"        it is not                                               *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    Players,        \* seats
    Hellos,         \* connections that may be waiting to join
    Sockets,
    Grants,         \* handles 1 .. Grants are installed
    Rest,
    Memory,
    MaxTime,
    MaxSessions,
    NumberRule, RestRule, SpendRule

ASSUME Players >= 1 /\ Hellos >= 1 /\ Sockets >= Players /\ Memory <= Rest
ASSUME NumberRule \in {"generation", "slot"} /\ RestRule \in {"rest", "none"} /\ SpendRule \in {"spend", "keep"}

Slots == 0 .. Players + Hellos - 1
None == -1

VARIABLES
    clock,
    state,          \* of each slot: "free", "hello" or "playing"
    generation,
    seat, socket,   \* of each slot, None without
    freeSlots,      \* a stack, the last on top
    freeSeats,
    resting,        \* the ring's places: [socket, until]
    first, count,
    spent,          \* grants
    draining,
    sessions,       \* ghost: sessions so far, numbered from 1
    who,            \* ghost: the session in each slot, 0 for none
    numbers,        \* ghost: what QUIC was given: [slot, generation, session]
    admitted,       \* ghost: the grant of each join
    server          \* ghost: whom the server may still send to: [socket, session, until], until -1 while they play

vars == <<clock, state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent, draining,
          sessions, who, numbers, admitted, server>>

Init ==
    /\ clock = 0
    /\ state = [s \in Slots |-> "free"] /\ generation = [s \in Slots |-> 1]
    /\ seat = [s \in Slots |-> None] /\ socket = [s \in Slots |-> None]
    /\ freeSlots = [i \in 1 .. Players + Hellos |-> Players + Hellos - i]
    /\ freeSeats = [i \in 1 .. Players |-> Players - i]
    /\ resting = [i \in 0 .. Sockets - 1 |-> [socket |-> i, until |-> 0]] /\ first = 0 /\ count = Sockets
    /\ spent = {} /\ draining = FALSE
    /\ sessions = 0 /\ who = [s \in Slots |-> 0] /\ numbers = {} /\ admitted = <<>> /\ server = {}

NumHello == Cardinality({s \in Slots : state[s] = "hello"})
NumPlaying == Cardinality({s \in Slots : state[s] = "playing"})
Top(stack) == stack[Len(stack)]
Pop(stack) == SubSeq(stack, 1, Len(stack) - 1)

\* GatewayCore::Hello
Hello ==
    /\ ~draining /\ sessions < MaxSessions
    /\ NumHello < Hellos /\ freeSlots # <<>>
    /\ LET s == Top(freeSlots) IN
       /\ state' = [state EXCEPT ![s] = "hello"]
       /\ who' = [who EXCEPT ![s] = sessions + 1]
       /\ numbers' = numbers \cup {[slot |-> s, generation |-> generation[s], session |-> sessions + 1]}
    /\ freeSlots' = Pop(freeSlots)
    /\ sessions' = sessions + 1
    /\ UNCHANGED <<clock, generation, seat, socket, freeSeats, resting, first, count, spent, draining, admitted, server>>

\* what a number finds: GatewayCore::Find
Good(n) == state[n.slot] # "free" /\ (NumberRule = "slot" \/ generation[n.slot] = n.generation)

Room == freeSeats # <<>> /\ count > 0 /\ (RestRule = "none" \/ resting[first].until <= clock)

\* GatewayCore::Join, with the status it returns. When there is no room it may first end the quietest
\* session, which is an End of its own. Without room it says 0, ask again, and after a while 503: the model
\* does not tell them apart. A grant is spent only on a player who gets in
Join(n, g, status) ==
    /\ Good(n) /\ state[n.slot] = "hello"
    /\ status \in IF draining THEN {503}
                  ELSE IF g \notin 1 .. Grants \/ g \in spent THEN {403}
                  ELSE IF Room THEN {200} ELSE {0, 503}
    /\ spent' = IF status = 200 /\ SpendRule = "spend" THEN spent \cup {g} ELSE spent
    /\ IF status = 200
       THEN /\ state' = [state EXCEPT ![n.slot] = "playing"]
            /\ seat' = [seat EXCEPT ![n.slot] = Top(freeSeats)]
            /\ freeSeats' = Pop(freeSeats)
            /\ socket' = [socket EXCEPT ![n.slot] = resting[first].socket]
            /\ first' = (first + 1) % Sockets
            /\ count' = count - 1
            /\ admitted' = Append(admitted, g)
            /\ server' = server \cup {[socket |-> resting[first].socket, session |-> who[n.slot], until |-> -1]}
       ELSE UNCHANGED <<state, seat, freeSeats, socket, first, count, admitted, server>>
    /\ UNCHANGED <<clock, generation, freeSlots, resting, draining, sessions, who, numbers>>

\* GatewayCore::End, however it came to it
End(s) ==
    /\ state[s] # "free"
    /\ IF state[s] = "playing"
       THEN /\ freeSeats' = Append(freeSeats, seat[s])
            /\ resting' = [resting EXCEPT ![(first + count) % Sockets] = [socket |-> socket[s], until |-> clock + Rest]]
            /\ count' = count + 1
            /\ server' = {IF m.session = who[s] THEN [m EXCEPT !.until = clock + Memory] ELSE m : m \in server}
       ELSE UNCHANGED <<freeSeats, resting, count, server>>
    /\ state' = [state EXCEPT ![s] = "free"]
    /\ generation' = [generation EXCEPT ![s] = @ + 1]
    /\ seat' = [seat EXCEPT ![s] = None] /\ socket' = [socket EXCEPT ![s] = None]
    /\ freeSlots' = Append(freeSlots, s)
    /\ who' = [who EXCEPT ![s] = 0]
    /\ UNCHANGED <<clock, first, spent, draining, sessions, numbers, admitted>>

\* time passes, and the server forgets
Tick(d) ==
    /\ clock + d <= MaxTime
    /\ clock' = clock + d
    /\ server' = {m \in server : m.until = -1 \/ m.until > clock + d}
    /\ UNCHANGED <<state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent, draining,
                   sessions, who, numbers, admitted>>

Drain ==
    /\ ~draining
    /\ draining' = TRUE
    /\ UNCHANGED <<clock, state, generation, seat, socket, freeSlots, freeSeats, resting, first, count, spent,
                   sessions, who, numbers, admitted, server>>

Next ==
    \/ Hello \/ Tick(1) \/ Drain
    \/ \E s \in Slots : End(s)
    \/ \E n \in numbers, g \in 0 .. Grants, status \in {200, 403, 503} : Join(n, g, status)     \* 0 does what 503 does

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

Range(q) == {q[i] : i \in 1 .. Len(q)}
RestingNow == {resting[(first + i) % Sockets].socket : i \in 0 .. count - 1}

TypeOK ==
    /\ state \in [Slots -> {"free", "hello", "playing"}]
    /\ first \in 0 .. Sockets - 1 /\ count \in 0 .. Sockets
    /\ NumHello <= Hellos /\ NumPlaying <= Players

\* every slot, seat and socket is in one place
OneEach ==
    /\ Len(freeSlots) + NumHello + NumPlaying = Players + Hellos
    /\ Range(freeSlots) = {s \in Slots : state[s] = "free"}
    /\ Len(freeSeats) + NumPlaying = Players
    /\ Range(freeSeats) \cup {seat[s] : s \in {t \in Slots : state[t] = "playing"}} = 0 .. Players - 1
    /\ count + NumPlaying = Sockets
    /\ RestingNow \cup {socket[s] : s \in {t \in Slots : state[t] = "playing"}} = 0 .. Sockets - 1

\* a number finds the session it was given for, or nobody
NumbersHold == \A n \in numbers : Good(n) => who[n.slot] = n.session

\* nothing the server may still send for one player finds another in its socket
NoStray == \A m \in server, s \in Slots : (state[s] = "playing" /\ socket[s] = m.socket) => who[s] = m.session

\* a grant lets in one player
SpentOnce == Cardinality(Range(admitted)) = Len(admitted)

\* the ring's order is the order of rest, so the first is the one to look at
RestInOrder == \A i \in 1 .. count - 1 : resting[(first + i - 1) % Sockets].until <= resting[(first + i) % Sockets].until

NoJoinInDrain == [][draining => admitted' = admitted]_vars

\* reached: a socket on its second player, and a full table
WitnessNoReuse == ~(\E s \in Slots : state[s] = "playing" /\ generation[s] > 1 /\ sessions > Sockets)
WitnessNeverFull == ~(NumPlaying = Players /\ NumHello = Hellos)

=============================================================================
