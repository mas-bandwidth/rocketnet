# RocketNet v1.6.1

Low bandwidth mode reduces idle traffic for games that send small, infrequent
events. It defaults to off. After initializing the configs and before
creating either endpoint, set the same option on both.

```c
client_config.low_bandwidth = 1;
server_config.low_bandwidth = 1;
```

The setting covers all connections on that endpoint. The corresponding
environment variables are `ROCKETNET_CLIENT_LOW_BANDWIDTH` and
`ROCKETNET_SERVER_LOW_BANDWIDTH`. There is no negotiation. Connect tokens,
packet formats and the [ACK confirmation](ACKS.md) default are unchanged.

Use reliable ordered messages on channel zero. There is room for four
outstanding events of up to 64 bytes each. The initial CONFIG record can
occupy one slot. If a start is refused, keep the event and retry later.

Keep calling update and send_packets. A new event goes on the next flush
with the other unacknowledged events. The sender retries pending events
every 100 ms. To use a different fixed interval, set all three message
resend delays to that interval. The usual send budget still applies.
Established connections with a timeout of at least five seconds send idle
keepalives once a second. ACKs keep their own timing.

An application built with the 1.6.0 header keeps its normal defaults.
Rebuild both ends with the new header and library to opt in.
