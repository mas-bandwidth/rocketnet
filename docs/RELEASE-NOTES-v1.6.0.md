# RocketNet v1.6.0

RocketNet can stop repeating older ACK ranges once the other end confirms
receipt. This can reduce bandwidth when packet loss leaves gaps in the
receive history. ACK confirmation is **on by default** on clients and servers.

- To keep repeating older ranges as in v1.5.0, call
  `rocketnet_server_set_ack_of_ack( server, false )` or
  `rocketnet_client_set_ack_of_ack( client, false )`. Each side chooses independently.
- Measure reliable message resends, standalone ACK packets and ACK block
  bytes per connection with `rocketnet_server_client_ack_stats` or
  `rocketnet_client_ack_stats`. The counters work in both modes.

Existing applications need no code changes. Build against the v1.6.0 header
and library to use the new calls. Existing public structs keep their layouts.
The [ACK wire format and timing](../standard/TRANSPORT.md#t15.3) are unchanged.
You can upgrade either side independently within the same clock format.

See [ACK confirmation and statistics](ACKS.md) for an example and how to
compare traffic with the setting on and off.
