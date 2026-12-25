#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the ways into the door to their model (proofs/tla/README-GatewayWays.md).
#   1. Walks the code (gateway/door/ways_test.go), the code with a late request let in, and the code with
#      a closed way opened again.
#   2. TLC accepts the first and stops the others at the first event they differ in.
#
# Usage:
#   gateway/test/trace_gateway_ways.sh <tla2tools.jar>

set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <tla2tools.jar>" >&2
    exit 2
fi

jar=$1
root=$(cd "$(dirname "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

walk() { (cd "$root/gateway/door" && GATEWAY_WAYS_WALK="$work/$1.ndjson" go test -count=1 -run TestWaysWalk "${@:2}" . > "$work/$1.log" 2>&1) || { cat "$work/$1.log" >&2; exit 1; }; }

check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/GatewayWaysTrace.tla" "$root/proofs/tla/GatewayWaysTrace.cfg" "$work/$1.ndjson" "${@:2}"; }
walk right
check right --expect pass

# wrong on purpose

code="$root/gateway/door/places.go"
wrong() {
    sed "$2" "$code" > "$work/$1.go"
    if cmp -s "$work/$1.go" "$code"; then
        echo "GATEWAY_WAYS_TRACE FAIL: nothing to make wrong in places.go for $1" >&2
        exit 1
    fi
    printf '{"Replace": {"%s": "%s"}}\n' "$code" "$work/$1.go" > "$work/$1.json"
    walk "$1" -overlay "$work/$1.json"
    check "$1" --expect-deadlock-at "$(cmp "$work/right.ndjson" "$work/$1.ndjson" | sed 's/.*line //')"
}
wrong late 's/if a == nil || a.taken {/if a == nil {/'
wrong again 's/if g.pending\[key\].closed {/if false {/'

echo "GATEWAY_WAYS_TRACE PASS: the code's walk accepted, a late request let in and a closed way opened again stopped by TLC"
