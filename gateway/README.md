# The gateway

A gateway lets a browser play on a RocketNet server. To the page it speaks WebTransport, or WebSockets where a browser
has no WebTransport. To the server it speaks RocketNet's own UDP. It carries sealed packets: the page and the server are
the two ends of the connection, and the gateway never holds a player's keys.

It is built only when you ask for it. Nothing in `sdk/` knows of it, and a RocketNet built without it needs none of what
is named here.

| directory | what it is |
|---|---|
| [core](core) | `rocketnet_gateway_core`, a C++ program for Linux with io_uring: WebTransport, the players' sessions, and the relay to the game server |
| [door](door) | a Go package: HTTPS, WebSockets, the page's settings, and the grants that let players in. It starts the core and stops it |
| [web](web) | the page's half, in JavaScript: WebTransport first, WebSockets second |
| [deps](deps) | the libraries of others that the core is built from, pinned, and our patches to them |
| [test](test) | tests, fuzzing, load, and the scripts that hold the code to its models in [proofs/tla](../proofs/tla) |

For one player at a desk, [proxy](../proxy/README.md) is smaller and runs anywhere.

## Build it

Linux with liburing 2.3 or later, clang or GCC, CMake, Ninja, curl and Go 1.26.

```sh
bash gateway/deps/build.sh /path/to/deps
cmake -S gateway -B build-gateway -DGATEWAY_DEPS=/path/to/deps
cmake --build build-gateway --target rocketnet_gateway_core
```

With `-DROCKETNET_BUILD_GATEWAY=ON -DGATEWAY_DEPS=...` RocketNet's own build makes it too. `rocketnet_gateway_core_lab` is
the same program without the limits by address, for load tests. Never put it on a server that strangers can reach.

Elsewhere than on Linux the door runs without a core, and browsers play on WebSockets.

## Run it

Your program calls the door, in the same process as the rest of what you do for a server: where it runs, its certificate,
its log.

```go
gateway, err := door.Start(ctx, door.Config{
	Listener: listener,                       // TCP, plain: the door has a limit before TLS
	TLS:      &tls.Config{Certificates: mine, ClientCAs: backend},
	Origins:  []string{"https://play.example"},
	Game:     netip.MustParseAddrPort("127.0.0.1:40000"),
	Core:     door.Core{Path: "./rocketnet_gateway_core", Public: publicIPv4},
})
```

`Start` returns when browsers may come. `Failed` says why the gateway can no longer do its work, `Drain` lets those who play
go on until they leave, and `Close` ends it. The TCP port also is the core's UDP port. [door.go](door/door.go) has every
setting with its default. `Handler` answers paths of your own on the same port. Two settings must fit your game:

- `FirstAnswer`: how long the server may take to let in somebody who has a place, which is what a connect token may have
  left to live and the server's wait for the answer to its challenge.
- `ClientTimeout`: the longest silence your server takes from a client.

### Letting a player in

1. Your backend makes a connect token for the player ([Sessions](../docs/SESSION.md)) and a grant from it:
   `door.NewGrant(token, expires)`.
2. It gives the grant to the gateway: `gateway.Grant(grant)` in the same process, or `PUT /grant` with the body
   `grant.JSON(server)` and a client certificate of `ClientCAs`. Its TLS settings are `door.GrantClient(certificate, trusted)`.
   A backend in another language names `rocketnet-grant` and `http/1.1` as its application protocols (ALPN): the door asks only
   such a caller for a certificate, for Chrome closes a WebSocket when it is asked for one. 204 is yes. It may be sent again.
3. It gives the token to the page. The page derives the same handles from it, so the token never goes to the gateway.
4. The page asks the gateway for `/config`, opens the best way it has, and names its handle.

A grant is good once for each way, for at most 30 seconds. Without `ClientCAs` nobody can give one
over HTTPS.

### The page

```js
import * as transports from './edge.mjs';
import {createWays} from './ways.mjs';

const ways = createWays({transports, origin, webSocketOrigin: origin, config});
ways.ask();                                   // while the token is on its way
const edge = await ways.open({...settings, proofs: await transports.edgeProofs(token, 64)}, onPacket, onClose, {deadlineMs});
```

`config` asks the gateway for `/config`. `edge.send(packet)` and `onPacket(packet)` go to RocketNet's WebAssembly client
([proxy/adapter](../proxy/adapter)). `edge.mjs` imports `stripe.mjs`, `ways.mjs` imports `choice.mjs`, and nothing else is
imported. WebTransport is taken as soon as it has opened. WebSockets are for a browser or a network that has none: packets
are spread over several of them, so that a lost segment holds up only its own.

