------------------------------- MODULE MCWays -------------------------------
EXTENDS Ways
MCWindow == [ w \in Way |-> 1 ]
MCBase == [ w \in Way |-> IF w = "webtransport" THEN 0 ELSE 1 ]
=============================================================================
