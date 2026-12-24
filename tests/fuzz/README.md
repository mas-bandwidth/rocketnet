# rocketnet fuzz targets

Developer notes for the libFuzzer targets in this directory: how to build
and run each one, where its corpus and dictionary live, how seeds are made,
how coverage is measured, and how a crash is replayed. Every target links
the development library (`ROCKETNET_DEV=1`). The targets that mint
connect tokens use only the published development keys from
`sdk/rocketnet_test_vectors.h`. No target reads a key from the environment.

## The targets

| target | what it drives | seeds | dictionary |
|---|---|---|---|
| `rocketnet_fuzz` | the stateless wire parsers: prefilter, base64, config values (`input[0]` picks one) | `corpus/` | `dict/rocketnet_fuzz.dict` |
| `rocketnet_fuzz_message` | the message record decoder, with oracles on the layer's promises | `corpus_message/` | `dict/rocketnet_fuzz_message.dict` |
| `rocketnet_fuzz_connect_token` | the server's token check sequence and the client's connect parse, raw and structured halves | `corpus_connect_token/` | `dict/rocketnet_fuzz_connect_token.dict` |
| `rocketnet_fuzz_token_private` | the token layouts behind the sealed block, reached directly | `corpus_token_private/` | `dict/rocketnet_fuzz_token_private.dict` |
| `rocketnet_fuzz_receive_structured` | a real client and server through the handshake into the session, input as a decision stream | `corpus_receive_structured/` | `dict/rocketnet_fuzz_receive_structured.dict` |
| `rocketnet_fuzz_round_trip` | every wire form encoded then decoded; the values read must equal the values written | `corpus_round_trip/` | `dict/rocketnet_fuzz_round_trip.dict` |
| `rocketnet_fuzz_config` | `rocketnet_config_apply_env` over every env-backed config field | `corpus_config/` | `dict/rocketnet_fuzz_config.dict` |
| `rocketnet_fuzz_xdp_frame` | the XDP transport's raw Ethernet frame reader (`rocketnet_xdp_frame_parse`, `rocketnet_xdp_frame_receive`), with oracles on the payload view and the drop counters | `corpus_xdp_frame/` | `dict/rocketnet_fuzz_xdp_frame.dict` |
| `rocketnet_fuzz_uring_recvmsg` | the io_uring multishot recvmsg buffer (`rocketnet_uring_recvmsg_parse`), then the source conversion and GRO split the receive completion makes; Linux only, a no-op elsewhere | `corpus_uring_recvmsg/` | `dict/rocketnet_fuzz_uring_recvmsg.dict` |
| `rocketnet_fuzz_gateway_netlink` | the XDP gateway discovery's rtnetlink reply parsers (`rocketnet_gateway_netlink_parse_route`, `_parse_neighbor`); Linux only, a no-op elsewhere | `corpus_gateway_netlink/` | `dict/rocketnet_fuzz_gateway_netlink.dict` |
| `rocketnet_fuzz_server_transport` | the server's real receive loop (`rocketnet_server_transport_update`) and the message server above it | `corpus_server_transport/` | `dict/rocketnet_fuzz_server_transport.dict` |
| `rocketnet_fuzz_client_transport` | the client's real receive loop (`rocketnet_client_transport_update`) and the message client above it | `corpus_client_transport/` | `dict/rocketnet_fuzz_client_transport.dict` |
| `rocketnet_fuzz_session` | a scripted session (send, tick, drop, duplicate, reorder, corrupt, inject) checked against the DST invariants in `../dst_checks.h` | `corpus_session/` | `dict/rocketnet_fuzz_session.dict` |
| `rocketnet_fuzz_session_raw` | the same scripted session with the client off its I/O-thread decrypt copy (a link simulator pattern set at create), so the client protocol's own replay check and open refusal see every session datagram | `corpus_session_raw/` | `dict/rocketnet_fuzz_session.dict` |
| `rocketnet_fuzz_endpoint` | the message layer's receive after decrypt, direct (`rn_endpoint_on_payload`: record decode, reliable window, channel dispatch, block and sequenced fragment reassembly, CONFIG) beside a real sending endpoint, with a clean-stream oracle (only A's bytes, reliable at most once, no disconnect) | `corpus_endpoint/` | `dict/rocketnet_fuzz_endpoint.dict` |
| `rocketnet_fuzz_payloads` | the same receive half with every reliable ordered message required to arrive in the end, records made up near the numbers the receiver expects next, and connections made again in the same memory | `corpus_payloads/` | `dict/rocketnet_fuzz_message.dict` |
| `rocketnet_fuzz_hostile_client` | a whole server with two clients that seal whatever the input says and one honest client that must not notice: takeover, the pass over the clients on threads, the update in its three calls | `corpus_hostile_client/` | `dict/rocketnet_fuzz_message.dict` |
| `rocketnet_fuzz_xdp_filter` | the XDP program `sdk/xdp/server_xdp.c` through the host shim (`tests/xdp_host/`), differential against `rocketnet_xdp_frame_parse` and the userspace prefilter rungs; fuzzed on Linux, a no-op where the filter is not built as host C | `corpus_xdp_filter/` | `dict/rocketnet_fuzz_xdp_filter.dict` |

