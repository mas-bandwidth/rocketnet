--------------------- MODULE PacketIoReceiveLayoutTrace ---------------------
(***************************************************************************)
(* Holds a run of the code (gateway/test/packet_io_walk.cpp) to              *)
(* PacketIoReceiveLayout: each event is a step of the model, and every     *)
(* index, entry and buffer the code reports is the model's. A run that     *)
(* differs stops the check at the event that does.                         *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, PacketIoReceiveLayoutTraceData

CONSTANTS B, TailWrap, BatchMax, MaxArrive, ReleaseRule

VARIABLES arrived, sock, armed, stopping, cq, brHead, brTail, entries, content, batch, view,
          reading, delivered, dup, cursor

R == INSTANCE PacketIoReceiveLayout

traceVars == <<arrived, sock, armed, stopping, cq, brHead, brTail, entries, content, batch, view,
               reading, delivered, dup, cursor>>

Matches(e) ==
    /\ brHead = e.head /\ brTail = e.tail
    /\ [i \in 1 .. B |-> entries[i - 1]] = e.entries
    /\ [i \in 1 .. B |-> content[i - 1]] = e.content
    /\ batch = e.batch /\ view = e.view

MatchesNext(e) ==
    /\ brHead' = e.head /\ brTail' = e.tail
    /\ [i \in 1 .. B |-> entries'[i - 1]] = e.entries
    /\ [i \in 1 .. B |-> content'[i - 1]] = e.content
    /\ batch' = e.batch /\ view' = e.view

Init == /\ R!Init /\ cursor = 1 /\ Trace[1].op = "init" /\ Matches(Trace[1])

Step(e) ==
    \/ e.op = "arrive" /\ R!Arrive
    \/ e.op = "receive" /\ R!KernelReceive
    \/ e.op = "none" /\ R!KernelNoBuffers
    \/ e.op = "cancel" /\ R!KernelCancel
    \/ e.op = "begin" /\ (R!FirstBegin \/ R!Begin)
    \/ e.op = "take" /\ R!Take
    \/ e.op = "stop" /\ R!Stop

Next ==
    \/ /\ cursor < Len(Trace)
       /\ Step(Trace[cursor + 1])
       /\ MatchesNext(Trace[cursor + 1])
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

TypeOK == R!TypeOK
NoTornRead == R!NoTornRead
BuffersKept == R!BuffersKept
NoDoubleTake == R!NoDoubleTake
InOrder == R!InOrder
Accounted == R!Accounted

=============================================================================
