# RNConnectToken: the version 3 connect token admits only what it should

`RNConnectToken.tla` models the admission rule of the version 3 connect token
(standard/TRANSPORT.md t6.4, t6.6). The backend seals each token's private
block with XChaCha20-Poly1305 under the server key of the one server it
names, with the public fields as associated data. A server admits a token
only when its version is 3, its server key id is the id of the server's own
key, and the seal opens under that key with the token's public fields as
associated data.

The AEAD is abstract and ideal: a seal opens under key `k` with associated
data `a` exactly when it was made under `k` with `a`. The attacker reads every
seal on the wire, holds the version 2 tokens of the previous deployment and
the keys of the servers in `Compromised`, and presents any seal it holds
under any public bytes it likes: every rewrite of a captured token at once.

| Invariant | Says |
|---|---|
| `OnlyCurrentVersion` | no version 2 token is admitted: there is no downgrade |
| `ForThisServer` | a server admits only a token the backend minted for it, unless its own key is compromised |
| `PublicFieldsIntact` | an admitted token's public bytes are exactly as minted |

| Case | Expected | Shows |
|---|---|---|
| `MCRNConnectToken.cfg` | pass | the three invariants hold with s2's key in the attacker's hands |
| `MCRNConnectTokenReachAdmit.cfg` | `NothingAdmitted` fails | an honest token is admitted; the model is not vacuous |
| `MCRNConnectTokenBrokenAcceptV2.cfg` | `OnlyCurrentVersion` fails | a server that still admits version 2 tokens |
| `MCRNConnectTokenBrokenSharedKey.cfg` | `ForThisServer` fails | keys derived without the server id: a token for s1 opens on s2 |
| `MCRNConnectTokenBrokenNoAD.cfg` | `PublicFieldsIntact` fails | an open without the associated data: a rewritten public field is admitted |

## The code binding

`Mint` is `rocketnet_write_connect_token`, and `Admit` and `Refuse` are the
server's token checks in their t6.4 order: `rocketnet_connect_data_version_is_current`,
`rocketnet_connect_data_pad_is_zero`, `rocketnet_connect_data_names_server_key`
and `rocketnet_open_connect_token` (sdk/rocketnet_connect_token.cpp), the calls
`rocketnet_server_protocol_process_connection_request` makes. The trace check
of layer `connect-token` (tests/tla_trace_connect_token.cpp (rocketnet_open_connect_token),
`TraceRNConnectToken.tla`, README-TraceCheck.md) walks that code: two servers
whose keys `rocketnet_derive_server_key` derives from one test master key (the
walk first checks each server gets its own key and key id), the second
compromised; the backend mints, the attacker mints with the compromised key,
and the servers check held seals as minted and rewritten (the expiry, the
version, the key id), the version 2 tokens of the previous deployment among
them. TLC checks each trace is a behaviour of the spec at the model's own
instance with more mints.

The model's state is the environment's knowledge (what was minted, what the
attacker holds, what was admitted); the code holds none between calls. What
binds the code is each act, read from the code's own result, and each minted
token's public bytes, read back from what the writer wrote.

The plant (`ROCKETNET_CONNECT_TOKEN_PLANT`, the defect
`MCRNConnectTokenBrokenNoAD.cfg` names) seals and opens with no associated
data: a token whose expiry was rewritten after minting then opens on its own
server, and TLC rejects the planted trace at that record. The self-test
`MCTraceRNConnectTokenSelf.tla` holds the control pair: a hand-written trace
that must pass (`MCTraceRNConnectTokenSelf.cfg`) and the same trace with a
rewritten token admitted, which must fail `TraceConsistent`
(`MCTraceRNConnectTokenSelfBrokenRewrite.cfg`).
