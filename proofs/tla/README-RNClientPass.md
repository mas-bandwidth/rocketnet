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
It runs under ThreadSanitizer. No trace check binds the code to the model yet.
