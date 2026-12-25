#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the gateway's packet I/O to its models (proofs/tla/README-PacketIo.md). Linux with liburing.
#   1. Builds gateway/test/packet_io_walk.cpp and gateway/test/packet_io_test.cpp three times: the code, and
#      the code with a slot or a buffer given back too early (PACKET_IO_MUTATE_FREE_AT_STAGE,
#      PACKET_IO_MUTATE_EARLY_RELEASE).
#   2. TLC accepts the code's walks and stops the wrong ones at the first event they differ in.
#   3. The unit test passes on the code and fails on both wrong builds.
#
# Usage:
#   gateway/test/trace_packet_io.sh <tla2tools.jar>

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
for build in PACKET_IO_UNCHANGED PACKET_IO_MUTATE_FREE_AT_STAGE PACKET_IO_MUTATE_EARLY_RELEASE; do
    for program in walk test; do
        trace=(); if [ $program = walk ]; then trace=(-DPACKET_IO_TRACE); fi
        "$cxx" -std=gnu++20 -O1 -Wall -Wextra -Werror "-D$build" "${trace[@]}" "-I$root/gateway/core" "$root/gateway/core/packet_io.cpp" \
            "$root/gateway/test/packet_io_$program.cpp" -luring -o "$work/$program-$build" &
        pids+=($!)
    done
done
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/walk-PACKET_IO_UNCHANGED" receive 4 1000 1 > "$work/receive.ndjson"
"$work/walk-PACKET_IO_UNCHANGED" send 3 1000 1 > "$work/send3.ndjson"
"$work/walk-PACKET_IO_UNCHANGED" send 4 1000 1 > "$work/send4.ndjson"
"$work/walk-PACKET_IO_MUTATE_EARLY_RELEASE" receive 4 200 1 > "$work/receive-wrong.ndjson"
"$work/walk-PACKET_IO_MUTATE_FREE_AT_STAGE" send 3 200 1 > "$work/send-wrong.ndjson"

# the first event the wrong build differs in: its first batch, and its first submission
receive_event=$(grep -n '"op": "take".*"tail": [5-9]' "$work/receive-wrong.ndjson" | head -1 | cut -d: -f1)
send_event=$(grep -n '"op": "stage"' "$work/send-wrong.ndjson" | head -1 | cut -d: -f1)

check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/PacketIo$1LayoutTrace.tla" "$root/proofs/tla/PacketIo$1LayoutTrace$2.cfg" "$work/$3.ndjson" "${@:4}"; }
pids=()
check Receive "" receive --expect pass & pids+=($!)
check Send "" send3 --expect pass & pids+=($!)
check Send 4 send4 --expect pass & pids+=($!)
check Receive "" receive-wrong --expect-deadlock-at "$receive_event" & pids+=($!)
check Send "" send-wrong --expect-deadlock-at "$send_event" & pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done

"$work/test-PACKET_IO_UNCHANGED"
for build in PACKET_IO_MUTATE_FREE_AT_STAGE PACKET_IO_MUTATE_EARLY_RELEASE; do
    if "$work/test-$build" > "$work/log"; then
        echo "PACKET_IO_TRACE FAIL: the unit test passes with $build" >&2
        exit 1
    fi
done

echo "PACKET_IO_TRACE PASS: the code's walks accepted, both wrong builds stopped by TLC and by the unit test"
