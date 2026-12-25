# RNTakeover: a client that lost its connection comes back into its own place

`RNTakeover.tla` models what a server does once `rocketnet_server_set_takeover`
has turned takeover on, in `sdk/rocketnet_server_protocol.cpp`: requests, responses, packets of live
connections and the update's sweep, on a server with too few places.

- `HeardKeeps`: nobody who is heard loses his place.
- `ProvenOnly`: nobody loses it to a request, which proves no keys.
- `FreshTakes`: nor to a token that a response has bound before.
- `NobodySlipsIn`: while a client's handshake lasts, nobody else is let in to
  the place its old connection left.
- `OwnPlace`: a place kept for another, whose old connection is still in it,
  never denies a client its own.

- `OneForAddress`: no address has two connections, nor two handshakes.

`NeverTooMany` and `OneEach` hold too: no more connections than places, and one
for each client id. Seven reversed witnesses each switch off one rule and must
break the invariant they name (`MCRNTakeoverBroken*.cfg`).

The instance is three clients with two tokens each and two places, the clients
taken as alike (`SYMMETRY`). `Addresses` says where the tokens are used from:
each from an address of its own (`MCRNTakeover.cfg`), a client's all from one,
so that it comes back to its old connection's address
(`MCRNTakeoverSameAddress.cfg`), or everybody's from one
(`MCRNTakeoverSharedAddress.cfg`). There a handshake waits beside the
connection of its address. If it took the connection's record instead, a
request would end the connection (`MCRNTakeoverBrokenOneRecord.cfg`), and if a
stranger could wait there, the address would get two connections
(`MCRNTakeoverBrokenStrangerBeside.cfg`). The unit case
`test_takeover_walk` takes the code through some hundred steps with three
clients on a server for two.

## The trace check

Layer `takeover` (`tests/tla_trace_takeover.cpp`, `TraceRNTakeover.tla`,
README-TraceCheck.md) binds the code to the model: three clients with sixteen
tokens each on a server of two places, four tokens in a row from one address
and two of the clients at the same addresses, every packet sealed and opened, and
after each step the server's mappings, slots, kept places and used-token
history must be the model's state. Its plant keeps a place until now, so nobody
is kept out of it.
