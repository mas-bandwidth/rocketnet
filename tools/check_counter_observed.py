#!/usr/bin/env python3
"""Every counter the library keeps is observed moving by some test.

The library's counters are the public ROCKETNET_COUNTER_* rows
(sdk/rocketnet_counters.h), the same on every platform, and the XDP program's
kernel map index (#define ROCKETNET_SERVER_XDP_COUNTER_<NAME> <n>, which the
public XDP_KERNEL_* rows copy). The server transports count into public rows
(gso and io_uring into GSO_* and URING_*, iocp and rio into IOCP_* and RIO_*),
as the client transports, msgx and portable do. A counter index of any other
kind (a new *_NUM_COUNTERS or *_counter_t in sdk/) fails, so no transport
grows a private counter family again.

The test code comes from the build, never a list of directories: every source
the compile database (--compile-commands, the build's compile_commands.json)
compiles into a target other than the library (sdk/rocketnet_tests.cpp, in
the suite's support library, among them; examples and benchmarks are programs,
not tests), every header those include by a quoted name, and the
`#if ROCKETNET_DEV` blocks of the library's DEV build and of the sdk/ headers
the tests include. The two sources that list every name as data are left out.
Test binaries differ by platform (test_iocp is Windows only, the XDP and
io_uring suites Linux only), so each platform's build is checked on its own
(--platform): a public row on every platform, except a transport's rows
(GSO_, URING_, IOCP_, RIO_, and the XDP program's index) on the platform that
runs that transport (elsewhere they read 0). An OWED row names the platforms it is owed
on. A test observes a counter when the counter's name appears in that code
(comments and string literals blanked, whole names only: a test function's
name, a string row or a comment never counts) inside a check:
- within the parentheses of a check call (check, posix_check, any call whose
  name has a word check, assert, expect, require or verify), or of a call to
  a helper whose body checks one of its own parameters;
- in an expression assigned to a name (a variable, or a field after . or ->)
  that a check in the same file reads;
- in a `return` of a function a check in the same file calls;
- in a row of a table whose field at that position (or, for an array of
  counters, whose element) a check in the same file reads.
A counter only summed, subtracted, printed, allowed in a list or looped over
with every index is not observed: that test does not say which value it
expects of that counter.

A RETIRED counter keeps its index in the ABI and reads zero forever: the
protocol no longer has the event it counted (connect token v3 has no
signature, and no public field copied into the sealed block). Nothing can
drive it, so it is not judged as observed; instead no library source outside
sdk/rocketnet_counters.h may name it (nothing in the library counts it), and
a test that observes it moving fails, since a retired counter never moves.

The counters no test observes today are OWED, each a named gap in
TESTS-MUTATION-GAPS.md. The list is a ratchet: a counter not observed and not
owed fails (a new counter without a test), and an owed counter a test now
observes fails until its row is removed, so the list only shrinks.

usage: check_counter_observed.py --build BUILD_DIR --platform linux|macos|windows [--root DIR] [--list]
       check_counter_observed.py --self-test
"""

import argparse
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

PUBLIC_ROW = re.compile(r"^\s*X\(\s*([A-Z0-9_]+)\s*,", re.M)
DEFINE_INDEX = re.compile(r"^#define\s+(ROCKETNET_SERVER_(?:GSO|URING|XDP)_COUNTER_[A-Z0-9_]+)\s+\d+", re.M)
ENUM_INDEX = re.compile(r"enum\s+(rocketnet_server_(?:iocp|rio)_counter_t)\s*\{(.*?)\}", re.S)
ANY_FAMILY = re.compile(r"\b([A-Z0-9_]+_NUM_COUNTERS)\b|\benum\s+([a-z0-9_]+_counter_t)\b")
# Counters are the public rows; the one other index is the XDP program's, a
# kernel map's layout. A transport keeps no counter index of its own: a new
# *_NUM_COUNTERS or *_counter_t fails (the owner, 2026-11-13: counters are
# ABI, the same on every platform).
# The io_uring queue modules' one-writer accumulators (sdk/rocketnet_uring_*.h)
# are not counter families: rocketnet_uring_counters_add_queue
# (sdk/rocketnet_uring_counters.h, tests/test_unit_uring_counters.cpp) sums
# them into the public URING_* rows, and nothing else reads them.
KNOWN_FAMILIES = {"ROCKETNET_NUM_COUNTERS", "ROCKETNET_SERVER_XDP_NUM_COUNTERS",
                  "ROCKETNET_URING_RECEIVE_NUM_COUNTERS", "ROCKETNET_URING_WORKER_NUM_COUNTERS",
                  "ROCKETNET_URING_QUEUE_SEND_NUM_COUNTERS"}
# the public rows a platform transport moves, judged on the platform that runs it
PUBLIC_TRANSPORT_PREFIXES = (("ROCKETNET_COUNTER_GSO_", "public-linux"), ("ROCKETNET_COUNTER_URING_", "public-linux"),
                             ("ROCKETNET_COUNTER_IOCP_", "public-windows"), ("ROCKETNET_COUNTER_RIO_", "public-windows"))
