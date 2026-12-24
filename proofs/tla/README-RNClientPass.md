# RNClientPass: one pass over the clients on the caller's threads

`RNClientPass.tla` models what an update does with session packets once
`rocketnet_server_set_parallel_for` has given the server the game's job system
(`sdk/rocketnet_server_transport.cpp`). The main thread chains each client's
packets in arrival order, any thread takes any client's chain from its first
packet to its last, and the main thread gathers what is not one client's own:
counters, goodbyes and ended mappings.

`SameAsSerial` is the whole specification: every client is left as processing
the batch on one thread in arrival order leaves him. Between clients the order
is free. Five reversed witnesses each switch off one rule and must break it
(`MCRNClientPassBroken*.cfg`).

The code is held to the same by `test_wide_pass_same_as_one_thread`
(`tests/wide_fill_cases.cpp`): the same game is played without the pass, in
slot order, backwards and on four threads, and every client's messages,
receipts and acknowledgements and every counter are equal after every update.
It runs under ThreadSanitizer.

## The trace check

Layer `client-pass` (`tests/tla_trace_client_pass.cpp`,
`TraceRNClientPass.tla`, README-TraceCheck.md) binds
`rocketnet_server_protocol_pass_client` to the model packet by packet: three
clients, one batch with packets skipped, late, twice, behind the window and
forged, and a goodbye with more behind it. After each packet the client's
replay window, verdicts and sequences must be the model's. Its plant goes on
behind a goodbye. The chains are the walk's own; the transport's are held by
the unit case above.

`Numbers` is the sequences an instance uses. The model's cases use 0 to 3, a
trace those its walk sent.
