# RocketNet v1.7.2

Changes since the `v1.7.1` tag. Three defect fixes; no API, wire or ABI
change.

- Processing an acknowledgement no longer hangs when the endpoint's highest
  sent sequence is `UINT64_MAX`. The reconcile step after each acknowledgement
  block walked sequences up to and including the highest sent one, and the
  step past `UINT64_MAX` wrapped to 0 and started the walk again, so the call
  never returned. It now stops after the highest sequence, and returns at once
  when every sequence has already been checked.
- The server counts a connection probe confirm that raises the connection's
  packet size once, as `CONNECTION_PROBE_CONFIRMED`. It used to count it as
  `CONNECTION_PROBE_ANSWERED` as well, so the `CONNECTION_PROBE_RECEIVED`
  family did not balance and `rocketnet_counters_conserved` reported it. A
  confirm that does not raise the size, and a plain probe, still count
  `CONNECTION_PROBE_ANSWERED`.
- The client counts `CLIENT_PROBE_ACCEPTED` for every probe reply it accepts:
  a confirm echo, a small reply, and a large reply that raises the packet size
  or keeps it at the first size. It used to count only raises, so the
  `CLIENT_PROBE_RECEIVED` family did not balance. Expect
  `CLIENT_PROBE_ACCEPTED` to read higher than on v1.7.1 on connections that
  probe; it counts the same raises as before, plus the other accepted replies.

New unit cases: `test_ack_reconcile_u64max`,
`test_server_probe_confirm_counter_conserved` and
`test_client_probe_counters_conserved`.

The changed files `sdk/rocketnet_ack.cpp`, `sdk/rocketnet_client_protocol.cpp`
and `sdk/rocketnet_server_protocol.cpp` are on the wire-affecting list, but
nothing sent or accepted changes: the protocol version, the connect token
version, the packet formats, the counter ids, the library ABI and the soname
are unchanged, and v1.7.2 interoperates with v1.7.1 in every direction.

Fixes by Emma.
