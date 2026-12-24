# RocketNet on macOS

This is the page a Mac engine programmer reads first: how to build, which
transport a client or server gets and how to pin one, the client's threads and
App Nap, what socket errors and ICMP do, the file-descriptor limit, the
application firewall prompt, debugging, and the commands that verify a Mac, in
order.

Each claim names the file that backs it. A section that says **pending** makes no claim. Every command on this page is run
on an Apple-silicon Mac with the Command Line Tools and no Xcode; a command
that needs more than that says what it needs. The support tiers themselves are
in [PLATFORMS.md](PLATFORMS.md); this page does not widen them.

## What is supported

The supported row is macOS 27 on arm64 with Apple Clang and the `portable` and
`msgx` transports. Continuous integration builds and tests that configuration;
nightly coverage also includes x86_64 under Rosetta 2. The support tiers are
listed in [PLATFORMS.md](PLATFORMS.md).

## Build

The tools are Apple clang from the Command Line Tools, `cmake` 3.20 or later,
`make`, `xxd` and Python 3; libsodium is vendored (`BUILDING.md`;
`CMakeLists.txt`, `cmake_minimum_required`). CI's macOS dependency step checks
for `cmake clang c++ xxd python3` (`.github/workflows/ci.yml`, "Check the
build dependencies are present").

Release, through the Makefile:

```sh
make
```

`make` configures `build/` as Release and builds with at most eight jobs
(`Makefile`, the `build` target; `make JOBS=4` lowers it). Debug configures
CMake directly, as CI's Debug row does (`.github/workflows/ci.yml`, "Build
(Debug)"):

```sh
cmake -B build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug --parallel 4
```

Both configurations write their executables and dylibs into the same `bin/`
(`CMakeLists.txt`, `CMAKE_RUNTIME_OUTPUT_DIRECTORY` and
`CMAKE_LIBRARY_OUTPUT_DIRECTORY`). Before switching configurations in one
checkout, run `make clean` to remove those shared outputs; otherwise a newer
binary from another configuration can be mistaken for an up-to-date target.
Then build the selected configuration and run its tests before switching again.

The targets a Mac programmer uses: `bin/test` (unit suite), `bin/functional`
(functional suite; it also runs `test_msgx` and
`test_transport_control` as sibling executables, `tests/functional/main.cpp`),
`bin/test_msgx` (built only on Apple, `CMakeLists.txt`, the `if(APPLE)` block
that adds it), `bin/test_lifecycle`, `bin/test_transport`, the
`bin/example_*` programs, `bin/soak`, `bin/soak_sim`, `bin/load` and
`bin/transport_memory`.

The CMake cache sets no `CMAKE_OSX_ARCHITECTURES`, so a build is the host's
native slice. CMake sets `CMAKE_OSX_DEPLOYMENT_TARGET` to 12.0 unless the
caller sets it. Check what a build produced:

```sh
grep -E 'CMAKE_OSX_(ARCHITECTURES|DEPLOYMENT_TARGET)' build-debug/CMakeCache.txt
lipo -archs bin/librocketnet.dylib
vtool -show-build bin/test
```

On an Apple-silicon Mac `lipo` prints `arm64` and `vtool` prints `minos 12.0`.

### Universal binaries, the Xcode generator, the deployment target

See [the contributor build reference](BUILD-REFERENCE.md) for the universal
build, the Xcode generator and the deployment target.

## The macOS transports

The transport registry has two rows that build on macOS: `portable` (every
platform; server rank 50, client
rank 30; the `PORTABLE` registry entry in `sdk/rocketnet_drivers.inc`)
and `msgx` (macOS, server and client rank 10; the `MSGX` registry entry);
lower ranks win. Server and client `auto` ask for `msgx` first and fall to `portable`
if `msgx` refuses. The `loopback` row is pin-only, an
in-memory transport for tests (the `LOOPBACK` registry entry). The two
clients share `portable_client_operations`. The servers differ: on macOS the
`msgx` server is its own transport (`msgx_server_operations`,
`sdk/rocketnet_server_msgx_apple.cpp`), and the `portable` server keeps the
bounded RX/TX banks and the per-packet fallback. These definitions are in
`sdk/rocketnet_driver_builtin.cpp` and
`sdk/rocketnet_platform.cpp`.

`portable` is the fallback server transport, not a production one: on a Mac
`msgx` is the production server transport.

**The msgx client's pump** is the darwin batch pump over `sendmsg_x` and
`recvmsg_x` (`sdk/rocketnet_platform.cpp`, the block that opens "The darwin
batch pump"). Among the SDK's transports only the `msgx` client uses it, so
this pump, its pause and its per-packet fallback below are client behaviour:
the `msgx` server does not use it, and its own send rules are under "The msgx
server's sends" below.
The two symbols are resolved with `dlsym` at platform init, with no link-time
reference, so their absence is never a load failure. At socket create a
non-blocking socket with both symbols becomes an `msgx` candidate; create reads
nothing. The macOS `recvmsg_x` rejects `MSG_PEEK` with `EINVAL`, so create
cannot peek at queued traffic. The first real batch call is the functional
probe: a `recvmsg_x` there delivers what it reads, so a fixed-port bind that
already has a datagram queued keeps it. A result of zero or more, or
`EAGAIN`/`EWOULDBLOCK`, keeps the pump;
ordinary receive-weather errors are skipped within the call's read budget.
An error outside that set pauses it and that same call finishes on the
portable per-packet loop (`rocketnet_msgx_pause`, the receive block in
`rocketnet_platform_socket_receive_packets`). The functional case
`test_posix_platform_send_seam` queues one datagram on the bound socket between
bind and that first batch call, checks that create left it queued, and requires
the batch call to deliver it with the pump still `msgx`.

At runtime a send errno that is ordinary UDP weather (`EINTR`, `EAGAIN`, `EWOULDBLOCK`,
`ENOBUFS`, `ECONNREFUSED`, `EHOSTUNREACH`, `ENETUNREACH`, `EMSGSIZE`,
`EADDRNOTAVAIL`, `EPERM`, `EACCES`, `EHOSTDOWN`, `ENETDOWN`) finishes that
chunk per packet and does not pause the pump; any other refusal pauses the
batch pump on that socket for 60 seconds, and the first batch call after the
pause is the re-probe (`rocketnet_msgx_send_weather`, `rocketnet_msgx_pause`,
`ROCKETNET_MSGX_RETRY_SECONDS`). The pump is per socket, so one socket can be
paused while another batches. `rocketnet_platform_socket_pump` reports the live
pump, so a paused socket reads as `portable`.

One refusal is final instead of a pause: `EINVAL` from `sendmsg_x` on an
unconnected socket (one made directly through the platform layer; a client's
socket is connected, so no SDK transport reaches this) whose per-packet replay
then sends every
message of the chunk. That is a kernel that takes no destination per message
(older macOS releases), so for the rest of the process unconnected sockets
send per packet, receives stay batched, one warning says so, and the chunk
counts no send failure, since nothing was dropped. A refusal whose replay also
fails is a refused destination and pauses as above.

**The msgx server's sends** have no pause and no per-packet fallback
(`rocketnet_server_msgx_run_send` in `sdk/rocketnet_server_msgx_apple.cpp`;
`sdk/rocketnet_msgx_send_runs.h`). A transmit worker sends a client's packets
on that client's connected socket, up to 64 per `sendmsg_x`
(`ROCKETNET_MSGX_SEND_BATCH`), and the errno decides what happens to them. A
full socket (`EAGAIN`, `EWOULDBLOCK`,
`ENOBUFS`, `EINTR`), or a send that takes only some, keeps the packets not
taken, and the worker waits up to 1 ms (`ROCKETNET_MSGX_SEND_RETRY_SECONDS`)
and tries them again. A refusal (`ECONNREFUSED`, `EHOSTUNREACH`,
`ENETUNREACH`, `EHOSTDOWN`, `ENETDOWN`) sends them once more, and a second
refusal drops them. A disconnected socket (`ENOTCONN`, `EPIPE`,
`EDESTADDRREQ`) sends them one at a time through the shared socket. Any other
error drops them. A packet with no client socket goes alone through the
shared socket, where a full socket keeps it and any other error drops it.
Once the server is stopping, a worker retries each send bank it takes at
most 100 times (`ROCKETNET_MSGX_SEND_RETRIES_AFTER_QUIT`; the count starts
again for every bank), then drops what that bank still keeps. When the transport closes it logs the dropped count
(`msgx transport stats:`).

**portable** uses per-packet `sendto` / `recvmsg` calls
(`rocketnet_platform_socket_send_packet` and
`rocketnet_platform_socket_receive_packet` in the macOS section of
`sdk/rocketnet_platform.cpp`). **Server threads.** The `msgx` server runs
`num_msgx_transmit_workers` transmit workers
(`ROCKETNET_SERVER_NUM_MSGX_TRANSMIT_WORKERS`, default 3, 1 to 16, refused
above that) and one receive worker, a socket for each connected client and
one shared socket (`sdk/rocketnet_server_msgx.h`); the `portable` server runs
one transmit worker and one receive worker, and has no count to set. macOS
gives no thread a core: neither transport pins its threads, and the scheduler
places them. More transmit workers are not always more throughput: under a
heavy send load a worker can spend most of its time in the kernel's send
path, and then more workers may not send more (see "How much a msgx server
sends" below). Consult [PERFORMANCE.md](PERFORMANCE.md) for dated
measurement records and their scope; measure your workload.

In the `portable` server the caller copies borrowed, sealed send frames
into one of three owned TX banks outside the lock; a try-lock publishes bank
indices to the transmit worker. The receive worker reads datagrams into three
owned RX banks and publishes them to the caller, which copies their packets and
performs shared protocol work. The workers send and receive per packet; the
client path is separate.

Each TX bank holds `ROCKETNET_SEND_PACKETS_PER_CLIENT` (16) packets per
configured client, and never fewer than `rocketnet_server_send_batch_packets`;
the three banks are one allocation made at create. A packet sent while all
three banks are in flight is dropped. A transmit worker that drains fewer
packets a second than the game sends, for longer than the banks hold, drops
packets this way; no bank size absorbs a deficit that lasts. A failed socket
send is counted apart, by call and errno, and the first of each is logged once.

In the `portable` server, the handoff counts each drop by its path: `no-free-bank` (the producer bank is
full and every other bank is in flight), `handoff-busy` (full, and the handoff
lock was held), `stopping` and `invalid-packet`. These counts are internal to
the SDK; no public call reads them. The log is where you see them: the first
drop on each path logs one line (`server send handoff dropped <n> packets
(<path>)`), and when the transport closes it logs every path's count, zeros
included, beside the socket's send failures (`server send handoff drops:`).

**The msgx client** is the portable client table under the `msgx` name: the
`MSGX` registry row's client operations are `portable_client_operations`
(`rocketnet_msgx_transport` in `sdk/rocketnet_driver_builtin.cpp`), so the two
client pins differ only in the name the client create hands the socket create
(`portable_io_client_create` -> `portable_socket_create` ->
`rocketnet_platform_socket_create_with_pump`). A `msgx` pin requires the
`sendmsg_x`/`recvmsg_x` pump and refuses the create without it; a `portable`
pin forces the per-packet loop. The client I/O thread (docs/CLIENT-IO.md)
sends and receives through the table's `send_batch` and `receive_batch`, which
on macOS call `rocketnet_platform_socket_send_packets` and
`rocketnet_platform_socket_receive_packets`, the pump seam above, so a `msgx`
client batches on its I/O thread and never on the game thread. Client `auto`
on macOS is `msgx` (client rank 10, above portable's 30). A runtime refusal
pauses that client's pump as described above: the batch in flight
finishes per packet and nothing is lost. The unit cases in
`tests/test_unit_client_msgx.cpp` pin the shared table, its I/O callbacks and
the client ranking without a socket; the functional cases
`test_msgx_client_pin_selects_batch_pump`,
`test_portable_client_pin_selects_portable_pump`,
`test_msgx_client_degrades_without_loss` and
`test_msgx_client_transport_wire_ipv4`, `_ipv6` and `_dual_stack` (against the
`msgx` and the `portable` server) read the pump off the client's live socket
and carry payloads both ways.

### Pinning a transport

The client and server configs each carry a `transport` string, with an
environment overlay: `ROCKETNET_CLIENT_TRANSPORT` and
`ROCKETNET_SERVER_TRANSPORT` (`sdk/rocketnet.h`, `rocketnet_client_config_t`
and `rocketnet_server_config_t`). `NULL` is `auto`; one name the endpoint has is a pin (that
transport or a refused create, never a silent fall), and one name it does
not have falls to `auto` with a warning; a comma list is an
ordered candidate list (`BUILDING.md`, "Server transports"). An unknown name
refuses the create and the log lists the valid names. A name the registry
knows but macOS does not build (`gso`, `xdp`, `iocp`, `io_uring`, `rio`) is
skipped with `transport <name> is not available here. skipped`, and a list
left with no transport for the endpoint falls to `auto` with a warning
(`sdk/rocketnet_config.cpp`, `rocketnet_transport_order_parse`):

```sh
ROCKETNET_SERVER_TRANSPORT=gso ./bin/example_transports
```

logs `transport list "gso" names no transport for this endpoint on this platform. using auto (msgx,portable)` and `auto chose msgx`. The variable
displaces whatever `transport` the program set (each create logs `server config override ROCKETNET_SERVER_TRANSPORT=gso (displaces <old>)`), so the
example's own impossible pin is displaced too, its last check fails, and it
exits 1. The functional
case `test_transport_env_pin_is_honoured` fails under such a pin for the same reason.

Pinning `msgx` requires the batch symbols on the host: without them the create
refuses instead of falling to `portable`. On a client, the first real batch
call then decides the live pump; if the kernel refuses it there, the pinned
client pauses `msgx` and sends per packet rather than failing after create. A
`msgx` server has no such fallback: its send errors follow "The msgx server's
sends" above. Pinning
`portable` skips the batch decision entirely, so a fixed-port bind never has a
queued datagram read before the caller does
(`rocketnet_platform_socket_create_with_pump`).

`./bin/example_transports` prints the transport chosen by the automatic transport order
and verifies an explicit portable pin.

Deployment fields have overlays named `ROCKETNET_<ENDPOINT>_<FIELD>` with
`<ENDPOINT>` `CLIENT` or `SERVER`. The comment beside each field in
`sdk/rocketnet.h` names its variable. Callback/context fields, `loopback_hub`,
`reserved_0`, and `config_bytes` have no environment form.

The test suites clear every config overlay before they
run, and keep only `ROCKETNET_SERVER_TRANSPORT` and
`ROCKETNET_CLIENT_TRANSPORT` (`sdk/rocketnet_tests.cpp`,
`rocketnet_test_environment_t`).

CI pins every macOS pair on IPv4, IPv6 and dual stack: `portable/portable`,
`portable/msgx`, `msgx/portable`, `msgx/msgx` and `loopback/loopback`, each
running `test_loopback_transport_udp`, `test_loopback_transport_ipv6`,
`test_transport_dual_stack_ipv4_client` and `test_transport_env_pin_is_honoured`
(`.github/workflows/ci.yml`, "Transport family matrix",
`TRANSPORT_MATRIX_MACOS`). The commands are in "Verify a Mac" below.

### How much a msgx server sends

Use the workloads and measurement definitions in
[PERFORMANCE.md](PERFORMANCE.md) when comparing results. The advice here
establishes no throughput figure for a Mac, network interface or workload.

The operating system and interface driver can limit how concurrent sends
reach the wire. A driver path with a shared output queue or transmit thread
can serialize work from several transmit workers; contention there can make
additional workers unhelpful. Queue layout, locking and transmit scheduling
depend on the driver and OS version. Profile the actual path before treating
any one queue or thread as its bottleneck.

Include representative client addresses and routes in the test. Sending to
one remote address can concentrate route or neighbor-cache work, so a
single-address load machine may differ from a deployment with many players.
Spreading clients across addresses is a useful comparison, not a promise of
higher throughput: addresses routed through one gateway can still share its
neighbor entry, and another part of the send path may set the limit. Keep
workload and other machine activity comparable, and report both topologies
with their delivery, refusal and timing results.

### A msgx server under load

To tell whether the interface or the kernel's send path limits a `msgx`
server, read these on the server during a run (no privilege; `en0` is the
interface the server sends on; diff two readings):

```sh
netstat -I en0 -qq     # the interface queue: qlength, dropped packets, flow control
netstat -I en0 -b      # Opkts and Obytes
netstat -s -p udp      # datagram output
ps -M -p <server pid>  # CPU per thread
```

These are clues, not a diagnosis. A growing drop or flow-control count may
indicate that the interface queue fills: check the receiving side too, since
a receiver that cannot keep up sends Ethernet pause frames. A queue length of
0 with the transmit workers near fully busy in system time may indicate that
the kernel's send path is the limit, and then more transmit workers may not
help. `sample <server pid> 10 -file out.txt` (no privilege) samples each
thread's user stacks; a busy transmit worker's samples are mostly under
`sendmsg_x`. Read these over the same interval, then compare throughput and
latency across worker counts under the same workload before you choose one.

## The client's threads, QoS and App Nap

On macOS the platform layer builds the kqueue wake (`sdk/rocketnet_platform.h`,
`ROCKETNET_PLATFORM_HAS_WAKE`), so a socket client runs a client I/O thread
(`sdk/rocketnet_client_transport.cpp`): a kqueue holds the socket's `EVFILT_READ` and
an `EVFILT_USER` trigger (`sdk/rocketnet_platform.cpp`, the kqueue wake). The
thread is a plain `pthread_create` with default attributes
(`rocketnet_platform_thread_create`). Right after the create, the creating
thread makes one call on it: `pthread_setschedparam( thread, SCHED_RR, { 32 } )`
(`rocketnet_platform_client_thread_priority` in `sdk/rocketnet_platform.cpp`,
through `rocketnet_platform_network_thread_priority`). The priority is
`rocketnet_platform_network_thread_rr_priority`: 32 clamped to the SCHED_RR
range, one above the ordinary-thread default of 31. The macOS request does not
depend on querying thread attributes, so a failed query cannot demote it.
Other POSIX platforms retain their previous selection; on Linux that remains
the SCHED_RR minimum, 1. The macOS minimum, 15, demoted the client I/O thread:
under CPU contention its sends and receives stalled for hundreds of
milliseconds while the game thread ran (`test_posix_send_to_closed_port` on a
loaded runner). The maximum, 47 (the user-interactive band), outranked the
game's ordinary threads. Priority 32 sits between them; it is not a promise
of lower latency on every Mac. To see the client frame's cost on yours, run
`./bin/client_main_thread_cost portable 32 2000`
(`benchmarks/client_main_thread_cost.md`).
That is the only thing the library sets on the macOS client network thread: no QoS
class (`thread_function_shim` in `sdk/rocketnet_platform.cpp` calls the thread
function and nothing else), no `THREAD_TIME_CONSTRAINT_POLICY`, no pinning, and
no App Nap call (a search of `sdk/` for `qos_class`, `NSProcessInfo` and
`LSAppNapIsDisabled` finds nothing). `rocketnet_thread_priority( false )`
turns the call off (`docs/CLIENT-IO.md`, Thread priority), and with it off the
library makes no scheduling call on any thread. The SDK sets no other
scheduling policy.

A `msgx` server has `num_msgx_transmit_workers` transmit workers (default 3)
and one receive worker; a `portable` server has two, one for receive and one
for transmit. All of them start with default `pthread_create` attributes. The
`msgx` transmit workers and its receive worker then get the same request as
the client I/O thread, `SCHED_RR` at priority 32
(`rocketnet_platform_server_thread_priority`, called from
`sdk/rocketnet_server_msgx_apple.cpp` right after it creates each worker), and
`rocketnet_thread_priority( false )` turns it off for them too. If macOS
refuses the request, the worker runs on at its default priority and the server
keeps going: the refusal is counted, and the first refused `SCHED_RR`
request in the process (client or server) logs a warning (`thread priority: pthread_setschedparam SCHED_RR 32 refused
(<reason>); the thread runs at its default priority`). The `portable`
server's workers get no priority request.

The deterministic cases in `test_unit_thread_priority.cpp` verify the client
and server priority requests, the off switch, and refusal counting and logging
through a fake platform call table. The functional scheduler readback and
App Nap timing cases have been retired: OS scheduling and process throttling
are outside RocketNet's control.

Development tests may set `ROCKETNET_CLIENT_STEP_DRIVEN=1` to run the client
I/O step inside `rocketnet_client_update` and
`rocketnet_client_send_packets` on the caller's thread without an I/O worker.
This is a deterministic test facility, not a production integration mode. A
production library does not recognize the variable and always uses the normal
worker-owned client route.

```sh
ROCKETNET_CLIENT_STEP_DRIVEN=1 ./bin/example_transports
```

The development executable logs
`client config override ROCKETNET_CLIENT_STEP_DRIVEN=1 (displaces 0)` and
exits 0. Do not use this command to qualify a production build.

App Nap is a property of the game process, not of the library: nothing in
`sdk/` holds a power or activity assertion. List the assertions a running game
holds with:

```sh
pmset -g assertions
```

How the client's timing behaves under App Nap and under a lowered QoS, and what
the library does about it: **pending.**

## Socket errors and ICMP

A client's socket is connected to its server
(`rocketnet_platform_socket_connect`, `STANDARD.md` t11: the client trusts only
the server), so the kernel drops datagrams from any other source, its sends
name no destination, and an ICMP error for the server reaches its receive,
which skips it as weather. The `portable` server's one socket is never
connected, and every send names its destination. The `msgx` server's shared
socket is not connected either; each client's own socket is connected to that
client, so its sends name no destination and an ICMP error for that client
reaches that socket's receive or its next send (`sdk/rocketnet_server_msgx.h`).
In the `portable` server and the client, a failed per-packet send
is logged at debug level and the packet is dropped
(`rocketnet_platform_socket_send_packet`). Receive-weather errors such as
`ECONNREFUSED`, `EHOSTUNREACH`, `ENETUNREACH`, `ENOBUFS`, `EINTR`, and
`EMSGSIZE` (an ICMP fragmentation-needed message naming a connected client's
4-tuple) are skipped. EAGAIN, a spent read budget, or another receive error ends the
drain; unexpected errors are logged at debug level. A zero-length datagram or
a refused source is skipped rather than read as "drained". Every read spends
one unit of the call's read budget (`max_packets` for a batch, 64 for the
single-packet call), kept or skipped, so a call returns after a bounded number
of reads whatever the socket holds. A datagram longer than the caller's slot
keeps its true length so the transport drops it as oversize
(`rocketnet_platform_socket_receive_packet`). The msgx client's pump applies
the weather and pause rules above to the same errnos.

`test_platform_batch_pump_refused_destination` is the run: a batch with a
refused destination in the middle delivers every other packet
(`tests/functional/rocketnet_functional_tests.cpp`).

```sh
./bin/functional --run test_platform_batch_pump_refused_destination
```

The hard-killed-client cases in `tests/functional/posix_hard_killed_client.cpp`
exercise ICMP handling for portable and msgx combinations; see
[ICMP errors](TRANSPORT-INTERNALS.md#icmp-errors). Discarded datagrams spend
the same read budget as errors and kept datagrams, so empty or rejected
traffic ends a portable or msgx drain like any other; see
[staging and drain bounds](TRANSPORT-INTERNALS.md#staging-and-drain-bounds).

## The file-descriptor limit

The two server transports differ (`sdk/rocketnet_driver_builtin.cpp`,
`rocketnet_builtin_server_memory_plan`):

- **portable** keeps one UDP socket for all of its clients, so the descriptor
  limit does not limit how many clients it accepts.
- **msgx** opens a socket per connected client beside its shared socket: its
  plan is `1 + max_clients` sockets. `rocketnet_server_create` opens no
  transport; `rocketnet_server_start` opens `msgx`, and that needs a
  descriptor limit of
  `max_clients` + 256 (`ROCKETNET_MSGX_DESCRIPTOR_SLACK`,
  `sdk/rocketnet_server_msgx.h`): 1256 at the default `max_clients` of 1000.
  If the soft limit is lower, `rocketnet_server_start` raises the process's
  soft limit to that figure and logs `msgx transport: descriptor limit raised from <old> to
  <new> for a socket per client`. The raise is for the whole process and
  stays after the server is destroyed. If the hard limit is lower, or the raise
  fails, `msgx` refuses with a log line that starts `msgx transport refused:`.
  Server `auto` then falls to `portable`; a `msgx` pin has nothing to fall
  to, and the server logs `server transport: no transport found`.
  `msgx` also refuses a `max_clients` above 1000
  (`ROCKETNET_MSGX_TABLE_MAX_SLOTS`, `sdk/rocketnet_msgx_socket_table.h`), so
  in a build with a larger `ROCKETNET_MAX_CLIENTS` such a server falls to
  `portable` the same way.

On the client side, each normal socket client needs one UDP descriptor and one
kqueue descriptor for its I/O wake, so the limit bounds how many client
transports one process holds open. Budget roughly two descriptors per client,
plus the process's other open files. A tool or test that runs many clients in
one process checks the limits first:

```sh
ulimit -n
launchctl limit maxfiles
sysctl kern.maxfilesperproc
```

`ulimit -n <n>` raises the soft limit for that shell and its children, up to
the hard limit and `kern.maxfilesperproc`. An app launched from Finder or the
Dock gets the launchd limit that `launchctl limit maxfiles` prints. Many
clients in one process on macOS, measured: **pending.**

## Who else can bind a server's port

Both server transports bind their server socket with no reuse option set, so
a port another socket holds is refused with
`ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED`
(`tests/functional/server_bind_address.cpp`). `portable` never sets one. `msgx`
sets `SO_REUSEADDR` and `SO_REUSEPORT` on its shared socket right after the
bind, so that its per-client sockets can join the port
(`rocketnet_server_msgx_open_bound` in `sdk/rocketnet_server_msgx_apple.cpp`);
what that lets other sockets do is below. A server that serves both
families binds the dual-stack `[::]` wildcard, and Darwin binds that without
checking the IPv4 port space, so it first takes an IPv4 reservation of its
port (`rocketnet_platform_bind_dual_stack`): a port held in IPv4 is refused,
and a kernel-chosen port (port 0) is never one an IPv4 socket holds.

After the bind, the port is not the server's alone. Measured on macOS with
every process run by one user:

- **msgx.** Its per-client sockets join the server's port with
  `SO_REUSEPORT`, so the shared socket sets `SO_REUSEPORT` too. Any later
  socket that sets `SO_REUSEPORT` can then bind the same port. Unicast goes to
  the most specific match: a socket on the server's own address, or an IPv4
  wildcard socket beside a dual-stack `[::]` server, receives every datagram
  meant for the shared socket, handshakes included, and the server sees
  nothing. The server does not notice, and nothing is counted.
- **Any wildcard server, either transport.** A socket bound to one of the
  host's specific addresses with `SO_REUSEADDR` or `SO_REUSEPORT` takes the
  datagrams sent to that address from a wildcard-bound UDP socket. This is how
  Darwin binds UDP, not something a transport sets.
- A socket with neither option is refused in both cases.

Whether a process run by **another user** can do the same was not measured.
The SDK's `sys/socket.h` defines `SO_REUSESHAREUID`, "Allow reuse of
port/socket by different userids", which suggests that by default a
different user is held back in some of these cases, but Darwin's man pages do
not say which, and macOS offers no option that makes a port exclusive while
still letting a server's own sockets share it.

On a machine where other programs you do not trust run (as you or, until
measured, as another user), they can take a macOS server's traffic. For such
a machine pin the `portable` server transport, serve one family, and set
`bind_ipv4_address` (or `bind_ipv6_address`) to the host's address (a server
that serves both families binds the wildcard and refuses a specific address):
a socket on a specific address
with no reuse option refuses a later socket on that address with either option,
and a later wildcard socket that does bind receives none of its datagrams
(measured, same user). A server on a machine only you run programs on is
unaffected.

## The application firewall prompt

By default a server binds the wildcard address on its port, whatever host its
public address names. A server that serves one family and sets
`bind_ipv4_address` or `bind_ipv6_address` binds that address on the port
instead; a server that serves both families always binds the `[::]` wildcard
(`rocketnet_server_transport_resolve_bind_address` in
`sdk/rocketnet_server_transport.cpp`; `sdk/rocketnet.h`). With public
address `127.0.0.1:0` and no bind address the log reads `server transport started on 0.0.0.0:<port>` (`./bin/example_transports`). A client binds the wildcard of
its family. The log reads `client bound to <address> [<transport>]`.

When the macOS application firewall is on, it asks "Do you want the
application to accept incoming network connections?" the first time an app it
has no rule for opens a socket that can receive from other machines; a
wildcard bind is such a socket. So a dev build of a game server, the examples
and the functional suite can each raise the prompt on a Mac with the firewall
on, even when every client is on loopback. The trigger is the bind, not the
transport: `msgx` and `portable` bind the same way.

- **Loopback-only tests need no exception.** The firewall filters traffic
  arriving from other machines; traffic to `127.0.0.1` and `::1` does not
  arrive that way. A run whose clients and server are all on loopback needs no rule, so the
  prompt can be denied. Do not add a rule for a test binary.
- **A server for players on other machines needs the exception**, for the
  game binary that hosts it.
- **A signed build avoids repeated prompts.** The firewall keys its rule to the
  app's code signature. The linker gives every build an ad-hoc signature that
  changes with the binary, so each rebuild is a new app to the firewall. A
  build signed with a stable identity (an Apple Development or Developer ID
  certificate, through `codesign` or the project's signing settings) keeps
  one rule across rebuilds.

```sh
/usr/libexec/ApplicationFirewall/socketfilterfw --getglobalstate
codesign -dv bin/functional
```

The first prints whether the firewall is on. The second prints
`Signature=adhoc` and `flags=0x20002(adhoc,linker-signed)` for a build from
this checkout. These commands were run on a Mac with the firewall off, so the
prompt and the loopback behaviour above are described from the firewall's
documented behaviour, not observed in a run.

## Debugging with lldb

`lldb` ships with the Command Line Tools. Build Debug (above), then load a
binary and set breakpoints; this works with no further setup:

```sh
lldb --batch -o "target create ./bin/example_transports" \
  -o "breakpoint set -n rocketnet_server_create" \
  -o "breakpoint set -n rocketnet_client_create"
lldb --batch -o "target create ./bin/functional" \
  -o "breakpoint set -n rocketnet_platform_socket_create_with_pump" \
  -o "image lookup -n rocketnet_platform_socket_pump"
```

`lldb --batch` reads standard input after its commands, so from a script or an
ssh session give it `< /dev/null`. Each `breakpoint set` resolves to a source
line. A breakpoint on `rocketnet_platform_socket_create_with_pump` stops at
every socket create, where the pump request is visible, and
`rocketnet_platform_socket_pump` reports the live pump of a socket.

Running or attaching under `lldb` needs developer tools access: Developer Mode
on (`DevToolsSecurity -status` prints its state; enabling it needs an
administrator), or a logged-in desktop session that answers the authorization
prompt. Without it, `run` waits on that prompt; over ssh nobody can answer it.
With access, the unit and functional suites each run one case in-process under
the debugger, through `--run <case>` (`tests/suite_runner.h`, `suite_main`):

```sh
lldb -- ./bin/functional --run test_loopback_transport_udp
lldb -- ./bin/test --run test_protocol_id_zero_refused
```

The suites otherwise run each case in a child process, so a breakpoint in a
whole-suite run is not hit. Inside `lldb`, `settings set target.env-vars ROCKETNET_CLIENT_TRANSPORT=msgx` pins a transport for that run.

## Sanitizers and leaks

`.github/workflows/nightly-macos-sanitizers.yml` runs nightly and on dispatch
with Apple clang (`/usr/bin/clang`, the system
toolchain), in three legs, each in its own job and its own build directory:

- **asan+ubsan**: Debug with `-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer`, the flags of ci.yml's
  Linux sanitizers job. Apple silicon AddressSanitizer has no `detect_leaks`,
  so `ASAN_OPTIONS=detect_leaks=0` and the leaks leg is the leak check.
- **tsan**: Debug with `-fsanitize=thread -fno-omit-frame-pointer -O1` (at
  `-O0` tsan does not report a struct copy's memcpy write after an unordered
  read), `TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1`. The full TSAN
  functional suite is a nightly check with no repository execution-time cap.
  The leg sets `ROCKETNET_NIGHTLY_NO_TIMEOUT=1`; this takes precedence over
  `ROCKETNET_TEST_CASE_TIME_SCALE=30`, which remains available to bounded
  manual callers. Per-PR CI keeps its existing bounds. The historical live
  message matrix took 106 to 116 s under TSan against a 120 s case limit.
- **leaks**: an unsanitized Debug build. The suites run each case in a child
  process (`tests/suite_runner.h`), and `leaks --atExit` inspects only the
  process it launched and does not pass its exit status through. So the suite
  first runs plainly with `MallocStackLogging=1` (its exit status is the suite
  verdict), then every case it named runs alone, in process, under
  `leaks --atExit --`, and each exec binary of the functional suite runs under
  it too. Each case's inspection is bounded at 300 s, nightly too (the
  slowest case takes 28 s under `leaks`), and the leg's job at 240 minutes
  (it takes about 95). A leak, or an inspection killed at its bound, is red.

Each leg runs `./bin/test` and `./bin/functional` with
`ROCKETNET_SERVER_TRANSPORT` and `ROCKETNET_CLIENT_TRANSPORT` both `msgx`, then
both `portable`: twelve runs a night. No suppression file, no skipped case and
unchanged leak and test assertions; a finding needs diagnosis.

One leg by hand, the tsan leg here (`asan+ubsan` takes the flags above,
`leaks` none):

```sh
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1" \
  -DCMAKE_CXX_FLAGS="-fsanitize=thread -fno-omit-frame-pointer -O1"
cmake --build build-tsan --target test functional test_transport_control test_msgx --parallel 4
ROCKETNET_NIGHTLY_NO_TIMEOUT=1 TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1 \
  ROCKETNET_SERVER_TRANSPORT=msgx ROCKETNET_CLIENT_TRANSPORT=msgx ./bin/functional
```

One case under `leaks`, in process:

```sh
MallocStackLogging=1 leaks --atExit -- ./bin/test test_endian
MallocStackLogging=1 ROCKETNET_TEST_SUITE_CAPTURE=1 leaks --atExit -- ./bin/functional --run test_loopback_transport_udp
```

Under `leaks --atExit` a forked child inherits libLeaksAtExit, which stops it
with SIGSTOP as it ends (by `exit`, `_exit` or `abort` alike) for an
inspection that only watches the parent. A case that forks a child therefore
waits with `WUNTRACED` and continues a stopped child before it reads the
child's output or status: the allocator-trap witness
(`tests/test_channels.cpp`) and the sodium-misuse witness
(`tests/functional/rocketnet_functional_tests.cpp`) do, with their exit and
abort assertions unchanged. A new forking case must do the same.

## The rest of the macOS run matrix

`.github/workflows/nightly-matrix-macos.yml` runs, nightly and on dispatch,
every macOS cell of `tools/verification_matrix.tsv` that no other workflow
runs (Apple clang, `ROCKETNET_NIGHTLY_NO_TIMEOUT=1`):

- **suites-macos**, one job per cell: the functional suite under each pin pair
  of ci.yml's `TRANSPORT_MATRIX_MACOS` (and auto/auto) not run elsewhere, in
  Debug, Debug asan+ubsan, Debug tsan (`-O1`, case windows scaled by 30) and
  Release; the Release cells also run `functional_production` under the same
  pins from a `ROCKETNET_DEV=OFF` tree. MinSizeRel, RelWithDebInfo and the
  Release builds with `ROCKETNET_HISTORY_PACKETS=32768`,
  `ROCKETNET_MAX_CLIENTS=512` and `32768`, `ROCKETNET_HARDEN=OFF` and
  `ROCKETNET_USE_SYSTEM_SODIUM=ON` (the host's libsodium, through pkg-config)
  each run the unit suite and the unpinned functional suite. Every whole
  functional run goes through `tools/run_functional.sh`, its leg in
  `tests/functional/expected_skips.txt` (`macos-dev-loopback`,
  `macos-prod-portable-msgx`, ...).
- **binaries-macos**: `test_wide` (`ROCKETNET_MAX_CHANNELS=512`),
  `test_platform_primitives`, `test_internal_c`, and
  `connect_token_vectors`, whose output must equal
  `standard/vectors/connect_token_v3.json` byte for byte.
- **package-macos**: a library-only build with `ROCKETNET_BUILD_SHARED=OFF` or
  `ROCKETNET_BUILD_DEV_LIBRARIES=OFF`, installed, relocated and consumed by
  `tools/check_package.py --embedded`.

One cell by hand, Release with both pins loopback:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target test functional test_transport_control test_msgx --parallel 4
ROCKETNET_SERVER_TRANSPORT=loopback ROCKETNET_CLIENT_TRANSPORT=loopback \
  bash tools/run_functional.sh dev-loopback ./bin/functional
```

## Fuzzing

The fuzz corpora replay on macOS without libFuzzer, as CI does on its macOS
rows (`.github/workflows/ci.yml`, "Replay the fuzz corpora without
libFuzzer"); `make` builds a replay binary for each of the eighteen harnesses in
[tests/fuzz/README.md](../tests/fuzz/README.md). Replay every corpus:

```sh
for harness in rocketnet_fuzz rocketnet_fuzz_message rocketnet_fuzz_connect_token \
    rocketnet_fuzz_receive_structured rocketnet_fuzz_token_private rocketnet_fuzz_round_trip \
    rocketnet_fuzz_config rocketnet_fuzz_server_transport rocketnet_fuzz_client_transport \
    rocketnet_fuzz_session rocketnet_fuzz_session_raw rocketnet_fuzz_xdp_frame rocketnet_fuzz_uring_recvmsg \
    rocketnet_fuzz_gateway_netlink rocketnet_fuzz_payloads rocketnet_fuzz_hostile_client \
    rocketnet_fuzz_endpoint rocketnet_fuzz_xdp_filter; do
  ./bin/fuzz_replay_$harness tests/fuzz/corpus${harness#rocketnet_fuzz}/* || echo "FAIL $harness"
done
```

Each prints `replayed <n> inputs` and exits 0.

## The functional suite

`./bin/functional` is the per-commit functional gate on the macOS rows of
`.github/workflows/ci.yml`. `ROCKETNET_TEST_NIGHTLY=1 ./bin/functional` adds
the nightly tier, selected by `rocketnet_functional_test_group` in
`tests/functional/main.cpp` and the `SUITE_GROUP_NIGHTLY` flag in
`tests/suite_runner.h`. The nightly tier adds the portable hard-killed-client
cases, three portable/msgx 1000-client connection combinations, and the
remaining transport combinations for `test_posix_destroy_under_traffic_100`.
The ordinary suite keeps the msgx hard-killed-client cases and the msgx/msgx
1000-client connection case.

The unit suite measures peak resident set and reports over-bound cases without
making the OS measurement part of its verdict. The functional suite enforces
the same bounds. Its `test_unit_case_memory` row runs the unit binary in
enforcement mode, reusing every `SUITE_CASE_RSS_BOUND` declaration and the
suite-wide fallback without copying their values.

Cases using the counting allocator are limited to their planned peak plus 64
MiB; other cases use the suite-wide 698 MiB bound or a case-specific
`SUITE_CASE_RSS_BOUND`. Set `ROCKETNET_TEST_MAX_CASE_RSS_MB` to override the
bounds, and `ROCKETNET_TEST_REPORT=1` to print each case's peak and bound.
These variables configure the test executable, not the library.

A page is 16 KiB on Apple silicon and 4 KiB on x86_64 Linux, and a case whose
library tables are touched sparsely holds one page resident per touch.
`test_server_stats_current_every_update` builds a server of 1000 slots and
1000 connected clients: the SDK allocates the same on both systems (about
36 GiB, almost all never touched), yet the case peaks at 1149 MiB on macOS and
567 MiB on Linux (1228 and 641 MiB in a 10000-client build), over the
suite-wide 698 (1217) on macOS only. The case therefore declares its own
`SUITE_CASE_RSS_BOUND` from what it builds, a byte allowance per connected
pair plus a page count scaled by the measured page size
(`no_worker_rss_bound_mb` in `tests/test_unit_server_stats_no_worker.cpp`):
669 MiB on Linux and 1325 MiB on macOS at 1000 build slots. Every other case
keeps the suite-wide bound.

## Verify a Mac

Run these in order from the checkout, one at a time; each exits 0. Builds and
suites never run two at once.

```sh
uname -s                  # Darwin
uname -m                  # arm64
sw_vers -productVersion
clang --version           # Apple clang
cmake --version
git log --oneline -1

make JOBS=4
./bin/test
./bin/functional
ROCKETNET_SERVER_TRANSPORT=portable ROCKETNET_CLIENT_TRANSPORT=portable ./bin/functional
./bin/test_msgx
./bin/test_lifecycle
./bin/test_transport
./bin/example_transports

(
  for pair in portable:portable portable:msgx msgx:portable msgx:msgx loopback:loopback; do
    for name in test_loopback_transport_udp test_loopback_transport_ipv6 \
                test_transport_dual_stack_ipv4_client test_transport_env_pin_is_honoured; do
      ROCKETNET_SERVER_TRANSPORT=${pair%%:*} ROCKETNET_CLIENT_TRANSPORT=${pair##*:} \
        ./bin/functional --run "$name" || exit 1
    done
  done
)

make clean
cmake -B build-debug -DCMAKE_BUILD_TYPE=Debug
cmake --build build-debug --clean-first --parallel 4
./bin/test
```

How to read them:

- `./bin/test` prints each unit case's name, then `*** ALL TESTS PASSED ***`;
  it opens no socket. A case over 120 seconds is killed and the suite fails
  (`tests/suite_runner.h`; Debug scales the limit).
- `./bin/functional` opens real sockets on loopback. With no pin set
  `test_transport_env_pin_is_honoured` is not in the suite; under the portable pin
  it prints `test_transport_env_pin_is_honoured`, which is what CI greps for
  (`.github/workflows/ci.yml`, "Run functional suite (portable rung pinned by
  env)").
- The loop covers the explicitly pinned macOS transport pairs, case by case,
  and returns nonzero on the first failure. CI also includes `portable/auto`
  to exercise automatic client selection.
- `./bin/functional` under a pin other than `portable` runs cases CI does not
  run under that pin; the four matrix cases are the per-pin claim.
- The functional suite has timing bounds. On a heavily loaded Mac a timed case
  such as `test_loopback_transport_live_message_matrix` (10 second bound) can fail on time;
  rerun that one case with `./bin/functional --run <case>` before reading it
  as a defect, and report it either way.

## Nightly coverage

The macOS nightly checks add soak behavior, frame-budget measurement, fuzz
corpus replay, and example builds to the regular build and test coverage.

### The resolver

A Mac that cannot resolve `github.com` fails every checkout of a job. Check
the resolver with `scutil --dns` and `networksetup -getdnsservers Ethernet`
(the service name is the network service in use), and test it with
`dscacheutil -q host -a name github.com`. mDNSResponder takes a REFUSED answer
from the first server as an answer and does not try the second, so a router
that refuses lookups should not be in the server list.
