#!/usr/bin/env bash
# RocketNet. Copyright 2026 Más Bandwidth LLC.
# Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
#
# Validates an NDJSON trace emitted by C++ code against a TLA+ trace-validation spec.
#
#   gateway/test/tlc_trace.sh <tla2tools.jar> <trace-module> <trace-cfg> <ndjson-file> \
#       [--data-module <Name>] [--expect pass|fail] [--expect-deadlock-at Event | --expect-deadlock-at-end | --expect-invariant-at Name Cursor]
#
# Example:
#   gateway/test/tlc_trace.sh /path/to/tla2tools.jar proofs/tla/WaysTrace.tla proofs/tla/WaysTrace.cfg \
#       /tmp/ways.ndjson --data-module WaysTraceData --expect pass
#
# Converts <ndjson-file> into a temporary TLA+ data module (<DataModule>.tla) inside a scratch
# directory, runs TLC with deadlock checking enabled (so any divergence between code and spec
# deadlocks at the exact failing step), and exits 0 iff TLC matches --expect (default: pass).

set -euo pipefail

if [ $# -lt 4 ]; then
    echo "usage: $0 <tla2tools.jar> <trace-module> <trace-cfg> <ndjson-file> [--data-module Name] [--expect pass|fail] [--expect-deadlock-at Event | --expect-deadlock-at-end | --expect-invariant-at Name Cursor]" >&2
    exit 2
fi

original_args=("$@")
jar=$1
module=$2
cfg=$3
ndjson=$4
shift 4

data_module=""
expect=""
expected_error=""
expected_event=""
expected_rc=""
while [ $# -gt 0 ]; do
    case "$1" in
        --data-module)
            data_module=$2
            shift 2
            ;;
        --expect)
            expect=$2
            shift 2
            ;;
        --expect-deadlock-at|--expect-deadlock-at-end|--expect-invariant-at)
            if [ -n "$expected_error" ]; then
                echo "tlc_trace: multiple rejection expectations" >&2
                exit 2
            fi
            if [ "$1" = "--expect-invariant-at" ]; then
                if ! [[ ${2:-} =~ ^[A-Za-z_][A-Za-z_0-9]*$ ]]; then
                    echo "tlc_trace: expected an invariant name" >&2
                    exit 2
                fi
                expected_error="Error: Invariant $2 is violated."
                expected_rc=12
                shift
            else
                expected_error="Error: Deadlock reached."
                expected_rc=11
                if [ "$1" = "--expect-deadlock-at-end" ]; then
                    expected_event=end
                    shift
                    continue
                fi
            fi
            if ! [[ ${2:-} =~ ^[1-9][0-9]*$ ]]; then
                echo "tlc_trace: expected a positive event number" >&2
                exit 2
            fi
            expected_event=$2
            shift 2
            ;;
        *)
            echo "tlc_trace: unknown option: $1" >&2
            exit 2
            ;;
    esac
done

# Event numbers are one-based, including any explicit init record. A trace
# deadlocks in the last accepted state, before consuming the rejected event.
if [ -n "$expected_error" ]; then
    if [ -n "$expect" ] && [ "$expect" != "fail" ]; then
        echo "tlc_trace: an exact rejection implies --expect fail" >&2
        exit 2
    fi
    expect=fail
fi
expect=${expect:-pass}
if [ "$expect" != "pass" ] && [ "$expect" != "fail" ]; then
    echo "tlc_trace: --expect must be 'pass' or 'fail' (got '$expect')" >&2
    exit 2
fi

if [ -z "$data_module" ]; then
    base=$(basename "$module" .tla)
    data_module="${base}Data"
fi

if [ ! -f "$jar" ]; then
    echo "tlc_trace: missing tla2tools.jar: $jar" >&2
    exit 2
fi
if [ ! -f "$module" ]; then
    echo "tlc_trace: missing trace module: $module" >&2
    exit 2
fi
if [ ! -f "$cfg" ]; then
    echo "tlc_trace: missing trace cfg: $cfg" >&2
    exit 2
fi
if [ ! -f "$ndjson" ]; then
    echo "tlc_trace: missing ndjson trace: $ndjson" >&2
    exit 2
fi

