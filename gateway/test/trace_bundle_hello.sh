#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the gateway's end of the bundle hello to its model (proofs/tla/README-BundleHello.md). Linux with liburing.
#   1. Builds gateway/test/bundle_hello_walk.cpp twice: the code, and the code that never gives the game server up
#      (GATEWAY_MUTATE_NEVER_LOST).
#   2. TLC accepts two walks of the code and stops the wrong one at the first event it differs in.
#
# Usage:
#   gateway/test/trace_bundle_hello.sh <tla2tools.jar>

set -euo pipefail

if [ $# -ne 1 ]; then
    echo "usage: $0 <tla2tools.jar>" >&2
    exit 2
fi

jar=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

pids=()
for build in GATEWAY_UNCHANGED GATEWAY_MUTATE_NEVER_LOST; do
    "${CXX:-g++}" -std=gnu++20 -O1 -Wall -Wextra -Werror "-D$build" "-I$root/gateway/core" "$root"/gateway/core/{packet_io,admission,gateway_core}.cpp \
        "$root/gateway/test/bundle_hello_walk.cpp" -luring -pthread -o "$work/$build" &
    pids+=($!)
done
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/GATEWAY_UNCHANGED" 800 1 > "$work/one.ndjson"
"$work/GATEWAY_UNCHANGED" 800 2 > "$work/two.ndjson"
"$work/GATEWAY_MUTATE_NEVER_LOST" 800 1 > "$work/wrong.ndjson"

# the first event the wrong build differs in: three seconds without a hello
event=$(cmp "$work/one.ndjson" "$work/wrong.ndjson" | sed 's/.*line //' || true)

check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/BundleHelloTrace.tla" "$root/proofs/tla/BundleHelloTrace.cfg" "$work/$1.ndjson" "${@:2}"; }
pids=()
check one --expect pass & pids+=($!)
check two --expect pass & pids+=($!)
check wrong --expect-deadlock-at "$event" & pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done

echo "BUNDLE_HELLO_TRACE PASS: the code's walks accepted, the wrong build stopped"
