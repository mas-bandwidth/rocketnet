-------------------------- MODULE MCRNFillPhaseSym --------------------------
(***************************************************************************)
(* The three-filler runs of RNFillPhase with symmetry reduction.           *)
(* MCRNFillPhaseN3.cfg (three main operations, one fill call per filler)   *)
(* and MCRNFillPhaseN3Fills.cfg (one main operation, two fill calls per    *)
(* filler) replace the single three-filler run that did not finish: at    *)
(* three main operations and two fill calls it passed 40 million distinct  *)
(* states in 15 minutes with its queue still growing, and the weekly run   *)
(* of 2026-12-02 was still in it after 17 hours.                           *)
(*                                                                         *)
(* f1 and f3 count on fills_in line 0 and f2 on line 1 (MCLineChoice);     *)
(* nothing else in RNFillPhase names a filler or a client: Next ranges     *)
(* over Fillers and Clients, the invariants quantify over them, and the    *)
(* one CHOOSE over Clients is Init's don't-care client of an idle filler.  *)
(* So swapping f1 with f3, or c1 with c2, maps a behaviour to a behaviour  *)
(* and keeps every invariant's value: Symmetry is sound for the safety     *)
(* the runs check (they check no liveness).                               *)
(***************************************************************************)
EXTENDS MCRNFillPhase, TLC

Symmetry == Permutations({f1, f3}) \cup Permutations(Clients)
=============================================================================
