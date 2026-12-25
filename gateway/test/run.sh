#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Every test of the gateway that needs one Linux machine and nobody's hands:
#
#   bash gateway/test/run.sh <directory for gateway/deps/build.sh> [tla2tools.jar]
#
# With the jar the code is held to its models too. BUILD names a build directory to keep.

set -euo pipefail

root="$( cd "$( dirname "${BASH_SOURCE[0]}" )/../.." && pwd )"
bash "$root/gateway/deps/build.sh" "${1:?usage: run.sh <deps> [tla2tools.jar]}"
deps="$( cd "$1" && pwd )"
jar="${2:-}"
work="$( mktemp -d )"
trap 'rm -rf "$work"' EXIT
build="${BUILD:-$work/build}"

cmake -S "$root/gateway" -B "$build" -DGATEWAY_DEPS="$deps" > "$work/configure.log"
cmake --build "$build" --target gateway_all --parallel "${JOBS:-8}"
for test in packet_io_test gateway_core_test quic_server_test quic_library_test quic_fuzz_test packet_io_socket_test packet_io_burst_test; do
    "$build/$test" > "$work/$test.log" 2>&1 || { cat "$work/$test.log"; echo "FAIL: $test"; exit 1; }
    echo "passed: $test"
done
"$build/admission_test" "$root/gateway/test/admission_cases.txt"

mkdir "$work/programs"
cp "$build"/{rocketnet_gateway_core_lab,gateway_load,quic_load} "$root/gateway/test/burst_sizes.txt" "$work/programs/"
bash "$root/gateway/test/gateway_life.sh" "$work/programs"

( cd "$root/gateway" && go vet ./... && GATEWAY_CORE="$build/rocketnet_gateway_core" go test -race -count=1 ./... )
node --test "$root"/gateway/web/*.test.mjs > "$work/web.log" 2>&1 || { cat "$work/web.log"; echo "FAIL: gateway/web"; exit 1; }
echo "passed: gateway/web"

if [ -n "$jar" ]; then
    for trace in packet_io gateway_sessions gateway_places gateway_ways bundle_hello ways; do bash "$root/gateway/test/trace_$trace.sh" "$jar"; done
    bash "$root/gateway/test/trace_quic_connections.sh" "$jar" "$deps"
fi
echo "gateway/test/run.sh: passed"
