#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Model-to-code trace validation of gateway/web/choice.mjs against proofs/tla/Ways.tla. gateway/web/ways-walk.mjs drives the
# real module (--expect pass) and four mutants of it (--expect fail), in parallel with per-pid waits:
#   waits     the best way waits for the lesser ones, or for the window
#   first     a lesser way is joined while a better one may yet answer
#   forever   a way that never answers holds up the join
#   stuck     a join that failed is still the way
#
# Usage:
#   gateway/test/trace_ways.sh <tla2tools.jar>

set -euo pipefail

JAR="${1:?usage: trace_ways.sh <tla2tools.jar>}"
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

python3 - "$ROOT/gateway/web" "$TMP" <<'PY'
import sys
from pathlib import Path

source, out = Path(sys.argv[1]), Path(sys.argv[2])
mutants = {
    "clean": None,
    "waits": ("this.over(way, now) || asked.every(other => this.ways[other].least > this.ways[way].least)", "this.over(way, now) || !asked.length"),
    "first": ("asked.every(other => this.ways[other].least > this.ways[way].least)", "true"),
    "forever": ("this.over(way, now) || asked", "asked"),
    "stuck": ("if (this.joined === way) this.joined = null;", ""),
}
for name, change in mutants.items():
    (out / name).mkdir()
    (out / name / "ways-walk.mjs").write_text((source / "ways-walk.mjs").read_text())
    text = (source / "choice.mjs").read_text()
    if change:
        assert text.count(change[0]) == 1, name
        text = text.replace(*change)
    (out / name / "choice.mjs").write_text(text)
PY

names=(clean waits first forever stuck)
pids=()
for m in "${names[@]}"; do
    node "$TMP/$m/ways-walk.mjs" "$TMP/$m.ndjson"
    expect=fail
    [ "$m" = clean ] && expect=pass
    "$ROOT/gateway/test/tlc_trace.sh" "$JAR" "$ROOT/proofs/tla/WaysTrace.tla" "$ROOT/proofs/tla/WaysTrace.cfg" \
        "$TMP/$m.ndjson" --data-module WaysTraceData --expect "$expect" > "$TMP/$m.log" 2>&1 &
    pids+=($!)
done
STEPS=$(wc -l < "$TMP/clean.ndjson" | tr -d ' ')

fail=0
for i in "${!names[@]}"; do
    if ! wait "${pids[$i]}"; then echo "FAIL: ${names[$i]} was not judged as expected:" >&2; tail -40 "$TMP/${names[$i]}.log" >&2; fail=1; fi
done
[ "$fail" -eq 0 ] || exit 1
if [ "$STEPS" -lt 2000 ]; then echo "FAIL: expected >= 2000 trace records, got $STEPS" >&2; exit 1; fi

echo "PASS: WaysTrace clean ($STEPS records) accepted; mutants waits, first, forever and stuck rejected"
