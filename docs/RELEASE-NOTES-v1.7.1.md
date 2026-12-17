# RocketNet v1.7.1

[Low bandwidth mode](RELEASE-NOTES-v1.7.0.md) now reduces socket requests
at both ends. Set `low_bandwidth = 1` before creating each endpoint.
Normal mode retains its existing requests. Packet formats, event limits
and the public configuration layout are unchanged.

- Clients request 64 KiB in each direction.
- UDP servers budget one maximum-size packet per client plus accounting
  headroom. At 20,000 clients each shared socket requests 60,000,000
  receive bytes, down from 500,000,000. The send request tops out at
  256 KiB. The host administrator still controls the kernel limits.
- Linux io_uring uses fewer receive buffers and bounded packet banks.
  XDP uses smaller rings and packet banks. UMEM per queue drops from
  384 MiB to 96 MiB with the same frame size.
- The browser gateway batches expired grant cleanup, avoids taking the
  shared gateway lock to forward each reply and reuses packet storage.

See [receive buffer sizing](MEMORY.md#receive-buffer-sizing) for the
full calculation. Allow for bursts when planning capacity. Monitor socket
drops and queue pressure under your own traffic.
