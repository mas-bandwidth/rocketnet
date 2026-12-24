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

`NeverTooMany` and `OneEach` hold too: no more connections than places, and one
for each client id. Five reversed witnesses each switch off one rule and must
break the invariant they name (`MCRNTakeoverBroken*.cfg`).

The instance is three clients with two tokens each and two places, the clients
taken as alike (`SYMMETRY`). The unit case
`test_takeover_walk` takes the code through some hundred steps with three
clients on a server for two; no trace check binds that walk to the model yet.