The input format of each target is described in the comment at the top of
its source file. `rocketnet_fuzz_server_transport`,
`rocketnet_fuzz_client_transport` and `rocketnet_fuzz_session` are the pair targets. They share
`rocketnet_fuzz_pair.h`: a real message server and message client joined by
the loopback transport, with the harness standing on the wire between them.
They run with no sockets, no threads and no clock, and their randomness is
deterministic. The pair is created and connected once per process and then
restored from a saved state for each input, so an input replays the same way
whether it runs alone or after other inputs.
On Linux the restore copies back only the pages the last input wrote: every
block owns whole pages, the pages are write-protected once both states are
saved, and the first write to each page is recorded by a SIGSEGV handler.
This took the transport targets from about 20 to 50-80 inputs a second per
worker. Elsewhere, or if protection cannot be set up, every restore copies
every block.

The session target is about twenty times slower than the transport targets
on the same build, by design: after its script every input runs a 300-step
quiet window, 200 steps with both ends sending and 100 draining, so the
liveness check can require every reliable message to arrive. Measured on a
16-core Linux host (clang 21, the nightly's Debug asan+ubsan build,
2026-11-12): `rocketnet_fuzz_session` 9 to 10 inputs a second per worker in
its first two minutes and about 5.6 averaged over a six-hour campaign as
its inputs grew, `rocketnet_fuzz_server_transport` about 210; the session
target's committed corpus replays in 2.2 s with the window at 300 steps,
0.9 s at 150 and 0.9 s at 100, so the sending steps take most of each
input. The same rate (9 a second) at v1.0.0: not a regression. The nightly
gives it the time that rate needs (`fuzz-nightly.yml`).

## Building

### With libFuzzer (Linux)

libFuzzer needs LLVM clang (`clang++`), not g++ or Apple clang. Build the
development library first, instrumented for coverage and the sanitizers as
the nightly builds it, then the targets. A library built without these flags
links, but libFuzzer then sees no coverage inside it and the sanitizers do
not check it:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
    -DCMAKE_C_FLAGS="-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer" \
    -DCMAKE_CXX_FLAGS="-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer"
cmake --build build --target rocketnet_dev --parallel 4
make -C tests/fuzz -j 4                 # the eighteen targets
make -C tests/fuzz compile              # syntax check of all eighteen sources on any host
```

`tests/fuzz/Makefile` builds the eighteen targets with
`-fsanitize=fuzzer,address,undefined`, the same flags and link set as the
nightly job (`.github/workflows/fuzz-nightly.yml`), against the library built
above. One target by hand, as the nightly builds it:

```sh
cd tests/fuzz
clang++ -g -O1 -std=c++17 -ffp-contract=off -DROCKETNET_DEV=1 -I../../sodium -I../../sdk \
    -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    rocketnet_fuzz_session.cpp ../../build/librocketnet_dev.a -lbpf -lxdp -luring -lpthread \
    -o rocketnet_fuzz_session