# Keep off isolated Linux CPUs.
cpus() {
    local IFS=, r
    for r in $1; do
        case $r in
            *-*) seq "${r%-*}" "${r#*-}" ;;
            ?*) echo "$r" ;;
        esac
    done
}
isolated=$(cat /sys/devices/system/cpu/isolated 2>/dev/null || true)
if [ -z "${TLC_TRACE_PINNED:-}" ] && [ -n "$isolated" ] && command -v taskset > /dev/null; then
    mine=$(taskset -cp $$ | sed 's/.*: //')
    keep=$(comm -23 <(cpus "$mine" | sort) <(cpus "$isolated" | sort) | sort -n | paste -sd, -)
    if [ -n "$keep" ]; then
        TLC_TRACE_PINNED=1 exec taskset -c "$keep" "$0" "${original_args[@]}"
    fi
fi

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

tla_dir=$(cd "$(dirname "$module")" && pwd)
module_abs="$tla_dir/$(basename "$module")"
cfg_abs=$(cd "$(dirname "$cfg")" && pwd)/$(basename "$cfg")

# Convert NDJSON trace to a pure TLA+ data module (stdlib json only; zero floating point).
python3 - "$ndjson" "$work/$data_module.tla" "$data_module" <<'PY'
import json, sys

ndjson_path, out_path, mod_name = sys.argv[1], sys.argv[2], sys.argv[3]

def to_tla(val):
    if isinstance(val, bool):
        return "TRUE" if val else "FALSE"
    if isinstance(val, int):
        return str(val)
    if isinstance(val, float):
        raise ValueError(f"floating-point value forbidden in trace: {val!r}")
    if isinstance(val, str):
        esc = val.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
        return f'"{esc}"'
    if isinstance(val, list):
        return "<<" + ", ".join(to_tla(x) for x in val) + ">>"
    if isinstance(val, dict):
        items = ", ".join(f"{k} |-> {to_tla(v)}" for k, v in val.items())
        return f"[{items}]"
    raise TypeError(f"unsupported JSON value: {type(val)}")

rows = []
with open(ndjson_path, "r", encoding="utf-8") as f:
    for lineno, line in enumerate(f, 1):
        s = line.strip()
        if not s:
            continue
        obj = json.loads(s)
        if not isinstance(obj, dict):
            raise ValueError(f"{ndjson_path}:{lineno}: expected JSON object")
        rows.append(to_tla(obj))

if not rows:
    raise ValueError(f"{ndjson_path}: empty trace")

with open(out_path, "w", encoding="utf-8") as f:
    f.write(f"---- MODULE {mod_name} ----\n")
    f.write("EXTENDS Integers\n")
    f.write("Trace == <<\n")
    for idx, r in enumerate(rows):
        sep = "," if idx + 1 < len(rows) else ""
        f.write(f"  {r}{sep}\n")
    f.write(">>\n")
    f.write("====\n")
PY

# Give each TLC JVM its own java.io.tmpdir so concurrent TLC runs never race
# extracting standard modules (Naturals.tla, Sequences.tla, ...) into shared /tmp.
tlc_tmp="$work/tmp"
mkdir -p "$tlc_tmp"

tlc_log="$work/tlc.log"
set +e
java -XX:+UseParallelGC ${TLC_JAVA_OPTS:--Xss64m} "-Djava.io.tmpdir=$tlc_tmp" "-DTLA-Library=$work:$tla_dir" \
    -cp "$jar" tlc2.TLC \
    -workers 1 -cleanup \
    -metadir "$work/states" \
    -config "$cfg_abs" \
    "$module_abs" > "$tlc_log" 2>&1
rc=$?
set -e

trace_len=$(grep -c '[^[:space:]]' "$ndjson" || true)
states_line=$(grep -E '^[0-9]+ states generated, [0-9]+ distinct states found' "$tlc_log" | tail -n 1 || true)
states_generated=$(printf '%s' "$states_line" | sed -nE 's/^([0-9]+) states generated.*/\1/p')
distinct_states=$(printf '%s' "$states_line" | sed -nE 's/^[0-9]+ states generated, ([0-9]+) distinct states found.*/\1/p')
depth_line=$(grep -E '^The depth of the complete state graph search is [0-9]+\.' "$tlc_log" | tail -n 1 || true)
search_depth=$(printf '%s' "$depth_line" | sed -nE 's/^The depth of the complete state graph search is ([0-9]+)\..*/\1/p')
states_generated=${states_generated:-0}
distinct_states=${distinct_states:-0}
search_depth=${search_depth:-0}

