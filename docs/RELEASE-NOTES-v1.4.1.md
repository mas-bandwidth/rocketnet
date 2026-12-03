# RocketNet v1.4.1

Changes since the `v1.4.0` tag. Docs and spec only: the connect token v3 delivery channel should be
TLS 1.3 with X25519MLKEM768; corrects a claim in v1.4.0's spec. No code, wire or ABI change.

- `standard/TRANSPORT.md` t6 rule 3 and the t19 security table no longer say a break of X25519
  alone opens no recorded session. The client receives the session keys in the clear inside its
  connect token v3, so a recorded session is only as safe as the channel that delivered it. A
  channel over the public internet that delivers connect token v3 to clients SHOULD be TLS 1.3
  with X25519MLKEM768, beside the existing MUST for channels that carry a server key.
- `docs/KEYS.md` says the same.

The protocol version, the connect token version, the library ABI and the soname
(`librocketnet.so.2`) are unchanged; v1.4.1 interoperates with v1.4.0 in every direction.
