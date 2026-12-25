---------------------- MODULE PacketIoSendLayoutTrace ----------------------
(***************************************************************************)
(* Holds a run of the code (gateway/test/packet_io_walk.cpp) to              *)
(* PacketIoSendLayout: each event is a step of the model, and every        *)
(* index, stack and queue entry the code reports is the model's. A run     *)
(* that differs stops the check at the event that does.                    *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, PacketIoSendLayoutTraceData

CONSTANTS Owners, Share, StageMax, MaxTrains, FreeRule, SettleRule, Socket

VARIABLES free, numFree, open, queue, sent, staged, tail, owner, inUse, result, unanswered, socketFull,
          content, want, trains, kq, kfull, cq, out, failed, torn, cursor

M == INSTANCE PacketIoSendLayout
S == M!S

traceVars == <<free, numFree, open, queue, sent, staged, tail, owner, inUse, result, unanswered, socketFull,
               content, want, trains, kq, kfull, cq, out, failed, torn, cursor>>

\* a place of the stack or the queue nobody has used is not compared: only the live ones mean anything
Matches(e) ==
    /\ numFree = e.numFree /\ [i \in 1 .. numFree |-> free[i - 1]] = e.free
    /\ open = e.open
    /\ sent = e.sent /\ staged = e.staged /\ tail = e.tail
    /\ [i \in 1 .. tail - sent |-> queue[(sent + i - 1) % S]] = e.queue
    /\ unanswered = e.unanswered /\ socketFull = e.socketFull
    /\ [i \in 1 .. S |-> content[i - 1]] = e.content
    /\ [i \in 1 .. Owners |-> inUse[i - 1]] = e.inUse
    /\ Len(out) = e.sentTrains
    /\ e.sentTrains > 0 => out[Len(out)] = e.lastSent

MatchesNext(e) ==
    /\ numFree' = e.numFree /\ [i \in 1 .. numFree' |-> free'[i - 1]] = e.free
    /\ open' = e.open
    /\ sent' = e.sent /\ staged' = e.staged /\ tail' = e.tail
    /\ [i \in 1 .. tail' - sent' |-> queue'[(sent' + i - 1) % S]] = e.queue
    /\ unanswered' = e.unanswered /\ socketFull' = e.socketFull
    /\ [i \in 1 .. S |-> content'[i - 1]] = e.content
    /\ [i \in 1 .. Owners |-> inUse'[i - 1]] = e.inUse
    /\ Len(out') = e.sentTrains
    /\ e.sentTrains > 0 => out'[Len(out')] = e.lastSent

Init == /\ M!Init /\ cursor = 1 /\ Trace[1].op = "init" /\ Matches(Trace[1])

Step(e) ==
    \/ e.op = "begin" /\ M!Begin(e.owner)
    \/ e.op = "commit" /\ M!Commit
    \/ e.op = "abort" /\ M!Abort
    \/ e.op = "stage" /\ M!Stage(e.n)
    \/ e.op = "ok" /\ M!Kernel("ok")
    \/ e.op = "full" /\ M!Kernel("full")
    \/ e.op = "error" /\ M!Kernel("error")
    \/ e.op = "take" /\ M!Take
    \/ e.op = "writable" /\ M!Writable
    \/ e.op = "old" /\ M!Old

Next ==
    \/ /\ cursor < Len(Trace)
       /\ Step(Trace[cursor + 1])
       /\ MatchesNext(Trace[cursor + 1])
       /\ cursor' = cursor + 1
    \/ /\ cursor = Len(Trace)
       /\ UNCHANGED traceVars

Spec == Init /\ [][Next]_traceVars

TypeOK == M!TypeOK
SlotsKept == M!SlotsKept
QueueFits == M!QueueFits
SharesHeld == M!SharesHeld
NoTornSend == M!NoTornSend
Accounted == M!Accounted
NoneTwice == M!NoneTwice

=============================================================================
