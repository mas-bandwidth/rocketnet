---------------------------- MODULE RNClientPass ----------------------------
(***************************************************************************)
(* One pass over the clients (rocketnet_server_open_t in                   *)
(* sdk/rocketnet_server_protocol.h).                                       *)
(*                                                                         *)
(* An update's packets are a batch in arrival order.  The main thread      *)
(* chains each client's packets together.  Pass is                         *)
(* rocketnet_server_protocol_pass_client: one worker takes one client's    *)
(* chain packet by packet, with that client's own replay window, while     *)
(* others take other clients, in any order.  A goodbye ends the chain.     *)
(* Gather is the main thread once every pass is over: it frees the slots   *)
(* of those who said goodbye, and what was left of their chains finds no   *)
(* connection.                                                             *)
(*                                                                         *)
(* ReplayWindow.tla says a window is the set of what was advanced into it, *)
(* so here a window is that set and its high-water mark.  taken stands for *)
(* everything else a packet does to its client: the acknowledgements, the  *)
(* statistics and the messages, in order.                                  *)
(*                                                                         *)
(* Serial is what processing the batch alone in arrival order does, and is *)
(* the whole specification.                                                *)
(*                                                                         *)
(* Reversed witnesses, each a switch that must fail SameAsSerial:          *)
(*   StopsAtGoodbye = FALSE   packets behind a goodbye are taken           *)
(*   KeepsOrder = FALSE       a chain is walked from its end               *)
(*   OwnWindow = FALSE        one window stands for every client           *)
(*   FreesSlots = FALSE       the gather forgets who said goodbye          *)
(*   OnlyAuthentic = FALSE    a forgery moves the window                   *)
(***************************************************************************)
EXTENDS Integers, Sequences

CONSTANTS Clients,
          W,              \* ROCKETNET_REPLAY_WINDOW_BITS
          Wire,           \* sequences the wire field tells apart: 2^32
          Numbers,        \* sequences a packet may be sealed with, and 0
          MaxBatch,
          StopsAtGoodbye, KeepsOrder, OwnWindow, FreesSlots, OnlyAuthentic

ASSUME Numbers \subseteq Nat

\* A packet: the low bits it shows, the sequence it was sealed with (0 for a
\* forgery) and whether it says goodbye
Packets == { [wire |-> s % Wire, sealed |-> s, bye |-> b] : s \in Numbers \ {0}, b \in BOOLEAN }
           \cup { [wire |-> s % Wire, sealed |-> 0, bye |-> b] : s \in Numbers, b \in BOOLEAN }

VARIABLES phase,          \* "fill", "pass" or "done"
          batch,          \* <<client, packet>> in arrival order
          chains,         \* client -> his packets not yet processed
          server,         \* client -> highest, received, taken, connected
          verdicts,       \* client -> what became of each of his packets
          ended           \* the clients whose chain a goodbye ended

vars == <<phase, batch, chains, server, verdicts, ended>>

Fresh == [highest |-> 0, received |-> {}, taken |-> <<>>, connected |-> TRUE]

\* rocketnet_reconstruct_sequence: of the numbers with these low bits, the
\* nearest to the next one expected, the larger on a tie
Reconstruct(wire, highest) ==
    LET e == highest + 1
        d == (wire - e) % Wire            \* 0..Wire-1 above it
        up == e + d
        down == up - Wire
    IN IF d = 0 \/ d <= Wire - d \/ down < 0 THEN up ELSE down

\* rocketnet_replay_already_received
Refuses(s, q) == q <= s.highest /\ (q <= s.highest - W \/ q \in s.received)

\* rocketnet_replay_advance
Advance(s, q) ==
    LET h == IF q > s.highest THEN q ELSE s.highest
    IN [s EXCEPT !.highest = h, !.received = { r \in s.received \cup {q} : r > h - W }]

\* One packet on its client's state: rocketnet_server_process_sealed_packet
Process(s, p) ==
    LET q == Reconstruct(p.wire, s.highest)
        tried == s.connected /\ q # 0 /\ ~Refuses(s, q)
        ok == tried /\ p.sealed # 0 /\ p.sealed = q
        moved == Advance(s, q)
    IN [state |-> IF ok THEN [moved EXCEPT !.taken = Append(@, q), !.connected = ~p.bye]
                  ELSE IF tried /\ ~OnlyAuthentic THEN moved ELSE s,
        verdict |-> IF ok THEN "taken" ELSE IF tried THEN "forged" ELSE "ignored"]

Start == [c \in Clients |-> Fresh]
Of(b, c) == LET own(e) == e[1] = c IN [i \in 1..Len(SelectSeq(b, own)) |-> SelectSeq(b, own)[i][2]]

RECURSIVE Alone(_, _)
Alone(s, chain) ==
    IF chain = <<>> THEN [state |-> s, verdicts |-> <<>>]
    ELSE LET q == Reconstruct(Head(chain).wire, s.highest)
             tried == s.connected /\ q # 0 /\ ~Refuses(s, q)
             ok == tried /\ Head(chain).sealed # 0 /\ Head(chain).sealed = q
             next == IF ok THEN [Advance(s, q) EXCEPT !.taken = Append(@, q), !.connected = ~Head(chain).bye] ELSE s
             rest == Alone(next, Tail(chain))
         IN [state |-> rest.state, verdicts |-> <<IF ok THEN "taken" ELSE IF tried THEN "forged" ELSE "ignored">> \o rest.verdicts]

Init == /\ phase = "fill" /\ batch = <<>> /\ chains = [c \in Clients |-> <<>>]
        /\ server = Start /\ verdicts = [c \in Clients |-> <<>>] /\ ended = {}

Arrive(c, p) ==
    /\ phase = "fill" /\ Len(batch) < MaxBatch
    /\ batch' = Append(batch, <<c, p>>)
    /\ chains' = [chains EXCEPT ![c] = Append(@, p)]
    /\ UNCHANGED <<phase, server, verdicts, ended>>

Dispatch == /\ phase = "fill" /\ batch # <<>> /\ phase' = "pass"
            /\ UNCHANGED <<batch, chains, server, verdicts, ended>>

Pass(c) ==
    /\ phase = "pass" /\ chains[c] # <<>> /\ c \notin ended
    /\ LET chain == chains[c]
           p == IF KeepsOrder THEN Head(chain) ELSE chain[Len(chain)]
           s == IF OwnWindow THEN server[c]
                ELSE LET o == CHOOSE o \in Clients : \A x \in Clients : server[x].highest <= server[o].highest
                     IN [server[c] EXCEPT !.highest = server[o].highest, !.received = server[o].received]
           done == Process(s, p)
       IN /\ server' = [server EXCEPT ![c] = [done.state EXCEPT !.connected = TRUE]]
          /\ verdicts' = [verdicts EXCEPT ![c] = Append(@, done.verdict)]
          /\ chains' = [chains EXCEPT ![c] = IF KeepsOrder THEN Tail(chain) ELSE SubSeq(chain, 1, Len(chain) - 1)]
          /\ ended' = IF ~done.state.connected /\ StopsAtGoodbye THEN ended \cup {c} ELSE ended
    /\ UNCHANGED <<phase, batch>>

Gather ==
    /\ phase = "pass" /\ \A c \in Clients : chains[c] = <<>> \/ c \in ended
    /\ phase' = "done"
    /\ server' = [c \in Clients |-> IF c \in ended /\ FreesSlots THEN [server[c] EXCEPT !.connected = FALSE] ELSE server[c]]
    /\ verdicts' = [c \in Clients |-> verdicts[c] \o [i \in 1..Len(chains[c]) |-> "ignored"]]
    /\ chains' = [c \in Clients |-> <<>>]
    /\ UNCHANGED <<batch, ended>>

Next == (\E c \in Clients, p \in Packets : Arrive(c, p)) \/ Dispatch \/ (\E c \in Clients : Pass(c)) \/ Gather
Spec == Init /\ [][Next]_vars

SameAsSerial == phase = "done" => \A c \in Clients :
                    LET alone == Alone(Fresh, Of(batch, c))
                    IN server[c] = alone.state /\ verdicts[c] = alone.verdicts
=============================================================================