## Who holds a place, and what a stranger can do

A place is the game's to give, never the browser's to keep. A player has his place for as long as the server sends him
packets that it sends to players only, told by the packet's type: keep-alives, payloads and acks. A stranger who goes on
sending gets a denial or a challenge from the server, and those hold nothing. When the gateway is full, whoever the game has
not taken in eight seconds gives way first, and then who has said nothing for three seconds, the quietest first.

Everything a client can send has a limit, and no client can end another's game. He can get in the way of those who are not in
yet: whoever opens connections from five addresses as fast as he can uses up nearly all of the thousand a second, and hardly
anybody new comes in while he goes on. A flood like that is for your network to stop. The limits:

| what | limit |
|---|---|
| new TCP connections | 1,000 a second, 200 of them from one address, the rest closed before TLS |
| connections of the core that have not joined | 512 on a thread, 128 from one address over all threads, 32 once half of the 512 are taken. A client first proves its address when 8 from it have not joined, or 128 in all |
| bytes and streams of one that has not joined, beside its datagrams | 64 KB, 4 streams both ways and 8 one way, in all |
| players | `Players`, and 128 from one address over all threads, heard or silent (an IPv6 /64 is one address). At an address with 128, only its own silent players make room for the next |
| time to join | 15 seconds |
| packets from one player | 1,000 a second, of which 20 may be connection requests; on WebTransport also 16 for each turn of the core |
| size of a packet | 1 to 1,452 bytes, or the connection ends |
| questions over WebSockets before joining | 256 open at once, 32 from one address, 64 bytes, 5 seconds |
| WebSockets of one player | `WebSockets`, and one more on its own |

### The game server on the same machine, on Linux

RocketNet's server counts bad connect tokens by the address they come from, and refuses an address with too many for up to
ten seconds. So behind a gateway each player needs an address of his own. On Linux, with the game server on a loopback IPv4
address of the same machine, each has one: 127.64.0.0/10 on WebTransport and 127.128.0.0/10 on WebSockets. It rests for at
least 12 seconds after he leaves.

Anywhere else (a game server on another machine or on IPv6, or a door that does not run on Linux) all players on WebSockets
share one address, and one client with one grant can keep others from joining for as long as he goes on. That is for a
developer's machine. Do not put it before strangers.

### What is yours to do

- `ClientCAs` must be an authority of your own that signs only your backends. The door looks at the chain and at no name: with a
  public authority there, everybody with a client certificate from it can give grants.
- `TLS.ClientAuth` is not looked at. If your own `Handler` has something to protect, protect it there: every browser reaches it.
- The connect token names the address that your server advertises, here 127.0.0.1:40000, and not the gateway's.
- A place given to a client id is that client's. If two people get one id, one can take the other's place when he falls silent.
- Browsers must reach the door themselves. Behind a proxy that carries `/ws` all players have the proxy's address, and 128 of
  them are all there may be.
- `Players` is for the whole gateway, on WebTransport and again on WebSockets. Each thread of the core has room for all of
  them: about half a megabyte for each player and 512 more, and three files for each player. Four threads for 1,000 players
  take 3 GB and 12,000 files.
- With more than some hundred players on two threads, set `Core.BundlePort`. Without it every packet is a datagram of its own,
  and 1,000 players in a busy game are more than two threads carry.
- Off Linux a WebSocket that has died is noticed only when its buffer is full.

## Many players' packets in one datagram

Between a gateway and a server on one machine, `Core.BundlePort` puts the packets of many players into one datagram over the
loopback, which is where most of the time goes otherwise. The server's half is
`rocketnet_server_set_datagram_hooks` with [server_bundle.h](core/server_bundle.h), which describes the format. Each side says
that it reads bundles before the other sends one, so either may start first.

## Tests

`bash gateway/test/run.sh <deps> [tla2tools.jar]` runs everything that needs no second machine. By hand, on a machine of
your own: `gateway_soak.sh`, `gateway_return.sh` (everybody drops and comes back at once), `fuzz.sh`, and `quic_browser.cjs`
with a real browser.

## Not there

HTTP polling, IPv6 to the browser, and WebTransport streams. The certificate with a name is read once, at the start: a
gateway that would outlive it has to be replaced.
