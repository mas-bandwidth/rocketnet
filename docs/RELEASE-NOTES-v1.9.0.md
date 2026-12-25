# RocketNet v1.9.0

Changes since the `v1.8.0` tag. A game that uses v1.8.0 rebuilds against this
release and changes nothing. The packets, the connect token and the library ABI
are the same, and the one new setting is off until you call it.

## The browser gateway

RocketNet now has the gateway that lets a browser play on a RocketNet server
([gateway](../gateway/README.md)). It is a component of its own beside the
library: nothing in `sdk/` knows of it, and it is built only with
`-DROCKETNET_BUILD_GATEWAY=ON`.

- **The core** is a C++ program for Linux with io_uring. It speaks WebTransport
  to browsers and RocketNet's UDP to your server, on as many threads as you give
  it, and can put many players' packets into one datagram on the way to a server
  on the same machine.
- **The door** is a Go package for your own program: HTTPS, WebSockets for
  browsers without WebTransport, the grants that let players in, and starting,
  watching and draining the core.
- **The page's half** is JavaScript: WebTransport first and WebSockets second,
  chosen by what answers on this link and never by the browser's name.
- Everything a client can send has a limit, and no client can end another's
  game. A flood of new connections can still keep others from joining. A place belongs to whom the game has taken, not to whoever holds a
  socket open. The [README](../gateway/README.md#who-holds-a-place-and-what-a-stranger-can-do)
  lists the limits, and says what you have to do. Before strangers, run it on
  Linux with the game server on the same machine: only there does each player
  have an address of his own, so that one client's bad connect tokens count
  against nobody else.
- With it come unit tests, fuzz targets, load and soak tests, and eight TLA+
  models with trace checks that hold the code to them.

`proxy/` stays, as the small gateway for trying things on one machine.

## Smaller packets

- `rocketnet_client_set_short_messages` and `rocketnet_server_set_short_messages`
  send a packet that carries one plain unreliable message three bytes shorter, in
  a form the protocol has had from the start. The receiving end needs no setting
  and may be an older RocketNet.

## Server

- Takeover (`rocketnet_server_set_takeover`) now also takes a client that comes
  back from the address and port of its old connection. Until its fresh connect
  token is proven the old connection stays as it is, and one packet from it keeps
  it. Before, such a client waited for the old connection's timeout.
- The XDP transport counts the datagrams that a stop leaves behind, in
  `RECEIVE_DROPPED_STOPPED`, as the io_uring and GSO transports do.

## WebAssembly client

- `-DROCKETNET_BROWSER_INCOMING_PACKETS=<count>` sets how many packets the browser
  transport keeps between two updates, for a server that sends more than 128 in a
  burst.
- `proxy/wasm` builds with threads.

## Upgrade notes

- Rebuild with the new header. An application built with the 1.8 header keeps
  working against the new shared library.
- Nothing has to be removed or renamed.
