# Memory, capacity, and host resources

Use this guide before choosing a server size or allocating a fixed arena.
The public config and planning functions in [rocketnet.h](../sdk/rocketnet.h)
define the inputs; [LOAD.md](LOAD.md) explains the detailed storage model.
Commands and C examples here run from the repository root.

## Planning order

1. Choose the workload: clients, channels, largest message, packet rate, and
   send/receive budgets. Keep server and client channel configurations compatible.
2. Select a transport or candidate list. Keep configuration and environment
   unchanged between planning and creation.
3. Query the required allocator memory. A zero result is a refused configuration,
   not a zero-cost endpoint. Account separately for OS resources and custom transports.
4. Check host plans, descriptor/memlock limits, and shutdown peak memory.
5. Measure the full lifecycle and active workload on the target hosts.

## Qualification and scale

The default build supports a runtime `max_clients` of up to 1000. The
compile-time ceiling can be raised as described under [Maximum clients](#maximum-clients).
Recorded 1000-client
correctness and LAN runs do not qualify every workload or establish the
100-microsecond main-call target. Above 1000 clients, users must research,
stabilize, and qualify their own configuration. Large configurations can also
spike in shutdown memory; the 1000-client example soak can run out of memory
on Linux.

The [LAN proof index](runs/lan-1000-proof.md) records runs of Linux GSO and
io_uring, macOS msgx, and AF_XDP copy mode, each on an earlier version of the
SDK that the index names. They retained 1000 connected clients
for 600 seconds (300 for AF_XDP), with minimum per-client rates of 276–283 kbps.
Read the individual records for topology, workload, measurements, and timing
failures. The [preview-2 record](QUALIFICATION-v1.0.0-preview-2.md) separately
records 60-second non-timing correctness rungs. None of these earlier-head
results is a measurement of your current build. See [Testing](TESTING.md).

## Server memory footprint

The Linux x86-64 Release development-build planner query described in
[LOAD.md](LOAD.md#platform-build-and-allocator-assumptions) reports
20,224,798,194 bytes (about 20.2 GB) for the default 1000-client server.
The difference from one to two slots is 19,372,814 bytes (about 19.4 MB).
These are source-specific sizing examples, not portable constants:
build options, platform, transport availability, and configuration affect the
result. Query your own build with `rocketnet_server_required_memory` before
allocating. It reports the planned allocator peak over create, start, stop,
restart, and destroy for the largest candidate transport (accounting for the
SDK's planned allocations and existing create-time overlap), plus a fixed 1 MiB
(1,048,576-byte) allowance for caller-allocator overhead. The number is
deliberately conservative, not exact: additional caller-allocator metadata or
fragmentation beyond that 1 MiB allowance must be included in the application's
budget, and custom arena sufficiency must be verified for the actual allocator
and configuration. Test coverage exercises the four-client loopback
64-byte-per-allocation overhead case and a separate unit-test packed-arena
oracle whose chunk table metadata sits outside the region, while
[examples/fixed_memory.c](../examples/fixed_memory.c) is a budget-accounting
`malloc` example with a 16-byte accounting header per allocation that holds the
process to that budget over the whole lifecycle and fails if a byte past it is
asked for:

```c
#include "rocketnet.h"
#include <stdio.h>

int main( void )
{
    struct rocketnet_server_config_t config;
    rocketnet_server_default_config( &config );

    config.max_clients = 1000;
    const size_t bytes_1000 = rocketnet_server_required_memory( &config );
    config.max_clients = 1;
    const size_t bytes_1 = rocketnet_server_required_memory( &config );
    config.max_clients = 2;
    const size_t bytes_2 = rocketnet_server_required_memory( &config );

    printf( "1000 clients: %zu\n1 client: %zu\n2 clients: %zu\ndelta: %zu\n",
            bytes_1000, bytes_1, bytes_2, bytes_2 - bytes_1 );
    return 0;
}
```

Build a Release tree, save the program as `measure_server_memory.c`, and run:

```sh
cc -I sdk measure_server_memory.c build/librocketnet.a -lbpf -lxdp -luring -lstdc++ -lpthread -lm -o measure_server_memory
./measure_server_memory
```

On the same Linux x86-64 build with io_uring and XDP enabled and
`ROCKETNET_DEV=ON`, it prints `1000 clients: 20224798194`,
`1 client: 689626832`, `2 clients: 708999646` and `delta: 19372814`.
These queries include the 1 MiB allowance. The figures differ by platform,
configuration, and source revision because each counts the largest transport
that platform's transport order can grant. Use the planner from the exact library you
will deploy; the regeneration details are in
[LOAD.md](LOAD.md#deterministic-memory-planning-and-regenerated-sizing-examples).

A light-client server uses `rocketnet_server_light_config`, which fills the
defaults and then sizes for one application message of up to 1,415 bytes
per 100 ms to each client (10 Hz). For reference, one 1,500-byte MTU packet
per 100 ms is 10 * 1,500 * 8 = 120,000 bits/s, about 120 kbps; that is a
single-packet reference, not what the largest message sends, since that
message can take two packets (below). The per-client send budget is 256 kbps
(2.13 times the reference). The largest message
is `ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1` (1,415 bytes). That is above every
one-record limit (`rocketnet_max_unfragmented_message_bytes`: 1,411 bytes for
`UNRELIABLE` and `UNRELIABLE_WITH_ACK_RECEIPT`, less for the other modes), so a 1,415-byte message is sent in up
to two parts, and an unreliable one is sent as its reliable type. Over the
default 10 s connection timeout, one message per 100 ms is 100 messages; a 1,415-byte
message can take two window numbers, so the reliable window is 256. The receive buffer is 142,400
bytes, the send buffer is 141,500 bytes, the send queue is 128 messages,
packets in flight are 256, each update may send 4 packets and 4 unreliable
messages, 100 sequenced messages are held, 128 receipts are kept, and there
are eight channels. At `max_clients` 1000, the same Linux development build
reports 2,147,358,194 bytes (about 2.1 GB) from
`rocketnet_server_required_memory`. The matching `rocketnet_client_light_config`
makes `rocketnet_client_required_memory` report 15,195,026 bytes. Those two
figures, and the default-profile figures above, are queries of the
Linux x86-64 development build with io_uring and XDP, the same build as
[LOAD.md](LOAD.md#platform-build-and-allocator-assumptions) Tables 1 and 2.

Both figures are the planned lifecycle peak (create, connect or start, stop or
disconnect, the next cycle, and destroy) plus the 1 MiB allowance. They exclude
memory owned by the operating system (worker thread stacks, XDP UMEM, io_uring
rings, kernel socket buffers) and process overhead. The same source built with
`ROCKETNET_DEV=OFF` reports 2,140,968,918 and 14,410,118 bytes, using an
accepted non-test packet filter (all zero). Other platforms have different
transport candidates and layouts: query the planner on the platform you
deploy. The default profile remains the stock acceptance.

```c
#include "rocketnet.h"

#include <stdio.h>

struct rocketnet_client_t * start_client( const char * token, const struct rocketnet_client_config_t * config )
{
    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    struct rocketnet_client_t * client = rocketnet_client_create( NULL, config, &status );
    if ( !client )
    {
        printf( "create refused: %s\n", rocketnet_status_name( status ) );
    }
    if ( client && ( status = rocketnet_client_connect( client, token ) ) != ROCKETNET_STATUS_OK )
    {
        printf( "connect refused: %s\n", rocketnet_status_name( status ) );
        rocketnet_client_destroy( client );
        return NULL;
    }
    return client;
}

struct rocketnet_server_t * start_server( const struct rocketnet_server_config_t * config )
{
    enum rocketnet_status_t status = ROCKETNET_STATUS_OK;
    /* the address clients connect to, as the connect tokens name it; not 0.0.0.0 */
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:40000", NULL, config, &status );
    if ( !server )
    {
        printf( "create refused: %s\n", rocketnet_status_name( status ) );
    }
    if ( server && ( status = rocketnet_server_start( server ) ) != ROCKETNET_STATUS_OK )
    {
        printf( "start refused: %s\n", rocketnet_status_name( status ) );
        rocketnet_server_destroy( server );
        return NULL;
    }
    return server;
}

void request_stop( struct rocketnet_client_t * client, struct rocketnet_server_t * server )
{
    rocketnet_client_disconnect( client );
    rocketnet_server_stop( server );
}

/* Call once per frame after request_stop; keep the event loop running. */
bool finish_stop( struct rocketnet_client_t * client, struct rocketnet_server_t * server )
{
    if ( !rocketnet_client_disconnected( client ) || !rocketnet_server_stopped( server ) )
    {
        return false;
    }
    rocketnet_client_destroy( client );
    rocketnet_server_destroy( server );
    return true; /* Both pointers are now invalid; do not call again. */
}
```

To check a config, create with it and read the status out-parameter, then
destroy the result if it was never connected or started. For an active object,
request shutdown and poll completion before destroy. Destroy asserts completion;
called early, it logs one error naming the skipped completion function, records
the misuse, then requests shutdown itself and polls for the worker's exit,
sleeping 1 ms between polls, for at most one second. Once complete it joins any remaining thread handle and
wipes/frees resources synchronously; if the worker has not exited it logs a
second error and keeps the object rather than free memory the worker owns. Keep
allocator/callback contexts and all borrowed storage alive until destroy
returns. A completion query does not free the object or promise receipt by the other side of the connection.

## Receive buffer sizing

Between two updates the server's socket holds every packet that arrives.
The portable transport's receive worker reads the socket into one of three
banks and publishes a bank after every read. While main holds the other
banks the worker has no free bank, stops reading the socket and waits,
so the traffic that arrives in that time waits in
the kernel's receive buffer, and a buffer too small for it drops datagrams
before the server sees them. The GSO receive worker stops reading the same
way once its buffer is full. In normal mode each shared UDP server socket asks for

```
receive buffer bytes = ceil( max_clients x 1000 kbps x 125 x 2 / 10 Hz )
                       at least 1,000,000, at most INT_MAX
```

that is, `max_clients` at the default client send budget
(`ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS`, 125,000 bytes/s per client), over
the slowest supported update interval (0.1 s at 10 Hz), times 2 for the
kernel's per-packet accounting, which charges more than the packet bytes. At
1000 clients that is 25,000,000 bytes; at 64 clients, 1,600,000. Servers
updating faster than 10 Hz need proportionally less; the request stays sized
for 10 Hz. Every transport uses the server's `max_clients`. Each GSO and
io_uring queue socket asks for the full client count, not a share of it:
`SO_REUSEPORT` hashes flows to sockets, so any one queue's socket may receive
any number of the clients. Four queues at 1000 clients ask for
4 x 25,000,000 bytes. The request is an upper
bound: the kernel charges only for what it holds.

With either low-bandwidth mode, each shared UDP socket instead budgets one
simultaneous maximum-size packet per configured client, with a factor of
two for accounting. The receive request is `max_clients × 1500 × 2` bytes
clamped to [65,536, INT_MAX]. The send request uses the same calculation
with an upper limit of 262,144 bytes. At 20,000 clients, the receive
request is 60,000,000 bytes on each queue. The host estimate uses these
same values. On macOS, each additional connected msgx socket requests
16 KiB each way instead of 64 KiB. Client endpoints request 64 KiB per
direction on all built-in socket transports.

Low-bandwidth io_uring keeps full-size datagrams and reduces the number
of provided buffers and packet slots. XDP has no UDP socket. Its RX and
TX rings and packet storage use a quarter of the normal capacity, with
96 MiB of UMEM per queue. The in-process loopback transport has no
kernel socket buffers. Custom drivers control their own allocations.

The kernel may grant less. Linux clamps the request to `net.core.rmem_max`
(about 208 KB by default) without an error; macOS and the BSDs refuse a
request above `kern.ipc.maxsockbuf` and the server walks down by halves. The
server reads the grant back after create and logs one line with what it
granted and what it asked for; when the grant is below the request that line
is a warning naming the limit to raise. On Linux, for 1000 clients:

```
sudo sysctl -w net.core.rmem_max=25000000
```

The GSO and io_uring transports also ask past the limit themselves. When a queue socket's
grant is short it asks once more with `SO_RCVBUFFORCE` (and `SO_SNDBUFFORCE`
for the send buffer, which asks for 1,000,000 bytes in normal mode), which the kernel takes
from a process with `CAP_NET_ADMIN` and refuses from any other. The server
then logs one line per buffer at start with what it asked for, what it got
and, when the grant is still short, why the force option did not raise it
and the sysctl and value to set, for example:

```
gso transport: socket receive buffer asked 25000000 bytes, got 4194304 (SO_RCVBUFFORCE refused: the process lacks CAP_NET_ADMIN); the kernel drops datagrams that arrive past the grant between updates: set sysctl net.core.rmem_max=25000000
```

The io_uring transport's line starts `io_uring transport:` instead.

A short grant is not fatal: the server runs, and the kernel counts what it
drops in the host's UDP `RcvbufErrors`; that host counter and the start
log line above are the signals to watch. For a GSO or io_uring server at 1000 clients the
operator sets both limits, and keeps them across reboots in a file under
`/etc/sysctl.d/`:

```
sudo sysctl -w net.core.rmem_max=25000000 net.core.wmem_max=1000000
```

A grant below one update's inbound traffic drops packets in the kernel
before the server sees them; at 1000 clients sending 256 kbps each, one 10 Hz
update carries 3.2 MB of payload, a 20 Hz update 1.6 MB and a 30 Hz update
1.07 MB (measured on the loopback, tests/functional/server_receive_low_tick.cpp:
3.46 MB, 1.83 MB and 1.30 MB of wire bytes per update, with 0 kernel
receive drops). The portable server is a portable implementation with no
performance guarantee: that case reports the kernel's receive drop count and
never fails on it, and runs when `ROCKETNET_LOW_TICK_MEASURE=1` names it.

## Maximum clients

`ROCKETNET_MAX_CLIENTS` (`sdk/rocketnet.h`) is the most clients one server can
hold. It is 1000 by default, the supported server size, and a build may set
another value from 512 through 32768:

    cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DROCKETNET_MAX_CLIENTS=10000

or `-DROCKETNET_MAX_CLIENTS=10000` on every compile when building the sources
into your own build. CMake hands the value to the libraries, their consumers
(a `PUBLIC` definition, so the header a game compiles matches its library),
the tests, the tools and the embedded XDP program; build `server_xdp.o` by hand
with `make ROCKETNET_MAX_CLIENTS=10000`. Rebuild everything together. A build
that embeds the XDP program with its own copy of `cmake/EmbedXdp.cmake` passes
nothing at the defaults and `-DMAX_CLIENTS=` (and `-DHISTORY_PACKETS=`) at
another value; the generated `rocketnet_server_xdp.h` refuses to compile into a
library whose `ROCKETNET_MAX_CLIENTS` or `ROCKETNET_HISTORY_PACKETS` differs
from the program's.

The supported server size is 1000 clients. An earlier custom build's bounded correctness results remain archived in
[QUALIFICATION-max-clients-10000.md](QUALIFICATION-max-clients-10000.md);
they do not qualify current code or establish support above 1000 clients.
The compile-time capacity setting remains available for callers who qualify
their own workload and deployment.

The value raises the ceiling, not the default: `max_clients` still defaults
to 1000 (or the build's maximum when that is smaller), and a server asks for
more in its config or with `ROCKETNET_SERVER_MAX_CLIENTS`. The ceiling sizes
nothing a server allocates: every server buffer that scales with clients is
sized at create from the server's configured `max_clients`, any count from 1
up (a few structures keep a minimum of their own slots, named in the table),
and `rocketnet_server_required_memory`
counts the same bytes, so a 1000-client server plans and holds the same
memory in the default build and in a 10000 build. The following limits follow
the configured count. Backend staging also has fixed limits, described below;
a larger server does not make every transport buffer larger.

| Limit | Rule | 1000 | 10000 |
|---|---|---|---|
| client slots, loopback endpoints | one per client (endpoints: plus the server) | 1000, 1001 | 10000, 10001 |
| per-update receive budget, payload batch, io_uring receive bank | 16 packets per client, at least 512 (twice the portable send batch's minimum); the IOCP process view at least twice one send lane, the XDP process view at least twice one queue's send queue | 16000 | 160000 |
| portable send batch | one per client, at least 256 (one connection's default `packets_per_update`) | 1000 | 10000 |
| server-wide send staging (the RIO send phase is this with a floor of 16384 per lane) | two packets per client, rounded up to a power of two | 2048 | 32768 |
| IOCP send lanes x operations per lane | 64 packets per client, in lanes of 4096, at most 16 lanes; a lane never smaller than every client slot plus 1024 (the protocol reserve counts each slot not connected in every lane), and all lanes within 65536 operations (sixteen index bits), so larger lanes are fewer (`rocketnet_server_iocp_send_lanes`, `rocketnet_server_iocp_send_queue_size`) | 16 x 4096 | 4 x 16384 |
| IOCP receive staging (all completion workers together) | the per-update receive budget, split across the workers, each worker's share at least the 128 receives it posts | 16000 | 160000 |
| RIO posted receives | twice the send staging, at least 512 (twice one connection's default send batch) | 4096 | 65536 |
| XDP kernel replay map (set at load) and userspace replay marks | one entry per client, rounded up to a multiple of 1024 | 1024 | 10240 |
| XDP reply MAC table | four slots per client, rounded up to a power of two, at least 64 (four probe windows) | 4096 | 65536 |
| socket receive buffer request | see [Receive buffer sizing](#receive-buffer-sizing) | 25,000,000 | 250,000,000 |

The server packet lease table is fixed at 131072 entries and 65536 leases per
update, enough for two packets per client up to the 32768 build ceiling.
XDP has 16384 send slots per queue and fixed UMEM geometry; increasing its
queue count adds staging, subject to memory and host limits.

GSO and io_uring stage sends per queue: a destination always stages in its
own queue. Each GSO queue has three send banks of 16384 slots, one of them
taking sends at a time. Each io_uring queue has three send banks, one of them
taking sends at a time; a bank's slots are sized at create from the client
count and the queue count as `clamp(ceil(36 * max_clients / queues), 4096,
32768)` (twice the queue's share of 18 packets a client an update). Adding
GSO queues adds send room. Adding io_uring queues splits about the same total
between them (each queue's share is rounded up), except at the clamps: while
a queue is held at the 32768 ceiling, more queues add room, and once a queue
is held at the 4096 floor, more queues add room too. One queue's room bounds what one update stages to the
destinations that hash to it. Each staged transport reports its remaining room
(`rocketnet_server_transport_send_capacity_available`), so the message
layer's send pass stops where the next unserved client waits and resumes
there on the next update, and the disconnect bursts of a kick or a stop leave
across as many updates as the room needs. See
[Staging and drain bounds](TRANSPORT-INTERNALS.md#staging-and-drain-bounds).
The replay-history depth remains a separate setting (below).

Memory is the caller's choice, made through the config. The library sizes
what the config asks for and sets no budget on the total: every field is held
to its own range (and to what its layout can represent), and a config whose
fields are all in range is accepted however much memory they add up to. The
only limits on the total are ones the caller sets or can raise: the CMake
component budgets and the operator memory budgets below.

Memory grows with the clients a server asks for, at the per-client depth the
config sets: `rocketnet_server_required_memory` gives the lifecycle allocator
peak before create, including the largest planned built-in transport in the
configured transports. Query the exact build and configuration for its requirement;
a 10000-client server can set lighter per-client limits (send and receive
buffers, queues, windows and receipts) for its game.
A build for more clients adds nothing to a smaller server: the receive arrays
and payload batches above are sized from the server's own `max_clients`, with
an allocation floor of 512 clients.

## History memory budget

`cmake -B build -DROCKETNET_HISTORY_PACKETS=8192` chooses the per-connection
sequence-history depth. The minimum and default are 4096, the maximum 32768;
values must be multiples of 64. CMake propagates the value consistently to both
libraries and consumers of internal headers. Rebuild all such consumers together.
This does not change packet encoding and does not configure a send or ACK rate.
Increasing it increases both per-connection memory and bounded ACK processing.

Separate build trees may select `CMAKE_RUNTIME_OUTPUT_DIRECTORY` and
`CMAKE_LIBRARY_OUTPUT_DIRECTORY` to keep sanitizer/configuration outputs apart.

The XDP allocation has its own CMake budget: `ROCKETNET_XDP_MEMORY_MIB`
defaults to 8192 and accepts 1 through 1048576 MiB. It includes userspace queue
structs and UMEM. Oversized geometry is refused with required and permitted byte counts before
allocation. These bounds are not an available-RAM check: reserve additional
memory for ACK history, other transport objects, allocator overhead, stacks,
kernel buffers and your application. Each default-geometry XDP queue has
384 MiB of raw UMEM, in addition to
its allocator storage and other host resources. Query the exact build and
queue count rather than using older total-memory figures.

## Pre-allocation server resource plans

`rocketnet_server_required_memory(config)` returns the peak bytes held by the
allocator over create, start, stop, restart and destroy for `config` at its
`max_clients`, including planned built-in transport allocations and the
development link simulator in development builds, plus 1 MiB of slack for the
caller's heap. The bound assumes unchanged
configuration and environment overrides; OS-owned memory and custom-transport
allocations are excluded. It works before
`rocketnet_init`, opens no sockets, starts no workers and allocates no memory.
Pass `NULL` config for defaults. The query reads the supplied configuration and
applies environment overrides (matching create), and performs the create-time configuration checks. It does not validate start-time keys, probe hardware, or
promise that a transport will pass its own resource checks at start. `rocketnet_client_required_memory` is
the client form. The detailed per-transport plan and the kernel-facing host memory
estimate are internal to the transport layer (`sdk/rocketnet_layers.h`), not part
of the public client and server API.

`rocketnet_loopback_hub_create` sits outside both memory plans. It allocates
one block: each client endpoint's queue is 2048 slots of 1476 bytes
(2048 * 1476 bytes). At `max_clients` 1000 the block is about 3.05 GB.
`rocketnet_client_required_memory` and `rocketnet_server_required_memory` do
not count it.

The client's corresponding transport plan is applied at connect, after the
token selects an address and the transport list. For portable and msgx it
includes the client transport block, socket, wake object and one SDK thread allocation. The normal client runs one background
network thread; its operating-system stack reserve, kernel socket queues and
application memory are outside that allocator plan. The
`ROCKETNET_CLIENT_MEMORY_BUDGET_BYTES` operator limit compares candidates with
this allocator plan before opening them.

The internal transport plan, allocated at start, includes the transport, protocol tables and ACK history, native transport queues and SDK worker allocations,
plus the SDK allocator's ownership/alignment overhead. XDP UMEM is counted
separately and included in the total. Worker startup shims are included even if
some have already been freed by the time create returns. OS thread stacks, kernel
socket/ring storage (`plan.mapped_ring_bytes` and `plan.os_bytes` in `rocketnet_server_memory_plan_t` count each `io_uring` queue's provided buffer ring and a bound on its submission and completion ring mappings separately from `plan.allocator_bytes` and `plan.total_bytes`), libbpf/libxdp allocations, libc bookkeeping, loader and
application memory are outside this count. Provision room for those costs; a
plan is not an available-RAM check or a whole-host peak estimate. Existing
component budgets, queue defaults and history limits are unchanged.

The internal transport layer's host memory estimate adds the kernel-facing
memory a transport requests to the plan, under the same config and transport
rules, with no allocation, socket or thread. Each field is a
request, never what the kernel grants: `allocator_bytes` (the plan without
UMEM), `umem_bytes` (XDP frame memory, the plan's UMEM), `socket_send_buffer_bytes`
and `socket_receive_buffer_bytes` (the `SO_SNDBUF` and `SO_RCVBUF` sizes asked of
every socket the transport opens, the receive size from
[Receive buffer sizing](#receive-buffer-sizing)), `xdp_ring_bytes` (the AF_XDP RX and TX
descriptor rings of every queue) and `thread_stack_bytes` (`worker_threads` x
`thread_stack_bytes_per_thread`; transports create threads with the platform
default stack, so on POSIX this is the default thread attribute's stack size,
set by `ulimit -s` on glibc, and on Windows the executable's 1 MiB default
reserve). `total_bytes` is their sum and is never below `required_memory`.
`exclusions` names what is not counted: kernel socket accounting beyond the
requests (Linux doubles each buffer request), the AF_XDP fill and completion
rings (the server asks for `ROCKETNET_XDP_FILL_RING_SIZE`, 65536 fill entries,
twice the receive frames it keeps on the ring, and for
`XSK_RING_CONS__DEFAULT_NUM_DESCS`, 2048 completion entries, in
`rocketnet_xdp_umem_config`, sdk/rocketnet_xdp_socket_config.h), libbpf/libxdp and the XDP program's maps, the io_uring
submission, completion and provided buffer rings (`plan.mapped_ring_bytes` in `rocketnet_server_memory_plan_t` counts them, each queue's provided buffer ring and a bound on its submission and completion rings, outside `allocator_bytes`), thread guard pages
and TLS, kernel page tables, loader memory, libc bookkeeping outside the SDK
allocator, and application memory. Stacks count reserved address space, not
resident pages. Statistics run on the ack path and add no thread. Each
transport's count is its own config field
([ENVIRONMENT.md](ENVIRONMENT.md#network-threads-per-transport)); the default
server topology, with nothing set, is:

| transport | sockets | I/O threads (total stacks) | set by |
| --- | --- | --- | --- |
| portable server | 1 | 2 | fixed |
| gso (Linux) | 2 | 2, one per socket | `num_gso_workers` |
| io_uring (Linux) | 2 | 2, one per socket, each owning its ring | `num_io_uring_workers` |
| xdp (Linux) | 1 | 1, one per NIC queue | `num_xdp_threads` |
| iocp (Windows), specific bind address | 2 | 4: 2 completion workers (one socket each) and 2 send threads | `num_iocp_completion_workers`, `num_iocp_send_threads` |
| iocp (Windows), wildcard bind | 1 | 3: 1 completion worker and 2 send threads | as above |
| rio (Windows), specific bind address | 6 | 6, one per lane | `num_rio_lanes` |
| rio (Windows), wildcard bind | 1 | 1 | `num_rio_lanes` |
| msgx (macOS) | 1 shared, plus 1 per connected client | 4: 3 transmit workers and 1 receive worker | `num_msgx_transmit_workers` |

The IOCP send threads are at most the send lanes (16 at 1000 clients, fewer
for a smaller server). These server counts do not include client objects;
each normal client adds its own one background network thread.

On Windows the plan is committed as it is allocated. Windows charges memory
against the machine's commit limit (RAM plus the page file) when it is
allocated, not when it is touched. Create allocates the server's message
block; start allocates the transport (the RIO registered
region included), and a client's transport is allocated at connect.
`rocketnet_server_required_memory` is the peak over that whole lifecycle, so
a running server can commit up to all of it though far less is ever
resident; query it on the Windows build you deploy. Linux and macOS commit
pages only as they are touched. A create that the host cannot commit fails
with `OUT_OF_MEMORY`, and a start whose transport cannot be allocated fails.
Count the plan of every server and client in the process against the commit
limit, not against free RAM ([WINDOWS.md](WINDOWS.md#limits-for-1000-clients)).

Transparent huge pages on Linux. The library allocates through malloc (or the
allocator you install) and leaves the page size to it. Where malloc asks for
transparent huge pages (Ubuntu 26.04's glibc on arm64 does, for its heap and
every block it maps), a server's sparsely touched plan is resident in 2 MiB
pages: the Debug unit case `test_server_stats_current_every_update` (a
1000-slot server and its clients in one process) peaked at 18,108 MiB, against
584 MiB on base pages, on an AWS c7g.4xlarge. The unit and functional suites
therefore run their own processes off huge pages (`tests/huge_pages_off.h`;
where the kernel or qemu user-mode refuses `PR_SET_THP_DISABLE` with EINVAL,
there is nothing to turn off, the suite says so on stderr and runs with the
system's setting, and any other refusal fails the run); the library does not. In a single-host loopback A/B on an AWS c7g.8xlarge
(Graviton3, 1000 players at peak, the space frame shape), huge pages took
0.470 ms of the main thread a frame at p99 against 0.518 ms on base pages (9%
less, six interleaved pairs, every pair), and 90.2 core-ms of the game threads
a frame against 91.4 (1.4% less, every pair). The base-page side of those six
pairs ran an allocator that mapped each large block itself; the same glibc
malloc with `GLIBC_TUNABLES=glibc.malloc.hugetlb=0` (two runs) read 0.506 ms
and 91.5 core-ms. In that load test the server's peak resident set was 7.3 GiB
with glibc malloc on huge pages and on base pages alike. The deployer chooses:
to run on base pages, start the process with
`GLIBC_TUNABLES=glibc.malloc.hugetlb=0`.

Multiply the total stacks by the host's default stack reserve. Use the probe
below for byte totals from the exact build and configured geometry; allocator
sizes also depend on platform layout and compile-time limits.

Build tools normally, then use the resource probe:

```
./bin/transport_memory 1000 1416 portable 0 --plan-only
# A live portable server probe works in either build mode.
# Linux live GSO probe:
./bin/transport_memory 1000 1416 gso 0
# Host requests, including stack reserves, without creating the server:
./bin/transport_memory 1000 1416 gso 0 --session-plan-only
# Linux only; this prints geometry without attaching XDP or allocating UMEM:
./bin/transport_memory 1000 1416 xdp 7 --plan-only
python3 tools/check_memory.py
```

Arguments are clients, a payload-size placeholder, concrete transport and
queue count (zero selects that transport's default). The payload argument is
retained for command compatibility; the plan uses
`ROCKETNET_MAX_PACKET_PAYLOAD_BYTES`. The queue count sets each transport's
own count: XDP threads, GSO and io_uring workers, RIO lanes, IOCP completion
workers (the IOCP send threads keep their default) and msgx transmit workers.
The pure `--plan-only` path sets no bind address and does not resolve
environment overrides. A zero count therefore plans one IOCP completion
worker or one RIO lane for its wildcard configuration, even if the process
environment names a specific bind address. This pure plan does not predict
a live server whose effective configuration differs; plan the same effective
configuration that the server will use.
`--plan-only` emits
a component breakdown, worker/socket counts and an explicit unknown OS/application
cost, then exits before initialization. `--session-plan-only` reports the public
server block plus its active transport's SDK allocations and host requests,
including socket buffers and thread stack reserves, without creating a server.
Run it without server configuration overrides in the environment, including development simulator overrides.
Without either option, the probe creates a loopback server, compares independent allocator live/peak observations against the plan,
reports process peak RSS separately and checks that destruction frees every SDK
allocation. Clear deployment `ROCKETNET_*` overrides when profiling a specific
argument set: real create still obeys those overrides and a mismatch fails loudly.
RSS and requested allocator bytes measure different things; untouched allocations
may not yet be resident. The probe never commits an XDP attachment.

Record the exact build, geometry and output when reporting byte totals. A live
measurement may be below the constructor plan because worker startup shims are
freed as their threads begin; the plan includes all of them. This does not relax
the requirement that destruction frees every SDK allocation. Large legal numeric
geometries can be planned without allocating them, while component budgets can
still refuse creation.

`test_transport_control`'s control-pressure case runs 300 and then 1000
clients through four updates each, with `ROCKETNET_SERVER_MAX_RECEIVE_PACKETS`
receives offered per update. Half the clients owe a standalone ACK and half a
keep-alive on every update; the response and ACK/keep-alive checks run on each
update, and every slot's RTT is checked after them. Its elapsed time is a diagnostic for that synthetic workload, not a packet rate
or a frame/send/ACK cadence requirement.