```

The pair targets compile `sdk/rocketnet_server_transport.cpp` and the
loopback driver into themselves, so the same command works for
`rocketnet_fuzz_server_transport` and `rocketnet_fuzz_client_transport`.

On a Mac, point `ROCKETNET_FUZZ_CXX` at an LLVM toolchain that ships the
libFuzzer runtime, for example
`make -C tests/fuzz ROCKETNET_FUZZ_CXX="$HOME/sdk/llvm/bin/clang++"`. On macOS the
Makefile links the CoreFoundation and SystemConfiguration frameworks in
place of the Linux bpf, xdp and io_uring libraries.

### With libFuzzer (Windows)

On Windows the libFuzzer runtime ships with Visual Studio's ClangCL toolset
(the "C++ Clang tools for Windows" component): `clang-cl.exe` under
`VC/Tools/Llvm/x64/bin`, and `clang_rt.fuzzer-x86_64.lib` with the
AddressSanitizer runtime in `lib/windows` of its resource directory
(`clang-cl -print-resource-dir`). Build the development library once with
that toolset, instrumented, on the static release C runtime (`/MT`) with
the STL's ASan string and vector annotations off: Visual Studio's
`clang_rt.fuzzer-x86_64.lib` is built that way, and its link refuses any
object that differs (`/failifmismatch` on `RuntimeLibrary` and
`annotate_string`). Then compile each target the same way at the tree's
warning floor and link it against the library. CMake's compiler check
builds a static library, since a test program linked with the sanitizer
flags has no runtime. From Git Bash at the checkout root:

```sh
cmake -B build-fuzz -T ClangCL -A x64 -DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY \
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded \
    "-DCMAKE_C_FLAGS=-DWIN32 -D_WINDOWS -D_DISABLE_STRING_ANNOTATION -D_DISABLE_VECTOR_ANNOTATION -fsanitize=address -fsanitize=fuzzer-no-link" \
    "-DCMAKE_CXX_FLAGS=-DWIN32 -D_WINDOWS -D_DISABLE_STRING_ANNOTATION -D_DISABLE_VECTOR_ANNOTATION -EHsc -fsanitize=address -fsanitize=fuzzer-no-link"
cmake --build build-fuzz --config Debug --target rocketnet_dev --parallel 4
CLANG_CL="$(cygpath "$(vswhere -latest -property installationPath)")/VC/Tools/Llvm/x64/bin/clang-cl.exe"
"$CLANG_CL" -nologo -Zi -O1 -MT -std:c++17 -EHsc -utf-8 -fp:precise -Xclang -ffp-contract=off \
    -W4 -WX -Wshadow -Wconversion -Wsign-conversion -Wcast-qual -Wformat=2 -Wundef -Wdouble-promotion \
    -DWIN32 -D_WINDOWS -D_DISABLE_STRING_ANNOTATION -D_DISABLE_VECTOR_ANNOTATION -DROCKETNET_DEV=1 \
    -fsanitize=fuzzer,address \
    -Isodium -Isdk -Itests tests/fuzz/rocketnet_fuzz_session.cpp build-fuzz/Debug/rocketnet_dev.lib \
    -fuse-ld=lld -Fe:bin/rocketnet_fuzz_session.exe
cp "$("$CLANG_CL" -print-resource-dir)/lib/windows/clang_rt.asan_dynamic-x86_64.dll" bin/
mkdir -p corpus_session
ASAN_OPTIONS=detect_leaks=0 ./bin/rocketnet_fuzz_session.exe \
    -dict=tests/fuzz/dict/rocketnet_fuzz_session.dict -max_total_time=60 corpus_session tests/fuzz/corpus_session
