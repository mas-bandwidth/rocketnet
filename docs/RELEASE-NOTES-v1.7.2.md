# RocketNet v1.7.2

Changes since the `v1.7.1` tag. One defect fix; no API, wire or ABI change.

- Processing an acknowledgement no longer hangs when the endpoint's highest
  sent sequence is `UINT64_MAX`. The reconcile step after each acknowledgement
  block walked sequences up to and including the highest sent one, and the
  step past `UINT64_MAX` wrapped to 0 and started the walk again, so the call
  never returned. It now stops after the highest sequence, and returns at once
  when every sequence has already been checked. The new unit case
  `test_ack_reconcile_u64max` covers both paths.

The changed file, `sdk/rocketnet_ack.cpp`, is on the wire-affecting list, but
nothing sent or accepted changes: the protocol version, the connect token
version, the acknowledgement block format, the library ABI and the soname are
unchanged, and v1.7.2 interoperates with v1.7.1 in every direction.

Fix by Emma.
