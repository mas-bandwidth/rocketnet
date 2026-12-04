------------------------ MODULE MCClientConnectionSym ------------------------
(***************************************************************************)
(* The S-environment safety runs (MCClientConnectionS*.cfg) at a size that *)
(* finishes.  The weekly tlc-debt run of 2026-11-28 stopped MCClientConn-  *)
(* ectionSNone and MCClientConnectionSArbitrary at their 96 h deadline     *)
(* (2.18e9 and 1.47e9 distinct states, queues still near 2e8), after the   *)
(* early send and the connect clock (W2-51, revision 1.1) grew every S run *)
(* three to five times.  Two reductions here keep every safety property    *)
(* the S runs check exactly as strong; neither applies to a liveness run.  *)
(*                                                                         *)
(* Symmetry.  A session nonce and a server session id are fresh values: a  *)
(* nonce is taken from FreshNonce, an id from FreshId, and every use       *)
(* compares them for equality or set membership only (no order, no        *)
(* arithmetic, no CHOOSE).  The S cfgs replace the pools 1..MaxNonces and  *)
(* 1..MaxIds with the model values below and declare Symmetry; the         *)
(* invariants and the action properties the S runs check name no single   *)
(* nonce or id, so a permuted state satisfies them iff the state does.     *)
(* NoKeys and NoMap keep 0 for "none", which is outside both pools.        *)
(*                                                                         *)
(* DeadView.  A variable whose value no guard and no checked property      *)
(* reads before an assignment overwrites it is dead; two states that       *)
(* differ only there have the same futures, so the VIEW drops it.  Under   *)
(* Spec (not the witnesses' specs):                                         *)
(*   - at or below 0 (Down), the only way back up is AppConnect, which     *)
(*     assigns cKept, cLatest, cAltLatest, cIndex, cSinceSend, cSinceRecv, *)
(*     cAge, cSeen, cFam, cReqFams, cEarly and cEarlySends; no Down step   *)
(*     reads them (ClientSend, ClientEarlySend, ClientRecvCookie, the      *)
(*     challenge, denied and session receives and Tick's timers are gated  *)
(*     on states 1..4; ServerSendSession only removes from cSeen, so       *)
(*     AcceptedUnderLiveKeys cannot hold an accept there);                 *)
(*   - cAge is read only in DeadlineStates (1..2), and states 3 and 4 are  *)
(*     left only downwards;                                                *)
(*   - cEarly and cEarlySends change only in 2 and 3 (and are FALSE and 0  *)
(*     in 1, from AppConnect).                                             *)
(* The invariants that read a dropped variable in every state (OneRequest- *)
(* Family, CommitsOnAnswer, EarlySendPerAdvance) read a value that is      *)
(* frozen outside the states where the VIEW keeps it, so the first state   *)
(* of any behaviour that violates one is a state the VIEW distinguishes.   *)
(* The reversed witnesses run through this module at each S size           *)
(* (README-ClientConnection.md lists them).                                *)
(***************************************************************************)
EXTENDS MCClientConnection, TLC

CONSTANTS n1, n2, i1, i2

SymNonces == {n1, n2}
SymIds    == {i1, i2}
Symmetry  == Permutations(SymNonces) \cup Permutations(SymIds)

Down == cstate <= 0

DeadView ==
    <<cstate, cAttempt,
      IF Down THEN "none" ELSE cKept, IF Down THEN "none" ELSE cLatest,
      IF Down THEN FALSE ELSE cAltLatest, cKeys, cEph, IF Down THEN FALSE ELSE cIndex,
      IF Down THEN 0 ELSE cSinceSend, IF Down THEN 0 ELSE cSinceRecv,
      IF cstate \in DeadlineStates THEN cAge ELSE 0,
      IF Down THEN {} ELSE cSeen, cPayloadDelivered, cDiscPending, cDiscKeys, cLostKinds,
      IF Down THEN "none" ELSE cFam, IF Down THEN {} ELSE cReqFams,
      IF cstate \in {2, 3} THEN cEarly ELSE FALSE,
      IF cstate \in {2, 3} THEN cEarlySends ELSE 0,
      serverVars, c2sVars, s2cVars>>
=============================================================================
