#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the connections of the gateway's QUIC server to their model (proofs/tla/README-QuicConnections.md). Linux with liburing.
#   1. Builds gateway/test/quic_connections_walk.cpp twice: the code, and the code that counts a connection the layer above
#      closes twice as two (QUIC_MUTATE_CLOSE_AGAIN).
#   2. TLC accepts two walks of the code and stops the wrong one at the first event it differs in.
#
# Usage:
#   gateway/test/trace_quic_connections.sh <tla2tools.jar> <what gateway/deps/build.sh made>

set -euo pipefail

if [ $# -ne 2 ]; then
    echo "usage: $0 <tla2tools.jar> <gateway-deps>" >&2
    exit 2
fi

jar=$1
deps=$2
root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

"${CC:-gcc}" -O1 -c "$root/gateway/deps/tlsf/tlsf.c" -o "$work/tlsf.o"
pids=()
for build in QUIC_UNCHANGED QUIC_MUTATE_CLOSE_AGAIN; do
    "${CXX:-g++}" -std=gnu++20 -O1 -Wall -Wextra -Werror "-D$build" "-I$root/gateway/core" -isystem "$deps/include" -isystem "$root/gateway/deps/tlsf" \
        "$root/gateway/test/quic_connections_walk.cpp" "$root"/gateway/core/{web_transport,packet_io}.cpp "$work/tlsf.o" \
        "$deps"/lib/lib{ngtcp2_crypto_boringssl,ngtcp2,nghttp3,ssl,crypto}.a -luring -pthread -o "$work/$build" &
    pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/QUIC_UNCHANGED" 2200 1 > "$work/one.ndjson"
"$work/QUIC_UNCHANGED" 2200 2 > "$work/two.ndjson"
"$work/QUIC_MUTATE_CLOSE_AGAIN" 2200 1 > "$work/wrong.ndjson"

# The walks are worth something: every kind of step, and the wrong one's first miscount
event=$(python3 -I - "$work" <<'PY'
import collections, json, sys
def events(name):
    return [json.loads(line) for line in open(f"{sys.argv[1]}/{name}.ndjson")]
for name in ("one", "two"):
    kinds = collections.Counter(e["op"] for e in events(name))
    print(name, dict(kinds), file=sys.stderr)
    for op, least in (("accept", 30), ("shaken", 25), ("open", 15), ("close", 15), ("end", 25), ("drain", 1)):
        if kinds[op] < least:
            sys.exit(f"QUIC_CONNECTIONS_TRACE FAIL: only {kinds[op]} of {op} in walk {name}")
for i, e in enumerate(events("wrong"), 1):
    if e["last"] and e["closing"] != sum(p[3] for p in e["places"] if p):
        print(i)
        break
else:
    sys.exit("QUIC_CONNECTIONS_TRACE FAIL: the wrong build never closed a connection twice")
PY
)

check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/QuicConnectionsTrace.tla" "$root/proofs/tla/QuicConnectionsTrace.cfg" "$work/$1.ndjson" "${@:2}"; }
pids=()
check one --expect pass & pids+=($!)
check two --expect pass & pids+=($!)
check wrong --expect-deadlock-at "$event" & pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done

echo "QUIC_CONNECTIONS_TRACE PASS: the code's walks accepted, the wrong build stopped at its first miscount"
