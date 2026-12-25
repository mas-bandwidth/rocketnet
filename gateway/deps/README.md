# What the gateway is built from

`build.sh` fetches these at the versions below, holds each archive to its SHA-256, applies the patches beside it and builds
them into one directory. None of their source is in this repository but TLSF.

| library | version | licence | for |
|---|---|---|---|
| ngtcp2 | 1.25.0 | MIT | QUIC |
| nghttp3 | 1.18.0 | MIT | HTTP/3 |
| sfparse | 2026-09-12 | MIT | HTTP header fields, inside nghttp3 |
| AWS-LC | 1.73.0 | Apache-2.0 and ISC, with older parts under OpenSSL's and SSLeay's | TLS and ciphers |
| [TLSF](tlsf) | 3.1 | BSD, three clauses | each connection's memory. Changed in two places, marked `RocketNet:`: blocks up to 512 GB |
| gorilla/websocket | 1.5.3 | BSD, two clauses | the door's WebSockets. A Go module |

All of them may be used with RocketNet under either of its licences. Who distributes `rocketnet_gateway_core` also
distributes their notices.

The patches: a congestion window that never moves, because a game decides what a path is sent; acknowledgements that wait
for a train that leaves anyway; stream resets with partial delivery, which Safari asks of a server; a new path measured from
the beginning; and WebTransport's settings.
