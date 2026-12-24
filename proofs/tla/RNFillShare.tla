---------------------------- MODULE RNFillShare ----------------------------
(***************************************************************************)
(* The numbers a line of game threads takes from a shared counter,         *)
(* rocketnet_fill_share_t in sdk/rocketnet_fill_phase.h, as the io_uring   *)
(* send banks claim their slots with it                                    *)
(* (rocketnet_uring_send_queue_claim in                                    *)
(* sdk/rocketnet_uring_send_queue.cpp).                                    *)
(*                                                                         *)
(* A thread takes the next number of its line's share.  When the share is  *)
(* spent it claims Share numbers with one add on the shared counter, or    *)
(* one when the counter has reached Spare, and gives the line what it does *)
(* not use itself.  Two threads of one line may find the share spent       *)
(* together, claim together and give in either order.                      *)
(*                                                                         *)
(* The line is a pair, the next number left and the end of the share: the  *)
(* two halves of one 64 bit word, so each step on it is one               *)
(* compare-and-swap.  A failed compare-and-swap reads again and changes    *)
(* nothing, so it is no step here.  The main thread's reset runs with the  *)
(* game threads joined and is not modelled: every fill starts at Init.     *)
(*                                                                         *)
(* Checked claims:                                                         *)
(*   Once     no number is used twice.                                    *)
(*   InBank   no number at or past Slots is used.                          *)
(*   Rising   what one thread uses only rises, so packets one thread       *)
(*            stages for a client leave in the order it staged them.       *)
(*                                                                         *)
(* KeepRule is the code's ("code"), or one of two that break Rising:       *)
(*   "noend"  a claim is given to a spent line even when a later share has *)
(*            been there;                                                  *)
(*   "own"    a thread that finds another's share unspent uses its own     *)
(*            claim all the same.                                          *)
(***************************************************************************)
EXTENDS Integers, FiniteSets

CONSTANTS Threads, Slots, Share, Spare, MaxUses, KeepRule

ASSUME Slots \in Nat /\ Share \in 2..Slots /\ Spare \in 0..Slots /\ MaxUses \in Nat
ASSUME KeepRule \in {"code", "noend", "own"}

VARIABLES count,                 \* the shared counter
          next, end,             \* the line's word
          pc, big, first, last,  \* per thread; last is ghost: the number it used last
          uses,                  \* per thread: calls done
          used, twice, fell      \* ghost

vars == <<count, next, end, pc, big, first, last, uses, used, twice, fell>>

Init ==
    /\ count = 0
    /\ next = 0
    /\ end = 0
    /\ pc = [t \in Threads |-> "idle"]
    /\ big = [t \in Threads |-> FALSE]
    /\ first = [t \in Threads |-> 0]
    /\ last = [t \in Threads |-> -1]
    /\ uses = [t \in Threads |-> 0]
    /\ used = {}
    /\ twice = FALSE
    /\ fell = FALSE

Use(t, n) ==
    /\ used' = used \cup {n}
    /\ twice' = (twice \/ n \in used)
    /\ fell' = (fell \/ n <= last[t])
    /\ last' = [last EXCEPT ![t] = n]
    /\ uses' = [uses EXCEPT ![t] = @ + 1]
    /\ pc' = [pc EXCEPT ![t] = "idle"]

(* the next of an unspent share *)
Take(t) ==
    /\ pc[t] = "idle"
    /\ uses[t] < MaxUses
    /\ next < end
    /\ Use(t, next)
    /\ next' = next + 1
    /\ UNCHANGED <<count, end, big, first>>

(* a spent share *)
Spent(t) ==
    /\ pc[t] = "idle"
    /\ uses[t] < MaxUses
    /\ next >= end
    /\ pc' = [pc EXCEPT ![t] = "look"]
    /\ UNCHANGED <<count, next, end, big, first, last, uses, used, twice, fell>>

(* the read that chooses between a share and one number: others may add after it *)
Look(t) ==
    /\ pc[t] = "look"
    /\ big' = [big EXCEPT ![t] = count < Spare]
    /\ pc' = [pc EXCEPT ![t] = "claim"]
    /\ UNCHANGED <<count, next, end, first, last, uses, used, twice, fell>>

(* the add on the shared counter, refused at the end of the bank *)
Claim(t) ==
    /\ pc[t] = "claim"
    /\ count' = count + (IF big[t] THEN Share ELSE 1)
    /\ first' = [first EXCEPT ![t] = count]
    /\ IF count >= Slots
       THEN /\ pc' = [pc EXCEPT ![t] = "idle"]
            /\ uses' = [uses EXCEPT ![t] = @ + 1]
       ELSE /\ pc' = [pc EXCEPT ![t] = "keep"]
            /\ UNCHANGED uses
    /\ UNCHANGED <<next, end, big, last, used, twice, fell>>

ClaimEnd(t) ==
    LET e == first[t] + (IF big[t] THEN Share ELSE 1)
    IN IF e < Slots THEN e ELSE Slots

(* the thread uses the first of its claim and gives the line the rest, or *)
(* leaves the claim unused and takes from the share it found              *)
Keep(t) ==
    /\ pc[t] = "keep"
    /\ IF KeepRule # "noend" /\ first[t] < end
       THEN Use(t, first[t]) /\ UNCHANGED <<next, end>>
       ELSE IF next < end
       THEN IF KeepRule # "own"
            THEN /\ pc' = [pc EXCEPT ![t] = "idle"]
                 /\ UNCHANGED <<next, end, last, uses, used, twice, fell>>
            ELSE Use(t, first[t]) /\ UNCHANGED <<next, end>>
       ELSE /\ Use(t, first[t])
            /\ next' = first[t] + 1
            /\ end' = ClaimEnd(t)
    /\ UNCHANGED <<count, big, first>>

Done == /\ \A t \in Threads : pc[t] = "idle" /\ uses[t] = MaxUses
        /\ UNCHANGED vars

Next == (\E t \in Threads : Take(t) \/ Spent(t) \/ Look(t) \/ Claim(t) \/ Keep(t)) \/ Done

Spec == Init /\ [][Next]_vars

TypeOK ==
    /\ count \in Nat /\ next \in Nat /\ end \in 0..Slots
    /\ pc \in [Threads -> {"idle", "look", "claim", "keep"}]
    /\ big \in [Threads -> BOOLEAN]
    /\ uses \in [Threads -> 0..MaxUses]

Once == ~twice
InBank == \A n \in used : n < Slots
Rising == ~fell

=============================================================================
