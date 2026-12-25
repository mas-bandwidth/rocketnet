# RocketNet v1.8.0

Changes since the `v1.7.2` tag. A game that uses v1.7.2 rebuilds against this
release and changes nothing: every new setting is off until you call it, and the
protocol, the connect token, the packet formats and the library ABI are the same.
v1.8.0 and v1.7.2 talk to each other in every direction.

## For servers with many players

- **One pass over the clients, on your threads.**
  `rocketnet_server_set_parallel_for( server, parallel_for, context )` gives the
  server your job system. Each client's part of an update (decrypting its
  packets, acknowledgements, timers, messages) is then one item of a job, and
  the main thread only looks up addresses before it and gathers counters after
  it. The result is the same with any number of threads.
- **Game threads that send no longer share counters.** Filling packets from many
  threads wrote the same four counters for every packet. Each thread now takes
  numbers in shares of 32. Nothing to turn on. What a thread has left of its share
  when the fill ends was counted and not used, so a fill that is nearly full is
  refused slightly sooner: 48 threads got 64,315 of 65,536 packets.
- **Your own carrier for some datagrams.** With the io_uring transport,
  `rocketnet_server_set_datagram_hooks` lets you put many clients' packets in
  one datagram to a relay on the same machine
  ([Transports](TRANSPORTS.md#carrying-many-clients-packets-in-one-datagram)).
  Keep the hooks' context until `rocketnet_server_stopped` returns true.

## For players on bad connections

- **A player who lost the connection gets the place back.**
  `rocketnet_server_set_takeover( server, silence_milliseconds )` lets a client
  with a fresh token for the same client id take the place of its old connection
  once that has been silent for so long, on a full server too. A connection that
  is heard is never thrown out ([Sessions](SESSION.md)). The client must come from
  another address or port than before, as one that opens a new socket does. One
  that binds a fixed port still waits for the timeout.
- **Tell your own drops from the path's.** `rocketnet_conditions_t` ends with
  `unreliable_over_budget`, the unreliable messages the connection's own send
  budget dropped, and, on the client, `newest_received`.

## For arm64

- `-DROCKETNET_AWS_LC_DIR=<AWS-LC source tree>` seals packets with AWS-LC's
  arm64 assembly in place of portable C ([Building](BUILDING.md)). RocketNet
  does not contain AWS-LC, and the packets are the same bytes.

## The browser proxy

- The game holds a player's place, not the browser: a place lasts while the
  server sends that client keep-alives, payloads or acks, and the transport
  choices of one grant share one place.
- In a browser that can open its datagram stream again (`datagrams.createWritable`),
  a datagram it refuses, or one too large for the path, is a lost packet and no
  longer ends the session. In others it still does. `edge.refused` counts them.
- WebTransport's first packets are 1,200 bytes. A path that loses larger ones never
  opened a connection before.

## Fixes

- A fixed-point build with clang-cl for x64 Windows compiles.
- The shared secret of a refused key exchange is wiped on that path too.
- Two CBMC proofs of the replay window, which had stopped at a parse error, read
  the code again.

## Upgrade notes

- Rebuild with the new header. An application built with the 1.7 header keeps
  working against the new shared library.
- `rocketnet_conditions_t` is 16 bytes longer. If you fill one with a full list
  of values, add two.
- The default 1,000-client server plans about 1.1 MB more memory. The client
  plans the same. If you create the server in memory of your own, ask
  `rocketnet_server_required_memory` for the size, as before.
- A proxy in front of a server that does not speak RocketNet will find that its
  clients time out: the proxy now looks at the packet type.

## Measured

1,000 clients on the in-memory transport, each sending one packet an update; a
third of them sent 17 messages of 1,100 bytes. AMD Ryzen Threadripper 2990WX (x86-64, 32 cores), both
versions built the same way and run turn about, three runs each, median
microseconds an update, with little else running on the machine.

| | v1.7.2 | v1.8.0 |
|---|---|---|
| receiving and updating, 1 thread | 4,640 to 4,680 | 4,390 to 4,520 |
| the same, 8 threads | 4,080 to 4,420 | 1,710 to 2,000 |
| the same, 14 threads | 3,990 to 4,510 | 1,460 to 1,720 |
| filling the messages, 14 threads | 1,510 to 1,630 | 1,150 to 1,190 |

The two versions differ on 8 and 14 threads because v1.8.0 has
`rocketnet_server_set_parallel_for` set; v1.7.2 uses the split update there.
With one thread and nothing turned on, a server update takes 0.7% more
instructions than in v1.7.2, 120 for a packet received and sent. The times above
are figures of that processor. Not measured on arm64.
