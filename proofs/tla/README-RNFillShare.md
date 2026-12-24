# RNFillShare: numbers taken from a shared counter, a share at a time

`RNFillShare.tla` models `rocketnet_fill_share_t` (`sdk/rocketnet_fill_phase.h`)
and the claim of a slot in a transport's io_uring send bank
(`rocketnet_uring_send_queue_claim`, `sdk/rocketnet_uring_send_queue.cpp`).

When every game thread adds to one counter for each packet, the counter's cache
line moves between cores for each packet. So a line of threads (the threads
whose ids hash to one of `ROCKETNET_FILL_PHASE_FILL_LINES` lines) claims
`ROCKETNET_FILL_SHARE` numbers with one add, and takes them from a word on its
own cache line.

## What it checks

- `Once`: no number is used twice.
- `InBank`: no number past the bank is used, though many threads may pass
  `Spare` together.
- `Rising`: what one thread uses only rises. A client has one filling thread in
  a fill, so its packets leave in the order they were staged.

`Rising` is the one that needs care. Two threads of one line can find the share
spent together, claim together, and reach `keep` in either order:

- `MCRNFillShareBrokenNoEnd.cfg`: the later claim is given to the line first and
  spent, then the earlier one is given to it. The next number falls. In the code
  the word's end never goes back: the earlier claim's first number is used and
  the rest is left.
- `MCRNFillShareBrokenOwn.cfg`: a thread finds the other's share unspent, uses
  its own later claim, and next time takes from the share, below it. In the code
  it leaves its claim unused and takes from the share.

A number left unused is a slot with no bytes, which the send worker passes over.

## The instance

Three threads of one line, three numbers each, ten slots, shares of three, one
at a time from the fifth slot on. The reset between fills runs with the game
threads joined and is not modelled. `proofs/tla/RUNS.tsv` has the measurements.

## The trace check

Layer `fill-share` (`tests/tla_trace_fill_share.cpp`, `TraceRNFillShare.tla`,
README-TraceCheck.md) binds the word: three threads of one line, stepped in a
random order, claim a bank of four shares with the code's `take` and `keep`,
and after each step the word and the numbers given out must be the model's. Its
plant is the `noend` rule. The shared counter is the walk's own.
