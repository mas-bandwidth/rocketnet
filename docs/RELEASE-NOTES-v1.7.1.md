# RocketNet v1.7.1

This release brings the low-bandwidth settings used for turn-based play
into the SDK. It also reduces buffering and contention in the browser gateway.

## Choose a mode

Set `low_bandwidth` on the client and server configs before creation.

| Value | Use | Acknowledgements |
| --- | --- | --- |
| `0` | Default, normal traffic | Standard |
| `1` | Small ordered events, including endpoints using v1.7.0 | Standard |
| `ROCKETNET_LOW_BANDWIDTH_COMPACT` (`2`) | Both ends support compact mode | 7 or 15 bytes, covering up to 64 packets |

**Enable compact mode at both ends together.** It changes the session wire
format ([acknowledgement block](../standard/TRANSPORT.md#t151-acknowledgement-block))
and the channel settings. There is no negotiation. Keep mode 1 for
a rolling upgrade and use a separate endpoint or protocol ID when enabling
compact mode. Older clients cannot accept a server advertising more than
32,768 slots.

Both low-bandwidth modes send reliable ordered events of up to 64 bytes
on channel zero. `low_bandwidth_outstanding_events` sets the local send
limit from 1 to 64, default 32. The initial CONFIG can occupy one slot.
If a send is refused, keep the event and retry after making progress.
Keep pumping updates and flushing packets. Idle connections skip unnecessary
work. Compact mode uses a 64-packet history, one ordered channel, a
4,096-byte receive budget and at most two packets per update per connection.

## Capacity and memory

The default build limit stays at 1,000 clients. Set `ROCKETNET_MAX_CLIENTS`
at build time for a higher limit. Low-bandwidth servers can configure up
to 262,144 slots on supported backends. Normal mode, in-process loopback
and IOCP retain a 32,768-slot ceiling. Profile the intended workload
before choosing a deployment size.

- Client sockets request 64 KiB in each direction in low-bandwidth mode.
- At 20,000 clients each shared UDP server socket requests 60,000,000
  receive bytes, down from 500,000,000. Send requests top out at 256 KiB.
  Host limits still apply.
- Linux io_uring uses fewer receive buffers and bounded packet banks.
  XDP uses smaller rings and packet banks. UMEM per queue drops from
  384 MiB to 96 MiB with the same frame size.

See [buffer sizing](MEMORY.md#receive-buffer-sizing) for the calculation.
The browser gateway also batches expired grant cleanup, selects reply
lanes without the shared gateway lock and reuses packet storage.
