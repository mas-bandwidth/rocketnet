# ACK confirmation and statistics

When client packets go missing, the server can spend extra bytes repeating
acknowledgements (ACKs) on every outgoing packet.
**ACK confirmation is on by default** for clients and servers. It lets the
sender stop repeating older ACK ranges once it knows they arrived. Each
side chooses independently, including when the other end runs v1.5.0 with
the same clock format.

## What costs bytes

Every session packet carries an ACK block. Its first seven bytes cover the
newest run of consecutive accepted packet numbers. Each older run costs four
more bytes for the gap and run length. Up to 255 older runs fit in a block
(1,027 bytes total), subject to the space left after reserving the payload.

Suppose the server accepts packets 1–100 and 102–110. It sends an 11-byte
block covering both runs. If the client retries the message from packet 101
in packet 111, the message can arrive while the hole at 101 remains. The
receive window advances with packet numbers. At 21 packets per second, it takes
about 195 seconds for a gap to leave the default
[4,096-packet history](MEMORY.md#history-memory-budget).

## When ranges stop repeating

RocketNet tracks one pending checkpoint per connection in each direction.
When no checkpoint is pending, a complete ACK block that reports new
history sets one at the newest packet number it covers. A block is complete
if it includes every eligible run in the window that still needs confirmation.

In the example, suppose the server sets a checkpoint at 110. When the
client acknowledges the packet carrying that block, the server can omit
the older run (1–100) and return to seven bytes. The newest run always
stays in the block.

- If that server packet is lost, an ACK for a later packet carrying a
  complete block can confirm the same checkpoint. Even if the later block
  reaches 120, the server only advances confirmation through 110 this time.
- If the payload or range limit forces the server to leave out unconfirmed
  runs, the block still acknowledges the packets it lists. An ACK for the
  packet carrying that partial block cannot advance confirmation.
- If a late packet fills a gap in the receive window, RocketNet moves any
  confirmation or pending checkpoint covering that gap back to just before
  the late packet. The sender can report the new arrival even if an ACK for
  an earlier block is still in flight. Replay protection stays in place.

## Choose the sending side

To use the previous behavior, call the setter on the
[owning thread](USAGE.md#threads) after creating the object. Disabling
confirmation restores all eligible runs that fit.

| Call | Outgoing packets affected |
| --- | --- |
| `rocketnet_server_set_ack_of_ack( server, false )` | Server to all current and future clients, including after a restart |
| `rocketnet_client_set_ack_of_ack( client, false )` | Client to its current and future servers |

Pass `true` to re-enable confirmation. For best results, enable it before
connecting. If you turn it on mid-session when the history already contains
more runs than fit, confirmation can stall until a complete block fits and
the other side acknowledges the packet carrying it.

The setting needs no negotiation. It changes which older runs a sender includes
under the [existing ACK rules](../standard/TRANSPORT.md#t15.3). ACK timing
stays the same. A standalone ACK still goes out on the next protocol update
when an ACK is due and no other packet carries it. A standalone ACK never
triggers another ACK by itself.

## Measure one connection

Read a `struct rocketnet_ack_stats_t stats` on the sending side with
`rocketnet_server_client_ack_stats( server, client_index, &stats )` or
`rocketnet_client_ack_stats( client, &stats )`. Both work with confirmation
on or off. All three fields are cumulative 64-bit unsigned counts for the
current connection. They read zero while disconnected and start over on
reconnect or slot reuse.

| Field | What it counts |
| --- | --- |
| `messages_resent` | Reliable message resends. Multiple retries of one message count separately. |
| `standalone_acks_sent` | Session packets sent solely to carry an ACK. |
| `ack_block_bytes_sent` | Encoded ACK bytes in all session packets, including the seven-byte base and blocks in standalone ACKs. Excludes other packet bytes. |

RocketNet counts ACKs when it seals a packet, before any simulated loss
or duplication.
For ACK bytes per second, take two readings of `ack_block_bytes_sent` from
the same connection and divide the increase by the elapsed seconds.
For example, 6,000 bytes over 10 seconds is 600 bytes/s, or 4.8 kbit/s.

Compare equivalent runs with the setting off and on at your game's send
rates, loss and reordering. Check ACK bytes alongside resends, standalone
ACKs and [total bytes sent](USAGE.md#counters-and-stats). A connection
already sending seven-byte blocks has no room to save ACK bytes. A connection
with many gaps and regular return traffic can confirm older runs quickly.
