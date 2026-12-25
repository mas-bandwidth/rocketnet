#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Holds the places of an address, over all cores, to their model (proofs/tla/README-GatewayPlaces.md). Linux with liburing.
#   1. Builds gateway/test/gateway_places_walk.cpp with the code, and with the code wrong on purpose in two ways: an address
#      has no limit, and any silent player goes for a full address.
#   2. TLC accepts four walks of the code and stops each wrong one.
#
# Usage:
#   gateway/test/trace_gateway_places.sh <tla2tools.jar>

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

# build <name> [file] [sed expression]
build() {
    cp -r "$root/gateway/core" "$work/core-$1"
    if [ $# -gt 1 ]; then
        sed -i "$3" "$work/core-$1/$2"
        if cmp -s "$work/core-$1/$2" "$root/gateway/core/$2"; then
            echo "GATEWAY_PLACES_TRACE FAIL: nothing to make wrong in $2 for $1" >&2
            exit 1
        fi
    fi
    "$cxx" -std=gnu++20 -O1 -Wall -Wextra "-I$work/core-$1" "$work/core-$1"/{packet_io,admission,gateway_core}.cpp "$root/gateway/test/gateway_places_walk.cpp" -luring -pthread -o "$work/walk-$1"
}
check() { "$root/gateway/test/tlc_trace.sh" "$jar" "$root/proofs/tla/GatewayPlacesTrace.tla" "$root/proofs/tla/GatewayPlacesTrace.cfg" "$work/$1.ndjson" "${@:2}"; }

build right
for seed in 1 2 3 4; do
    "$work/walk-right" 60 "$seed" > "$work/$seed.ndjson"
    check "$seed" --expect pass
done
if ! grep -q '"op": "meet"' "$work"/[1-4].ndjson; then
    echo "GATEWAY_PLACES_TRACE FAIL: no walk has a neighbour on another core make room" >&2
    exit 1
fi

# the first walk that is not the code's, up to the event it differs in
wrong() {
    build "$@"
    for seed in 1 2 3 4; do
        "$work/walk-$1" 60 "$seed" > "$work/$1.ndjson"
        if ! cmp -s "$work/$seed.ndjson" "$work/$1.ndjson"; then
            check "$1" --expect-deadlock-at "$(cmp "$work/$seed.ndjson" "$work/$1.ndjson" | sed 's/.*line //')"
            return
        fi
    done
    echo "GATEWAY_PLACES_TRACE FAIL: $1 changes no walk" >&2
    exit 1
}
wrong uncounted admission.cpp 's/from->players >= most/false/'
wrong anybody gateway_core.cpp 's/EndOne( false, &address )/EndOne( false )/'

echo "GATEWAY_PLACES_TRACE PASS: the code's walks accepted, an address without a limit and one that costs others a place stopped by TLC"
