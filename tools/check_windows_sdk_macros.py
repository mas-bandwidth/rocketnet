#!/usr/bin/env python3
"""Refuse identifiers that the Windows SDK headers #define.

windows.h defines ordinary words as macros: rpcndr.h has `#define small
char`, minwindef.h makes `near` and `far` nothing, winbase.h makes `Yield()`
nothing. The SDK units include windows.h on Windows (rocketnet_internal.h),
and sdk/rocketnet_tests.cpp sees rpcndr.h too, so a variable named `small`
there compiles on Linux and macOS and fails only on Windows, and only in the
configurations a Windows row builds. The Windows
rows here do not build ROCKETNET_FIXED_POINT, so a fixed-point-only case
named that way reached a release (test_server_payload_ring_packets).

Every unit of the library and its tests in a configured build's
compile_commands.json (sodium/, third-party, is left out) is compiled
syntax-only by its own compiler, with its own flags, and with
tools/windows_sdk_macros.h forced in first (-include). A unit that fails is
refused, with the compiler's errors. Run on a ROCKETNET_FIXED_POINT=ON
configure: that is the configuration no Windows row compiles.

The list is the union over the SDK's headers, so it is stricter than a unit
built WIN32_LEAN_AND_MEAN needs; the tests/ units of a default configure
(which a Windows row compiles with the real headers) use `small` freely and
are not this check's input.

Not covered: code inside _WIN32 conditionals (the Windows rows compile it
with the real headers), and macros outside the header's list.

Usage: check_windows_sdk_macros.py COMPILE_COMMANDS_JSON | --self-test
"""

import argparse
import concurrent.futures
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MACROS = ROOT / "tools" / "windows_sdk_macros.h"
DROP_WITH_VALUE = {"-o", "-MF", "-MT", "-MQ"}
DROP = {"-c", "-MD", "-MMD"}


def units(compile_commands):
    """(directory, argv) for each library and test unit, deduplicated."""
    try:
        entries = json.loads(Path(compile_commands).read_text())
    except (OSError, ValueError) as error:
        raise SystemExit(f"FAIL: cannot read {compile_commands}: {error}")
    seen = {}
    for entry in entries:
        path = Path(entry["file"])
        if "sodium" in path.parts or not ({"sdk", "tests"} & set(path.parts)):
            continue
        argv = entry["arguments"] if "arguments" in entry else shlex.split(entry["command"])
        out, skip = [], False
        for arg in argv:
            if skip:
                skip = False
            elif arg in DROP_WITH_VALUE:
                skip = True
            elif arg not in DROP:
                out.append(arg)
        seen.setdefault((str(path), tuple(out)), (entry["directory"], out))
    return list(seen.values())


def compile_unit(unit):
    directory, argv = unit
    command = argv + ["-fsyntax-only", "-include", str(MACROS)]
    result = subprocess.run(command, cwd=directory, capture_output=True, text=True)
    return argv[-1], result.returncode, result.stderr


def check(compile_commands):
    found = units(compile_commands)
    if not found:
        return 0, [f"no sdk/ or tests/ unit in {compile_commands}: nothing was checked"]
    problems = []
    with concurrent.futures.ThreadPoolExecutor(max(1, min(8, os.cpu_count() or 1))) as pool:
        for name, code, errors in pool.map(compile_unit, found):
            if code:
                lines = [line for line in errors.splitlines() if "error" in line][:8]
                problems.append(f"{name} does not compile with the Windows SDK's macros:\n  " + "\n  ".join(lines))
    return len(found), problems


def self_test():
    compiler = shutil.which(os.environ.get("CXX", "c++")) or shutil.which("clang++") or shutil.which("g++")
    if compiler is None:
        raise SystemExit("TOOL-MISSING c++ (any) (PATH): nothing was checked")
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        sdk = work / "sdk"
        sdk.mkdir()
        (sdk / "clean.cpp").write_text("int small_plan = 0;\nint far_end = 1;\nvoid yield_slot( int ) {}\n")
        plants = {
            "small": "int small = 0;\n",
            "far": "int far = 1;\n",
            "Yield": "struct roster { void Yield( int slot ) { (void) slot; } };\n",
        }
        for name, text in plants.items():
            (sdk / f"plant_{name}.cpp").write_text(text)

        def database(files):
            path = work / "compile_commands.json"
            path.write_text(json.dumps([{"directory": str(work), "file": str(sdk / f),
                                         "arguments": [compiler, "-ffp-contract=off", "-c", str(sdk / f)]} for f in files]))
            return path

        count, problems = check(database(["clean.cpp"]))
        if count != 1 or problems:
            print(f"SELF-TEST FAIL: the clean unit is refused: {problems}", file=sys.stderr)
            return 1
        for name in plants:
            count, problems = check(database([f"plant_{name}.cpp"]))
            if not problems:
                print(f"SELF-TEST FAIL: plant {name} was not refused", file=sys.stderr)
                return 1
        if not check(database([]))[1]:
            print("SELF-TEST FAIL: zero units were not refused", file=sys.stderr)
            return 1
    print("check_windows_sdk_macros self-test: a clean unit passes; small, far and Yield plants and zero units are refused")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("compile_commands", nargs="?")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    if not args.compile_commands:
        parser.error("give a compile_commands.json or --self-test")
    count, problems = check(args.compile_commands)
    for problem in problems:
        print(f"FAIL: {problem}", file=sys.stderr)
    if not problems:
        print(f"check_windows_sdk_macros: {count} units compile with the Windows SDK's macros")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