```

The link set is the replay drivers' one: `rocketnet_dev.lib` alone, since
the platform source names `WS2_32`, `Qwave` and `winmm` itself.
LeakSanitizer does not exist on Windows (AddressSanitizer there has no leak
checker), so the Windows leg runs with `detect_leaks=0` and leaks are
checked on Linux. The nightly `fuzz-windows` job in
`.github/workflows/fuzz-nightly.yml` runs exactly these commands for
fifteen of the targets in the table above: not `rocketnet_fuzz_uring_recvmsg`,
`rocketnet_fuzz_gateway_netlink` or `rocketnet_fuzz_xdp_filter`, which read
Linux kernel interfaces (the Makefile's `LINUX_ONLY_TARGETS`).

### Without libFuzzer: the replay drivers

CMake builds a `fuzz_replay_<target>` binary for every target. Each one is
the harness linked with `replay_main.cpp`, a main that calls
`LLVMFuzzerTestOneInput` once per file in argument order. These build with
any compiler (Apple clang, MSVC, g++) and land in `bin/`:

```sh
cmake --build build --target fuzz_replay_rocketnet_fuzz_session --parallel 4
./bin/fuzz_replay_rocketnet_fuzz_session tests/fuzz/corpus_session/*
```

With no file arguments a replay driver runs its standalone mode instead:
`FUZZ_ITERS` pseudo-random inputs (default 200000) of up to 4096 bytes from
a fixed stream seeded by `FUZZ_SEED` (default `0x1234567`). The stream is
fixed, so a crash found this way reproduces with the same two variables.

## Running

Copy the committed corpus out first, so a run never changes the tree:

```sh
mkdir -p /tmp/corpus_session && cp tests/fuzz/corpus_session/* /tmp/corpus_session/
./tests/fuzz/rocketnet_fuzz_session -dict=tests/fuzz/dict/rocketnet_fuzz_session.dict \
    -max_total_time=60 /tmp/corpus_session
```

### The campaigns

| campaign | where | library | harness | what it runs |
|---|---|---|---|---|
| nightly fuzz | `fuzz-nightly.yml` job `fuzz` (and `fuzz-macos`, `fuzz-msan`) | Debug, asserts live | asserts live | every target for `max_total_time` seconds |
| NDEBUG | `fuzz-nightly.yml` job `fuzz-ndebug`, or `tools/fuzz_ndebug.sh` by hand | Release (`-DNDEBUG`), `rocketnet_assert` compiled out | `-DNDEBUG` | every target, so a bound only an assert holds is fuzzed as a release build runs it |
| NDEBUG smoke | `ci.yml` job `fuzz-smoke-ndebug` | Debug, asserts live | `-DNDEBUG` | corpus replay only |

`tools/fuzz_ndebug.sh --seconds 30 --jobs 8` builds the Release library and
all eighteen targets in `build-fuzz-ndebug/`, checks that every `sdk/` compile
line carries `-DNDEBUG` and that no library object references the assert
callback, and fuzzes each target; `--target <name>` runs one. Reproducers
land in `build-fuzz-ndebug/out/crashes/<target>/` and the script exits 1
naming them.

Targets without their own dictionary use `tests/fuzz/rocketnet.dict`. Leak
checking stays on. The pair targets keep their pair in statics, so what they
hold is reachable, not leaked.

Environment switches that every pair target reads:

| variable | effect |
|---|---|
| `ROCKETNET_FUZZ_CHECK_REPLAY=1` | runs every input twice and requires the same counters both times |
| `ROCKETNET_FUZZ_CHECK_RESTORE=1` | after every restore, requires every block to equal its saved copy byte for byte |
| `ROCKETNET_FUZZ_DUMP_COUNTERS=1` | prints every nonzero counter after each input, to show which branch an input reached |
| `ROCKETNET_FUZZ_SEED_DIR=<dir>` | runs the seed generator into `<dir>` and exits (see below) |
| `ROCKETNET_FUZZ_SEED_FROM=tests/fuzz/corpus` | gives the generator the committed wire corpus to wrap |
| `ROCKETNET_FUZZ_COVERAGE_INPUTS_ONLY=1` | zeroes the coverage counters once setup is done (set by `tools/fuzz_coverage.sh`) |

## Corpora

Each `corpus_*` directory is the committed seed set for one target (see the
table). The files have three origins:

- **generated seeds** with descriptive names (`raw_payload`,
  `sealed_keep_alive`, `every_type_small`, ...), written by the target's own
  seed generator;
- **wire seeds** (`prefilter_pcap_*`, and their `wire_*` and `garbage_*`
  wrappings in the pair corpora), derived from the pcapng captures under
  `tests/pcapng/` by `tools/pcapng_fuzz_seeds.py --write`. `--check` confirms
  the committed set matches the captures;
- **regressions** (`regress_<name>`), minimized findings kept forever (see
  "Replaying a crash").

`corpus_config/regress_config_f80d0030` is the four bytes `f8 0d 00 30`:
table 2 (the message table, as "client"), field 13
(`message_resend_delay_max_ms`), mode 0 (the per-endpoint name), value "0".
It is the input that raised the ASan heap oracle "an overlay leaves the heap
as it found it" at de53cc6a, when `fuzz_setenv` called glibc `setenv`, which
keeps every NAME=value string it makes for the life of the process. 9e9bac41
moved `fuzz_setenv` to `putenv` over one harness buffer, and the signal has
been gone since: on an ASan replay build the input aborts with that oracle
line at de53cc6a and passes at 9e9bac41 and at main 830c5437; a plain replay
build never trips it, because the heap check exists only under ASan.
The library was never at fault. The seed is kept as a regression input for
that oracle, and the unit case `test_message_config_resend_delay_max_zero_refused`
in `tests/test_unit_message_config.cpp` pins the library side of the same
input: the value is refused by the table's range and never clamped.

## Seed generators

`rocketnet_fuzz_server_transport`, `rocketnet_fuzz_client_transport`,
`rocketnet_fuzz_session`, `rocketnet_fuzz_round_trip`,
`rocketnet_fuzz_token_private`, `rocketnet_fuzz_config`,
`rocketnet_fuzz_connect_token`, `rocketnet_fuzz_receive_structured`,
`rocketnet_fuzz`, `rocketnet_fuzz_message`, `rocketnet_fuzz_xdp_frame`,
`rocketnet_fuzz_uring_recvmsg`, `rocketnet_fuzz_gateway_netlink`,
`rocketnet_fuzz_endpoint` and `rocketnet_fuzz_xdp_filter` each contain a
deterministic seed generator. Set `ROCKETNET_FUZZ_SEED_DIR` and run the
binary (the libFuzzer build or the replay driver) to use it:

```sh
ROCKETNET_FUZZ_SEED_DIR=tests/fuzz/corpus_server_transport ROCKETNET_FUZZ_SEED_FROM=tests/fuzz/corpus \
    ./bin/fuzz_replay_rocketnet_fuzz_server_transport
```

The pair generators record one real handshake and one scripted session
between the deterministic pair, then turn every recorded packet type into
seeds. The two stateless generators turn the types their own parsers read
into seeds: `rocketnet_fuzz` writes one seed per packet type the prefilter
returns, and per base64 and config shape, and `rocketnet_fuzz_message` writes one seed per violation
the decoder names and per code a record carries. `rocketnet_fuzz_connect_token`
writes one seed per branch the connect-token check sequence and the client's
pre-send checks take (raw and structured halves, the open verdicts, the
client's flags, window, version, expiry and address-family refusals), and
`rocketnet_fuzz_receive_structured` writes one seed per packet type the stateful
receive path dispatches on, from a completed handshake and the real send
paths. The three kernel-input generators write the inputs their unit cases
build: `rocketnet_fuzz_xdp_frame` one frame per receive outcome and per
refusal (through the real frame builder), `rocketnet_fuzz_uring_recvmsg` one
buffer per verdict, GRO stride and GRO fault, and
`rocketnet_fuzz_gateway_netlink` one datagram per parser outcome, the last
two in the 64-bit Linux layout, held to the uapi headers by `static_assert`
where those exist; off Linux those two write their seeds without replaying
them. `rocketnet_fuzz_endpoint` writes one script per config, reliability
and message size, each replayed with the stream kept clean, and requires
every reliability to reach B under every config; `rocketnet_fuzz_payloads`
writes one script per kind of op and requires a delivery of every
reliability, a block, and a connection ended and made again;
`rocketnet_fuzz_hostile_client` writes one script per kind of op, with the
server driven in three ways, and requires a hostile client's messages and
blocks to reach the application; `rocketnet_fuzz_xdp_filter`
writes three frames (structured, with a replay entry, raw) per
server-facing packet type, size and family, each replayed to the verdict
the userspace rungs name for its payload (where the filter is not built as
host C: MSVC, and the Makefile's Darwin build, it writes them without replaying). The other generators replay each seed through the target before writing it;
`rocketnet_fuzz_config`, `rocketnet_fuzz_round_trip` and
`rocketnet_fuzz_token_private` write their seeds without replaying them, and
have no completeness check. Every other generator
exits 1 and prints `INCOMPLETE` unless every packet type the
target's receive loop reads has a seed that raises that type's counter (or,
for the session target, unless every reliability type is delivered in both
directions). A type with no seed would be a parser the fuzzer never enters,
because random mutation cannot produce a valid AEAD tag. Seeds are
deterministic, so a regenerated corpus differs only when the code under it
changed. Every generator but those three exits the process itself, from
`LLVMFuzzerInitialize`, in the libFuzzer build and the replay driver alike:
libFuzzer ignores that function's return value, and so does the replay
driver. Those three return 0 from `LLVMFuzzerInitialize` once their seeds
are written, and the binary goes on as usual. ci.yml's macOS checks leg, on the nightly tier, runs all seventeen
generators and requires each to exit 0, and requires
`rocketnet_fuzz_connect_token` and `rocketnet_fuzz_receive_structured` to
exit 1 with `INCOMPLETE` when a seed is withheld
(`ROCKETNET_FUZZ_WITHHOLD`).

## Coverage

`tools/fuzz_coverage.sh` builds the replay drivers with source-based
coverage, runs each over its committed corpus plus a batch of pseudo-random
inputs, and prints line and function coverage per area of the
untrusted-input surface, per target, and for all targets together:

```sh
CC=clang CXX=clang++ FUZZ_COV_JOBS=4 tools/fuzz_coverage.sh rocketnet_fuzz_session rocketnet_fuzz_server_transport
```

The comment at the top of the script lists its variables (`FUZZ_COV_ITERS`,
`FUZZ_COV_BUILD`, `FUZZ_COV_OUT`, `FUZZ_COV_JOBS`, `FUZZ_COV_SETUP`,
`FUZZ_COV_SUMMARY`, `SLOT`, `LLVM_PROFDATA`, `LLVM_COV`). Set
`FUZZ_COV_SUMMARY=<file>` to append the per-area table to that file as a
Markdown table (the job summary in CI), e.g.
`FUZZ_COV_SUMMARY=$GITHUB_STEP_SUMMARY`. By default the pair targets count only what
inputs reach, not their one-time create and connect. To get a comparable
before and after number for a change, run it the same way on both commits.
On Linux the script adds `-mllvm -runtime-counter-relocation`, which
continuous-mode profiles need there; without it every area reads 0%. It
also defines `ROCKETNET_FUZZ_COVERAGE_BUILD`, the only build in which the pair
harnesses call the profile runtime (so the replay drivers link on macOS
without it). The script refuses a `build-fuzz-cov/` configured without the
current flags; delete it and rerun.

## Replaying a crash

libFuzzer writes a reproducer such as `crash-<sha1>` into the working
directory. To replay it:

```sh
./tests/fuzz/rocketnet_fuzz_session crash-<sha1>                        # libFuzzer build
./bin/fuzz_replay_rocketnet_fuzz_session crash-<sha1>             # any compiler
ROCKETNET_FUZZ_DUMP_COUNTERS=1 ./bin/fuzz_replay_rocketnet_fuzz_session crash-<sha1>
```

Shrink it with `-minimize_crash=1 -runs=100000 crash-<sha1>`. An oracle
failure prints `fuzz oracle failed: <property>` before it aborts. A crash in
the standalone mode reproduces with the same `FUZZ_ITERS` and `FUZZ_SEED`.

After the fix, keep the finding as a regression. For `rocketnet_fuzz`
(prefilter selector) and `rocketnet_fuzz_message`,
`python3 tools/fuzz_finding_to_pcapng.py <harness> <input> --name <name>`
writes `tests/fuzz/<corpus>/regress_<name>` and `tests/pcapng/regress/<name>.pcapng`,
so the unit tier replays it too. `python3 tools/check_fuzz_regressions.py`
checks that every regression seed has its capture. For any other target,
commit the minimized input to its corpus as `regress_<name>`.

## In CI

- `ci.yml` `fuzz-smoke` deterministically replays all eighteen committed corpora
  through the `fuzz_replay_*` drivers on every push. The time-boxed
  fixed-seed mutation pass moved to `fuzz-nightly.yml`.
- `fuzz-nightly.yml` builds the libFuzzer targets on Linux, macOS and
  Windows, restores each target's growing corpus from the cache (one cache
  per platform), runs a bounded campaign (`max_total_time`, 900 s by
  default; the session target 9600 s on Linux and 2400 s in the NDEBUG
  campaign) and uploads any reproducer. The XDP filter target runs on the
  Linux legs only.
- `fuzz-nightly.yml` also runs the same eighteen-target matrix under
  MemorySanitizer on Linux (`fuzz-msan`): the development library, vendored
  sodium included, is built with the MSan flags and the instrumented libc++
  headers at `-O1`, exactly as `tools/run_msan.sh` does, and each target
  links `-fsanitize=fuzzer-no-link,memory` with origin tracking and the
  instrumented libc++ (`/opt/msan-libcxx-<clang version>`; a runner without
  it fails with a TOOL-MISSING line). The leg builds libFuzzer's engine from
  the compiler-rt source pinned by `tools/build_msan_libcxx.sh` against that
  libc++ and with the same MSan flags: the engine clang ships is built
  against libstdc++, so it cannot resolve a target's `std::__1` references
  and, forced to link, leaves poison its uninstrumented `std::string` writes
  never clear. The engine is cached per runner clang version (the fleet's
  Linux runners carry different clangs, and the engine is built against
  each one's libc++). Any MemorySanitizer report fails that leg.
- After the matrix, one `coverage` job per OS (Linux and macOS) runs
  `tools/fuzz_coverage.sh` over every target and appends its per-area table
  as Markdown to the job summary (`FUZZ_COV_SUMMARY=$GITHUB_STEP_SUMMARY`).

## OSS-Fuzz (prepared, not submitted)

`tests/oss-fuzz/` holds `build.sh`, `Dockerfile` and `project.yaml` for running
these targets on OSS-Fuzz. `build.sh` compiles the development library from
`sdk/` and the vendored `sodium/`, links the fourteen targets its list names
(every target here but `rocketnet_fuzz_session_raw` and
`rocketnet_fuzz_xdp_filter`), zips
each target's corpus to `<target>_seed_corpus.zip` and copies its
dictionary. Every compile line carries `-ffp-contract=off`, which
`tools/check_oss_fuzz_fp_contract.cmake` enforces (the `oss_fuzz_fp_contract`
CMake target). Nothing has been submitted. `tests/oss-fuzz/README.md` has the
local test steps and the submission steps for when that is decided.
