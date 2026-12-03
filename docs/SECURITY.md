# Security policy

## Reporting a vulnerability

Report vulnerabilities through GitHub's private vulnerability reporting for this
repository: open the **Security** tab, choose **Report a vulnerability**, and
submit the report there. Do not open a public issue, pull request, or discussion
for a suspected vulnerability, and do not include exploit details in any public
channel.

A useful report names the affected version or commit, the component, the impact,
the steps that reproduce it, and any proof of concept. If a detail is sensitive,
keep it inside the private report.

## What a reporter can expect, and when

- An acknowledgement within 3 business days.
- An initial assessment within 10 business days: whether the report is accepted
  as a vulnerability, the affected versions, and the severity.
- A progress update at least every 30 days while the report is open.
- A fix target of 90 days from acknowledgement for accepted vulnerabilities.
  Critical issues are targeted sooner. When a fix needs longer, the reason and a
  new target are stated in the private report and in the advisory.
- A written explanation when a report is not accepted as a vulnerability.
- Credit in the advisory under the name or handle the reporter chooses. No
  private contact details are published.

## Versions that receive fixes

The newest tagged minor release line receives security fixes in a patch release.
Previews such as v1.0.0-preview-1, the development branch and untagged
commits are not supported for production use. Older minor lines are not maintained: a fix ships in the newest
line and upgrading is the remedy. An advisory always names the affected versions
and the first fixed version.

## How a fix is disclosed

Fixes are coordinated privately until a patched release is available. The default
disclosure date is 90 days after acknowledgement, or an earlier date agreed with
the reporter. If a fix is not ready by that date, the advisory is published with
the available mitigation rather than extending the embargo indefinitely.

Disclosure is a GitHub Security Advisory on this repository. The advisory names
the affected versions, the fixed version, the impact, and any workaround, and it
links the release that carries the fix. The release is cut from `main` by
[docs/RELEASING.md](RELEASING.md). A security release also carries the
advisory reference in its release notes.

## Fuzz findings

A security-sensitive fuzz finding follows the private reporting and disclosure
process above. Its regression is prepared with the fix, without publishing an
unresolved vulnerability. A fuzz finding is minimized first
(`-minimize_crash=1`), then converted with
`tools/fuzz_finding_to_pcapng.py <harness> <input> --name <name>`, and lands
with its fix in the same pull request. The functional-tier replay
(`test_pcapng_corpus_replay` in `tests/functional/corpus_consistency.cpp`, run by
`./bin/functional`) reads `tests/pcapng/regress/` and holds the finding
thereafter. `tools/check_fuzz_regressions.py` refuses a regression seed without
its capture, a capture without its seed, and a capture that does not carry the
seed's bytes. A finding with no pcapng form keeps its `regress_` seed in the
harness corpus and names why in the pull request.

## Scope and security posture

This policy covers the rocketnet library and its wire protocol. The threat model,
the guarantees, and the explicit non-goals are normative in
[standard/TRANSPORT.md](../standard/TRANSPORT.md) and
[standard/MESSAGES.md](../standard/MESSAGES.md), each under **Security
considerations**. Under RN-1, session traffic has forward secrecy while the handshake does
not; a connect token's seal proves only that a holder of that one server's key
(the backend, or the server itself) minted it, so a leaked server key admits
tokens to that server alone; connection-request replay is a
denial of service against one client rather than an authentication break; no
response may be larger than the packet that provoked it, and a source that has
not returned a cookie is sent at most one cookie per update; and volumetric floods
and attackers holding valid tokens are answered by the backend, not by this
layer. Those sections are the authority; this file does not restate their
reasoning.

The connect-token time checks read the application's clock: the epoch
`token_epoch_unix_seconds` (or `ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS`
and `ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS`) plus the time the caller
passes. The server checks the create and expire times at each request; its
epoch of 0 is resolved once, at its first update after start: wall-clock Unix
seconds minus the caller's elapsed seconds, with a positive fallback when
subtraction is not possible. Later server checks add the caller's elapsed
seconds to that epoch; they do not read the wall clock again. The client
checks only the expire time, once, at connect: against its epoch plus the time
of its most recent update (zero if it has never been updated; on reconnect,
the time the ended connection handed back), or with an epoch of 0 against the
wall clock read then. During the handshake the client measures the token's
lifetime on the caller's clock. Pausing the caller's clock therefore pauses
token expiry. The application must advance the supplied clock correctly; an
explicit epoch must represent Unix time at that clock's zero, not Unix time at
the current update, and a client on such an epoch whose clock does not start
at zero is updated at least once before connect.

A server on an epoch of 0 that passes `rocketnet_time()` stays on the wall
clock's rate: that clock is `CLOCK_BOOTTIME` on Linux and `CLOCK_MONOTONIC` on
macOS, both running at the rate the host's time sync sets and counting
suspend, so on a host with working time sync neither oscillator drift nor a
sleep moves the server's token clock away from the backend's. Three things
remain the operator's. A wall-clock step after the server's first update is
not followed until it restarts, so run time sync and start servers after it
has set the clock. On Windows `rocketnet_time()` is QueryPerformanceCounter,
which counts sleep (Microsoft, "Acquiring high-resolution time stamps") but
runs at the hardware oscillator's rate, calibrated at boot: an error of 50 ppm
uses up the 30-second margin of the token checks in about a week, so restart
Windows servers within that. A game that passes its own clock owns that
clock's drift.

The following are in scope for a report: packet parsing and generation, the
connect handshake and token handling, replay and acknowledgement state, message
block reassembly, the public C API and ABI boundary, and the SDK's build and
configuration surface. The following are out of scope by design: volumetric
denial of service, the backend's identity and token-issuance policy, application
payloads above the transport, and deployment choices in the operating system or
network. A vulnerability in a vendored dependency is in scope for this repository
when the affected code is the copy built here; report it privately as above.
