---------------------------- MODULE MCRNTakeover ----------------------------
(***************************************************************************)
(* Three clients with two tokens each on a server of two places.           *)
(* README-RNTakeover.md.                                                   *)
(***************************************************************************)
EXTENDS RNTakeover, TLC

CONSTANTS a, b, c

\* the clients are alike
Sym == Permutations(Clients)

=============================================================================
