----------------------- MODULE PacketIoReceiveLayout -----------------------
(***************************************************************************)
(* The receive buffers of one gateway core (gateway/core/packet_io_core.h) with   *)
(* their index arithmetic. The kernel takes buffers from a ring of B       *)
(* entries and fills one for each run of packets. The core hands them up   *)
(* as a batch, and gives the batch back at the start of its next update.   *)
(* See proofs/tla/README-PacketIo.md.                                             *)
(*                                                                         *)
(* The entry for counter c is c & (B - 1). The kernel's head and the       *)
(* core's tail are 16 bit counters that wrap (TailWrap, 65536 in the       *)
(* kernel and smaller here).                                               *)
(*                                                                         *)
(* One step is one thing the code or the kernel does whole: Begin is an    *)
(* update up to its system call, Take is the rest of it.                   *)
(*                                                                         *)
(* ReleaseRule selects the code:                                           *)
(*   "next"   the batch goes back at the next update (the code)            *)
(*   "early"  it goes back as it is handed up, so the kernel fills a       *)
(*            buffer the layer above is still reading                      *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets

CONSTANTS
    B,              \* buffers. create refuses all but a power of two
    TailWrap,       \* where the ring's counters wrap
    BatchMax,       \* the most buffers one update hands up
    MaxArrive,      \* runs the network sends
    ReleaseRule

ASSUME B >= 1 /\ TailWrap > B /\ BatchMax >= 1 /\ MaxArrive >= 1
ASSUME ReleaseRule \in {"next", "early"}

Bufs == 0 .. B - 1

RECURSIVE And(_, _)
And(x, y) == IF x = 0 \/ y = 0 THEN 0
             ELSE 2 * And(x \div 2, y \div 2) + (IF x % 2 = 1 /\ y % 2 = 1 THEN 1 ELSE 0)

Entry(c) == And(c, B - 1)
Min(a, b) == IF a < b THEN a ELSE b

VARIABLES
    arrived,        \* runs sent so far, numbered from 1
    sock,           \* the runs waiting in the socket
    armed,          \* the kernel holds the receive
    stopping,
    cq,             \* completions: the buffer, or End
    brHead,         \* the kernel's counter
    brTail,         \* the core's
    entries,        \* the buffer each ring entry names
    content,        \* the run each buffer holds, 0 for none
    batch,          \* the buffers the layer above is reading, in order
    view,           \* ghost: the runs they held when handed up
    reading,        \* the layer above has the batch
    delivered,      \* ghost: the runs handed up, in order
    dup             \* ghost: the kernel took a buffer that was not in the ring

vars == <<arrived, sock, armed, stopping, cq, brHead, brTail, entries, content, batch, view,
          reading, delivered, dup>>

End == -1

\* packet_io_core_init adds buffer b at counter b
InitEntry(e) == LET bs == {b \in Bufs : Entry(b) = e}
                IN IF bs = {} THEN 0 ELSE CHOOSE b \in bs : \A c \in bs : c <= b

Init ==
    /\ arrived = 0 /\ sock = <<>> /\ armed = FALSE /\ stopping = FALSE /\ cq = <<>>
    /\ brHead = 0 /\ brTail = B % TailWrap
    /\ entries = [e \in Bufs |-> InitEntry(e)]
    /\ content = [b \in Bufs |-> 0]
    /\ batch = <<>> /\ view = <<>> /\ reading = FALSE /\ delivered = <<>> /\ dup = FALSE

RingCount == (brTail - brHead) % TailWrap
InCq == {cq[i] : i \in 1 .. Len(cq)} \ {End}
InBatch == {batch[i] : i \in 1 .. Len(batch)}

-----------------------------------------------------------------------------
(* The network and the kernel.                                             *)

Arrive ==
    /\ arrived < MaxArrive
    /\ arrived' = arrived + 1
    /\ sock' = Append(sock, arrived + 1)
    /\ UNCHANGED <<armed, stopping, cq, brHead, brTail, entries, content, batch, view, reading, delivered, dup>>

\* the kernel fills the buffer at its head's entry
KernelReceive ==
    /\ armed /\ sock # <<>> /\ RingCount > 0
    /\ LET b == entries[Entry(brHead)] IN
       /\ content' = [content EXCEPT ![b] = Head(sock)]
       /\ cq' = Append(cq, b)
       /\ dup' = (dup \/ b \in InCq \/ (ReleaseRule = "next" /\ b \in InBatch))
    /\ brHead' = (brHead + 1) % TailWrap
    /\ sock' = Tail(sock)
    /\ UNCHANGED <<arrived, armed, stopping, brTail, entries, batch, view, reading, delivered>>

\* none left: the receive ends, and the run stays in the socket
KernelNoBuffers ==
    /\ armed /\ sock # <<>> /\ RingCount = 0
    /\ armed' = FALSE
    /\ cq' = Append(cq, End)
    /\ UNCHANGED <<arrived, sock, stopping, brHead, brTail, entries, content, batch, view, reading, delivered, dup>>

KernelCancel ==
    /\ armed /\ stopping
    /\ armed' = FALSE
    /\ cq' = Append(cq, End)
    /\ UNCHANGED <<arrived, sock, stopping, brHead, brTail, entries, content, batch, view, reading, delivered, dup>>

-----------------------------------------------------------------------------
(* The core.                                                               *)

\* add_buffer for each of bs, then publish_buffers
RECURSIVE AddAll(_, _, _)
AddAll(bs, ents, tail) ==
    IF bs = <<>> THEN <<ents, tail>>
    ELSE AddAll(Tail(bs), [ents EXCEPT ![Entry(tail)] = Head(bs)], (tail + 1) % TailWrap)

\* the core knows the receive ended only when it takes the completion
Known == armed \/ End \in {cq[i] : i \in 1 .. Len(cq)}

\* packet_io_update up to the system call: release_batch, arm_receive
Begin ==
    /\ reading
    /\ reading' = FALSE
    /\ LET added == IF ReleaseRule = "next" THEN AddAll(batch, entries, brTail) ELSE <<entries, brTail>>
       IN entries' = added[1] /\ brTail' = added[2]
    /\ batch' = <<>> /\ view' = <<>>
    /\ armed' = (armed \/ (~Known /\ ~stopping))
    /\ UNCHANGED <<arrived, sock, stopping, cq, brHead, content, delivered, dup>>

\* the first packet_io_update has no batch to give back
FirstBegin ==
    /\ ~reading /\ ~Known /\ ~stopping /\ batch = <<>> /\ cq = <<>>
    /\ armed' = TRUE
    /\ UNCHANGED <<arrived, sock, stopping, cq, brHead, brTail, entries, content, batch, view, reading, delivered, dup>>

\* the completions one update takes: up to the BatchMax'th buffer, and the ends before the next one
RECURSIVE TakeCount(_, _)
TakeCount(q, room) ==
    IF q = <<>> THEN 0
    ELSE IF Head(q) = End THEN 1 + TakeCount(Tail(q), room)
    ELSE IF room = 0 THEN 0
    ELSE 1 + TakeCount(Tail(q), room - 1)

\* packet_io_update from the system call on: take_completions, and the batch is handed up
Take ==
    /\ ~reading
    /\ Known \/ cq # <<>> \/ stopping
    /\ LET n == TakeCount(cq, BatchMax)
           taken == SelectSeq(SubSeq(cq, 1, n), LAMBDA c : c # End)
           runs == [i \in 1 .. Len(taken) |-> content[taken[i]]]
           added == IF ReleaseRule = "early" THEN AddAll(taken, entries, brTail) ELSE <<entries, brTail>>
       IN /\ cq' = SubSeq(cq, n + 1, Len(cq))
          /\ batch' = taken
          /\ view' = runs
          /\ delivered' = delivered \o runs
          /\ entries' = added[1] /\ brTail' = added[2]
    /\ reading' = TRUE
    /\ UNCHANGED <<arrived, sock, armed, stopping, brHead, content, dup>>

\* packet_io_stop, called between updates
Stop ==
    /\ reading /\ ~stopping
    /\ stopping' = TRUE
    /\ UNCHANGED <<arrived, sock, armed, cq, brHead, brTail, entries, content, batch, view, reading, delivered, dup>>

Next == Arrive \/ KernelReceive \/ KernelNoBuffers \/ KernelCancel \/ FirstBegin \/ Begin \/ Take \/ Stop

Spec == Init /\ [][Next]_vars

Fair ==
    /\ WF_vars(KernelReceive) /\ WF_vars(KernelNoBuffers)
    /\ WF_vars(FirstBegin) /\ WF_vars(Begin) /\ WF_vars(Take)

FairSpec == Spec /\ Fair

-----------------------------------------------------------------------------

TypeOK ==
    /\ arrived \in 0 .. MaxArrive
    /\ armed \in BOOLEAN /\ stopping \in BOOLEAN /\ reading \in BOOLEAN /\ dup \in BOOLEAN
    /\ brHead \in 0 .. TailWrap - 1 /\ brTail \in 0 .. TailWrap - 1
    /\ entries \in [Bufs -> Bufs]
    /\ content \in [Bufs -> 0 .. MaxArrive]
    /\ Len(batch) <= BatchMax

\* what the layer above reads is what it was handed
NoTornRead == \A i \in 1 .. Len(batch) : content[batch[i]] = view[i]

\* a buffer is in the ring, in a completion or in the batch, and in one of them
BuffersKept ==
    ReleaseRule = "next" =>
        RingCount + Cardinality(InCq) + Cardinality(InBatch) = B

NoDoubleTake == ~dup

\* every run is handed up once, in order
InOrder == delivered = [i \in 1 .. Len(delivered) |-> i]

Accounted == arrived = Len(sock) + Len(SelectSeq(cq, LAMBDA c : c # End)) + Len(delivered)

\* the completion ring holds a receive for every buffer and an end
CompletionsFit == Len(cq) <= B + 1

\* a core that keeps updating hands up everything that arrives, unless it stops
AllDelivered == (arrived = MaxArrive) ~> (stopping \/ Len(delivered) = MaxArrive)

\* reached: the counters wrapped, and the buffers ran out
WitnessNeverWraps == ~(brTail < brHead /\ Len(delivered) > B)
WitnessNeverEmpty == ~(End \in {cq[i] : i \in 1 .. Len(cq)} /\ ~stopping)

=============================================================================
