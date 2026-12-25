#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the gateway's sessions to their model (proofs/tla/README-GatewaySessions.md). Linux with liburing.
#   1. Builds gateway/test/gateway_sessions_walk.cpp and gateway/test/gateway_core_test.cpp twice: the code,
#      and the code with sockets used again at once (GATEWAY_MUTATE_NO_REST).
#   2. TLC accepts two walks of the code and stops the wrong one at the first event it differs in.
#   3. The unit test passes on the code and fails on the wrong build.
#
# Usage:
#   gateway/test/trace_gateway_sessions.sh <tla2tools.jar>

set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <tla2tools.jar>" >&2
    exit 2
fi

jar=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
cxx="${CXX:-g++}"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

pids=()
for build in GATEWAY_UNCHANGED GATEWAY_MUTATE_NO_REST; do
    for program in gateway_sessions_walk gateway_core_test; do
        "$cxx" -std=gnu++20 -O1 -Wall -Wextra -Werror "-D$build" "-I$root/gateway/core" "$root"/gateway/core/{packet_io,admission,gateway_core}.cpp \
            "$root/gateway/test/$program.cpp" -luring -pthread -o "$work/$program-$build" &
        pids+=($!)
    done
done
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/gateway_sessions_walk-GATEWAY_UNCHANGED" 700 1 > "$work/one.ndjson"
"$work/gateway_sessions_walk-GATEWAY_UNCHANGED" 700 2 > "$work/two.ndjson"
"$work/gateway_sessions_walk-GATEWAY_MUTATE_NO_REST" 200 1 > "$work/wrong.ndjson"
"$work/gateway_sessions_walk-GATEWAY_UNCHANGED" 200 1 > "$work/right.ndjson"

# the first event the wrong build differs in: the first player to leave
event=$(cmp "$work/right.ndjson" "$work/wrong.ndjson" | sed 's/.*line //' || true)

check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/GatewaySessionsTrace.tla" "$root/proofs/tla/GatewaySessionsTrace.cfg" "$work/$1.ndjson" "${@:2}"; }
pids=()
check one --expect pass & pids+=($!)
check two --expect pass & pids+=($!)
check wrong --expect-deadlock-at "$event" & pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/gateway_core_test-GATEWAY_UNCHANGED"
if "$work/gateway_core_test-GATEWAY_MUTATE_NO_REST" > "$work/log"; then
    echo "GATEWAY_SESSIONS_TRACE FAIL: the unit test passes with GATEWAY_MUTATE_NO_REST" >&2
    exit 1
fi

echo "GATEWAY_SESSIONS_TRACE PASS: the code's walks accepted, the wrong build stopped by TLC and by the unit test"
