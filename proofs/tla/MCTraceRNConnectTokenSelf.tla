------------------------ MODULE MCTraceRNConnectTokenSelf ------------------------
(***************************************************************************)
(* The trace check's own controls for RNConnectToken, before any code      *)
(* writes a trace: a hand-written record of the backend minting a token    *)
(* for s1, s1 admitting it, s1 refusing it with its expiry rewritten, s2   *)
(* refusing it with the key id rewritten to s2's, s1 refusing a version 2  *)
(* token, the attacker minting under s2's compromised key and s2 admitting *)
(* that forgery must be accepted (MCTraceRNConnectTokenSelf.cfg), and the  *)
(* same record with the rewritten expiry admitted must be rejected at that *)
(* record (MCTraceRNConnectTokenSelfBrokenRewrite.cfg, TraceConsistent).   *)
(* Each record carries the op, the action and its arguments, and every     *)
(* variable.                                                               *)
(***************************************************************************)
EXTENDS TraceRNConnectToken, TLC

Rec(op, act, args, st) == [op |-> op, act |-> act, args |-> args, state |-> st]
V2Seal2(s, f) == [n |-> 0, sk |-> "v2", sad |-> <<2, f, s>>]
SealW(n, s, f) == [n |-> n, sk |-> s, sad |-> <<3, f, s>>]
Tok(ver, f, kid, w) == [ver |-> ver, f |-> f, kid |-> kid, n |-> w.n, sk |-> w.sk, sad |-> w.sad]

W0 == {V2Seal2("s1", 1), V2Seal2("s1", 2), V2Seal2("s2", 1), V2Seal2("s2", 2)}
M1 == SealW(1, "s1", 1)
T1 == Tok(3, 1, "s1", M1)
F2 == SealW(2, "s2", 2)
T2 == Tok(3, 2, "s2", F2)

V1 == [minted |-> {}, wire |-> W0, accepted |-> {}, next |-> 1]
S1 == Rec("init", "init", << >>, V1)

\* Mint("s1", 1): token 1, sealed under s1's key over its own public bytes
V2 == [V1 EXCEPT !.minted = {[srv |-> "s1", tok |-> T1]}, !.wire = W0 \cup {M1}, !.next = 2]
S2 == Rec("mint", "Mint", <<"s1", 1>>, V2)

\* Admit("s1", token 1 as minted)
V3 == [V2 EXCEPT !.accepted = {<<"s1", T1>>}]
S3 == Rec("present", "Admit", <<"s1", T1>>, V3)

\* Refuse("s1", token 1 with its expiry rewritten): the seal does not open
S4 == Rec("present", "Refuse", <<"s1", Tok(3, 2, "s1", M1)>>, V3)

\* Refuse("s2", token 1 with s2's key id): the seal is under s1's key
S5 == Rec("present", "Refuse", <<"s2", Tok(3, 1, "s2", M1)>>, V3)

\* Refuse("s1", a version 2 token of the previous deployment)
S6 == Rec("present", "Refuse", <<"s1", Tok(2, 1, "s1", V2Seal2("s1", 1))>>, V3)

\* AttackerMint("s2", 2): sealed under s2's compromised key
V7 == [V3 EXCEPT !.wire = W0 \cup {M1, F2}, !.next = 3]
S7 == Rec("attacker_mint", "AttackerMint", <<"s2", 2>>, V7)

\* Admit("s2", the forgery): a leaked key admits to its own server
V8 == [V7 EXCEPT !.accepted = {<<"s1", T1>>, <<"s2", T2>>}]
S8 == Rec("present", "Admit", <<"s2", T2>>, V8)

GoodLog == << S1, S2, S3, S4, S5, S6, S7, S8 >>

\* the open without the associated data: the rewritten expiry admitted
B4 == Rec("present", "Admit", <<"s1", Tok(3, 2, "s1", M1)>>,
          [V3 EXCEPT !.accepted = {<<"s1", T1>>, <<"s1", Tok(3, 2, "s1", M1)>>}])

BadLog == << S1, S2, S3, B4 >>
=============================================================================
