#!/usr/bin/env python3
"""Compile the fixed-point time arithmetic as clang-cl does for x64 Windows.

sdk/rocketnet_time.h forms a * b + add in 128 bits and divides by d. On
_MSC_VER x64 it uses _umul128 and a 128 by 64 divide; clang-cl defines
_MSC_VER and has _umul128 but no _udiv128, and a __uint128_t division would
call __udivti3, which the MSVC runtime does not have. The Windows rows of CI
build with MSVC cl and the clang-cl rows are nightly, and neither builds
ROCKETNET_FIXED_POINT, so this check is what sees that path on each push.

It compiles a unit that calls rocketnet_muldiv_add and rocketnet_muldiv_u64
with clang for x86_64-pc-windows-msvc in its Microsoft mode
(-fms-extensions -fms-compatibility, so _MSC_VER and _M_X64 are set),
ROCKETNET_FIXED_POINT=1, -O2, to assembly. No Windows SDK or CRT is needed:
the unit is freestanding and a stub <inttypes.h> stands in for the CRT's.
Refused: a compile error; a call of __udivti3, __umodti3, __divti3 or
__modti3; no 64-bit divide instruction in the output (the divide was
optimised to something else, so the check proved nothing).

Not covered: the results. The unit case test_time_scale_and_ratios checks
the values on every compiler that builds the fixed-point suite.

Usage: check_clang_cl_time.py [--root DIR] | --self-test
Environment: CLANG names the compiler (default clang).
"""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
HEADER = "sdk/rocketnet_time.h"
HELPERS = ("__udivti3", "__umodti3", "__divti3", "__modti3")

UNIT = """#include "rocketnet_time.h"
uint64_t check_muldiv_add( uint64_t a, uint64_t b, uint64_t add, uint64_t d ) { return rocketnet_muldiv_add( a, b, add, d ); }
uint64_t check_muldiv_u64( uint64_t a, uint64_t b, uint64_t d ) { return rocketnet_muldiv_u64( a, b, d ); }
"""

STUB_INTTYPES = """#include <stdint.h>
#define PRId64 "lld"
#define PRIu64 "llu"
#define PRIx64 "llx"
#define PRIi64 "lli"
#define PRIX64 "llX"
#define PRIo64 "llo"
"""

DIVIDE = re.compile(r"^\s*(divq|div)\s", re.M)


def check(root):
    """Returns a list of problems; empty when the header passes."""
    header = Path(root) / HEADER
    if not header.is_file():
        return [f"no {HEADER} under {root}: nothing to check"]
    clang = os.environ.get("CLANG", "clang")
    if shutil.which(clang) is None:
        raise SystemExit(f"TOOL-MISSING {clang} (any) (PATH): nothing was checked")
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        (work / "stub").mkdir()
        (work / "stub" / "inttypes.h").write_text(STUB_INTTYPES)
        (work / "unit.c").write_text(UNIT)
        command = [clang, "--target=x86_64-pc-windows-msvc", "-fms-extensions", "-fms-compatibility",
                   "-ffreestanding", "-isystem", str(work / "stub"), "-I", str(header.parent),
                   "-DROCKETNET_FIXED_POINT=1", "-O2", "-S", "-o", "-", str(work / "unit.c")]
        result = subprocess.run(command, capture_output=True, text=True)
    if result.returncode != 0:
        return [f"{HEADER} does not compile for x64 Windows under clang (clang-cl):\n{result.stderr.strip()}"]
    problems = [f"{HEADER} calls {helper}, which the MSVC runtime does not provide"
                for helper in HELPERS if helper in result.stdout]
    if not DIVIDE.search(result.stdout):
        problems.append(f"{HEADER}: no 64-bit divide instruction in the x64 Windows output; the check proved nothing")
    return problems


def self_test():
    with tempfile.TemporaryDirectory() as work:
        work = Path(work)
        good = work / "good"
        shutil.copytree(ROOT / "sdk", good / "sdk")
        if check(good):
            print("SELF-TEST FAIL: the tree's own header is refused", file=sys.stderr)
            return 1
        text = (good / HEADER).read_text()
        plants = {
            # clang-cl taking the _udiv128 branch: the error this check exists for
            "udiv128": text.replace("#if defined( __clang__ )", "#if 0", 1),
            # a 128-bit division: compiles, but links __udivti3
            "udivti3": text.replace("#if defined( _MSC_VER ) && defined( _M_X64 )\n    uint64_t high",
                                    "#if 0\n    uint64_t high", 1),
        }
        for name, planted in plants.items():
            if planted == text:
                print(f"SELF-TEST FAIL: plant {name} did not apply", file=sys.stderr)
                return 1
            bad = work / name
            shutil.copytree(ROOT / "sdk", bad / "sdk")
            (bad / HEADER).write_text(planted)
            if not check(bad):
                print(f"SELF-TEST FAIL: plant {name} was not refused", file=sys.stderr)
                return 1
        if not check(work / "empty"):
            print("SELF-TEST FAIL: an empty root was not refused", file=sys.stderr)
            return 1
    print("check_clang_cl_time self-test: the tree passes; the _udiv128 and __udivti3 plants and an empty root are refused")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", default=str(ROOT))
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    problems = check(args.root)
    for problem in problems:
        print(f"FAIL: {problem}", file=sys.stderr)
    if not problems:
        print(f"check_clang_cl_time: {HEADER} compiles for x64 Windows under clang-cl with a 64-bit divide and no 128-bit runtime call")
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main())