tlc_no_error=0
if [ "$rc" -eq 0 ] && grep -q "Model checking completed. No error has been found." "$tlc_log"; then
    tlc_no_error=1
fi

passed=0
if [ "$tlc_no_error" -eq 1 ] && [ "$states_generated" -gt 0 ] && [ "$distinct_states" -gt 0 ] && [ "$search_depth" -ge "$trace_len" ]; then
    passed=1
fi

# Only genuine TLC semantic rejections count for --expect fail:
#   rc 11 = Deadlock reached (EC.EXIT_VIOLATION_DEADLOCK)
#   rc 12 = Safety / Invariant / Action property violation (EC.EXIT_VIOLATION_SAFETY)
# Any tool, JVM, missing-binary (e.g. 127), or TLA+ parse/semantic spec error MUST fail
# in BOTH --expect pass and --expect fail modes.
semantic_fail=0
if { [ "$rc" -eq 11 ] || [ "$rc" -eq 12 ]; } && grep -Eq '^Error: (Deadlock reached\.|Invariant .* is violated\.|Behavior |Action property )' "$tlc_log"; then
    semantic_fail=1
fi

if [ "$expect" = "pass" ]; then
    if [ "$passed" -eq 1 ]; then
        states=$(grep -E '^[0-9]+ states generated' "$tlc_log" | tail -n 1 || true)
        echo "TLC_TRACE PASS module=$(basename "$module") trace=$(basename "$ndjson") expect=pass ($states)"
        exit 0
    else
        if [ "$tlc_no_error" -eq 1 ]; then
            echo "TLC_TRACE FAIL module=$(basename "$module") trace=$(basename "$ndjson") expect=pass (vacuous init or short search: states=$states_generated distinct=$distinct_states depth=$search_depth trace_len=$trace_len)" >&2
        else
            echo "TLC_TRACE FAIL module=$(basename "$module") trace=$(basename "$ndjson") expect=pass rc=$rc" >&2
        fi
        tail -n 40 "$tlc_log" >&2
        exit 1
    fi
else
    if [ "$semantic_fail" -eq 1 ]; then
        reason=$(grep -E '^Error: (Deadlock reached\.|Invariant .* is violated\.|Behavior |Action property )' "$tlc_log" | head -n 1)
        if [ -n "$expected_error" ]; then
            # Reset on each state header, so a missing final cursor cannot
            # silently match an earlier state. TLC prints /\ for tuples.
            cursor=$(awk '/^State [0-9]+:/ { last = ""; state = 1 }
                state && /^([\/][\\] )?cursor = [0-9]+$/ { last = $NF }
                END { print last }' "$tlc_log")
            if [ "$expected_event" = end ]; then
                expected_cursor=$trace_len
            elif ! [ "$expected_event" -le "$trace_len" ]; then
                echo "TLC_TRACE FAIL event $expected_event outside trace of length $trace_len" >&2
                exit 1
            elif [ "$expected_rc" -eq 11 ]; then
                expected_cursor=$((expected_event - 1))
            else
                expected_cursor=$expected_event
            fi
            if [ "$rc" -ne "$expected_rc" ] || [ "$reason" != "$expected_error" ] || [ "$cursor" != "$expected_cursor" ]; then
                echo "TLC_TRACE FAIL expected $expected_error at cursor $expected_cursor, got $reason (rc=$rc cursor=$cursor)" >&2
                exit 1
            fi
            reason="$reason cursor=$cursor event=$expected_event"
        fi
        echo "TLC_TRACE PASS module=$(basename "$module") trace=$(basename "$ndjson") expect=fail ($reason)"
        exit 0
    elif [ "$passed" -eq 1 ]; then
        echo "TLC_TRACE FAIL module=$(basename "$module") trace=$(basename "$ndjson") expect=fail (unexpectedly passed!)" >&2
        tail -n 20 "$tlc_log" >&2
        exit 1
    else
        echo "TLC_TRACE FAIL module=$(basename "$module") trace=$(basename "$ndjson") expect=fail (tool or spec error rc=$rc, not a TLC deadlock/invariant rejection)" >&2
        tail -n 40 "$tlc_log" >&2
        exit 1
    fi
fi