CHECK_CALL = re.compile(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(")
DECLARATION_END = frozenset("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_*&")
CHECK_WORD = re.compile(r"(?:^|_)(?:check|assert|expect|require|verify)(?:_|$)", re.I)
IDENT = re.compile(r"\b[A-Za-z_][A-Za-z0-9_]*\b")
TEST_EXTS = (".c", ".cpp", ".h", ".hpp", ".inc")
# these list every counter name as data, the audit of the list itself
NAME_LISTS = ("tests/test_unit_counter_classes.cpp",)
NAME_LIST_PREFIX = "tests/source_audit_"

# Counter -> (the platforms it is owed on, the gap). Each is a named gap in
# TESTS-MUTATION-GAPS.md (fix-verify-e, E26). Drop a platform, then the row,
# as a test comes to observe the counter there: the list only shrinks.
ALL = ("linux", "macos", "windows")
OWED = {
    "ROCKETNET_COUNTER_GSO_RECEIVE_DROPPED_SOURCE": (("linux",), "a source family the boundary cannot convert"),
    "ROCKETNET_COUNTER_IOCP_URO_BATCHES": (("windows",), "a receive completion split into more than one segment; checked only == 0"),
    "ROCKETNET_COUNTER_IOCP_USO_FALLBACKS": (("windows",), "a USO send refused and resent frame by frame; checked only == 0"),
    "ROCKETNET_COUNTER_CLIENT_ACKED_BATCH_FULL": (("linux", "macos", "windows"),
                                                  "the client's delivery batch filling within one update; checked only == 0 "
                                                  "(roadmap client-acked-batch-full-test)"),
}

# Counter -> why it is retired. Each keeps its index and reads zero
# (sdk/rocketnet_counters.h marks it RETIRED); the list grows only when the
# protocol drops the event a counter counted.
RETIRED = {
    "ROCKETNET_COUNTER_CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY":
        "connect token v3 (TRANSPORT.md t18): the token carries no signature",
    "ROCKETNET_COUNTER_CONNECTION_REQUEST_SEALED_MISMATCH":
        "connect token v3 (TRANSPORT.md t18): the sealed block carries no copy of a public field",
}
# the library sources that name every counter as data, not as a count
RETIRED_NAMED_BY = ("rocketnet_counters.h", "rocketnet_tests.cpp")

# The rows a builtin transport's receive_drop_totals (sdk/rocketnet_driver_builtin.cpp)
# does not feed yet, though that transport drops for the reason: (counter,
# transport) -> the gap. The rows are observed (a builtin that feeds them and
# the server's fold are checked by value), so they are not OWED above; this
# list names which transport's contribution is missing, is printed with every
# verdict, and only shrinks as each transport counts at its site.
OWED_TRANSPORT_FEEDS = {
}


def code_only(text):
    """Comments and string or character literals become spaces; newlines stay."""
    out = list(text)
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                out[i] = " "
                i += 1
            continue
        if c == "/" and nxt == "*":
            out[i] = out[i + 1] = " "
            i += 2
            while i < n and not (text[i] == "*" and i + 1 < n and text[i + 1] == "/"):
                if text[i] != "\n":
                    out[i] = " "
                i += 1
            if i < n:
                out[i] = out[i + 1] = " "
                i += 2
            continue
        if c in "\"'":
            quote = c
            out[i] = " "
            i += 1
            while i < n and text[i] != quote:
                if text[i] == "\\" and i + 1 < n:
                    out[i] = " "
                    i += 1
                if text[i] != "\n":
                    out[i] = " "
                i += 1
            if i < n:
                out[i] = " "
                i += 1
            continue
        i += 1
    return "".join(out)


def balanced(code, open_at):
    """The text inside the parenthesis or brace that opens at open_at."""
    pair = {"(": ")", "{": "}"}[code[open_at]]
    depth = 0
    for j in range(open_at, len(code)):
        if code[j] == code[open_at]:
            depth += 1
        elif code[j] == pair:
            depth -= 1
            if depth == 0:
                return code[open_at + 1:j]
    return code[open_at + 1:]


def library_counters(root):
    sdk = root / "sdk"
    counters = {}
    text = (sdk / "rocketnet_counters.h").read_text()
    for name in PUBLIC_ROW.findall(text):
        full = "ROCKETNET_COUNTER_" + name
        counters[full] = next((family for prefix, family in PUBLIC_TRANSPORT_PREFIXES if full.startswith(prefix)), "public")
    problems = []
    for path in sorted(sdk.glob("*.h")) + sorted(sdk.glob("*.cpp")):
        text = code_only(path.read_text(errors="replace"))
        for name in DEFINE_INDEX.findall(text):
            counters[name] = path.name
        for _, body in ENUM_INDEX.findall(text):
            for name in IDENT.findall(body):
                if not name.endswith("NUM_COUNTERS"):
                    counters[name] = path.name
        for m in ANY_FAMILY.finditer(text):
            family = m.group(1) or m.group(2)
            if family not in KNOWN_FAMILIES:
                problems.append("sdk/%s: counter index %s is not one this checker reads; add its family" % (path.name, family))
    if not any(v == "public" for v in counters.values()):
        problems.append("sdk/rocketnet_counters.h: no X( NAME, ... ) counter rows found")
    return counters, sorted(set(problems))


LIBRARY_TARGET = re.compile(r"^rocketnet(?:_shared)?(?:_dev)?$|^rocketnet_header_warnings$")
NOT_TESTS = ("examples/", "benchmarks/")
INCLUDE = re.compile(r'^\s*#\s*include\s+"([^"]+)"', re.M)


def build_targets(root, build):
    """target -> the repo-relative sources it compiles, read from a configured CMake build directory:
    the CMake File API's codemodel reply when the build has one (every generator, Visual Studio
    included; ask for it with an empty .cmake/api/v1/query/codemodel-v2 before configuring), else
    its compile_commands.json."""
    build = Path(build)
    targets = {}

    def native(path):
        # a Windows build's reply read from WSL: C:/x -> /mnt/c/x
        m = re.match(r"^([A-Za-z]):[/\\](.*)$", str(path))
        if m and Path("/mnt").is_dir():
            return Path("/mnt") / m.group(1).lower() / m.group(2).replace("\\", "/")
        return Path(path)

    def add(target, path, base):
        path, base = native(path), native(base)
        if not path.is_absolute():
            path = Path(base) / path
        path = path.resolve()
        if path.suffix not in TEST_EXTS or not path.is_file() or path.is_relative_to(build.resolve()):
            return  # a custom target's rule or stamp, or a generated file: not a source of the repository
        try:
            rel = str(path.relative_to(root))
        except ValueError:
            return
        targets.setdefault(target, set()).add(rel)

    reply = build / ".cmake" / "api" / "v1" / "reply"
    indexes = sorted(reply.glob("index-*.json")) if reply.is_dir() else []
    if indexes:
        index = json.loads(indexes[-1].read_text())
        for obj in index.get("objects", []):
            if obj.get("kind") != "codemodel":
                continue
            model = json.loads((reply / obj["jsonFile"]).read_text())
            source_dir = model["paths"]["source"]
            for config in model["configurations"][:1]:
                for ref in config["targets"]:
                    target = json.loads((reply / ref["jsonFile"]).read_text())
                    for source in target.get("sources", []):
                        add(target["name"], source["path"], source_dir)
        return targets
    database = build / "compile_commands.json"
    if not database.is_file():
        return targets
    for entry in json.loads(database.read_text()):
        output = entry.get("output") or (re.search(r"\s-o\s+(\S+)", entry.get("command", "")) or [None, ""])[1]
        target = re.search(r"CMakeFiles/([^/]+)\.dir", output or "")
        add(target.group(1) if target else "", entry["file"], entry.get("directory", "."))
    return targets


def build_sources(root, builds):
    """From the configured builds: (test code files, files counted by their DEV blocks only, library files).

    A test code file is a source a target other than the library compiles (examples and benchmarks
    are programs, not tests), and every header those include by a quoted name. A library source,
    wherever it is compiled (a test binary may compile one directly), and an sdk/ header a test
    includes, count only by their ROCKETNET_DEV blocks."""
    tests, library = set(), set()
    for build in builds:
        for target, files in build_targets(root, build).items():
            if LIBRARY_TARGET.match(target):
                library.update(files)
            else:
                tests.update(f for f in files if not f.startswith(NOT_TESTS))
    dev = tests & library
    tests -= library
    dev |= {f for f in tests if f.startswith("sdk/") and not f.endswith((".c", ".cpp"))}
    tests -= dev
    queue = sorted(tests)
    while queue:
        rel = queue.pop()
        try:
            text = (root / rel).read_text(errors="replace")
        except OSError:
            continue
        for inc in INCLUDE.findall(code_only_keep_strings(text)):
            for base in (Path(rel).parent, Path("tests"), Path("sdk"), Path(".")):
                cand = (root / base / inc).resolve()
                if not cand.is_file():
                    continue
                try:
                    crel = str(cand.relative_to(root))
                except ValueError:
                    break
                if crel.startswith("sdk/") or crel in library:
                    dev.add(crel)
                elif crel not in tests:
                    tests.add(crel)
                    queue.append(crel)
                break
    tests = {t for t in tests if t not in NAME_LISTS and not t.startswith(NAME_LIST_PREFIX)}
    dev |= {f for f in library if f.endswith((".c", ".cpp"))}
    return sorted(tests), sorted(dev - tests), sorted(library)


def code_only_keep_strings(text):
    """Comments blanked, literals kept (to read #include lines)."""
    return re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: re.sub(r"[^\n]", " ", m.group(0)), text, flags=re.S)


def dev_blocks(code):
    """The lines inside each #if ROCKETNET_DEV block (not its #else part); every other line blanked."""
    out = []
    keep = []  # one entry per open #if: whether it is a DEV block being kept
    for line in code.split("\n"):
        stripped = line.strip()
        if re.match(r"#\s*if", stripped):
            keep.append(re.match(r"#\s*if\s+ROCKETNET_DEV\b", stripped) is not None)
            out.append("")
        elif re.match(r"#\s*(?:else|elif)", stripped) and keep:
            keep[-1] = False
            out.append("")
        elif re.match(r"#\s*endif", stripped) and keep:
            keep.pop()
            out.append("")
        else:
            out.append(line if any(keep) else "")
    return "\n".join(out)


def check_spans(code, helpers=frozenset()):
    """The argument text of every check call, and of every call to a helper that checks its parameters."""
    spans = []
    for m in CHECK_CALL.finditer(code):
        name = m.group(1)
        if not (CHECK_WORD.search(name) or name in helpers):
            continue
        # the text before the name, its trailing whitespace dropped, read in
        # place: a copy of the prefix per call made the check quadratic in a
        # file's length (56 s of a Linux unit row's 120 s budget)
        end = m.start()
        while end > 0 and code[end - 1].isspace():
            end -= 1
        if end > 0 and code[end - 1] in DECLARATION_END and not code.endswith(("return", "else"), 0, end):
            continue  # a declaration or definition, not a call
        spans.append(balanced(code, m.end() - 1))
    return spans


def checking_helpers(codes):
    """Functions whose body checks one of their own parameters: a call to one is a check of its arguments."""
    helpers = set()
    for _ in range(2):
        for code in codes:
            for m in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(((?:[^;{}()]|\([^()]*\))*)\)\s*(?:const\s*)?\{", code):
                fname, params = m.group(1), m.group(2)
                if fname in helpers or CHECK_WORD.search(fname) or fname in ("if", "for", "while", "switch"):
                    continue
                names = set()
                for param in params.split(","):
                    words = IDENT.findall(re.sub(r"\[[^\]]*\]", "", param))
                    if len(words) >= 2:
                        names.add(words[-1])
                if not names:
                    continue
                body = balanced(code, m.end() - 1)
                if names & set(IDENT.findall(" ".join(check_spans(body, helpers)))):
                    helpers.add(fname)
    return frozenset(helpers)


def struct_fields(codes):
    """struct name -> its field names in order."""
    fields = {}
    for code in codes:
        for m in re.finditer(r"\bstruct\s+([A-Za-z_][A-Za-z0-9_]*)\s*\{", code):
            fields.setdefault(m.group(1), _field_names(balanced(code, m.end() - 1)))
        for m in re.finditer(r"\btypedef\s+struct\s*(?:[A-Za-z_][A-Za-z0-9_]*)?\s*\{", code):
            body = balanced(code, m.end() - 1)
            after = code[m.end() + len(body) + 1:]
            name = re.match(r"\s*([A-Za-z_][A-Za-z0-9_]*)\s*;", after)
            if name:
                fields.setdefault(name.group(1), _field_names(body))
    return fields


def _field_names(body):
    names = []
    for decl in body.split(";"):
        for part in decl.split(","):
            words = IDENT.findall(re.sub(r"\[[^\]]*\]|:\s*\d+", "", part))
            if words and len(IDENT.findall(re.sub(r"\[[^\]]*\]", "", decl))) >= 2:
                names.append(words[-1])
    return names


def enclosing_brace(code, at):
    depth = 0
    for j in range(at - 1, -1, -1):
        if code[j] == "}":
            depth += 1
        elif code[j] == "{":
            if depth == 0:
                return j
            depth -= 1
    return -1


def table_fields(code, at, fields):
    """For a name at offset at inside an array initializer: (array name, field read for it or None)."""
    row = enclosing_brace(code, at)
    if row < 0:
        return None
    decl = re.compile(r"(?:struct\s+)?([A-Za-z_][A-Za-z0-9_]*)\s+([A-Za-z_][A-Za-z0-9_]*)\s*\[[^\]]*\]\s*=\s*$")
    m = decl.search(code[:row])
    if m:
        return m.group(2), None  # an array of counters: its elements are read by index
    outer = enclosing_brace(code, row)
    if outer < 0:
        return None
    m = decl.search(code[:outer])
    if not m or m.group(1) not in fields:
        return None
    depth, position = 0, 0
    for c in code[row + 1:at]:
        if c in "({[":
            depth += 1
        elif c in ")}]":
            depth -= 1
        elif c == "," and depth == 0:
            position += 1
    names = fields[m.group(1)]
    return m.group(2), (names[position] if position < len(names) else None)


def functions(code):
    """name -> body for each function definition in the text."""
    found = {}
    for m in re.finditer(r"\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^;{}()]|\([^()]*\))*\)\s*(?:const\s*)?\{", code):
        found.setdefault(m.group(1), balanced(code, m.end() - 1))
    return found


# a zero in any spelling a test writes it: 0, 0u, 0ull, (uint64_t) 0
ZERO = r"(?:\(\s*[A-Za-z_][A-Za-z0-9_ ]*\)\s*)?0[uUlL]*"


def moving_clause(clause):
    """Whether one clause of a check can say a value moved. A clause that holds
    whatever the value is, or only when it never moved, says nothing about a
    count: `x == 0` (any spelling of zero, either side), `!x`, `x >= 0` (always
    true of a count), and `x == x` (a value compared with itself)."""
    if re.search(r"==\s*" + ZERO + r"\s*\)*\s*$", clause) or re.match(r"^\s*\(*\s*" + ZERO + r"\s*==", clause):
        return False
    if re.search(r">=\s*" + ZERO + r"\s*\)*\s*$", clause) or re.match(r"^\s*\(*\s*" + ZERO + r"\s*<=", clause):
        return False
    if re.match(r"^\s*\(*\s*!(?!=)", clause):
        return False
    sides = re.split(r"==|>=|<=|!=|<(?!<)|(?<![->])>(?!>)", clause)
    if len(sides) == 2 and re.sub(r"[\s()]", "", sides[0]) == re.sub(r"[\s()]", "", sides[1]):
        return False
    return True


def wrapped(text):
    """Whether text is one parenthesis: its first ( closes at its last character
    (`( a ) && ( b )` starts and ends with one, but is not wrapped)."""
    if not (text.startswith("(") and text.endswith(")")):
        return False
    depth = 0
    for i, c in enumerate(text):
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
            if depth == 0:
                return i == len(text) - 1
    return False


def clauses(span):
    """A check's clauses: its text split at &&, || and commas outside any inner
    parenthesis or bracket, so `value( c, X ) == 1` is one clause. A clause
    that is one parenthesis is split again inside it, so
    `( X == 0 ) && ( other == 2 )` is the clauses `X == 0` and `other == 2`."""
    text = span.strip()
    while wrapped(text):
        text = text[1:-1].strip()
    parts, depth, start, i = [], 0, 0, 0
    while i < len(text):
        c = text[i]
        if c in "([{":
            depth += 1
        elif c in ")]}":
            depth -= 1
        elif depth == 0 and (text.startswith("&&", i) or text.startswith("||", i)):
            parts.append(text[start:i])
            start = i + 2
            i += 2
            continue
        elif depth == 0 and c == ",":
            parts.append(text[start:i])
            start = i + 1
        i += 1
    parts.append(text[start:])
    if len(parts) == 1:
        return parts
    return [clause for part in parts for clause in clauses(part)]


def moving_words(spans):
    """The names read by a clause of a check that can say a value moved."""
    words = set()
    for span in spans:
        for clause in clauses(span):
            if moving_clause(clause):
                words.update(IDENT.findall(clause))
    return words


def moves(span, word):
    """Whether a check span reads the counter in a clause that can say it moved (never as
    `counter == 0`, which says it never moved, nor in a clause that holds whatever it is)."""
    return any(word.search(clause) and moving_clause(clause) for clause in clauses(span))


def observed_in(code, names, helpers=frozenset(), fields=None, called=frozenset()):
    fields = fields or {}
    spans = check_spans(code, helpers)
    checked = " ".join(spans)
    # only a name a check reads in a clause that can say a value moved: a
    # name read by `x == 0`, `x >= 0` or `!x` alone observes nothing. The
    # clauses are split once per file, joined by newlines (a name never spans one)
    moving = "\n".join(c for span in spans for c in clauses(span) if moving_clause(c))
    checked_words = set(IDENT.findall(moving))
    statics = set(re.findall(r"\bstatic\b[^;{}()=]*?\b([A-Za-z_][A-Za-z0-9_]*)\s*\(", code))
    seen = set()
    for name in names:
        if name not in code:
            continue
        word = re.compile(r"(?<![A-Za-z0-9_])%s(?![A-Za-z0-9_])" % re.escape(name))
        if word.search(moving):
            seen.add(name)
            continue
        # a row of a table whose field (or element) a check reads
        for m in word.finditer(code):
            hit = table_fields(code, m.start(), fields)
            if not hit:
                continue
            array, field = hit
            if field is None:
                if re.search(r"(?<![A-Za-z0-9_])%s\s*\[" % re.escape(array), checked) or array in checked_words:
                    seen.add(name)
            elif re.search(r"(?:\.|->)\s*%s(?![A-Za-z0-9_])" % re.escape(field), checked):
                seen.add(name)
            if name in seen:
                break
        if name in seen:
            continue
        # assigned to a name a check reads
        for stmt in re.split(r"[;{}]", code):
            if not word.search(stmt) or "=" not in stmt:
                continue
            lhs = re.split(r"(?<![=!<>+\-*/%&|^])=(?!=)", stmt, maxsplit=1)
            if len(lhs) != 2 or not word.search(lhs[1]):
                continue
            target = IDENT.findall(lhs[0])
            if target and target[-1] in checked_words:
                seen.add(name)
                break
        if name in seen:
            continue
        # returned by a function a check calls (in any test source): in its return, or folded
        # into a name it returns (`valid &= counter == 1; ... return valid;`), or read into a
        # name a check in this file reads
        for fname, body in functions(code).items():
            # a static function is called only from its own file: a check in
            # another file that calls a function of the same name calls another
            if fname in checked_words or (fname in called and fname not in statics):
                returned = set()
                for ret in re.findall(r"\breturn\b([^;]*);", body):
                    if word.search(ret):
                        seen.add(name)
                        break
                    returned.update(IDENT.findall(ret))
                if name not in seen and word.search(body):
                    for stmt in re.split(r"[;{}]", body):
                        if word.search(stmt) and "=" in stmt:
                            parts = re.split(r"(?<![=!<>])(?:[&|]?=)(?!=)", stmt, maxsplit=1)
                            left = IDENT.findall(parts[0])
                            if len(parts) == 2 and left and (left[-1] in checked_words or left[-1] in returned):
                                seen.add(name)
                                break
            if name in seen:
                break
    return seen


def observed(root, counters, tests, dev):
    names = sorted(counters)
    seen = {}
    codes = {rel: code_only((root / rel).read_text(errors="replace")) for rel in tests}
    for rel in dev:
        codes[rel] = dev_blocks(code_only((root / rel).read_text(errors="replace")))
    helpers = checking_helpers(codes.values())
    fields = struct_fields(codes.values())
    called = set()
    for code in codes.values():
        called.update(moving_words(check_spans(code, helpers)))
    called = frozenset(called)
    for rel, code in codes.items():
        for name in observed_in(code, names, helpers, fields, called):
            seen.setdefault(name, rel)
    return seen


# the platform whose build runs a transport's counters; a public row is judged on every platform
FAMILY_PLATFORMS = {
    "rocketnet_wire.h": ("linux",), "public-linux": ("linux",), "public-windows": ("windows",), "public-macos": ("macos",),
    "public": ("linux", "macos", "windows"),
}


def retired_problems(root, counters, retired, seen):
    problems = []
    library = [p for p in sorted((root / "sdk").glob("*.h")) + sorted((root / "sdk").glob("*.cpp"))
               if p.name not in RETIRED_NAMED_BY]
    for name in sorted(retired):
        if name not in counters:
            problems.append("RETIRED names %s, which is no library counter" % name)
            continue
        if name in seen:
            problems.append("%s is RETIRED, yet %s observes it moving: a retired counter never moves" % (name, seen[name]))
        pattern = re.compile(r"\b%s\b" % re.escape(name))
        for path in library:
            if pattern.search(code_only(path.read_text(errors="replace"))):
                problems.append("%s is RETIRED, yet sdk/%s names it: nothing in the library counts a retired counter"
                                % (name, path.name))
    return problems


def check(root, owed, builds, platform, retired=None):
    if retired is None:
        retired = RETIRED
    counters, problems = library_counters(root)
    for family in sorted(set(counters.values()) - set(FAMILY_PLATFORMS)):
        problems.append("counter family in %s has no platform in FAMILY_PLATFORMS" % family)
    tests, dev, _ = build_sources(root, builds)
    if not tests:
        problems.append("the build names no test source: give a configured build directory")
    scope = {n: f for n, f in counters.items() if platform in FAMILY_PLATFORMS.get(f, ())}
    seen = observed(root, scope, tests, dev)
    owed_here = {n for n, (platforms, _) in owed.items() if platform in platforms}
    problems.extend(retired_problems(root, counters, retired, seen))
    for name in sorted(set(scope) - set(retired)):
        if name in seen and name in owed_here:
            problems.append("%s is observed by %s on %s: drop %s from its OWED row (the list only shrinks)"
                            % (name, seen[name], platform, platform))
        elif name not in seen and name not in owed_here:
            problems.append("%s (%s) is observed by no test the %s build compiles: a test must drive it and check its value"
                            % (name, scope[name], platform))
    for name, (platforms, _) in sorted(owed.items()):
        if name not in counters:
            problems.append("OWED names %s, which is no library counter" % name)
        elif platform in platforms and name not in scope:
            problems.append("OWED lists %s on %s, where its transport does not run" % (name, platform))
    return scope, seen, tests, problems


def self_test():
    failures = []

    def tree(sdk_extra="", test_text="", written=True, rows_extra=""):
        d = Path(tempfile.mkdtemp(prefix="cco-"))
        (d / "sdk").mkdir()
        (d / "tests").mkdir()
        (d / "sdk" / "rocketnet_counters.h").write_text(
            "#define ROWS(X) \\\n" + rows_extra + "    X( ALPHA, ARRIVAL, NONE ) \\\n    X( BETA, REFUSAL, NONE )\n"
            "enum { ROCKETNET_NUM_COUNTERS };\n")
        extra = "rocketnet_server_gso.h" if "GSO" in sdk_extra else "rocketnet_server_rio.h" if "rio" in sdk_extra else "extra.h"
        (d / "sdk" / extra).write_text(sdk_extra)
        (d / "sdk" / "rocketnet_x.cpp").write_text('#include "' + extra + '"\nvoid w( uint64_t * c ) { c[0]++; }\n'
                                                   + (" ".join(IDENT.findall(sdk_extra)) if written else "") + "\n")
        (d / "tests" / "test_unit_x.cpp").write_text(test_text)
        (d / "support").mkdir()
        (d / "support" / "suite_support.cpp").write_text(support)
        entries = [{"directory": str(d / "build"), "file": str(d / f), "output": "CMakeFiles/%s.dir/x.o" % t,
                    "command": "c++ -c " + f}
                   for f, t in (("tests/test_unit_x.cpp", "test"), ("support/suite_support.cpp", "test_support"),
                                ("sdk/rocketnet_x.cpp", "rocketnet_dev"))]
        (d / "build").mkdir()
        (d / "build" / "compile_commands.json").write_text(json.dumps(entries))
        return d

    support = ""

    cases = [0]

    def run(name, d, owed, want_problems, platform="linux", retired=None):
        cases[0] += 1
        _, _, _, problems = check(d.resolve(), owed, [d / "build"], platform, retired if retired is not None else {})
        got = bool(problems)
        if got != want_problems:
            failures.append("%s: problems=%s" % (name, problems))

    both = ("static void t() { check( rocketnet_counter_value( c, ROCKETNET_COUNTER_ALPHA ) == 1 );\n"
            "    uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 ); }\n")
    run("both observed", tree(test_text=both), {}, False)
    run("comment only", tree(test_text=both.replace("check( beta == 2 );", "// check( ROCKETNET_COUNTER_BETA );")), {}, True)
    run("string only", tree(test_text=both.replace("uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );",
                                                   "check( strcmp( n, \"ROCKETNET_COUNTER_BETA\" ) == 0 );")), {}, True)
    run("test name only", tree(test_text=both.replace("uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );",
                                                      "} static void test_ROCKETNET_COUNTER_BETA_x() { check( 1 );")), {}, True)
    run("named, never checked", tree(test_text=both.replace("check( beta == 2 );", "printf( \"%d\", (int) beta );")), {}, True)
    gap = (("linux",), "gap")
    run("owed and unobserved", tree(test_text=both.replace("check( beta == 2 );", "")), {"ROCKETNET_COUNTER_BETA": gap}, False)
    run("owed on another platform only", tree(test_text=both.replace("check( beta == 2 );", "")),
        {"ROCKETNET_COUNTER_BETA": (("windows",), "gap")}, True)
    run("owed but observed: ratchet", tree(test_text=both), {"ROCKETNET_COUNTER_BETA": gap}, True)
    run("owed names no counter", tree(test_text=both), {"ROCKETNET_COUNTER_GAMMA": gap}, True)
    gone = {"ROCKETNET_COUNTER_BETA": "the event is gone"}
    unmoved = both.replace("check( beta == 2 );", "check( beta == 0 );")
    run("retired, checked only as never moved", tree(test_text=unmoved), {}, False, retired=gone)
    run("retired, never named by a test", tree(test_text=both.replace("check( beta == 2 );", "")), {}, False, retired=gone)
    run("retired, yet a test observes it moving", tree(test_text=both), {}, True, retired=gone)
    run("retired, yet the library counts it",
        tree(sdk_extra="void count( uint64_t * c ) { c[ROCKETNET_COUNTER_BETA]++; }\n", test_text=unmoved), {}, True, retired=gone)
    run("retired names no counter", tree(test_text=both), {}, True, retired={"ROCKETNET_COUNTER_GAMMA": "gone"})
    run("not retired: the same unmoved check still fails", tree(test_text=unmoved), {}, True)
    support = "void beta_case() { check( c->values[ROCKETNET_COUNTER_BETA] == 1 ); }\n"
    run("a test source outside tests/, compiled into a test binary, observes",
        tree(test_text=both.replace("check( beta == 2 );", "")), {}, False)
    support = "void beta_case() { check( c->values[ROCKETNET_COUNTER_BETA] == 1 ); }\n"
    d = tree(test_text=both.replace("check( beta == 2 );", ""))
    entries = json.loads((d / "build" / "compile_commands.json").read_text())
    (d / "build" / "compile_commands.json").write_text(json.dumps([e for e in entries if "suite_support" not in e["file"]]))
    run("the same source, not compiled into any test binary, does not", d, {}, True)
    support = ""
    run("new transport counter with no test",
        tree(sdk_extra="#define ROCKETNET_SERVER_GSO_COUNTER_NEW 0\n#define ROCKETNET_SERVER_GSO_NUM_COUNTERS 1\n", test_text=both), {}, True)
    run("new counter family", tree(sdk_extra="enum rocketnet_server_foo_counter_t { FOO_A, FOO_NUM_COUNTERS };\n", test_text=both), {}, True)
    run("a private transport enum family, even observed",
        tree(sdk_extra="enum rocketnet_server_rio_counter_t { ROCKETNET_RIO_COUNTER_A, ROCKETNET_RIO_NUM_COUNTERS };\n",
             test_text=both + "void u() { check( counters[ROCKETNET_RIO_COUNTER_A] == 3 ); }\n"), {}, True, platform="windows")
    rio_row = "    X( RIO_A, REFUSAL, NONE ) \\\n"
    run("a transport's public row observed on its platform",
        tree(rows_extra=rio_row, test_text=both + "void u() { check( counters[ROCKETNET_COUNTER_RIO_A] == 3 ); }\n"), {}, False,
        platform="windows")
    run("a transport's public row unobserved on its platform", tree(rows_extra=rio_row, test_text=both), {}, True, platform="windows")
    run("a transport's public row not judged off its platform", tree(rows_extra=rio_row, test_text=both), {}, False, platform="linux")
    run("read into a field a check reads",
        tree(test_text=both.replace("uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );",
                                    "out->beta = c->values[ROCKETNET_COUNTER_BETA]; check( now.beta - start.beta == 1 );")), {}, False)
    run("returned by a function a check calls",
        tree(test_text=both.replace("uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );",
                                    "} static uint64_t read_beta( const c_t * c ) { return c->values[ROCKETNET_COUNTER_BETA]; }\n"
                                    "static void v() { check( read_beta( c ) == 2 );")), {}, False)
    table = ("struct row_t { int kind; int outcome; int other; };\n"
             "static const row_t rows[] = { { 1, ROCKETNET_COUNTER_ALPHA, 0 }, { 2, ROCKETNET_COUNTER_BETA, 0 } };\n"
             "static void run_row( const row_t * row ) { check( value( row->outcome ) == 1 ); }\n")
    run("table rows whose field a check reads", tree(test_text=table), {}, False)
    run("table rows in a field no check reads", tree(test_text=table.replace("row->outcome", "row->kind")), {}, True)
    helper = ("static void drive_and_read( const counters_t * c, int counter ) { check( c->values[counter] == 1 ); }\n"
              "static void t() { drive_and_read( c, ROCKETNET_COUNTER_ALPHA ); drive_and_read( c, ROCKETNET_COUNTER_BETA ); }\n")
    run("passed to a helper that checks its parameter", tree(test_text=helper), {}, False)
    run("passed to a helper that only prints it",
        tree(test_text=helper.replace("check( c->values[counter] == 1 );", "printf( \"%d\", counter );")), {}, True)
    scalar = ("static const int refusals[] = { ROCKETNET_COUNTER_ALPHA, ROCKETNET_COUNTER_BETA };\n"
              "static void t() { for ( int i = 0; i < 2; i++ ) { check( value( refusals[i] ) == 1 ); } }\n")
    run("array of counters a check indexes", tree(test_text=scalar), {}, False)
    run("checked only as never moved (== 0)",
        tree(test_text=both.replace("check( beta == 2 );", "check( c->values[ROCKETNET_COUNTER_BETA] == 0 );")), {}, True)
    run("folded into a result a check reads in another file",
        tree(test_text=both.replace("uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );",
                                    "check( seam_ok( c ) );")
             + "bool seam_ok( const c_t * c ) { bool valid = true; valid &= c->values[ROCKETNET_COUNTER_BETA] == 1; return valid; }\n"),
        {}, False)
    # the forms that hold whatever the counter is, or only when it never
    # moved: none observes it (FG-G5)
    beta_read = "uint64_t beta = c->values[ROCKETNET_COUNTER_BETA];\n    check( beta == 2 );"
    for form in ("check( c->values[ROCKETNET_COUNTER_BETA] >= 0 );",
                 "check( c->values[ROCKETNET_COUNTER_BETA] == 0u );",
                 "check( c->values[ROCKETNET_COUNTER_BETA] == 0ull );",
                 "check( c->values[ROCKETNET_COUNTER_BETA] == (uint64_t) 0 );",
                 "check( 0u == c->values[ROCKETNET_COUNTER_BETA] );",
                 "check( !c->values[ROCKETNET_COUNTER_BETA] );",
                 "check( c->values[ROCKETNET_COUNTER_BETA] == c->values[ROCKETNET_COUNTER_BETA] );",
                 "check( value( c, ROCKETNET_COUNTER_BETA ) == value( c, ROCKETNET_COUNTER_BETA ) );"):
        run("checked by a form that holds whatever it is: " + form, tree(test_text=both.replace(beta_read, form)), {}, True)
    run("read into a name a check reads only as never moved",
        tree(test_text=both.replace("check( beta == 2 );", "check( beta == 0 );")), {}, True)
    run("read into a name a check reads only as >= 0",
        tree(test_text=both.replace("check( beta == 2 );", "check( beta >= 0 );")), {}, True)
    run("checked only as never moved, in parentheses beside another clause",
        tree(test_text=both.replace(beta_read, "check( ( c->values[ROCKETNET_COUNTER_BETA] == 0 ) && ( other == 2 ) );")),
        {}, True)
    run("still observed: a move checked beside a zero",
        tree(test_text=both.replace("check( beta == 2 );", "check( beta == 2 && other == 0 );")), {}, False)
    run("still observed: a move in parentheses beside a zero",
        tree(test_text=both.replace("check( beta == 2 );", "check( ( beta == 2 ) && ( other == 0 ) );")), {}, False)
    run("still observed: nonzero by truth value", tree(test_text=both.replace("check( beta == 2 );", "check( beta );")), {}, False)
    run("still observed: compared with a value before", tree(test_text=both.replace("check( beta == 2 );",
                                                                                     "check( beta == before + 1 );")), {}, False)
    support = "static uint64_t read_beta( const c_t * c ) { return c->values[ROCKETNET_COUNTER_BETA]; }\n"
    run("returned by a static function of another file that a check calls by the same name",
        tree(test_text=both.replace(beta_read, "} static uint64_t read_beta( void ) { return 2; }\n"
                                               "static void v() { check( read_beta() == 2 );")), {}, True)
    support = ""
    if failures:
        for f in failures:
            print("FAIL self-test:", f)
        return 1
    print("ok check_counter_observed self-test: %d cases" % cases[0])
    return 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--root", default=".")
    ap.add_argument("--build", action="append", default=[],
                    help="a configured CMake build directory (repeatable); the test sources are read from it")
    ap.add_argument("--platform", choices=("linux", "macos", "windows"), help="the platform that build is for")
    ap.add_argument("--list", action="store_true", help="print each unobserved counter, one per line")
    ap.add_argument("--self-test", action="store_true")
    args = ap.parse_args()
    if args.self_test:
        return self_test()
    root = Path(args.root).resolve()
    if not (root / "sdk" / "rocketnet_counters.h").is_file():
        print("FAIL check_counter_observed: no sdk/rocketnet_counters.h under %s: 0 counters, nothing was checked" % root)
        return 1
    if not args.build or not args.platform:
        print("FAIL check_counter_observed: give --build (a configured CMake build directory) and --platform")
        return 2
    counters, seen, tests, problems = check(root, OWED, args.build, args.platform)
    if args.list:
        for name in sorted(counters):
            if name not in seen:
                print("%s\t%s" % (name, counters[name]))
        return 0
    if problems:
        for p in problems:
            print("FAIL check_counter_observed:", p)
        print("%d of %d counters judged on %s are observed by a test (%d test sources from the build)"
              % (len(seen), len(counters), args.platform, len(tests)))
        return 1
    print("ok check_counter_observed: %d of %d counters judged on %s are observed by a test (%d test sources from the build); "
          "the rest owed, each a named gap" % (len(seen), len(counters), args.platform, len(tests)))
    for (name, transport), gap in sorted(OWED_TRANSPORT_FEEDS.items()):
        print("owed feed: %s from the %s transport: %s" % (name, transport, gap))
    return 0


if __name__ == "__main__":
    sys.exit(main())
