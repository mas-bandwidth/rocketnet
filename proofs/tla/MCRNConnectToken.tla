------------------------- MODULE MCRNConnectToken -------------------------
(***************************************************************************)
(* The committed runs of RNConnectToken: two servers, one of them          *)
(* compromised in the passing control so a leaked key is shown to admit    *)
(* only to its own server, two public field values, two mints.  The       *)
(* Broken cfgs set Plant; each must fail its named invariant.  The Reach  *)
(* cfg names NothingAdmitted and must fail: an honest token is admitted.   *)
(***************************************************************************)
EXTENDS RNConnectToken

CONSTANTS s1, s2
MCServers == {s1, s2}
MCFields == {1, 2}
=============================================================================
