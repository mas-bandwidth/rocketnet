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

The code binding is the trace check of `rocketnet_open_connect_token`
(`tests/tla_trace_connect_token.cpp`), which lands with the SDK change.
