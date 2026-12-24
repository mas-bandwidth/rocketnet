-------------------------- MODULE TraceRNFillShare ---------------------------
(***************************************************************************)
(* The trace check of RNFillShare (README-TraceCheck.md).  TraceLog is     *)
(* the record sequence tests/tla_trace_fill_share.cpp writes: one          *)
(* record per step, with the operation the walk called (op), the walk's    *)
(* arguments to it (args), the model action the code's own result says it  *)
(* took (act), and every model variable after it (state).  Record 1 is     *)
(* "init".                                                                 *)
(* The word (next, end) and what take and keep answer are the              *)
(* code's (rocketnet_fill_share_t); the shared counter, the look at it and *)
(* the add on it are the walk's, as the caller does them.                  *)
(*                                                                         *)
(* TraceStep allows only the recorded action with the recorded arguments,  *)
(* and only when the operation can be that action (OpActs): a step that    *)
(* did one thing but landed in a state another action allows is rejected.  *)
(* The step must be a Next step too, so Next's ranges and guards around an *)
(* action hold for the recorded arguments.  A state that names fewer or    *)
(* other fields than VarsRec never matches, and a record that is not       *)
(* [op, act, args, state] fails the ASSUME: an                             *)
(* under-logged harness fails red, never green.                            *)
(*                                                                         *)
(* A copy changes only EXTENDS, VarsRec, OpActs, Act and the row's reach   *)
(* predicates; tools/tla_trace_check.py compares the rest with this text   *)
(* and checks the shapes of those.                                         *)
(*                                                                         *)
(* When no step matches, TraceReject sets rejected, so TraceConsistent     *)
(* fails; the behaviour TLC prints ends at ti, the last record that        *)
(* matched, and record ti + 1 is the first code step that is not a model   *)
(* step.  At the last record the trace stutters (TraceDone).  Nothing here *)
(* quantifies over the log in a state formula, and nothing reads TraceLog  *)
(* but Trace (below).                                                      *)
(***************************************************************************)
EXTENDS RNFillShare, Sequences

CONSTANT TraceLog

\* the log as a definition of no arguments, which TLC evaluates once when
\* it starts; every formula below reads Trace, never TraceLog. Read through
\* the substituted constant, TLC rebuilds the whole log at each access, and a
\* 3200-record trace takes 68 s instead of 3 s (bench-nyc-6, 2026-11-12)
Trace == TraceLog

\* checked once, when TLC starts
ASSUME /\ Len(TraceLog) >= 2
       /\ \A n \in DOMAIN TraceLog : DOMAIN TraceLog[n] = {"op", "act", "args", "state"}

VARIABLES ti,        \* the index of the record the state matches
          rejected   \* the record after ti is not a model step

\* every model variable by the field name the harness writes
VarsRec == [count |-> count, next |-> next, end |-> end, pc |-> pc, big |-> big, first |-> first,
            last |-> last, uses |-> uses, used |-> used, twice |-> twice, fell |-> fell]

\* the actions each operation of the code can be
OpActs == [take |-> {"Take", "Spent"}, look |-> {"Look"}, claim |-> {"Claim"}, keep |-> {"Keep"}]

\* the action a record names, with the record's arguments; a name this CASE
\* lacks stops TLC with an error
Act(a, x) == CASE a = "Take" -> Take(x[1])
               [] a = "Spent" -> Spent(x[1])
               [] a = "Look" -> Look(x[1])
               [] a = "Claim" -> Claim(x[1])
               [] a = "Keep" -> Keep(x[1])

TraceInit ==
    /\ Init
    /\ ti = 1
    /\ rejected = (Trace[1].op # "init" \/ Trace[1].act # "init" \/ Trace[1].args # <<>>
                   \/ VarsRec # Trace[1].state)

TraceStep ==
    /\ ~rejected
    /\ ti < Len(Trace)
    /\ LET r == Trace[ti + 1]
       IN /\ r.op \in DOMAIN OpActs
          /\ r.act \in OpActs[r.op]
          /\ Act(r.act, r.args)
          /\ Next
          /\ VarsRec' = r.state
    /\ ti' = ti + 1
    /\ UNCHANGED rejected

TraceReject ==
    /\ ~rejected
    /\ ti < Len(Trace)
    /\ ~ENABLED TraceStep
    /\ rejected' = TRUE
    /\ UNCHANGED <<vars, ti>>

TraceDone ==
    /\ rejected \/ ti = Len(Trace)
    /\ UNCHANGED <<vars, ti, rejected>>

TraceSpec == TraceInit /\ [][TraceStep \/ TraceReject \/ TraceDone]_<<vars, ti, rejected>>

\* every record of the trace is the model step it names, from the one before
TraceConsistent == ~rejected

\* the row's reach predicates. Some clean trace must have
\* a claim refused at the end of the bank
Refused == count >= Slots + 1
\* a claim whose line has had a later share since
LaterShare == \E t \in Threads : pc[t] = "keep" /\ first[t] < end
\* a claim whose line holds another thread's share, unspent
OthersShare == \E t \in Threads : pc[t] = "keep" /\ first[t] >= end /\ next < end

=============================================================================
