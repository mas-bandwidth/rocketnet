------------------------- MODULE PacketIoSendLayout -------------------------
(***************************************************************************)
(* The trains of one gateway core (gateway/core/packet_io_core.h) with their      *)
(* index arithmetic: S slots of memory, a stack of the free ones, and a    *)
(* queue of the committed ones with three positions that only grow, the    *)
(* slot at position p in queue[p % S]:                                     *)
(*                                                                         *)
(*     [sent, staged)   given to the kernel, answers to come               *)
(*     [staged, tail)   waiting                                            *)
(*                                                                         *)
(* There are Owners * Share slots and an owner holds at most Share of them.*)
(* A train that waited too long is dropped at the front of the queue (Old: *)
(* any may be, at any time).                                               *)
(*                                                                         *)
(* A train the socket had no room for goes back to the front of the queue  *)
(* when its whole submission is answered. See proofs/tla/README-PacketIo.md.      *)
(*                                                                         *)
(* FreeRule selects the code:                                              *)
(*   "settle"  a slot is free when its submission is settled (the code)    *)
(*   "answer"  it is free as soon as its own answer is taken, so new       *)
(*             trains can run the queue over its front while the rest of   *)
(*             the submission is unanswered                                *)
(*   "stage"   it is free as it is given to the kernel, so the layer       *)
(*             above can write the next train over one not yet sent         *)
(* SettleRule:                                                             *)
(*   "keep"    refused trains go back to the front, in order (the code)    *)
(*   "drop"    the whole submission is passed                              *)
(* Socket:                                                                 *)
(*   "any"     the socket may refuse one train and take the next           *)
(*   "full"    once full it stays full for the rest of the submission      *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    Owners,         \* players
    Share,          \* slots each may hold
    StageMax,       \* the most trains in one submission
    MaxTrains,      \* trains the layer above commits
    FreeRule, SettleRule, Socket

ASSUME Owners >= 1 /\ Share >= 1 /\ StageMax >= 1 /\ MaxTrains >= 1
ASSUME FreeRule \in {"settle", "answer", "stage"} /\ SettleRule \in {"keep", "drop"} /\ Socket \in {"any", "full"}

S == Owners * Share
Slots == 0 .. S - 1
OwnerIds == 0 .. Owners - 1
Min(a, b) == IF a < b THEN a ELSE b

VARIABLES
    free,           \* the stack: free[0 .. numFree - 1]
    numFree,
    open,           \* the slot being written, -1 for none
    queue,
    sent, staged, tail,
    owner,          \* who holds each slot, of those held
    inUse,          \* the slots each owner holds
    result,         \* of each slot's last send: "waiting", "done" or "full"
    unanswered,
    socketFull,     \* nothing is given to the kernel until the poll answers
    content,        \* the train each slot's memory holds, 0 for none
    want,           \* ghost: the train committed in each slot
    trains,         \* ghost: trains committed so far, numbered from 1
    kq,             \* the kernel: slots given and not answered
    kfull,          \* the kernel: the socket refused one of this submission
    cq,             \* answers not taken: [slot, answer]
    out,            \* ghost: the trains that left, in order
    failed,         \* ghost: the trains the kernel refused for good, and those that waited too long
    torn            \* ghost: a train left with another's bytes

vars == <<free, numFree, open, queue, sent, staged, tail, owner, inUse, result, unanswered, socketFull,
          content, want, trains, kq, kfull, cq, out, failed, torn>>

coreVars == <<free, numFree, open, queue, sent, staged, tail, owner, inUse, result, unanswered, socketFull>>
kernelVars == <<kq, kfull, cq, out, failed, torn>>

\* packet_io_core_init: slot 0 is on top
Init ==
    /\ free = [i \in Slots |-> S - 1 - i] /\ numFree = S /\ open = -1
    /\ queue = [i \in Slots |-> 0] /\ sent = 0 /\ staged = 0 /\ tail = 0
    /\ owner = [s \in Slots |-> 0] /\ inUse = [o \in OwnerIds |-> 0]
    /\ result = [s \in Slots |-> "waiting"] /\ unanswered = 0 /\ socketFull = FALSE
    /\ content = [s \in Slots |-> 0] /\ want = [s \in Slots |-> 0] /\ trains = 0
    /\ kq = <<>> /\ kfull = FALSE /\ cq = <<>> /\ out = <<>> /\ failed = {} /\ torn = FALSE

-----------------------------------------------------------------------------
(* The layer above.                                                        *)

\* packet_io_begin, and the train is written
Begin(o) ==
    /\ open = -1 /\ inUse[o] < Share /\ trains < MaxTrains
    /\ owner' = [owner EXCEPT ![free[numFree - 1]] = o]
    /\ inUse' = [inUse EXCEPT ![o] = @ + 1]
    /\ open' = free[numFree - 1]
    /\ numFree' = numFree - 1
    /\ content' = [content EXCEPT ![free[numFree - 1]] = trains + 1]
    /\ UNCHANGED <<free, queue, sent, staged, tail, result, unanswered, socketFull, want, trains>>
    /\ UNCHANGED kernelVars

Commit ==
    /\ open # -1
    /\ queue' = [queue EXCEPT ![tail % S] = open]
    /\ tail' = tail + 1
    /\ want' = [want EXCEPT ![open] = trains + 1]
    /\ trains' = trains + 1
    /\ open' = -1
    /\ UNCHANGED <<owner, inUse>>
    /\ UNCHANGED <<free, numFree, sent, staged, result, unanswered, socketFull, content>>
    /\ UNCHANGED kernelVars

Abort ==
    /\ open # -1
    /\ free' = [free EXCEPT ![numFree] = open]
    /\ numFree' = numFree + 1
    /\ inUse' = [inUse EXCEPT ![owner[open]] = @ - 1]
    /\ open' = -1
    /\ UNCHANGED owner
    /\ UNCHANGED <<queue, sent, staged, tail, result, unanswered, socketFull, content, want, trains>>
    /\ UNCHANGED kernelVars

-----------------------------------------------------------------------------
(* The core.                                                               *)

\* stage_sends, n trains
Stage(n) ==
    /\ open = -1 /\ unanswered = 0 /\ ~socketFull
    /\ n \in 1 .. Min(tail - staged, StageMax)
    /\ LET slots == [i \in 1 .. n |-> queue[(staged + i - 1) % S]] IN
       /\ kq' = slots
       /\ result' = [s \in Slots |-> IF \E i \in 1 .. n : slots[i] = s THEN "waiting" ELSE result[s]]
       /\ IF FreeRule = "stage"
          THEN /\ free' = [i \in Slots |-> IF i >= numFree /\ i < numFree + n THEN slots[i - numFree + 1] ELSE free[i]]
               /\ numFree' = numFree + n
               /\ inUse' = [o \in OwnerIds |-> inUse[o] - Cardinality({i \in 1 .. n : owner[slots[i]] = o})]
          ELSE UNCHANGED <<free, numFree, inUse>>
    /\ UNCHANGED owner
    /\ staged' = staged + n
    /\ unanswered' = n
    /\ kfull' = FALSE
    /\ UNCHANGED <<open, queue, sent, tail, socketFull, content, want, trains, cq, out, failed, torn>>

\* settle_sends: from the last position to the first, a refused train moves up to the last free place
RECURSIVE Settle(_, _, _, _)
Settle(position, keep, q, answered) ==
    IF position = sent THEN <<keep, q>>
    ELSE LET slot == q[(position - 1) % S] IN
         IF answered[slot] = "full"
         THEN Settle(position - 1, keep - 1, [q EXCEPT ![(keep - 1) % S] = slot], answered)
         ELSE Settle(position - 1, keep, q, answered)

\* the others go on the free stack, from the last to the first
RECURSIVE FreeSettled(_, _, _, _)
FreeSettled(position, stack, n, answered) ==
    IF position = sent THEN <<stack, n>>
    ELSE LET slot == queue[(position - 1) % S] IN
         IF answered[slot] = "full"
         THEN FreeSettled(position - 1, stack, n, answered)
         ELSE FreeSettled(position - 1, [stack EXCEPT ![n] = slot], n + 1, answered)

\* what each slot's send came to, with every answer there is
Results == [s \in Slots |->
               IF \E i \in 1 .. Len(cq) : cq[i].slot = s
               THEN LET i == CHOOSE i \in 1 .. Len(cq) : cq[i].slot = s
                    IN IF cq[i].answer = "full" THEN "full" ELSE "done"
               ELSE result[s]]

RECURSIVE FreeDone(_, _, _)
FreeDone(q, stack, n) ==
    IF q = <<>> THEN <<stack, n>>
    ELSE IF Head(q).answer = "full" THEN FreeDone(Tail(q), stack, n)
    ELSE FreeDone(Tail(q), [stack EXCEPT ![n] = Head(q).slot], n + 1)

\* complete_send for every answer there is, and settle_sends when it was the last
Take ==
    /\ cq # <<>>
    /\ result' = Results
    /\ socketFull' = (socketFull \/ \E i \in 1 .. Len(cq) : cq[i].answer = "full")
    /\ LET freed == CASE FreeRule = "answer" -> FreeDone(cq, free, numFree)
                   [] FreeRule = "settle" /\ unanswered = Len(cq) -> FreeSettled(staged, free, numFree, Results)
                   [] OTHER -> <<free, numFree>>
       IN /\ free' = freed[1] /\ numFree' = freed[2]
          /\ inUse' = [o \in OwnerIds |-> inUse[o] - Cardinality({i \in numFree .. freed[2] - 1 : owner[freed[1][i]] = o})]
    /\ UNCHANGED owner
    /\ unanswered' = unanswered - Len(cq)
    /\ IF unanswered = Len(cq)
       THEN LET settled == IF SettleRule = "keep" THEN Settle(staged, staged, queue, Results) ELSE <<staged, queue>>
            IN sent' = settled[1] /\ staged' = settled[1] /\ queue' = settled[2]
       ELSE UNCHANGED <<sent, staged, queue>>
    /\ cq' = <<>>
    /\ UNCHANGED <<open, tail, content, want, trains, kq, kfull, out, failed, torn>>

\* the poll answers
Writable ==
    /\ socketFull /\ unanswered = 0
    /\ socketFull' = FALSE
    /\ UNCHANGED <<free, numFree, open, queue, sent, staged, tail, owner, inUse, result, unanswered, content, want, trains>>
    /\ UNCHANGED kernelVars

\* drop_old, one train
Old ==
    /\ open = -1 /\ unanswered = 0 /\ sent < tail
    /\ LET slot == queue[sent % S] IN
       /\ free' = [free EXCEPT ![numFree] = slot]
       /\ inUse' = [inUse EXCEPT ![owner[slot]] = @ - 1]
       /\ failed' = failed \cup {want[slot]}
    /\ numFree' = numFree + 1
    /\ sent' = sent + 1
    /\ staged' = sent + 1
    /\ UNCHANGED <<open, queue, tail, owner, result, unanswered, socketFull, content, want, trains, kq, kfull, cq, out, torn>>

-----------------------------------------------------------------------------
(* The kernel answers a submission in order, reading each train as it goes. *)

Kernel(answer) ==
    /\ kq # <<>>
    /\ LET slot == Head(kq) IN
       /\ kq' = Tail(kq)
       /\ cq' = Append(cq, [slot |-> slot, answer |-> answer])
       /\ (Socket = "full" /\ kfull) => answer = "full"
       /\ kfull' = (kfull \/ answer = "full")
       /\ IF answer = "ok"
          THEN out' = Append(out, content[slot]) /\ torn' = (torn \/ content[slot] # want[slot])
          ELSE UNCHANGED <<out, torn>>
       /\ failed' = IF answer = "error" THEN failed \cup {want[slot]} ELSE failed
    /\ UNCHANGED coreVars /\ UNCHANGED <<content, want, trains>>

Next ==
    \/ \E o \in OwnerIds : Begin(o)
    \/ Commit \/ Abort \/ Take \/ Writable \/ Old
    \/ \E n \in 1 .. StageMax : Stage(n)
    \/ \E answer \in {"ok", "full", "error"} : Kernel(answer)

Spec == Init /\ [][Next]_vars

-----------------------------------------------------------------------------

TypeOK ==
    /\ numFree \in 0 .. S /\ open \in -1 .. S - 1
    /\ sent <= staged /\ staged <= tail
    /\ unanswered \in 0 .. StageMax

FreeSet == {free[i] : i \in 0 .. numFree - 1}
QueueSlots(from, to) == {queue[p % S] : p \in from .. to - 1}

\* a slot is free, open or in the queue, and in one of them
SlotsKept ==
    LET opened == IF open = -1 THEN {} ELSE {open}
    IN /\ FreeSet \cup opened \cup QueueSlots(sent, tail) = Slots
       /\ numFree + Cardinality(opened) + (tail - sent) = S

\* an owner under its share finds a free slot, whatever the others hold
SharesHeld ==
    /\ \A o \in OwnerIds : inUse[o] \in 0 .. Share
    /\ (open = -1 /\ \E o \in OwnerIds : inUse[o] < Share) => numFree > 0

NoTornSend == ~torn

\* every train committed left, failed, or is still in the queue. None leaves twice
OutSet == {out[i] : i \in 1 .. Len(out)}
Accounted ==
    (unanswered = 0) =>
        /\ Len(out) + Cardinality(failed) + (tail - sent) = trains
        /\ OutSet \cup failed \cup {want[s] : s \in QueueSlots(sent, tail)} = 1 .. trains
NoneTwice == Cardinality(OutSet) = Len(out)

InOrder == \A i, j \in 1 .. Len(out) : i < j => out[i] < out[j]

\* no committed slot is written over in the queue
QueueFits == tail - sent <= S

\* reached: a refused train, and a queue that wrapped with some of its submission kept
WitnessNeverKept == ~(socketFull /\ unanswered = 0 /\ sent > S /\ tail - sent > 1)

=============================================================================
