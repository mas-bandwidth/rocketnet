# RN-1: RocketNet connection layer

Version: 1.2<br>
Status: normative<br>
Companion documents: RN-2 (`MESSAGES.md`), the message layer; RN-R
(`RATIONALE.md`), informative rationale.

Abstract. RN-1 specifies a secure client/server connection protocol over UDP:
a connect token minted by a backend, an address-validated handshake, sealed
packets with per-connection keys, replay protection and acknowledgement.
Its byte layouts and state rules define the shared contract
for independently implemented clients, servers and backends.

<a id="t1"></a>
## t1. Introduction, scope, terminology and conventions

<a id="t1.1"></a>
### t1.1. Requirements language

The key words "MUST", "MUST NOT", "REQUIRED", "SHALL", "SHALL NOT",
"SHOULD", "SHOULD NOT", "RECOMMENDED", "NOT RECOMMENDED", "MAY", and
"OPTIONAL" in this document and in RN-2 are to be interpreted as described in
BCP 14 (RFC 2119, RFC 8174) when, and only when, they appear in all capitals,
as shown here.

<a id="t1.2"></a>
### t1.2. Scope

RN-1 specifies the bytes on the wire, the order of every check a receiver
makes, the key schedule, the states of a connection and the defaults of every
tunable value of the connection layer. It specifies the interface RN-2 relies
on ([t20 Conformance](#t20) lists what an implementation claims).

RN-1 does not specify:

1. how a backend authenticates a player or chooses a server;
2. how a server key travels between a server's host and the backend, except
   for the requirements on that channel ([t6.6 Server keys](#t6.6));
3. the transports that carry the bytes. Every transport carries the same
   bytes, and nothing in RN-1 varies by transport except where a server's
   transport drops a datagram for its size before the shared checks
   ([t10 Receive processing](#t10), rule 2);
4. the content of a payload. A payload is opaque to RN-1; RN-2 specifies the
   message layer carried inside it.

<a id="t1.3"></a>
### t1.3. Terminology

| Term | Meaning |
|---|---|
| backend | the service that mints connect tokens. It holds every server key of its deployment, or the master key they derive from. |
| server | the endpoint that accepts connections. It holds its own server key and no other long-term key. |
| client | the endpoint that initiates a connection with a connect token. |
| endpoint | a client or a server. |
| transport | a selectable packet carrier of an implementation (for example `xdp`, `gso`, `msgx`, `portable`), chosen by name in the endpoint's configuration. |
| connect token | the fixed-size credential a backend gives a client ([t6 Connect token](#t6)). |
| slot | one of a server's connection places, indexed from 0 below `max_clients`. |
| connection | one client's session with one server, from the request that creates its mapping to its end. |
| attempt | one run of the client handshake, with a fresh connection salt. |
| key phase | the handshake phase or the session phase of a connection; each has its own keys and sequences. |
| sequence | the per-packet counter of one direction of one key phase ([t4 Wire encoding primitives](#t4)). |
| session packet | a packet of type 4, 5, 6 or 8. |
| payload | the application bytes of a type 5 packet. |
| sealed | encrypted and authenticated with the AEAD of [t9 Packet protection](#t9). |
| sealed to the server | encrypted and authenticated with `crypto_aead_xchacha20poly1305_ietf` under the server key of that one server ([t6 Connect token](#t6)). |
| drop | discard a packet with no reply and no change of state, and count it ([t18 Error handling and counters](#t18)). |
| time | a value in seconds that the application passes to the endpoint on each update. |

<a id="t1.4"></a>
### t1.4. Conventions

These conventions apply to every structure in RN-1 and RN-2, and no section
restates them.

1. Every multi-byte integer is little-endian. This includes port numbers, the
   16-bit groups of an IPv6 address, nonces formed from sequences, and
   associated data passed to an AEAD.
2. Every structure is packed: fields lie end to end at the offsets their
   sizes imply, with no padding. Where a structure is longer than its fields,
   the remainder is a named `zero[n]` field.
3. A sender MUST write every `zero[n]` field as zero bytes. A receiver MUST
   drop a structure whose `zero[n]` field is not all zero, unless the section
   that defines it says otherwise.
4. Every size is in bytes unless its unit is named.
5. Timestamps on the wire are unsigned 64-bit counts of seconds since the
   unix epoch.
6. Elapsed time is an input. An endpoint MUST take the current time as an
   argument of its update, and MUST NOT derive a protocol decision from a
   clock it reads itself, with the one exception of the token clock. The
   token clock is the time an endpoint compares with connect token and
   cookie timestamps: its token epoch plus the time of its most recent
   update, in whole seconds. The token epoch is a unix time the application
   MAY configure; when it does not, the endpoint takes it from one reading of
   the wall clock, less the update time at that reading, once at a server's
   first update after each start and once at each client connect. That
   reading is the only clock reading a protocol decision derives from.
7. Cryptographic primitives are those of libsodium, named by function, with
   the sizes of [t3 Constants and registries](#t3):
   `crypto_aead_xchacha20poly1305_ietf` (XChaCha20-Poly1305, IETF),
   `crypto_scalarmult` (X25519), `crypto_generichash` (BLAKE2b),
   `crypto_shorthash` (SipHash-2-4) and
   `crypto_aead_chacha20poly1305_ietf` (ChaCha20-Poly1305, IETF). The
   connect token uses no signature and no public-key encryption.
8. `a ‖ b` is the concatenation of byte strings `a` and `b`.

<a id="t1.5"></a>
### t1.5. How to read this document

Each section states its rule first, then its fields, then its states, then its
vectors. A constant is named by its row in
[t3 Constants and registries](#t3) and never repeated. The reasons are in
RN-R under the same section id; [RN-R t1 Introduction, scope, terminology and conventions](RATIONALE.md#t1)
explains this layout.

The section ids `t8.10` and `t16` are not assigned. They named the connection
payload fragment packet (type 9) and fragmentation and reassembly, which an
earlier revision removed. A removed id is never reused, so the gaps are
intentional. Packet type 9 is assigned again, to the connection probe of
[t8.13 Connection probe packet (type 9)](#t8.13), and type 10 is the first
reserved packet type.

<a id="t2"></a>
## t2. Architecture and key inventory

<a id="t2.1"></a>
### t2.1. Components

RN-1 has three parties:

1. The backend authenticates players, decides which server a player joins,
   and mints connect tokens. It holds the server key of every server it mints
   for: each one derived from its master key, or registered with it by the
   server's host.
2. A server accepts connections. It holds its own server key, shared with the
   backend and with no other server, and no other long-term key.
3. A client connects with a connect token it receives from the backend over a
   confidential, authenticated channel outside RN-1 (for example HTTPS).

RN-1 uses no signature and no public-key encryption for authorization. A
connect token is sealed with an authenticated cipher under the key of the one
server it names; that seal is both its secrecy and its proof of origin.

A connection proceeds in this order:

1. The client authenticates with the backend and asks to play.
2. The backend mints a connect token for one server and returns it to the
   client.
3. The client runs the handshake of [t11 Handshake: client](#t11) against
   that server; the server runs [t12 Handshake: server](#t12).
4. Client and server exchange sealed session packets
   ([t13 Session: keep-alive, timeout, disconnect, slot reset](#t13)).

<a id="t2.2"></a>
### t2.2. Key inventory

Every key in RN-1 is listed here. An implementation MUST NOT hold, derive or
transmit a key this table does not list, and MUST NOT let a key leave the
party the table names as its holder, except as the table states.

| Key | Holder | Primitive | Size row | Lifetime | Leaves the holder |
|---|---|---|---|---|---|
| master key | backend | BLAKE2b key | master key | long term | never |
| server key | one server and the backend | XChaCha20-Poly1305 key | server key | long term | from the backend to the server as configuration, or from the server's host to the backend over the registration channel; never to a client and never to another server |
| cookie key | one server | BLAKE2b key | BLAKE2b key | one rotation period | never; never stored |
| lookup keys, one for each keyed lookup table the server holds | one server | SipHash-2-4 key | SipHash key | one server run | never |
| token keys (client to server, server to client) | the backend, then one client and one server | ChaCha20-Poly1305 key input | token key | one connect token | inside the connect token: in clear to the client, sealed to the server |
| token nonce | the backend, then one client and one server | XChaCha20-Poly1305 nonce | token nonce | one connect token | in clear inside the connect token |
| ephemeral keypair | one client attempt, one server mapping | X25519 | X25519 secret key | one attempt | the public half, in handshake packets |
| derived keys (four per connection) | one client, one server | ChaCha20-Poly1305 key | AEAD key | one connection | never |
| prefilter magic | backend, servers, clients of one deployment | SipHash-2-4 key of [t5.1 Keyed epochs (optional extension)](#t5.1) | SipHash key | one magic generation | as configuration |

Rules:

1. A server MUST trust no byte of a connect token's sealed block, and no
   public field of the token past the cheap checks of
   [t6.4 Verification and refusal order](#t6.4), until the sealed block has
   opened under its own server key with the token's public fields as
   associated data. That open is the token's authorization: only a holder of
   the server key could have sealed it, and it fails if any public field was
   changed.
2. A server key MUST be 32 bytes from a cryptographically secure random
   source, or derived from the master key as
   [t6.6 Server keys](#t6.6) states. Two servers MUST NOT share a server key.
   The channel that carries a server key between a host and the backend MUST
   be confidential, integrity-protected, and authenticated in both
   directions; its form is outside RN-1, and
   [t6.6 Server keys](#t6.6) states the requirements on it.
3. A server MUST generate its cookie key and its lookup keys from a
   cryptographically secure random source at start, and MUST NOT write either
   to storage.
4. Two secrets are shared between parties: each server key, between one
   server and the backend, and the prefilter magic, across a deployment. No
   key, token or derivation in RN-1 depends on the prefilter magic, and every
   guarantee of RN-1
   other than flood rejection holds when it is disclosed
   ([t5 Prefilter header](#t5)).
5. An endpoint MUST erase an ephemeral secret key, and every derived key, when
   the attempt or connection that owns it ends
   ([t7 Key schedule](#t7)).

<a id="t2.3"></a>
### t2.3. Configuration surface

A client is configured by one client configuration and a server by one
server configuration. Each configuration declares every field once, with its
type, default and valid range. The fields of the connection layer are the
table below; the fields of the message layer, including its send budgets, are
declared in the RN-2 section that owns each one. These rules bind every field
of both configurations:

1. Every field MUST have an environment variable that overrides it, named
   `ROCKETNET_SERVER_` or `ROCKETNET_CLIENT_` followed by the field name in
   upper case (the server field `max_clients` is `ROCKETNET_SERVER_MAX_CLIENTS`).
   Fields that hold a callback or a pointer, and the configuration's
   `config_bytes` size marker, are exempt. Each exempt
   field MUST be stated as exempt where it is declared.
2. Precedence is default, then configuration struct, then environment: a
   value from the environment replaces a value from the struct, which
   replaces the default.
3. An environment value is parsed by the field's type: an integer field as a
   decimal integer with an optional leading minus sign; an integer list field
   as one or more decimal integers joined by single commas, with no spaces;
   an unsigned 64-bit field as a decimal integer; a bytes field as standard base64 (RFC 4648,
   section 4, with padding) that decodes to exactly the field's size; a string
   field as its bytes, at most the field's capacity. An endpoint MUST refuse to
   create, naming the variable, when a value does not parse. An empty value
   is treated as an unset variable, with one log line.
4. An endpoint MUST log each environment override at create, naming the
   variable and the value it displaced. In override logs and refusal
   diagnostics, an endpoint MUST redact values that hold secret material.
5. An endpoint MUST refuse to create, with an error naming the field, when any
   field holds a value outside its valid range, from the struct or from the
   environment alike. It MUST NOT clamp or otherwise correct a value.
6. An endpoint MUST resolve its configuration completely, every field through
   rule 2, once at create, before it validates the configuration and before
   it sizes any memory from it. It MUST keep that one resolved configuration
   for its lifetime: client connect and server start MUST NOT read the
   environment again, so a variable changed after create has no effect on
   that endpoint.

The fields of the connection layer. A Value of `none` is a field with no
numeric default: a key the deployment sets, or a bytes field whose unset
value its range cell names. Where a range admits 0, a value of 0 selects the
field's default.

| Name | Value | Type | Environment variable | Valid range |
|---|---|---|---|---|
| server protocol_id | `0` | u64 | `ROCKETNET_SERVER_PROTOCOL_ID` | nonzero; equal to the connect token's protocol id |
| server max_clients | `1000` | integer | `ROCKETNET_SERVER_MAX_CLIENTS` | 1 to the server max_clients limit |
| server max_clients limit | `1000` | integer | none: fixed when the implementation is built | at most 262144 in low bandwidth mode and 32768 otherwise; the Value is the limit of a default build |
| server packet_filter | `none` | bytes[4] | `ROCKETNET_SERVER_PACKET_FILTER` | 4 bytes; unset, the embedded test title's unkeyed filter value of [t5 Prefilter header](#t5), which a build without the development flag refuses at create |
| server server_key | `none` | bytes[32] | `ROCKETNET_SERVER_SERVER_KEY` | the server key of [t6.6 Server keys](#t6.6); not all zero; secret, redacted in every log (rule 4) |
| server transport | `"auto"` | string | `ROCKETNET_SERVER_TRANSPORT` | [t2.4 Transport selection](#t2.4) |
| server ipv4_address and ipv6_address, create arguments | none | string | `ROCKETNET_SERVER_IPV4_ADDRESS` and `ROCKETNET_SERVER_IPV6_ADDRESS` | an address and port of that family, or NULL; not both NULL |
| server max_timeout_seconds | `60` | integer | `ROCKETNET_SERVER_MAX_TIMEOUT_SECONDS` | 1 to 3600 |
| server handshake_deadline_seconds | `5` | integer | `ROCKETNET_SERVER_HANDSHAKE_DEADLINE_SECONDS` | 1 to 60 |
| server link_mtus | `1500` | integer list | `ROCKETNET_SERVER_LINK_MTUS` | 1 to 8 entries, largest first, each below the one before it, from 546 to 1500 |
| client packet_filter | `none` | bytes[4] | `ROCKETNET_CLIENT_PACKET_FILTER` | 4 bytes; unset, the embedded test title's unkeyed filter value of [t5 Prefilter header](#t5), which a build without the development flag refuses at create |
| client transport | `"auto"` | string | `ROCKETNET_CLIENT_TRANSPORT` | [t2.4 Transport selection](#t2.4) |
| client link_mtus | `1500` | integer list | `ROCKETNET_CLIENT_LINK_MTUS` | 1 to 8 entries, largest first, each below the one before it, from 546 to 1500 |

The server max_clients limit is not a protocol value. An implementation fixes
it when it is built, at most 262144, and refuses at create a max_clients above
it (rule 5). The server max_clients default is `1000`, or the limit when the
limit is smaller. The reference implementation's default build fixes `1000`,
and it accepts a built limit from 512 to 262144. Above 32768 slots the server
and client MUST enable low bandwidth. Loopback and IOCP remain limited to 32768.

Create checks every field against its range but two. A server checks that it
holds a server key that is not all zero and that its protocol_id is nonzero
when it starts, not at create, and refuses that start naming the field; until
then a server created with either unset is valid. An endpoint opens its
transport later too, when a client connects or a server starts
([t2.4 Transport selection](#t2.4)).

The server key is fixed at create. A server never generates one: the
deployment supplies it, from the struct or the environment, so that the
backend that mints for the server already holds it
([t6.6 Server keys](#t6.6)). The server MUST copy it at create and MUST erase
its owned copy when it is destroyed; the application remains responsible for
its own copy.

The link MTU list of each endpoint is the IP MTUs of the links its path may
cross, largest first; its Value is the default, the one entry 1500, which
sends no probe and changes nothing on the wire. An endpoint MUST refuse to
create with a list that has no entry or more than eight, an entry not below
the one before it, an entry above 1500, or an entry below 546, the floor of
this revision (a 546-byte IPv4 link carries every handshake packet). The reference
implementation refuses each with its own status (`LINK_MTUS_EMPTY`,
`LINK_MTUS_NOT_DESCENDING`, `LINK_MTUS_TOO_LARGE`, `LINK_MTUS_TOO_SMALL`),
and with `LINK_MTUS_TOO_SMALL_FOR_MESSAGES` a list whose smallest packet
size cannot carry the largest message in the reliable window
([RN-2 m2.2 Constants](MESSAGES.md#m2.2)). The packet sizes a list gives,
and the probe that raises a connection to a larger one, are
[t11.4 Path probe](#t11.4). The client and the server SHOULD hold the same
list: a server answers a large probe, accepts a response and raises a
connection only at a packet size its own list gives.

An implementation MAY add fields of its own (for example a count of kernel
queues for one transport); each one keeps rules 1 to 5.

<a id="t2.4"></a>
### t2.4. Transport selection

The field `transport` selects the transport that carries the endpoint's
packets. A transport never changes a byte on the wire. A transport is
applicable to an endpoint when the implementation offers it for that
endpoint's role (client or server) on the platform it runs on. A transport
that the implementation documents as pin-only (for example an in-process
loopback for tests) is never part of an `auto` order and is applicable only
as the sole name of a list. An implementation with exactly one transport MAY
ignore rules 1 to 5 and keeps rules 6 and 7.

Create parses the value: rules 1 and 2 fail the create. The transport is
tried and opened when a client connects or a server starts, so in rules 3 to 6
and 8 the create is that connect or start, and a failure they name fails it.

1. The value is `auto`, or empty, or an ordered, comma-separated list of
   transport names. `auto` and the empty value MUST expand to the
   implementation's documented order for that endpoint's role on that
   platform. `auto` is valid only as the whole value: a list that holds
   `auto` beside any other name, or holds an empty name, MUST fail the
   create, naming the fault.
2. A name the implementation does not know MUST fail the create, listing the
   valid transport names, whatever the length of the list.
3. A list of one applicable name is a pin. The endpoint MUST create on that
   transport or fail the create naming the transport and why it refused. A
   pin never falls to another transport. A list of one name that is not
   applicable is not a pin: rule 4 applies to it as to any list that names
   no applicable transport.
4. A list of transport names MUST be tried left to right, nothing
   appended and nothing reordered; the first applicable transport that
   succeeds carries the endpoint. A name that is not applicable MUST be
   skipped with one log line. When no name in the list is applicable,
   whatever the length of the list, the endpoint MUST fall to its `auto`
   order, with one warning naming the list and that order, so that one
   configuration line can be deployed to endpoints it does not address. When
   at least one name is applicable and every applicable name refuses, the
   endpoint MUST fail the create, naming each refusal apart from each skip.
5. A transport MUST NOT change machine state (kernel parameters, queue
   configuration, interrupt affinity) at create. It checks its conditions,
   and refuses by name when one is unmet.
6. An endpoint MUST report the name of the transport that carries it, and
   MUST log at create the chosen transport and the reason each earlier
   candidate was skipped or refused.
7. A server transport that sends several of one destination's packets as one
   segmented send scopes a refusal of that send to its destination. When the
   operating system refuses a segmented send for its destination (its route
   cannot carry one), the transport MUST send those packets unsegmented, MUST
   NOT drop them for that refusal, and MUST NOT send any other destination's
   packets unsegmented because of it. A transport MAY stop segmenting for
   every destination only when segmented sends to several destinations were
   refused and none was ever accepted, so that the operating system itself
   cannot segment.
8. A transport that fails to open for want of memory does not refuse. The
   endpoint MUST end the opening with that failure, and MUST NOT fall to a
   later transport of the list, to its `auto` order, or to the other address
   family.

<a id="t3"></a>
## t3. Constants and registries

Every protocol-wide constant and registry entry of RN-1 is a row of the table
below, while section-specific constants, derived wire sizes, state numbers and
limits are rows of the pinned tables in their defining sections; every
configuration field and its default is a row of the table in
[t2.3 Configuration surface](#t2.3). A section that uses a value names its
row. An implementation MUST use every row of this table and of each section's
pinned tables exactly. A row of kind `protocol value` is a rate, a count or a
size the protocol fixes rather than a wire format; it is not configurable in
this revision.

Registry rules:

1. A receiver MUST drop a packet whose type is the first reserved packet type
   or above.
2. Version, packet types and key derivation labels are assigned only by a
   revision of RN-1. A revision that changes any byte on the wire MUST assign
   a new version.
3. Each key derivation label is 8 ASCII bytes with no terminating zero.

| Name | Value | Unit | Kind | Defined in |
|---|---|---|---|---|
| version | `0x1737BC9C` | | version | [t6 Connect token](#t6) |
| connection request packet | `0` | | packet type | [t8 Packet formats](#t8) |
| connection denied packet | `1` | | packet type | [t8 Packet formats](#t8) |
| connection challenge packet | `2` | | packet type | [t8 Packet formats](#t8) |
| connection response packet | `3` | | packet type | [t8 Packet formats](#t8) |
| connection keep-alive packet | `4` | | packet type | [t8 Packet formats](#t8) |
| connection payload packet | `5` | | packet type | [t8 Packet formats](#t8) |
| connection disconnect packet | `6` | | packet type | [t8 Packet formats](#t8) |
| connection cookie packet | `7` | | packet type | [t8 Packet formats](#t8) |
| connection ack packet | `8` | | packet type | [t8 Packet formats](#t8) |
| connection probe packet | `9` | | packet type | [t8 Packet formats](#t8) |
| first reserved packet type | `10` | | packet type | [t10 Receive processing](#t10) |
| unkeyed filter epoch | `0` | | registry | [t5 Prefilter header](#t5) |
| handshake client to server label | `"RKTNHNDC"` | | key derivation label | [t7 Key schedule](#t7) |
| handshake server to client label | `"RKTNHNDS"` | | key derivation label | [t7 Key schedule](#t7) |
| session client to server label | `"RKTNSESC"` | | key derivation label | [t7 Key schedule](#t7) |
| session server to client label | `"RKTNSESS"` | | key derivation label | [t7 Key schedule](#t7) |
| server key derivation label | `"RKTNSKEY"` | | key derivation label | [t6 Connect token](#t6) |
| server key id label | `"RKTNKYID"` | | key derivation label | [t6 Connect token](#t6) |
| master key | `32` | bytes | size | [t2 Architecture and key inventory](#t2) |
| server key | `32` | bytes | size | [t2 Architecture and key inventory](#t2) |
| server key id | `8` | bytes | size | [t6 Connect token](#t6) |
| token nonce | `24` | bytes | size | [t6 Connect token](#t6) |
| X25519 public key | `32` | bytes | size | [t2 Architecture and key inventory](#t2) |
| X25519 secret key | `32` | bytes | size | [t2 Architecture and key inventory](#t2) |
| AEAD key | `32` | bytes | size | [t9 Packet protection](#t9) |
| AEAD nonce | `12` | bytes | size | [t9 Packet protection](#t9) |
| AEAD tag | `16` | bytes | size | [t9 Packet protection](#t9) |
| BLAKE2b key | `32` | bytes | size | [t7 Key schedule](#t7) |
| SipHash key | `16` | bytes | size | [t2 Architecture and key inventory](#t2) |
| prefilter header | `6` | bytes | size | [t5 Prefilter header](#t5) |
| filter value | `4` | bytes | size | [t5 Prefilter header](#t5) |
| sequence | `4` | bytes | size | [t4 Wire encoding primitives](#t4) |
| per-packet overhead | `26` | bytes | size | [t8 Packet formats](#t8) |
| associated data | `21` | bytes | size | [t9 Packet protection](#t9) |
| associated data with ephemeral key | `53` | bytes | size | [t9 Packet protection](#t9) |
| connection salt | `8` | bytes | size | [t7 Key schedule](#t7) |
| session nonce | `8` | bytes | size | [t7 Key schedule](#t7) |
| connect token | `312` | bytes | size | [t6 Connect token](#t6) |
| connect data | `248` | bytes | size | [t6 Connect token](#t6) |
| token associated data | `72` | bytes | size | [t6 Connect token](#t6) |
| sealed block | `152` | bytes | size | [t6 Connect token](#t6) |
| private block | `136` | bytes | size | [t6 Connect token](#t6) |
| user data | `64` | bytes | size | [t6 Connect token](#t6) |
| token key | `32` | bytes | size | [t6 Connect token](#t6) |
| token identifier | `16` | bytes | size | [t6 Connect token](#t6) |
| ack block minimum | `7` | bytes | size | [t15 Acknowledgement](#t15) |
| link MTU | `1500` | bytes | size | [t8 Packet formats](#t8) |
| receive ceiling | `1452` | bytes | size | [t10 Receive processing](#t10) |
| maximum packet size limit | `1452` | bytes | size | [t8 Packet formats](#t8) |
| payload capacity | `1416` | bytes | size | [t8 Packet formats](#t8) |
| received payload maximum | `1416` | bytes | size | [t10 Receive processing](#t10) |
| maximum packet size | `1452` | bytes | protocol value | [t8 Packet formats](#t8) |
| replay window depth minimum | `4096` | sequences | size | [t14 Replay protection](#t14) |
| replay window depth maximum | `32768` | sequences | size | [t14 Replay protection](#t14) |
| cookie lifetime | `3` | seconds | protocol value | [t12 Handshake: server](#t12) |
| cookie key rotation | `60` | seconds | protocol value | [t12 Handshake: server](#t12) |
| server redundant disconnect packets | `10` | packets | protocol value | [t13 Session: keep-alive, timeout, disconnect, slot reset](#t13) |
| client redundant disconnect packets | `10` | packets | protocol value | [t13 Session: keep-alive, timeout, disconnect, slot reset](#t13) |
| ack debt threshold | `1` | packet | protocol value | [t15 Acknowledgement](#t15) |
| used-token history per slot | `8` | entries | protocol value | [t12 Handshake: server](#t12) |
| slot count maximum | `262144` | slots | protocol value | [t10 Receive processing](#t10) |

The maximum applies when both endpoints enable low bandwidth. Otherwise
the slot count MUST NOT exceed 32768.

The token identifier of a connect token is the BLAKE2b hash, of token
identifier size and with no key, of the token's connect data. For the
frozen connect token of [t6 Connect token](#t6) it is:

```vector t3.token-identifier
input: connect data, bytes 0 to 247 of the frozen connect token
input: crypto_generichash, output 16 bytes, no key
d4 cb 5a c5 a5 1e 3c 62 31 3e 9b 64 78 1d d0 da
```

<a id="t4"></a>
## t4. Wire encoding primitives

1. A sender MUST write the packet sequence in the `sequence` field of
   [t3 Constants and registries](#t3) as the low half of the 64-bit sequence,
   least-significant byte first. A sender MUST NOT emit a packet whose
   sequence is zero.
2. A receiver MUST reconstruct the 64-bit sequence from that field before any
   replay check or AEAD open. Let `expected` be the highest sequence the
   receiver has successfully opened in that direction and key phase, plus
   one; when nothing has been opened, `expected` is one. Among all 64-bit
   values whose low half equals the wire field, the receiver MUST take the
   value nearest to `expected`, and on an exact tie it MUST take the larger.
3. A receiver MUST ignore a packet whose reconstructed sequence is zero.
   Zero is never a valid sequence and is never sent.
4. An address on the wire is one family byte, the address bytes and the port,
   packed with no padding. A sender MUST write family `1` with the four IPv4
   octets in order, or family `2` with the eight IPv6 groups as sixteen-bit
   values, each group little-endian, and MUST NOT write any other family. The
   port is a sixteen-bit value, little-endian.

The sequence field of a sealed packet:

       0                   1                   2                   3
       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
      |                    sequence, low half (u32)                   |
      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| sequence | 0 | 4 | u32 | low half of the packet sequence | any; a reconstructed value of zero is ignored |

The address encoding:

       0                   1                   2                   3
       0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
      |    family     |                                               |
      +-+-+-+-+-+-+-+-+                                               +
      |                    address (4 or 16 bytes)                    |
      +                               +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
      |                               |             port              |
      +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| family | 0 | 1 | u8 | address family | `1` (IPv4), `2` (IPv6) |
| address | 1 | 4 or 16 | bytes[4] or bytes[16] | four IPv4 octets in order, or eight IPv6 groups little-endian | 4 bytes for family `1`, 16 for family `2` |
| port | 5 or 17 | 2 | u16 | UDP port | any |

| Name | Value | Unit | Meaning |
|---|---|---|---|
| address family IPv4 | `1` | number | family byte of an IPv4 address |
| address family IPv6 | `2` | number | family byte of an IPv6 address |
| encoded IPv4 address | `7` | bytes | family byte, four address octets, port |
| encoded IPv6 address | `19` | bytes | family byte, eight address groups, port |

The sequence is reconstructed at the start of a key phase:

```vector t4.sequence-start
input: highest opened sequence 0, wire field 1
01 00 00 00 00 00 00 00
```

In steady state:

```vector t4.sequence-steady
input: highest opened sequence 999, wire field 1000
e8 03 00 00 00 00 00 00
```

At an exact tie of half the field's range in each direction, the larger wins:

```vector t4.sequence-tie
input: highest opened sequence 0x17fffffff, wire field 0
00 00 00 00 02 00 00 00
```

Across the field's wrap:

```vector t4.sequence-wrap
input: highest opened sequence 0xffffffff, wire field 0
00 00 00 00 01 00 00 00
```

A wire field of zero with nothing opened reconstructs to zero and is ignored:

```vector t4.sequence-zero
input: highest opened sequence 0, wire field 0
00 00 00 00 00 00 00 00
```

An IPv4 address, 198.51.100.7 port 56789:

```vector t4.address-ipv4
input: address 198.51.100.7, port 56789
01 c6 33 64 07 d5 dd
```

An IPv6 address, 2001:db8::7 port 56789:

```vector t4.address-ipv6
input: address 2001:db8::7, port 56789
02 01 20 b8 0d 00 00 00 00 00 00 00 00 00 00 07
00 d5 dd
```

<a id="t5"></a>
## t5. Prefilter header

Every packet a sender emits carries this header, and a receiver reads it
before any other field. Its size is the row named prefilter header in
[t3 Constants and registries](#t3).

1. A sender MUST begin every packet with the prefilter header.
2. A receiver MUST read the packet type from byte offset 0, the filter epoch
   from byte offset 1, and the filter value from byte offsets 2 through 5. A
   receiver MUST NOT read a prefilter field at any other offset.
3. A receiver MUST apply the checks of this section in the order given, before
   any per-type check and before any cryptographic operation.
4. A receiver MUST refuse a packet shorter than the prefilter header as too
   short.
5. A receiver MUST refuse a packet longer than the receive ceiling, the row
   named receive ceiling in [t3 Constants and registries](#t3), as too large.
6. A receiver MUST refuse a packet whose filter epoch is not the unkeyed
   filter epoch, the row named unkeyed filter epoch in
   [t3 Constants and registries](#t3), as a wrong epoch. A receiver that
   implements [t5.1 Keyed epochs (optional extension)](#t5.1) applies the
   epoch rules of that subsection in place of this rule, and for a keyed
   epoch compares the filter value with the value that subsection computes
   in place of the unkeyed filter value of rule 7.
7. A receiver MUST refuse a packet whose filter value does not equal the
   receiver's unkeyed filter value as a wrong value.
8. A receiver MUST return the packet type byte of a packet that passes every
   check to the next processing step.
9. A refusal MUST be silent: the receiver MUST NOT send a response.
10. The unkeyed filter value MUST be a 32-bit per-title constant agreed by
    value. A receiver MUST NOT derive it from the packet, from an address or
    from a port.
11. An implementation MUST take the unkeyed filter value from the field of
    [t2.3 Configuration surface](#t2.3).
12. The unkeyed filter value of the embedded test title is the value carried
    by the accept vector below.

Fields:

    0                   1                   2                   3
    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |  packet type  |  filter epoch |      filter value [0..1]      |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |      filter value [2..3]      |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | the type of the packet that follows | 0 to 8; the per-type checks are later |
| filter epoch | 1 | 1 | u8 | the rule that produced the filter value | 0, or 1 to 255 under [t5.1 Keyed epochs (optional extension)](#t5.1) |
| filter value | 2 | 4 | bytes[4] | the unkeyed tag or a keyed MAC | any 4 bytes |

Every constant this section states is a row of the table below.

| Name | Value | Unit | Kind |
|---|---|---|---|
| packet type field width | `1` | bytes | size |
| filter epoch field width | `1` | bytes | size |
| filter value field width | `4` | bytes | size |
| prefilter header width | `6` | bytes | size |
| first keyed filter epoch | `1` | | registry |
| last keyed filter epoch | `255` | | registry |
| keyed filter input width | `7` | bytes | size |

<a id="t5.1"></a>
### t5.1. Keyed epochs (optional extension)

This subsection is an optional extension. It is not part of conformance: an
implementation that omits it conforms to this standard. The reference
implementation does not implement it: it writes the unkeyed filter epoch and
refuses every keyed epoch as a wrong epoch by rule 6 of
[t5 Prefilter header](#t5). No vector covers keyed epochs; the vectors below
are those of the unkeyed rules of [t5 Prefilter header](#t5).

An implementation MAY accept filter epochs from the row named first keyed
filter epoch through the row named last keyed filter epoch in the table above.
A receiver that accepts them MUST hold a prefilter magic for each epoch it
accepts, and MUST compute the expected filter value as the low 4 bytes,
little-endian, of SipHash-2-4 under that magic over the keyed filter input:
the packet type, the packet length as a little-endian 16-bit value, then the
first 4 bytes after the prefilter header. The packet length is the length of
the whole packet in bytes. The 4 bytes after the prefilter header are read at
the same offset for every packet type.

A receiver that accepts keyed epochs MUST refuse a packet whose filter epoch
names no magic it holds, before computing any MAC, and MUST refuse a packet
shorter than the prefilter header plus the 4 bytes the keyed filter input
covers, before computing any MAC. It MUST compare the computed value with the
packet's filter value in constant time. It MUST NOT accept the unkeyed filter
epoch.

A sender that uses keyed epochs MUST use the generation most recently
distributed to it. Generations MUST advance by one from the first keyed filter
epoch and MUST wrap from the last keyed filter epoch back to the first; the
unkeyed filter epoch MUST NOT name a generation.

An implementation MUST NOT ship a default prefilter magic.

Vectors:

Each vector states the packet a receiver is given and the packet's bytes. The
accept vector is the header a sender writes, and a receiver returns packet
type 5 for it. The reject vector `t5.reject-short` is refused as too short,
`t5.reject-long` as too large, `t5.reject-epoch` as a wrong epoch and
`t5.reject-value` as a wrong value.

```vector t5.unkeyed-accept
packet type: 5
filter epoch: 0
filter value: the embedded test filter value
packet length: 6
05 00 b7 59 01 00
```

```vector t5.reject-short
packet type: 5
filter epoch: 0
filter value: the embedded test filter value
packet length: 5
05 00 b7 59 01
```

```vector t5.reject-long
packet type: 5
filter epoch: 0
filter value: the embedded test filter value
packet length: 1453
05 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00
```

```vector t5.reject-epoch
packet type: 5
filter epoch: 1
filter value: the embedded test filter value
packet length: 6
05 01 b7 59 01 00
```

```vector t5.reject-value
packet type: 5
filter epoch: 0
filter value: 00 00 00 00
packet length: 6
05 00 00 00 00 00
```

<a id="t6"></a>
## t6. Connect token

A connect token is a fixed-size credential that a backend gives to a client. It names one server and carries the keys the client and that server use to establish a session. A server MUST accept a connection request only after it verifies the request's token as this section specifies.

The token is symmetric. The backend seals the token's private block with XChaCha20-Poly1305 (IETF) under the server key of the one server the token names, with the token's public fields as associated data. The one open gives the server three things at once: the private block is confidential, the token came from a holder of that server key, and no public field was changed. No signature and no public-key encryption is involved, so the token's security rests only on the 256-bit server key and the AEAD, not on any elliptic curve.

1. A token MUST be exactly the `connect token` size of [t3 Constants and registries](#t3) long. Every byte of the token is part of the layout below; there is no variable-length field.
2. The version field MUST hold the `version` value of [t3 Constants and registries](#t3). The protocol performs no version negotiation and defines no mode by version. A server MUST ignore a connection request whose token carries any other version, and MUST NOT accept a token of an earlier version alongside this one: an earlier token is refused, never interpreted, so there is nothing to downgrade to.
3. The backend MUST write the session keys twice: in the clear for the client, and inside the sealed block for the server. A client holds no server key and MUST NOT try to open the sealed block; it trusts the clear copy because the secure channel delivered the token. A tampered clear copy causes the handshake to fail and nothing worse. Because the client's copy is in the clear, a recorded session is only as confidential as the channel that delivered the connect token v3: a channel over the public internet that delivers connect token v3 to clients SHOULD be TLS 1.3 whose key exchange is the hybrid post-quantum group X25519MLKEM768, so that a recorded delivery and a recorded session stay confidential if X25519 alone is later broken.
4. The token identifier MUST be the BLAKE2b hash, of the `token identifier` size of [t3 Constants and registries](#t3) and with no key, of the connect data. The identifier is content-determined; since the connect data holds the token's random nonce, two tokens never share it.

<a id="t6.1"></a>
### t6.1. Private connect token data

The private connect token data is the block that only the target server reads. Before sealing it is:

```
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                          client id                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   client to server key                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   server to client key                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                        user data                             |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| client id | 0 | 8 | u64 | the identity the backend keys on | any |
| client to server key | 8 | 32 | bytes[32] | the session key from client to server | any |
| server to client key | 40 | 32 | bytes[32] | the session key from server to client | any |
| user data | 72 | 64 | bytes[64] | application-defined data bound to the session | any |

The private block is the `private block` size of [t3 Constants and registries](#t3). It carries no copy of a public field: the associated data binds every public field to the seal, so a copy would add nothing.

User data is for small items: an index or key into the backend's own records, such as a session key or a user hash, not the data itself. The game server uses that key to fetch whatever else it needs from the backend after connect, so the `user data` size of [t3 Constants and registries](#t3) is enough.

A backend MUST seal this block with `crypto_aead_xchacha20poly1305_ietf_encrypt`: the key is the server key of the server the token names, the nonce is the token nonce of [t6.2 Connect data](#t6.2), and the associated data is the token associated data, bytes 0 to 71 of the connect data. The sealed block is the ciphertext followed by the 16-byte tag: the `sealed block` size of [t3 Constants and registries](#t3), the private block plus the `AEAD tag` size. A server MUST open it with `crypto_aead_xchacha20poly1305_ietf_decrypt` under its own server key, the token nonce and the same associated data.

<a id="t6.2"></a>
### t6.2. Connect data

Everything the server checks is gathered into one fixed buffer of the `connect data` size of [t3 Constants and registries](#t3). The token carries this buffer, and every connection request carries it verbatim. Bytes 0 to 71 are the token associated data: every public field, the zero pad and the server key id. The AEAD tag of the sealed block covers them, so a change to any of these bytes makes the open fail.

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| version | 0 | 4 | u32 | the wire revision | the version constant |
| protocol id | 4 | 8 | u64 | the title; MUST equal the receiving server's configured protocol id | any |
| create timestamp | 12 | 8 | u64 | unix time the token was created | any |
| expire timestamp | 20 | 8 | u64 | unix time the token expires | any |
| timeout seconds | 28 | 4 | i32 | the connection timeout in seconds | `1..2147483647`; zero and negative values are refused at both ends |
| address flags | 32 | 1 | u8 | bit 0 set means an IPv4 address is present, bit 1 an IPv6 address; bits 2 to 7 MUST be zero; at least one address MUST be present | `0x01`, `0x02`, `0x03` |
| ipv4 address | 33 | 6 | bytes[6] | four octets then the port little-endian; zero when bit 0 is clear | any; a client refuses a token whose flagged address has port 0 ([t11 Handshake: client](#t11) rule 2) |
| ipv6 address | 39 | 18 | bytes[18] | eight uint16 groups little-endian then the port little-endian; zero when bit 1 is clear | any; a client refuses a token whose flagged address has port 0 ([t11 Handshake: client](#t11) rule 2) |
| zero pad | 57 | 7 | zero[7] | zero | zero |
| server key id | 64 | 8 | bytes[8] | the id of the server key the block is sealed under ([t6.6 Server keys](#t6.6)) | any |
| token nonce | 72 | 24 | bytes[24] | the XChaCha20-Poly1305 nonce of the seal | any; drawn fresh for every token |
| sealed private block | 96 | 152 | bytes[152] | the sealed block of [t6.1 Private connect token data](#t6.1) | any |

| Name | Value | Unit | Meaning |
|---|---|---|---|
| address flag IPv4 | `0x01` | bit | bit 0: an IPv4 address is present |
| address flag IPv6 | `0x02` | bit | bit 1: an IPv6 address is present |
| address flags both | `0x03` | bit | both address families are present |

The server key id is public. It lets a server refuse a token minted for another server with one compare, before any cryptographic work, and lets a client recognize a token minted for the published development server key ([t19.2 Development keys](#t19.2)). It reveals nothing about the key: it is a 64-bit hash of it.

<a id="t6.3"></a>
### t6.3. Connect token format

The full token is handed to the client over the secure channel. The client splits it into its parts without parsing any length:

```
0                   1                   2                   3
0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   connect data (248 bytes)                   |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|             client to server key (32 bytes)                  |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|             server to client key (32 bytes)                  |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| connect data | 0 | 248 | bytes[248] | the buffer of [t6.2 Connect data](#t6.2) | any |
| client to server key | 248 | 32 | bytes[32] | the clear session key, for the client | any |
| server to client key | 280 | 32 | bytes[32] | the clear session key, for the client | any |

<a id="t6.4"></a>
### t6.4. Verification and refusal order

A server MUST check a token in this order and MUST stop at the first failure and refuse the request:

1. The version field holds the `version` value of [t3 Constants and registries](#t3); otherwise the request is ignored. A token of any earlier version, its version field included, fails here.
2. The address flags are valid: not zero, and no bit above bit 1 set. Then the zero pad of the connect data is all zero.
3. The server key id equals the id of the server's own server key.
4. The sealed block opens under the server's own server key, with the token nonce and the token associated data ([t6.1 Private connect token data](#t6.1)).

Checks of the protocol id, the expiry, the timeout and the advertised address belong to [t12 Handshake: server](#t12) and do not change this order. Checks 1 to 3 read public fields and cost no cryptographic work; they reject what does not concern this server, and they are not authorization. Check 4 is the authorization: a public field changed after minting, a token sealed under any other key, and a token whose server key id was rewritten to this server's all fail it, because the tag covers bytes 0 to 71 and only the server key opens the seal.

A zero pad of the connect data that is not all zero is counted as `CONNECTION_REQUEST_WRONG_VERSION`: the connect data is not a structure of this version, an exception to [t18 Error handling and counters](#t18) rule 2 in this revision that shares the counter with check 1. A sealed block that does not open is counted as `CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK` and is recorded against its source as a failed verification ([t17 Timing and defaults](#t17) item 12). A client refuses a connect token whose zero pad is not all zero as an invalid connect token ([t11 Handshake: client](#t11) rule 2).

```vector t6.frozen-token
input: the minting inputs of the frozen token: IPv4 203.0.113.10, port 40000, empty user data
input: client id 0123456789abcdef, protocol id 1122334455667788, create timestamp 1756166400, expire timestamp 1756166700, timeout 10 seconds, address flags 01
input: token keys 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20 (client to server) and a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0 (server to client)
input: token nonce 303132333435363738393a3b3c3d3e3f4041424344454647
input: sealed under the development server key printed under Development keys
input: the connect data (248 bytes), then the clear keys
9c bc 37 17 88 77 66 55 44 33 22 11 00 f9 ac 68
00 00 00 00 2c fa ac 68 00 00 00 00 0a 00 00 00
01 cb 00 71 0a 40 9c 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
e7 fc ff d4 63 bf f9 25 30 31 32 33 34 35 36 37
38 39 3a 3b 3c 3d 3e 3f 40 41 42 43 44 45 46 47
d5 42 4d 63 74 56 17 5e d2 a9 40 2e 1d e5 ad d9
16 c6 d4 82 9e 33 be 58 1f 0a 56 a1 fe 04 e7 20
e2 d4 12 5b d6 5c be cb eb 95 d8 59 1b 92 19 69
5a 11 84 75 dd 2e b8 af 36 10 9b 3d 1e d5 66 47
b7 ce 6b 9c f3 bb 48 50 d0 ca 70 52 35 c8 55 a6
7f d7 45 31 3a 55 60 e1 7b 57 34 e8 0c 20 ac 7d
aa 81 08 2a ce 36 fc 18 f2 63 82 2f dd 09 80 1b
3f 19 aa 62 a3 21 24 6a 6e 17 7d 9a 3c c9 4e 49
e5 77 cd 72 67 d2 07 fb c9 8a 04 56 cd be a6 9b
e4 47 71 a2 74 7a fd 8b 01 02 03 04 05 06 07 08
09 0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18
19 1a 1b 1c 1d 1e 1f 20 a1 a2 a3 a4 a5 a6 a7 a8
a9 aa ab ac ad ae af b0 b1 b2 b3 b4 b5 b6 b7 b8
b9 ba bb bc bd be bf c0
```

```vector t6.token-identifier
input: the connect data, bytes 0 to 247 of the frozen connect token
input: BLAKE2b, output 16 bytes, no key
d4 cb 5a c5 a5 1e 3c 62 31 3e 9b 64 78 1d d0 da
```

```vector t6.bad-address-flags
input: the frozen token's inputs, IPv4 127.0.0.1, port 40000, address flags 0x05 (a bit above bit 1 set)
input: a token the server MUST refuse at the address-flags check, before any cryptographic work
9c bc 37 17 88 77 66 55 44 33 22 11 00 f9 ac 68
00 00 00 00 2c fa ac 68 00 00 00 00 0a 00 00 00
05 7f 00 00 01 40 9c 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
e7 fc ff d4 63 bf f9 25 70 71 72 73 74 75 76 77
78 79 7a 7b 7c 7d 7e 7f 80 81 82 83 84 85 86 87
d6 ff af c4 02 71 0b aa 40 b3 9b 19 20 7d 72 dd
4a 0d 77 bd cb 78 45 1c 8d 0f d4 97 f4 24 b1 67
97 ed f1 3b 82 d9 c0 d2 ac 54 a9 3f f5 fc 22 c0
cd 74 12 e6 8a 87 d0 49 7d 24 eb 71 a6 c2 75 d0
40 90 e6 3f cb 1a ad da 93 48 c1 57 f4 df 0c 6e
6b eb ef e9 c8 49 32 60 88 b9 18 dc 14 fa 19 51
50 c9 2a 95 e1 5e 9e a7 2a a8 43 d9 cb 0f 69 51
79 6d ea 9b bc 94 8f f0 06 e1 67 43 20 77 c8 a1
48 37 1d c7 de 74 d4 ed 17 3b 06 e8 87 e4 a4 96
69 be 59 c9 81 f8 b9 48 01 02 03 04 05 06 07 08
09 0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18
19 1a 1b 1c 1d 1e 1f 20 a1 a2 a3 a4 a5 a6 a7 a8
a9 aa ab ac ad ae af b0 b1 b2 b3 b4 b5 b6 b7 b8
b9 ba bb bc bd be bf c0
```

```vector t6.wrong-server-key
input: the frozen token's inputs, IPv4 127.0.0.1, port 40000, sealed under the server key 00112233445566778899aabbccddeeff00112233445566778899aabbccddeeff, which is not the target server's
input: a token the server MUST refuse at the server key id check
9c bc 37 17 88 77 66 55 44 33 22 11 00 f9 ac 68
00 00 00 00 2c fa ac 68 00 00 00 00 0a 00 00 00
01 7f 00 00 01 40 9c 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
fc c3 2b f1 83 e0 e1 2f 90 91 92 93 94 95 96 97
98 99 9a 9b 9c 9d 9e 9f a0 a1 a2 a3 a4 a5 a6 a7
8f ac 55 10 fe 3a 10 e6 6a 00 d2 7b 07 2e 7e 51
d8 83 87 30 89 28 7f d0 6f 5c 0e db 98 61 76 2f
24 a3 d3 68 18 35 06 a9 5a 67 2f 2e 9c b5 d1 40
2a 42 f6 e1 c7 0a 6d 57 13 c7 e3 9f de 1e 2d b6
7d 32 09 bc 72 a5 80 4c 59 57 cc 08 3d 11 10 ba
a5 59 8b 64 e5 f3 ed 4f de af ae d9 f4 af 8d 58
43 f1 73 f0 a8 dd 01 08 b4 71 1d 60 71 31 ec 07
b1 98 74 a2 74 4a a7 ab ef 1b 17 58 e9 b9 4f 50
7d 78 83 58 a3 1f 1c 2e 8a 48 de a4 b7 40 3a 2f
ad bb 12 16 7b 06 b2 c6 01 02 03 04 05 06 07 08
09 0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18
19 1a 1b 1c 1d 1e 1f 20 a1 a2 a3 a4 a5 a6 a7 a8
a9 aa ab ac ad ae af b0 b1 b2 b3 b4 b5 b6 b7 b8
b9 ba bb bc bd be bf c0
```

```vector t6.tampered-public-field
input: the frozen token's inputs, IPv4 127.0.0.1, port 40000, with the expire timestamp raised by one after sealing
input: a token whose server key id matches and whose seal MUST NOT open, because the associated data changed
9c bc 37 17 88 77 66 55 44 33 22 11 00 f9 ac 68
00 00 00 00 2d fa ac 68 00 00 00 00 0a 00 00 00
01 7f 00 00 01 40 9c 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
e7 fc ff d4 63 bf f9 25 b0 b1 b2 b3 b4 b5 b6 b7
b8 b9 ba bb bc bd be bf c0 c1 c2 c3 c4 c5 c6 c7
e4 53 22 ee eb ba c5 b9 11 3d fc d7 86 12 6a c8
12 44 c5 c4 c6 f5 a3 b5 61 45 c0 dd 71 bf b8 39
53 b6 aa 98 96 ce d3 63 06 a8 b8 8c 83 7c 8e 5a
d2 5b f3 bb 1b 50 7d 60 fc 2d 0f 84 ca a8 3a b5
b3 af d3 44 22 37 68 30 92 b7 62 12 76 73 94 ee
f1 a6 a4 6f 3c 85 52 41 f4 e9 ea b6 70 90 e7 d4
51 49 a7 56 6d 8e 7b 4f 2a b7 2a 67 f3 fc 23 73
ab 02 ba 46 d6 72 cc c4 ae 3b 0a df 2e 71 63 ea
60 8c df 60 0a 6d 8a dc d8 90 8b 39 ae 7e aa 2a
af 3a bf b7 2e 0b 2e c4 01 02 03 04 05 06 07 08
09 0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18
19 1a 1b 1c 1d 1e 1f 20 a1 a2 a3 a4 a5 a6 a7 a8
a9 aa ab ac ad ae af b0 b1 b2 b3 b4 b5 b6 b7 b8
b9 ba bb bc bd be bf c0
```

<a id="t6.5"></a>
### t6.5. Token string and published vectors

A backend in any language MAY write connect tokens. This section and [t6.1 Private connect token data](#t6.1) to [t6.6 Server keys](#t6.6) are the whole contract; an implementation that follows them interoperates with every RocketNet server without the SDK.

1. The token is carried to the client, and handed to the client's connect call, as text: the 312 bytes of [t6.3 Connect token format](#t6.3) encoded in standard base64 (RFC 4648 section 4, alphabet `A-Z a-z 0-9 + /`), which is exactly 416 characters with no padding and no line breaks. A client MUST refuse a string of any other length or one that does not decode to exactly the `connect token` size of [t3 Constants and registries](#t3).
2. Every integer in the token is little-endian. Every pad byte MUST be zero; the zero pad lies inside the token associated data, so the seal covers it.
3. The private block is sealed as [t6.1 Private connect token data](#t6.1) states: XChaCha20-Poly1305 (IETF), the server key, the token nonce, the token associated data. A writer MUST draw a fresh token nonce of the `token nonce` size from a cryptographically secure random source for every token, and fresh session keys for every token. A random 192-bit nonce does not repeat under one key in any number of tokens a backend can mint.
4. The format is versioned by the `version` constant alone. A change to any byte of the layout, the encoding or the crypto takes a new, unrelated version constant ([t3 Constants and registries](#t3)) and a new vector file; no field is ever reinterpreted under an existing version.
5. The published known answers for this version are the version 3 connect token vector file published with this standard. Its `version` field equals the `version` constant; each vector gives every minting input, including the token nonce that replaces the random draw and the server key, and the 312-byte token. A writer MUST reproduce every `token` byte for byte from its inputs. The file also gives server key derivations and server key ids of [t6.6 Server keys](#t6.6). The file is generated only by the SDK's `connect_token_vectors` tool from the library's own writer and is checked against the library on every unit run, so the file and the library cannot disagree. Its keys are published test keys; a deployment MUST NOT use them.

<a id="t6.6"></a>
### t6.6. Server keys

Each server has its own server key, of the `server key` size of [t3 Constants and registries](#t3). The backend holds the key of every server it mints for; a server holds only its own. A server key that leaks lets its holder mint tokens for that one server and open the tokens minted for it, and nothing else: no other server accepts them.

A backend gets a server's key in one of two ways, and MAY use both in one deployment:

1. **Derived.** The backend holds one master key, of the `master key` size, from a cryptographically secure random source, and derives each server's key from it and the server's id: the server key is `crypto_generichash` (BLAKE2b) with a 32-byte output, keyed by the master key, over the message `"RKTNSKEY" ‖ server id`, where `"RKTNSKEY"` is the server key derivation label of [t3 Constants and registries](#t3) and the server id is the backend's name for that server, 1 to 64 bytes. The backend gives the derived key to the server as configuration, over a channel that meets rule 4. The master key never leaves the backend.
2. **Registered.** The server's host draws the key itself from a cryptographically secure random source, configures its server with it, and registers it with the backend over a channel that meets rule 4. This is the form for a server the backend did not start: a player-hosted or listen server that admits players on other machines.

Rules:

3. The server key id is the first 8 bytes of `crypto_generichash` (BLAKE2b) with a 32-byte output and no key, over the message `"RKTNKYID" ‖ server key`, where `"RKTNKYID"` is the server key id label of [t3 Constants and registries](#t3).
4. A channel that carries a server key MUST be confidential, integrity-protected, and authenticated in both directions: the backend MUST know which server the key belongs to, and the server's host MUST know it is talking to its own backend. A channel over the public internet MUST be TLS 1.3 whose key exchange is the hybrid post-quantum group X25519MLKEM768, refusing every other group, so that a recorded registration stays confidential if either X25519 or ML-KEM-768 is later broken. Its form is otherwise outside RN-1.
5. A server key MUST NOT be reused for a second server, and a host MUST draw a new key for each server it creates. A server MUST refuse to start with a server key that is all zero.
6. An endpoint that mints and connects within one process, a singleplayer game or a listen server's own client, MAY draw a server key in process and mint its own tokens with it. Those tokens are production tokens. Every client in another process, on the same machine or another, gets its token from the backend, and the host registers its server key with the backend (form 2) for those clients to be able to join.
7. A server holds one server key. A server key is changed by creating the server again with the new key and registering it, or configuring it, before tokens are minted under it; a token minted under the old key is refused by a server holding the new one, at check 3 of [t6.4 Verification and refusal order](#t6.4), and the short token lifetime bounds how long such tokens are out.

```vector t6.server-key-derivation
input: master key 000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f
input: server id "server-1" (8 ASCII bytes)
input: BLAKE2b, output 32 bytes, keyed by the master key, message "RKTNSKEY" then the server id
2a f7 ec 26 ef 27 d6 b2 69 90 b9 57 2a c1 af ca
51 5a 66 92 b0 e9 5f 3f 6f 21 73 82 1b c9 93 c5
```

```vector t6.server-key-id
input: the development server key printed under Development keys
input: BLAKE2b, output 32 bytes, no key, message "RKTNKYID" then the server key; the first 8 bytes
e7 fc ff d4 63 bf f9 25
```

<a id="t7"></a>
## t7. Key schedule

The token keys of [t6 Connect token](#t6) never seal a packet; every
connection derives four working keys, one for each phase and direction, and a
key never serves two roles.

Rules:

1. Both endpoints MUST derive the four keys of a connection from the same
   fixed-length inputs in the same order: the two token keys, the client's
   connection salt, the server's session nonce, the ephemeral exchange and the
   key derivation labels of [t3 Constants and registries](#t3).
2. The client MUST choose a fresh connection salt for every connection
   attempt, from a cryptographically secure random source, and MUST send it in
   the clear in the connection request. The salt is the connection salt row of
   [t3 Constants and registries](#t3).
3. The server MUST choose a fresh session nonce for every encryption mapping
   it creates, from a cryptographically secure random source, and MUST send it
   in the clear in the connection challenge. The nonce is the session nonce row
   of [t3 Constants and registries](#t3). A server MUST NOT reuse a session
   nonce across mappings.
4. Each endpoint MUST use one X25519 keypair for the attempt: the client MUST
   generate a fresh keypair for every attempt, and the server MUST generate a
   fresh keypair for every mapping.
   The client MUST send its ephemeral public key in the clear in the connection
   request. The server MUST send its ephemeral public key inside the sealed
   connection challenge. Both keys are X25519 public keys of
   [t3 Constants and registries](#t3).
5. Each endpoint MUST compute the shared secret with X25519 from its own
   ephemeral secret key and the remote endpoint's ephemeral public key. When the scalar
   multiplication reports a small-order public key, the endpoint MUST
   abandon the attempt, MUST NOT derive a session key, and MUST NOT create a
   mapping.
6. An endpoint MUST derive the handshake client-to-server key by keyed BLAKE2b
   (RFC 7693), with the token client-to-server key as the key and the handshake
   input of [t7.1 Handshake key input](#t7.1) as the message, and MUST derive
   the handshake server-to-client key by keyed BLAKE2b with the token
   server-to-client key as the key and the same input as the message.
7. An endpoint MUST derive the session client-to-server key by keyed BLAKE2b,
   with the token client-to-server key as the key and the session input of
   [t7.2 Session key input](#t7.2) as the message, and MUST derive the session
   server-to-client key by keyed BLAKE2b with the token server-to-client key as
   the key and the same input as the message.
8. The output length of every derivation is the derived key row of
   [t7.3 Derived key sizes](#t7.3), and the key length is the BLAKE2b key row
   of [t3 Constants and registries](#t3).
9. Not assigned in this revision. It named the strict signature
   verification of the version 2 connect token, which carried a signature;
   the version 3 token carries none ([t6 Connect token](#t6)). The number is
   kept so that rule 10 keeps its number.
10. Both endpoints MUST erase the shared secret as soon as the four keys are
    derived, MUST erase an ephemeral secret key when no handshake that needs it
    remains, and MUST erase the four keys and the token keys when the attempt
    or connection that owns them ends.

<a id="t7.1"></a>
### t7.1. Handshake key input

The handshake input is the concatenation below, with the key derivation label
of the direction appended last. It holds no ephemeral key material.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                       connection salt                         +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                       session nonce                           +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                    key derivation label                       +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| connection salt | 0 | 8 | bytes[8] | the client's salt for this attempt | any |
| session nonce | 8 | 8 | bytes[8] | the server's nonce for this mapping | any |
| key derivation label | 16 | 8 | bytes[8] | the direction's label row of [t3 Constants and registries](#t3) | `"RKTNHNDC"` or `"RKTNHNDS"` |

<a id="t7.2"></a>
### t7.2. Session key input

The session input is the concatenation below, with the key derivation label of
the direction appended last. The shared secret comes first; the two ephemeral
public keys follow in client then server order, whichever endpoint computes
the input.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                        shared secret                          +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                 client ephemeral public key                   +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                 server ephemeral public key                   +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                       connection salt                         +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                       session nonce                           +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                                                               |
+                    key derivation label                       +
|                                                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| shared secret | 0 | 32 | bytes[32] | the X25519 output of rule 5 | any |
| client ephemeral public key | 32 | 32 | bytes[32] | the client's ephemeral public key | any 32 bytes; rule 5 refuses a key of small order |
| server ephemeral public key | 64 | 32 | bytes[32] | the server's ephemeral public key | any 32 bytes; rule 5 refuses a key of small order |
| connection salt | 96 | 8 | bytes[8] | the client's salt for this attempt | any |
| session nonce | 104 | 8 | bytes[8] | the server's nonce for this mapping | any |
| key derivation label | 112 | 8 | bytes[8] | the direction's label row of [t3 Constants and registries](#t3) | `"RKTNSESC"` or `"RKTNSESS"` |

<a id="t7.3"></a>
### t7.3. Derived key sizes

| Name | Value | Unit |
|---|---|---|
| derived key | `32` | bytes |
| shared secret | `32` | bytes |

<a id="t7.4"></a>
### t7.4. Vectors

The inputs are the same in every vector below: the token keys, salt, session
nonce and ephemeral keys of the frozen inputs, with the direction's label
appended. The small-order vector's single byte is the value the derivation
returns, zero for a refused derivation.

```vector t7.handshake-client-to-server
input: token client-to-server key = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
input: token server-to-client key = a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: connection salt = 53414c5430303031
input: session nonce = 4e4f4e4345303031
input: key derivation label = "RKTNHNDC"
4b 4d 63 0c db 00 c8 7b 73 d4 6b 34 21 d8 91 c2
4c fd 0a b9 28 c9 87 51 5a ab bb d7 8b e2 73 50
```

```vector t7.handshake-server-to-client
input: token client-to-server key = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
input: token server-to-client key = a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: connection salt = 53414c5430303031
input: session nonce = 4e4f4e4345303031
input: key derivation label = "RKTNHNDS"
86 04 5b 5f 8e 2d a9 4d bf 44 5a 65 80 86 d6 3d
50 b7 3b 1e 66 6c 76 c4 95 2f ab f9 98 c0 c0 e0
```

```vector t7.session-client-to-server
input: token client-to-server key = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
input: token server-to-client key = a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: connection salt = 53414c5430303031
input: session nonce = 4e4f4e4345303031
input: client ephemeral secret key = c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0
input: client ephemeral public key = 3a553d74792d727efa9b9a4cde3da1ad93f1a2d0c09cb639b1a3c0fda14cbe24
input: server ephemeral public key = 489cebba7a166c619835fe12eedc581dbfc1b36de10c830e4f0bc1c48734864b
input: key derivation label = "RKTNSESC"
ae dc 46 56 e3 f8 2b 7e 87 91 27 95 88 c7 f6 20
4e d2 c1 bc 0c 17 ba 97 79 c0 4e 3b 1c 9e f4 3c
```

```vector t7.session-server-to-client
input: token client-to-server key = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
input: token server-to-client key = a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: connection salt = 53414c5430303031
input: session nonce = 4e4f4e4345303031
input: client ephemeral secret key = c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0
input: client ephemeral public key = 3a553d74792d727efa9b9a4cde3da1ad93f1a2d0c09cb639b1a3c0fda14cbe24
input: server ephemeral public key = 489cebba7a166c619835fe12eedc581dbfc1b36de10c830e4f0bc1c48734864b
input: key derivation label = "RKTNSESS"
3c 63 7e 37 b1 01 b8 2c 9e da a9 a3 b5 5a 31 a8
a3 bc 10 8f 13 3b a0 5e 8a 41 6b 3c fb 73 0e f0
```

```vector t7.small-order-key-refused
input: token client-to-server key = 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20
input: token server-to-client key = a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: connection salt = 53414c5430303031
input: session nonce = 4e4f4e4345303031
input: client ephemeral secret key = c1c2c3c4c5c6c7c8c9cacbcccdcecfd0d1d2d3d4d5d6d7d8d9dadbdcdddedfe0
input: client ephemeral public key = 3a553d74792d727efa9b9a4cde3da1ad93f1a2d0c09cb639b1a3c0fda14cbe24
input: server ephemeral public key = 0000000000000000000000000000000000000000000000000000000000000000
input: key derivation label = "RKTNSESC"
00
```

<a id="t8"></a>
## t8. Packet formats

Every packet begins with the 6-byte prefilter header of [t5 Prefilter header](#t5): the packet type at offset 0, the filter epoch at offset 1, and the filter value at offsets 2 to 5. A sender MUST set the packet type byte to one of the ten types below, the packet type rows of [t3 Constants and registries](#t3). A receiver MUST drop a packet whose type is the row `first reserved packet type` or above.

A sender MUST emit a packet of the size its type and fields give, and MUST NOT emit a packet larger than the maximum packet size. A receiver MUST drop a packet whose size is below its type's minimum or above the receive ceiling before it examines any field inside the packet ([t10 Receive processing](#t10)).

Types 0 (connection request) and 7 (connection cookie) are not sealed. Types 1 to 6, 8 and 9 are sealed: after the prefilter header and the 4-byte sequence, their bytes are the sealed data of [t9 Packet protection](#t9). Types 1 and 2 place the 8-byte session nonce in the clear between the sequence and the sealed data. The session types 4, 5, 6 and 8 open their sealed plaintext with the ack block of [t15 Acknowledgement](#t15), and the type data follows it.

Every integer is little-endian, every structure is packed with no padding, and every size is in bytes ([t1.4 Conventions](#t1.4)). The offsets below count from the first byte of the packet, the packet type.

<a id="t8.1"></a>
### t8.1. Connection request packet (type 0)

The connection request is not sealed. It carries the client's per-attempt salt and ephemeral key, and the connect data taken verbatim from the connect token ([t6 Connect token](#t6)).

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                    return cookie (bytes[24])                  |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|              connection salt (bytes[8])                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|         client ephemeral public key (bytes[32])               |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                connect data (bytes[248])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `0` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| return cookie | 6 | 24 | bytes[24] | the cookie expire timestamp followed by the cookie MAC, echoed from a type 7 packet | all zero on the first request of an attempt |
| connection salt | 30 | 8 | bytes[8] | the client's salt for this attempt | any |
| client ephemeral public key | 38 | 32 | bytes[32] | the client's X25519 ephemeral public key | any |
| connect data | 70 | 248 | bytes[248] | bytes 0 to 247 of the connect token | any |

<a id="t8.2"></a>
### t8.2. Connection denied packet (type 1)

The connection denied packet is sealed and carries no type data.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   session nonce (bytes[8])                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `1` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's handshake sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| session nonce | 10 | 8 | bytes[8] | the server's session nonce for this mapping, in the clear | any |
| AEAD tag | 18 | 16 | bytes[16] | the tag over an empty plaintext | any |

<a id="t8.3"></a>
### t8.3. Connection challenge packet (type 2)

The connection challenge is sealed. Its cleartext session nonce lets a client that has not yet derived handshake keys open it.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                   session nonce (bytes[8])                    |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|          server ephemeral public key (bytes[32])              |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `2` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's handshake sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| session nonce | 10 | 8 | bytes[8] | the server's session nonce for this mapping, in the clear | any |
| server ephemeral public key | 18 | 32 | bytes[32] | the server's X25519 ephemeral public key, sealed | any |
| AEAD tag | 50 | 16 | bytes[16] | the tag over the server ephemeral public key | any |

<a id="t8.4"></a>
### t8.4. Connection response packet (type 3)

The connection response is sealed and carries 24 bytes: the connection's
first packet size P0 of [t11.4 Path probe](#t11.4) as a u16, 0 when P0 is
the maximum packet size, then 22 zero bytes. A client on the default link MTU
list sends 24 zero bytes.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|       packet size (u16)       |                               |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+                               +
|                     padding (zero[22])                        |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `3` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's handshake sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| packet size | 10 | 2 | u16 | the connection's packet size, sealed; 0 for the maximum packet size | 0, or a packet size the server's link MTU list gives the source's family ([t12 Handshake: server](#t12) rule 16) |
| padding | 12 | 22 | zero[22] | zero bytes, sealed | all zero |
| AEAD tag | 34 | 16 | bytes[16] | the tag over the packet size and the padding | any |

<a id="t8.5"></a>
### t8.5. Connection keep-alive packet (type 4)

The keep-alive is a session packet. Its sealed plaintext is the ack block followed by the keep-alive fields.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               ack block (bytes[7] to bytes[1027])            |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      client index (u32)                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      max clients (u32)                        |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `4` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's session sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| ack block | 10 | 7 to 1027 | bytes[n] | the ack block of [t15 Acknowledgement](#t15), sealed | a well-formed block |
| client index | 10 plus the ack block size | 4 | u32 | the slot that holds this connection | below max clients |
| max clients | 14 plus the ack block size | 4 | u32 | the server's slot count | 1 to the slot count maximum |
| AEAD tag | 18 plus the ack block size | 16 | bytes[16] | the tag over the ack block and the keep-alive fields | any |

<a id="t8.6"></a>
### t8.6. Connection payload packet (type 5)

The payload packet is a session packet. Its sealed plaintext is the ack block followed by one payload.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               ack block (bytes[7] to bytes[1027])            |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                      payload data (bytes[n])                  |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `5` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's session sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| ack block | 10 | 7 to 1027 | bytes[n] | the ack block of [t15 Acknowledgement](#t15), sealed | a well-formed block |
| payload data | 10 plus the ack block size | 1 to the smaller of the payload capacity and the maximum packet size less 26 and the ack block size | bytes[n] | one payload of the message layer | at least 1 byte |
| AEAD tag | 10 plus the ack block size and the payload size | 16 | bytes[16] | the tag over the ack block and the payload | any |

<a id="t8.7"></a>
### t8.7. Connection disconnect packet (type 6)

The disconnect packet is a session packet with no type data.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               ack block (bytes[7] to bytes[1027])            |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `6` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's session sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| ack block | 10 | 7 to 1027 | bytes[n] | the ack block of [t15 Acknowledgement](#t15), sealed | a well-formed block |
| AEAD tag | 10 plus the ack block size | 16 | bytes[16] | the tag over the ack block | any |

<a id="t8.8"></a>
### t8.8. Connection cookie packet (type 7)

The connection cookie is not sealed.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|              connection salt (bytes[8])                       |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                  cookie expire timestamp (u64)                |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                    cookie MAC (bytes[16])                     |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `7` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| connection salt | 6 | 8 | bytes[8] | the salt echoed from the request | any |
| cookie expire timestamp | 14 | 8 | u64 | the time at which the cookie expires | any |
| cookie MAC | 22 | 16 | bytes[16] | the MAC of [t12 Handshake: server](#t12) over the client address and port, the salt and the expire timestamp | any |

<a id="t8.9"></a>
### t8.9. Connection ack packet (type 8)

The standalone ack packet is a session packet whose ack block is its whole type data.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|               ack block (bytes[7] to bytes[1027])            |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `8` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's session sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| ack block | 10 | 7 to 1027 | bytes[n] | the ack block of [t15 Acknowledgement](#t15), sealed | a well-formed block |
| AEAD tag | 10 plus the ack block size | 16 | bytes[16] | the tag over the ack block | any |

<a id="t8.11"></a>
### t8.11. Packet sizes

The wire size of each type is the sum of its fields. The handshake types have a fixed size; the session types have a minimum and a receive maximum, because the ack block and the type data vary.

| Name | Value | Unit | Composition |
|---|---|---|---|
| connection request packet wire size | `318` | bytes | 6 + 24 + 8 + 32 + 248 |
| connection denied packet wire size | `34` | bytes | 6 + 4 + 8 + 16 |
| connection challenge packet wire size | `66` | bytes | 6 + 4 + 8 + 32 + 16 |
| connection response packet wire size | `50` | bytes | 6 + 4 + 24 + 16 |
| connection keep-alive packet minimum wire size | `41` | bytes | 6 + 4 + 7 + 8 + 16 |
| connection payload packet minimum wire size | `34` | bytes | 6 + 4 + 7 + 1 + 16 |
| connection disconnect packet minimum wire size | `33` | bytes | 6 + 4 + 7 + 16 |
| connection cookie packet wire size | `38` | bytes | 6 + 8 + 8 + 16 |
| connection ack packet minimum wire size | `33` | bytes | 6 + 4 + 7 + 16 |

A session packet MUST NOT exceed the receive ceiling, and a sender MUST NOT emit one larger than the maximum packet size. The payload capacity and the receive payload maximum are rows of [t3 Constants and registries](#t3).

The packet budget is per connection. A connection has one packet size P at a time, at most the maximum packet size: it starts at its first size P0 and only rises, never falls; an implementation that takes P from a list of link MTUs ([t11.4 Path probe](#t11.4)) MUST NOT emit a session packet larger than that connection's P at the time it builds it, and its payload capacity is C(P) = floor((P − 33) / 8) × 8 bytes, the ack block cut to fit the same P. The rows `maximum packet size` and `payload capacity` of [t3 Constants and registries](#t3) are the ceiling's values, P = 1452 and C = 1416, which a connection with no link MTU list uses, byte for byte. A receiver still accepts a session packet up to the receive ceiling.

Every handshake type but the connection probe fits 548 bytes, the UDP payload of a 576-byte IPv4 MTU (576 less a 20-byte IPv4 header and an 8-byte UDP header), the smallest datagram every IPv4 host accepts, so a client on any IPv4 path can connect. The connection request is the largest of them. A large connection probe is as large as the packet size it probes, and is sent only once the connection is connected ([t11.4 Path probe](#t11.4)).

<a id="t8.12"></a>
### t8.12. Vectors

Each vector below is one assembled packet, from its packet type byte to its last tag byte.

```vector t8.request
input: packet type 0, filter value b7 59 01 00
input: return cookie 24 zero bytes
input: connection salt bytes 30 31 32 33 34 35 36 37
input: client ephemeral public key bytes 20 to 3f
input: connect data byte i is i, for i 0 to 247
00 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 30 31
32 33 34 35 36 37 20 21 22 23 24 25 26 27 28 29
2a 2b 2c 2d 2e 2f 30 31 32 33 34 35 36 37 38 39
3a 3b 3c 3d 3e 3f 00 01 02 03 04 05 06 07 08 09
0a 0b 0c 0d 0e 0f 10 11 12 13 14 15 16 17 18 19
1a 1b 1c 1d 1e 1f 20 21 22 23 24 25 26 27 28 29
2a 2b 2c 2d 2e 2f 30 31 32 33 34 35 36 37 38 39
3a 3b 3c 3d 3e 3f 40 41 42 43 44 45 46 47 48 49
4a 4b 4c 4d 4e 4f 50 51 52 53 54 55 56 57 58 59
5a 5b 5c 5d 5e 5f 60 61 62 63 64 65 66 67 68 69
6a 6b 6c 6d 6e 6f 70 71 72 73 74 75 76 77 78 79
7a 7b 7c 7d 7e 7f 80 81 82 83 84 85 86 87 88 89
8a 8b 8c 8d 8e 8f 90 91 92 93 94 95 96 97 98 99
9a 9b 9c 9d 9e 9f a0 a1 a2 a3 a4 a5 a6 a7 a8 a9
aa ab ac ad ae af b0 b1 b2 b3 b4 b5 b6 b7 b8 b9
ba bb bc bd be bf c0 c1 c2 c3 c4 c5 c6 c7 c8 c9
ca cb cc cd ce cf d0 d1 d2 d3 d4 d5 d6 d7 d8 d9
da db dc dd de df e0 e1 e2 e3 e4 e5 e6 e7 e8 e9
ea eb ec ed ee ef f0 f1 f2 f3 f4 f5 f6 f7
```

```vector t8.denied
input: packet type 1, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 1
input: session nonce bytes 40 to 47
input: handshake server-to-client key bytes 80 to 9f
input: sealed data empty
01 00 b7 59 01 00 01 00 00 00 40 41 42 43 44 45
46 47 49 a5 15 f7 d3 9f 90 e2 ca 49 d8 60 36 5a
cb 34
```

```vector t8.challenge
input: packet type 2, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 1
input: session nonce bytes 40 to 47
input: server ephemeral public key bytes 40 to 5f
input: client ephemeral public key bytes 20 to 3f
input: handshake server-to-client key bytes 80 to 9f
02 00 b7 59 01 00 01 00 00 00 40 41 42 43 44 45
46 47 a3 50 36 4e 3a 3a 61 a1 2a 4c 90 5d c6 39
c8 a5 49 1e 7e 8d 4b 7c 58 51 98 cd 4b 94 4e e9
d1 90 fd 51 c8 f3 3f be c6 60 82 69 d3 45 0b d2
dd 80
```

```vector t8.response
input: packet type 3, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 1
input: padding 24 zero bytes
input: client ephemeral public key bytes 20 to 3f
input: handshake client-to-server key bytes 60 to 7f
03 00 b7 59 01 00 01 00 00 00 f6 0f fd 9b d3 d8
bd e8 c3 8b e5 af 01 f3 eb a1 47 55 ea 1a 6a ff
0c 04 ee b6 39 cd f2 15 86 79 56 57 94 ed dc 89
39 95
```

```vector t8.keep-alive
input: packet type 4, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 1
input: ack block 00 00 00 00 00 00 00
input: client index 3, max clients 1000
input: session server-to-client key bytes c0 to df
04 00 b7 59 01 00 01 00 00 00 93 f3 ae 3f 05 4a
38 d0 41 ec 2f 98 38 7a ff 70 c3 98 24 bd f6 ca
f8 c0 12 f4 6c dd 0a fd 79
```

```vector t8.payload
input: packet type 5, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 3
input: ack block 00 00 00 00 00 00 00
input: payload bytes 68 65 6c 6c 6f
input: session client-to-server key bytes a0 to bf
05 00 b7 59 01 00 03 00 00 00 d2 ca 22 7d 0d e1
9a dc 82 7d ea d4 40 22 54 a1 ac 45 87 09 19 8d
02 34 22 c3 88 b6
```

```vector t8.disconnect
input: packet type 6, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 4
input: ack block 00 00 00 00 00 00 00
input: no type data
input: session client-to-server key bytes a0 to bf
06 00 b7 59 01 00 04 00 00 00 17 e7 37 e8 c4 f6
f2 50 88 6d 23 58 03 82 13 07 ee ad 8b 0d b2 e9
1c
```

```vector t8.cookie
input: packet type 7, filter value b7 59 01 00
input: connection salt bytes 30 31 32 33 34 35 36 37
input: cookie expire 0x0102030405060708, little-endian on the wire
input: cookie mac bytes d0 to df
07 00 b7 59 01 00 30 31 32 33 34 35 36 37 08 07
06 05 04 03 02 01 d0 d1 d2 d3 d4 d5 d6 d7 d8 d9
da db dc dd de df
```

```vector t8.ack
input: packet type 8, filter value b7 59 01 00
input: protocol id 0x1122334455667788
input: connection salt bytes 30 to 37
input: sequence 5
input: ack block 00 00 00 00 00 00 00
input: no type data
input: session client-to-server key bytes a0 to bf
08 00 b7 59 01 00 05 00 00 00 18 11 d7 e6 43 54
2c c1 27 15 5d dd 52 33 9a a1 cd 4f 50 7e 6d d6
95
```

<a id="t8.13"></a>
### t8.13. Connection probe packet (type 9)

The connection probe is sealed and carries an 8-byte probe header, then zero padding: its wire size is the size it probes. A client sends probes and confirms only once connected, and a server answers each with a probe of the same wire size and header ([t11.4 Path probe](#t11.4), [t12 Handshake: server](#t12) rule 15). A probe is authenticated as every packet after the challenge is: a client's probe is sealed under the session client-to-server key and a server's under the session server-to-client key, each on its sender's session sequence, with the associated data of [t9 Packet protection](#t9), which carries no ephemeral key for this type. Only the two ends of the challenge's ephemeral exchange hold those keys. A probe does not mark the receiver's replay window, is not recorded in its sender's ack history, and is never acknowledged.

The header's kind is 0 for a probe and 1 for a confirm. A probe's size field is its own wire size and its pair field pairs a small probe, of the minimum wire size, with the large probe sent beside it. A confirm is always of the minimum wire size; its size field is the packet size the client raised to and its pair field is zero.

```
 0                   1                   2                   3
 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|  packet type  | filter epoch  |        filter value           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                       sequence (u32)                          |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|     kind      |   reserved    |          size (u16)           |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                         pair (u32)                            |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                padding (zero[0] to zero[1418])                |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
|                     AEAD tag (bytes[16])                      |
|                              ...                              |
+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| packet type | 0 | 1 | u8 | selects this layout | `9` |
| filter epoch | 1 | 1 | u8 | the epoch of the filter value | `0` |
| filter value | 2 | 4 | bytes[4] | the value of [t5 Prefilter header](#t5) | any |
| sequence | 6 | 4 | u32 | the sender's session sequence | any; a reconstructed value of zero is ignored ([t4 Wire encoding primitives](#t4)) |
| kind | 10 | 1 | u8 | 0 a probe, 1 a confirm; sealed | `0` or `1` |
| reserved | 11 | 1 | u8 | sealed | `0` |
| size | 12 | 2 | u16 | a probe: its own wire size; a confirm: the packet size confirmed; sealed | a probe: its wire size; a confirm: a candidate packet size |
| pair | 14 | 4 | u32 | a probe: its pair number; a confirm: zero; sealed | a confirm: `0` |
| padding | 18 | 0 to 1418 | zero[n] | zero bytes, sealed; n is the wire size less the per-packet overhead and the header | all zero |
| AEAD tag | 18 plus the padding size | 16 | bytes[16] | the tag over the header and padding | any |

A receiver MUST drop a probe whose wire size is below the minimum below, or above the receive ceiling, before it examines any field. A probe that opens with a malformed header -- a reserved byte not zero, an unknown kind, a probe whose size field is not its wire size, a confirm that is not of the minimum wire size or whose pair is not zero -- or with padding not all zero is refused as padding not zero ([t11.4 Path probe](#t11.4) rule 6, [t12 Handshake: server](#t12) rule 15). The sizes:

| Name | Value | Unit | Composition |
|---|---|---|---|
| connection probe packet minimum wire size | `34` | bytes | the per-packet overhead and the 8-byte probe header |
| connection probe packet maximum wire size | `1452` | bytes | the maximum packet size |

<a id="t9"></a>
## t9. Packet protection

Every sealed packet carries encrypted per-packet data followed by the
authentication tag of ChaCha20-Poly1305 (IETF), under one key of the connection.
The associated data binds the version, the application protocol id, the
packet type and the connection salt, and, for the two handshake types that
carry the ephemeral exchange, the client's ephemeral public key. It never
travels on the wire; both ends construct it. The sealed types are the
connection denied, connection challenge, connection response, connection
keep-alive, connection payload, connection disconnect, connection ack and
connection probe packets of [t8 Packet formats](#t8); the
connection request and connection cookie are not sealed.

1. A sender MUST seal the per-packet data of every sealed type with
   `crypto_aead_chacha20poly1305_ietf_encrypt` under the type's key of the
   sender's direction and key phase, the nonce below, and the associated data
   below. The sealed output is the per-packet data followed by the AEAD tag.
2. A receiver MUST open the sealed data with
   `crypto_aead_chacha20poly1305_ietf_decrypt`, the same key, nonce and
   associated data. A receiver MUST reject a packet whose tag does not verify,
   before using any plaintext byte.
3. A sender MUST NOT seal with sequence zero. A receiver MUST reject sequence
   zero before opening the packet.
4. The nonce MUST be the AEAD nonce size of [t3 Constants and registries](#t3):
   four zero bytes followed by the 64-bit sequence as a little-endian integer.
5. The associated data MUST be exactly the fields and length of the table
   below. Its length MUST be the associated data row of
   [t3 Constants and registries](#t3) for types 1, 4, 5, 6, 8 and 9, and the
   associated data with ephemeral key row for types 2 and 3.
6. A sender MUST set the version field to the version row of
   [t3 Constants and registries](#t3), the protocol id to the connection's
   application protocol id, the packet type to the type being sealed, and the
   connection salt to the connection's salt. For types 2 and 3, and only those
   types, the sender MUST append the client's ephemeral public key. A receiver
   MUST construct the same bytes.
7. The associated data length is fixed by the packet type: a receiver
   constructs the associated data from the type it read, by rule 6, and never
   takes its length from the packet.
8. A sender and a receiver MUST each count, per connection and across all of
   that connection's keys, every sealed packet whose AEAD open fails. The count
   MUST NOT include a packet refused before the open for its wire size, its
   state, its sequence or its replay mark, and MUST NOT include a packet that
   opens and then fails a later structural check. On reaching the AEAD
   integrity limit below, the endpoint MUST end the connection and MUST
   increment the `INTEGRITY_LIMIT_REACHED` counter; the client enters the
   disconnected state, and the server removes the mapping and releases the
   slot it holds for it, if any. No packet carries the reason. The reference
   implementation reports this end as protocol violation: on the client as
   the state protocol violation (-10) of
   [t11 Handshake: client](#t11), and on the server as the disconnect reason
   `PROTOCOL_VIOLATION` of the slot, when the mapping holds one.

The key that seals a sealed type:

| Packet type | Name | Key phase | Direction | Key |
|---|---|---|---|---|
| 1 | connection denied | handshake | server to client | handshake server-to-client |
| 2 | connection challenge | handshake | server to client | handshake server-to-client |
| 3 | connection response | handshake | client to server | handshake client-to-server |
| 4 | connection keep-alive | session | either; the sender's direction | session key of that direction |
| 5 | connection payload | session | either; the sender's direction | session key of that direction |
| 6 | connection disconnect | session | either; the sender's direction | session key of that direction |
| 8 | connection ack | session | either; the sender's direction | session key of that direction |
| 9 | connection probe | session | either; the sender's direction | session key of that direction |

The four keys are derived as [t7 Key schedule](#t7) specifies.

<a id="t9.1"></a>
### t9.1. Associated data

    0                   1                   2                   3
    0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |                          version                              |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |                        protocol id                            |
   |                                                               |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |  packet type  |            connection salt                    |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |               connection salt (continued)                     |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
   |                                                               |
   |             client ephemeral public key (32 bytes)            |
   |                  types 2 and 3 only                           |
   |                                                               |
   +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| version | 0 | 4 | u32 | the protocol version | the version row of [t3 Constants and registries](#t3) |
| protocol id | 4 | 8 | u64 | the application protocol id | any; equal at both ends |
| packet type | 12 | 1 | u8 | the type of the sealed data | 1 to 6, 8 and 9 |
| connection salt | 13 | 8 | bytes[8] | the connection's salt | the connection's salt |
| client ephemeral public key | 21 | 32 | bytes[32] | the client's ephemeral public key | present for types 2 and 3; absent otherwise |

<a id="t9.2"></a>
### t9.2. Nonce

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| zero | 0 | 4 | zero[4] | four zero bytes | zero |
| sequence | 4 | 8 | u64 | the packet's sequence | not zero |

<a id="t9.3"></a>
### t9.3. Constants

| Name | Value | Unit | Kind | Defined in |
|---|---|---|---|---|
| AEAD integrity limit | `68719476736` | sealed open failures | protocol value | [t9 Packet protection](#t9) |

<a id="t9.4"></a>
### t9.4. Vectors

The vectors use these fixed inputs. The application protocol id is
`0x1122334455667788`. The connection salt is
`53 41 4c 54 30 30 30 31` and the session nonce is
`4e 4f 4e 43 45 30 30 31`. The client ephemeral public key is
`3a 55 3d 74 79 2d 72 7e fa 9b 9a 4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0 fd a1 4c be 24`
and the server ephemeral public key is
`48 9c eb ba 7a 16 6c 61 98 35 fe 12 ee dc 58 1d bf c1 b3 6d e1 0c 83 0e 4f 0b c1 c4 87 34 86 4b`.
The handshake client-to-server key is
`4b 4d 63 0c db 00 c8 7b 73 d4 6b 34 21 d8 91 c2 4c fd 0a b9 28 c9 87 51 5a ab bb d7 8b e2 73 50`;
the handshake server-to-client key is
`86 04 5b 5f 8e 2d a9 4d bf 44 5a 65 80 86 d6 3d 50 b7 3b 1e 66 6c 76 c4 95 2f ab f9 98 c0 c0 e0`;
the session client-to-server key is
`ae dc 46 56 e3 f8 2b 7e 87 91 27 95 88 c7 f6 20 4e d2 c1 bc 0c 17 ba 97 79 c0 4e 3b 1c 9e f4 3c`;
the session server-to-client key is
`3c 63 7e 37 b1 01 b8 2c 9e da a9 a3 b5 5a 31 a8 a3 bc 10 8f 13 3b a0 5e 8a 41 6b 3c fb 73 0e f0`.

```vector t9.challenge-ad
input: the fixed inputs, packet type 2, with the client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 02 53 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.challenge-sealed
input: the challenge associated data, the handshake server-to-client key, sequence 1, plaintext the server ephemeral public key (32 bytes)
68 6f b7 09 43 5f f0 0e 1a c2 60 ee ea fb b2 91
20 20 10 86 c8 27 62 55 d7 d3 87 c3 92 32 94 7b
06 e1 33 62 32 d0 11 30 f4 ab b1 f5 75 42 70 86
```

```vector t9.denied-ad
input: the fixed inputs and packet type 1, with no client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 01 53 41 4c
54 30 30 30 31
```

```vector t9.denied-sealed
input: the denied associated data, the handshake server-to-client key, sequence 2, empty plaintext
72 d9 56 de e2 14 95 85 37 96 14 b3 a3 fa df 3f
```

```vector t9.response-ad
input: the fixed inputs, packet type 3, with the client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 03 53 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.response-sealed
input: the response associated data, the handshake client-to-server key, sequence 1, plaintext 24 zero bytes
9c 08 60 98 96 b9 d4 05 d5 14 9e 1e d9 da e4 dc
2b d2 4a e4 cd a1 93 10 da df 2a a8 8c 0a c1 d5
d2 a5 a1 cc c7 3d c3 0c
```

```vector t9.keepalive-ad
input: the fixed inputs and packet type 4, with no client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 04 53 41 4c
54 30 30 30 31
```

```vector t9.keepalive-sealed
input: the keep-alive associated data, the session server-to-client key, sequence 1, plaintext the keep-alive block and fields
input: plaintext an ack block of seven zero bytes, client index 3, slot count 1000: 00 00 00 00 00 00 00 03 00 00 00 e8 03 00 00
d2 48 d8 10 b0 69 78 85 27 a0 51 d0 6e bc ea 33
44 14 fa a1 c1 d5 40 c7 b9 d0 4d 64 90 92 f3
```

```vector t9.payload-ad
input: the fixed inputs and packet type 5, with no client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 05 53 41 4c
54 30 30 30 31
```

```vector t9.payload-sealed
input: the payload associated data, the session client-to-server key, sequence 3, plaintext an empty ack block of seven zero bytes and the five bytes 68 65 6c 6c 6f: 00 00 00 00 00 00 00 68 65 6c 6c 6f
e3 e6 e1 ab c8 d7 33 fe f9 d5 e1 e2 e6 ba 88 ff
66 bf 28 b6 58 8d 74 7c 0d db 3a 49
```

```vector t9.disconnect-ad
input: the fixed inputs and packet type 6, with no client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 06 53 41 4c
54 30 30 30 31
```

```vector t9.disconnect-sealed
input: the disconnect associated data, the session client-to-server key, sequence 4, plaintext seven zero bytes
e4 db 4c 3d 2d 40 30 09 52 af 2d f4 05 f9 55 50
65 f1 66 f6 4d 32 11
```

```vector t9.ack-ad
input: the fixed inputs and packet type 8, with no client ephemeral public key
9c bc 37 17 88 77 66 55 44 33 22 11 08 53 41 4c
54 30 30 30 31
```

```vector t9.ack-sealed
input: the ack associated data, the session client-to-server key, sequence 5, plaintext the ack block
input: plaintext the 11-byte ack block of the one-loss vector of Acknowledgement: e8 03 00 00 01 0a 00 01 00 5a 00
cb ac a3 98 67 d9 e7 2a 0e 3f b6 35 3c e4 cb 65
29 2f b7 a8 81 a6 e0 5e 5c 8b a9
```

The tamper vectors below are the challenge associated data with one field
altered. No sealed vector opens under any of them.

```vector t9.version-tampered
input: the challenge associated data with the version low byte changed from 93 to 92
9d bc 37 17 88 77 66 55 44 33 22 11 02 53 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.protocol-id-tampered
input: the challenge associated data with the protocol id low byte changed from 88 to 89
9c bc 37 17 89 77 66 55 44 33 22 11 02 53 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.packet-type-tampered
input: the challenge associated data with the packet type changed from 2 to 3
9c bc 37 17 88 77 66 55 44 33 22 11 03 53 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.connection-salt-tampered
input: the challenge associated data with the connection salt first byte changed from 53 to 52
9c bc 37 17 88 77 66 55 44 33 22 11 02 52 41 4c
54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

```vector t9.client-ephemeral-tampered
input: the challenge associated data with the client ephemeral public key first byte changed from 3a to 3b
9c bc 37 17 88 77 66 55 44 33 22 11 02 53 41 4c
54 30 30 30 31 3b 55 3d 74 79 2d 72 7e fa 9b 9a
4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0
fd a1 4c be 24
```

<a id="t10"></a>
## t10. Receive processing

A client MUST drop a datagram whose source is not the server it dialed
before applying this list. A client protocol call with insufficient output
capacity MUST be refused before this list and MUST increment
`RECEIVE_CURSOR_TOO_SMALL`; it does not increment `PACKETS_RECEIVED`.
A receiver MUST process every datagram that reaches this list through the
ordered checks below. Each check MUST reject exactly the packets named for
it and MUST increment exactly the counter named for it in
[t18 Error handling and counters](#t18). A receiver MUST NOT examine a packet
beyond the first check that rejects it. The list is the same for both ends;
a row marked server or client applies only at that end.

1. A receiver MUST count the datagram as `PACKETS_RECEIVED` on entry to this
   list, before any check.
2. A receiver MUST apply the prefilter of [t5 Prefilter header](#t5). A
   datagram shorter than the prefilter header is `PREFILTER_TOO_SHORT`; a
   datagram longer than the receive ceiling is `PREFILTER_TOO_LARGE`; an
   epoch this receiver does not hold is `PREFILTER_WRONG_EPOCH`; a filter
   value that does not compare is `PREFILTER_WRONG_VALUE`. The comparison is
   constant time when the epoch is nonzero. A server's transport MAY drop
   natively, before this list, a datagram shorter than the smallest packet a
   server receives (the connection disconnect packet minimum wire size of
   [t8.11 Packet sizes](#t8.11)) or longer than the receive ceiling. Such a
   drop MUST be counted as `PREFILTER_TOO_SHORT` or `PREFILTER_TOO_LARGE`; it
   does not reach rule 1 and is not counted as `PACKETS_RECEIVED`. A server
   transport that filters in the kernel (XDP) MAY drop there, before this
   list, only the datagrams below, each counted in the kernel counter named
   and in no counter of this list. A datagram that passes them and finds no
   socket to take it is dropped and counted in `XDP_KERNEL_DROPPED_NO_SOCKET`,
   a failure of the transport rather than a check. A frame too short to hold
   its IPv4 or IPv6 header is dropped there with no count, whatever its port.
   1. A datagram shorter than the smallest packet a server receives, or whose
      UDP length is below the UDP header: `XDP_KERNEL_DROPPED_TOO_SMALL`.
   2. A datagram longer than the receive ceiling, or whose UDP length exceeds
      the length its IP header leaves for it or its frame (a malformed IP
      length leaves none): `XDP_KERNEL_DROPPED_TOO_LARGE`.
   3. A filter epoch other than the server's: `XDP_KERNEL_DROPPED_WRONG_EPOCH`.
   4. A filter value other than the server's: `XDP_KERNEL_DROPPED_WRONG_FILTER`.
   5. A packet type a server does not receive, or a size that is not that
      type's wire size (exactly the size for the connection request and
      response; from the type's minimum to the receive ceiling for the session
      types and the connection probe), which rules 3, 4 and 6 and [t12 Handshake: server](#t12) rule 2
      refuse: `XDP_KERNEL_DROPPED_INVALID_TYPE`.
   6. A session packet whose sequence is the receiver's replay window depth or
      more behind the highest sequence the server has accepted from its source
      address and port, which [t14 Replay protection](#t14) refuses:
      `XDP_KERNEL_DROPPED_REPLAYED`.
   7. The first fragment of an IP datagram addressed to the server's address
      and port: `XDP_KERNEL_DROPPED_FIRST_FRAGMENT`; and a datagram addressed
      to it whose UDP header sits behind IPv4 options or IPv6 extension
      headers: `XDP_KERNEL_DROPPED_IP_OPTIONS_OR_EXTENSION`. A server never
      needs IP fragmentation and never sends options or extension headers.
3. A receiver MUST reject a packet type at or above the first reserved
   packet type as `RESERVED_TYPE`.
4. A server MUST reject the connection denied, connection challenge and
   connection cookie types as `WRONG_DIRECTION`. A client MUST reject the
   connection request and connection response types as `WRONG_DIRECTION`.
   These types travel in one direction only.
5. A server MUST pass a connection request to
   [t12 Handshake: server](#t12). A client MUST apply the connection cookie
   state gate before checking its exact wire size, then pass an accepted cookie
   to [t11 Handshake: client](#t11). A cookie in any other client state is
   `CLIENT_COOKIE_WRONG_STATE`; a cookie in an accepted state with the wrong
   exact size is `CLIENT_COOKIE_WRONG_SIZE`. Connection requests and cookies
   carry no sealed data.
6. For every other type with both checks, a receiver MUST apply the type's
   size check before its state gate and before any decryption. A packet that
   fails the size check MUST increment the type's `WRONG_SIZE` counter and
   MUST NOT increment the integrity-failure count or a `DID_NOT_OPEN` counter.
7. A receiver MUST apply each remaining type's state gate. A packet the
   current state does not process is dropped with that type's `WRONG_STATE`
   counter. A connection probe's gates are those of
   [t11.4 Path probe](#t11.4) at a client and of
   [t12 Handshake: server](#t12) rule 15 at a server.
8. A server MUST look up the connection mapping for the source address. A
   packet with no mapping is `NO_MAPPING`. A client MUST drop a datagram
   whose source is not the server it dialed, before the list above.
9. A receiver MUST reconstruct the 64-bit sequence from the 32-bit wire
   field and the highest sequence already opened. A reconstructed sequence
   of zero is `ZERO_SEQUENCE`.
10. For the session types, a receiver MUST reject a sequence already marked
    received as `ALREADY_RECEIVED`, before decryption. The handshake types
    have no replay test.
11. For the connection denied and connection challenge types, the clear
    session nonce sits between the sequence and the sealed data; a client
    MUST derive handshake keys into temporary storage and MUST commit them
    only after the open succeeds.
12. A server MUST reject a session packet whose mapping has no assigned
    slot as `NOT_CONNECTED`, before decryption. The packet is not opened, so
    the drop says nothing of its authenticity: it MUST NOT increment the
    integrity-failure count or a `DID_NOT_OPEN` counter. The connection
    response is not a session packet and is not gated here.
13. A receiver MUST open the sealed data with the key for the type and the
    associated data of [t9 Packet protection](#t9). A packet that does not
    open, or whose expected handshake plaintext size is not exact, is
    `DID_NOT_OPEN`; this check alone increments the integrity-failure count
    that [t14 Replay protection](#t14) bounds. A connection response that
    opens and whose padding is not all zero is
    `CONNECTION_RESPONSE_PADDING_NOT_ZERO`; it opened, so it does not
    increment the integrity-failure count. A connection probe that opens and
    whose padding is not all zero is likewise
    `CONNECTION_PROBE_PADDING_NOT_ZERO` at a server and
    `CLIENT_PROBE_PADDING_NOT_ZERO` at a client.
14. For the session types, a receiver MUST mark the sequence received and
    then advance the most recent sequence.
15. For session types, a receiver MUST read and validate the ack block at
    the front of the opened data as [t15 Acknowledgement](#t15) specifies. A
    malformed block is `BAD_ACK_BLOCK`; the type data behind it is not
    examined. Handshake types have no ack block.
16. For session types, a receiver MUST check the opened size less the ack
    block against the type. A mismatch is `WRONG_OPENED_SIZE`.
17. Before applying the ack block, a client MUST validate the index and
    slot count in a keep-alive. The slot count MUST be at least 1 and at
    most the slot count maximum, and the index MUST be less than the slot
    count; within that the client has no opinion about the server's slot
    count. An invalid value is `CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE`.
18. After the session checks pass, a receiver MUST apply the ack block's
    delivery information and refresh the connection's receive time, then
    perform the type-specific processing. A type-specific refusal increments
    its counter; it does not undo the ack information or receive-time
    refresh. Handshake types follow their type-specific processing after
    their checks pass.

| Step | Check | Position | Refusal counter |
|---|---|---|---|
| 1 | packet counted | entry | |
| 2 | prefilter length, epoch, value | before decryption | `PREFILTER_TOO_SHORT`, `PREFILTER_TOO_LARGE`, `PREFILTER_WRONG_EPOCH`, `PREFILTER_WRONG_VALUE` |
| 3 | reserved type | before decryption | `RESERVED_TYPE` |
| 4 | direction | before decryption | `WRONG_DIRECTION` |
| 5 | client cookie state gate | before exact cookie size | `CLIENT_COOKIE_WRONG_STATE` |
| 5a | client cookie exact size | after cookie state gate | `CLIENT_COOKIE_WRONG_SIZE` |
| 6 | wire size for each other type | before its state gate and before decryption | the type's `WRONG_SIZE` |
| 7 | remaining state gates | before decryption | the type's `WRONG_STATE` |
| 8 | server mapping | before decryption | `NO_MAPPING` |
| 9 | sequence reconstruction | before decryption | `ZERO_SEQUENCE` |
| 10 | replay already received | before decryption | `ALREADY_RECEIVED` |
| 12 | server slot gate | before decryption | `NOT_CONNECTED` |
| 13 | sealed open and expected handshake plaintext size | decryption | `DID_NOT_OPEN` |
| 15 | session ack block | after decryption | `BAD_ACK_BLOCK` |
| 16 | session opened size less the ack block | after decryption | `WRONG_OPENED_SIZE` |
| 17 | client keep-alive index and slot count | after decryption, before ack application | `CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE` |
| 18 | type-specific processing | after session ack application, or after handshake checks | the type's own counters |

The fixed sizes of the handshake types, the minimum wire sizes of the session
types, and the response padding are:

| Name | Value | Unit | Kind | Defined in |
|---|---|---|---|---|
| receive connection request wire size | `318` | bytes | size | [t8 Packet formats](#t8) |
| receive connection denied wire size | `34` | bytes | size | [t8 Packet formats](#t8) |
| receive connection challenge wire size | `66` | bytes | size | [t8 Packet formats](#t8) |
| receive connection response wire size | `50` | bytes | size | [t8 Packet formats](#t8) |
| receive connection cookie wire size | `38` | bytes | size | [t8 Packet formats](#t8) |
| receive connection keep-alive minimum wire size | `41` | bytes | size | [t8 Packet formats](#t8) |
| connection payload minimum wire size | `34` | bytes | size | [t8 Packet formats](#t8) |
| connection disconnect minimum wire size | `33` | bytes | size | [t8 Packet formats](#t8) |
| connection ack minimum wire size | `33` | bytes | size | [t8 Packet formats](#t8) |
| connection response padding | `24` | bytes | size | [t8 Packet formats](#t8) |

A session packet's total wire size is its minimum or larger, up to the
receive ceiling, which equals the maximum packet size. After the ack block, a
connection payload packet MUST hold at least one byte and MUST NOT exceed
the received payload maximum of [t3 Constants and registries](#t3). A
receiver MUST refuse a payload outside that range as the type's
`WRONG_OPENED_SIZE`, before timeout refresh or ack processing.

The vectors below name one malformed packet per refusal and the counter it
fires. Each packet begins with the prefilter header of type, epoch and the
test filter value, and each is truncated or altered at the step it tests.

```vector t10.prefilter-too-short
input: a connection payload packet truncated one byte below the prefilter header
counter: PREFILTER_TOO_SHORT
05 00 b7 59 01
```

```vector t10.prefilter-wrong-epoch
input: a connection payload packet whose epoch is not a held generation
counter: PREFILTER_WRONG_EPOCH
05 01 b7 59 01 00
```

```vector t10.prefilter-wrong-value
input: a connection payload packet whose filter value is not the receiver's
counter: PREFILTER_WRONG_VALUE
05 00 00 00 00 00
```

```vector t10.reserved-type
input: a packet whose type is the first reserved packet type
counter: RESERVED_TYPE
0a 00 b7 59 01 00
```

```vector t10.server-wrong-direction
input: a connection denied packet arriving at a server
counter: WRONG_DIRECTION
01 00 b7 59 01 00
```

```vector t10.client-session-wrong-size
input: a connection keep-alive packet that is its prefilter header alone, six bytes, below its minimum wire size
counter: CLIENT_KEEP_ALIVE_WRONG_SIZE
04 00 b7 59 01 00
```

```vector t10.prefilter-too-large
input: a connection payload packet one byte above the receive ceiling
counter: PREFILTER_TOO_LARGE
05 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00
```

```vector t10.client-wrong-direction
input: a connection request packet arriving at a client
counter: WRONG_DIRECTION
00 00 b7 59 01 00
```

```vector t10.client-cookie-state-before-size
input: an undersized connection cookie at a client in a state that rejects cookies
counter: CLIENT_COOKIE_WRONG_STATE
07 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00
```

```vector t10.client-wrong-state
input: a connection keep-alive packet at a client not in a session state
counter: CLIENT_KEEP_ALIVE_WRONG_STATE
04 00 b7 59 01 00 e8 03 00 00 1e 9e 15 64 b9 d8
a0 8f 69 ab 93 07 a5 3c d6 bd 36 10 9b b0 8d a2
eb f0 0c 58 72 a1 61 89 5c
```

```vector t10.server-no-mapping
input: a connection keep-alive packet from an address with no mapping
counter: KEEP_ALIVE_NO_MAPPING
04 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00
```

```vector t10.server-not-connected
input: a connection keep-alive packet for a mapping with no assigned slot
counter: KEEP_ALIVE_NOT_CONNECTED
04 00 b7 59 01 00 e8 03 00 00 2e 73 ac 3a 5d df
e7 a5 8a f0 4a f3 97 9d f3 76 4f 63 86 5e 87 c3
a7 95 de 8a 14 63 9f ef d9
```

```vector t10.zero-sequence
input: a connection keep-alive packet whose reconstructed sequence is zero
counter: CLIENT_KEEP_ALIVE_ZERO_SEQUENCE
04 00 b7 59 01 00 00 00 00 00 1e 9e 15 64 b9 d8
a0 8f 69 ab 93 07 a5 3c d6 bd 36 10 9b b0 8d a2
eb f0 0c 58 72 a1 61 89 5c
```

```vector t10.already-received
input: a connection keep-alive packet whose sequence is already marked received
counter: CLIENT_KEEP_ALIVE_ALREADY_RECEIVED
04 00 b7 59 01 00 e8 03 00 00 1e 9e 15 64 b9 d8
a0 8f 69 ab 93 07 a5 3c d6 bd 36 10 9b b0 8d a2
eb f0 0c 58 72 a1 61 89 5c
```

```vector t10.did-not-open
input: a connection keep-alive packet sealed under a key the receiver does not hold
counter: CLIENT_KEEP_ALIVE_DID_NOT_OPEN
04 00 b7 59 01 00 e8 03 00 00 f8 c3 ad 9b 05 4e
a2 d3 b5 79 df 29 48 34 2f 37 a2 ed 04 b2 a3 c5
80 e9 76 56 03 39 5a 86 f9
```

```vector t10.bad-ack-block
input: a connection keep-alive packet whose ack block is malformed
counter: CLIENT_KEEP_ALIVE_BAD_ACK_BLOCK
04 00 b7 59 01 00 e8 03 00 00 1b 9e 15 64 b9 d8
a0 8f 69 ab 93 03 a5 3c d6 f9 ca a7 aa 67 80 34
72 e7 c7 e7 29 0e b7 e3 b0
```

```vector t10.wrong-opened-size
input: a connection keep-alive packet with nine type bytes after the ack block
counter: CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE
04 00 b7 59 01 00 e8 03 00 00 1e 9e 15 64 b9 d8
a0 8f 69 ab 93 03 a5 3c d6 c6 66 d0 81 1d 7c aa
b2 68 85 9b 24 aa ce 61 8d c3
```

```vector t10.keep-alive-invalid-index
input: a validly opened keep-alive whose client index equals its slot count
counter: CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE
04 00 b7 59 01 00 e8 03 00 00 1e 9e 15 64 b9 d8
a0 8b 69 ab 93 07 a5 3c d6 44 b7 75 ab ef f4 b1
cc 53 09 0e 57 e4 9c d1 fb
```

<a id="t11"></a>
## t11. Handshake: client

The client is in exactly one of the states of the table below. A state number is signed: a negative state is how the last attempt or connection ended, and a non-negative state is a state the client acts in.

1. A client MUST be created in disconnected (0) and MUST hold no connect token at creation. A connect token MUST be accepted only in disconnected (0) or in a negative state once any retiring transport from the ended attempt has finished stopping. In every positive state, or while a retiring transport has not finished stopping, a connect token MUST be ignored and the state MUST NOT change.
2. An accepted connect token MUST perform the per-connection reset of [t13 Session: keep-alive, timeout, disconnect, slot reset](#t13) and MUST be checked before any packet is sent. The token is invalid when its address flags name no family or set any bit above the two family flags, when its create timestamp is later than its expire timestamp, when its timeout seconds is zero or negative, or when its version is not the version of [t3 Constants and registries](#t3), a token of an earlier version included, or when the connect data's zero pad is not all zero. An invalid token MUST put the client in invalid connect token (-6). A token whose expire timestamp is not later than the current time MUST put the client in connect token expired (-7). Neither check sends a packet. A token that passes both checks and names a flagged address, IPv4 or IPv6, whose port is 0 can reach no server: the client MUST refuse it at connect, before any packet, and stays in disconnected (0); the reference implementation's connect returns `ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO` when no earlier refusal at connect applies. In a build without the development flag, a token whose server key id is the id of the development server key is refused first ([t19.2 Development keys](#t19.2) rule 2), with the same silence and the same state.
3. An accepted token MUST select one server address for the whole attempt: the IPv6 address when its flag is set and the client's host can open an IPv6 socket; otherwise the IPv4 address when its flag is set; otherwise the IPv6 address. A host that cannot open a socket of the selected family MUST NOT send to it. When the token names both families and the client's socket for the selected IPv6 address is refused, at open or at connect, for any reason but a want of memory, the client MUST open a socket for the IPv4 address on the same transport and connect it before it treats that transport as refused; when that socket is granted, the IPv4 address is the server address for the attempt and nothing races. A refusal for want of memory on either family ends the attempt. When the token names both families and the host can use both, the selected address is the IPv6 address and the client MUST also dial the IPv4 address, from a socket of its own opened with the connect, and send each requesting cookie (1) packet to both addresses until the first valid connection cookie arrives. Only this stateless stage races: that first cookie commits the attempt to the family it arrived on, the committed family's address is the server address for the rest of the attempt, the client MUST send its connection request only to that family, and it MUST close the other family's socket. A packet from the other family's address after the commit, a late cookie included, MUST be dropped and counted as from a foreign source. The token's lifetime and timeout bound the attempt as for one address. With one family named, or one family usable, the choice is the single address exactly as above.
4. An attempt MUST begin with a fresh connection salt and a fresh ephemeral keypair. The handshake and session sending sequences MUST start at one and MUST NOT be reset within the attempt.
5. The client MUST enter requesting cookie (1), sending connection request (2), sending connection response (3) and connected (4) in that order, each at most once per attempt.
6. While the client is in requesting cookie (1) or sending connection request (2), it MUST abandon the attempt for connect token expired (-7) once the token's lifetime, the difference between its expire timestamp and its create timestamp, has elapsed since the attempt began. The check does not apply in sending connection response (3) or connected (4): from the moment the client has sent its connection response the server can already hold it connected, so from then on the only clock that ends the attempt is the timeout of rule 8, and in sending connection response (3) the client waits for the timeout even when the timeout is larger than the token's lifetime.
7. In requesting cookie (1), sending connection request (2) and sending connection response (3), the client MUST retransmit its current packet at the send rate of [t17 Timing and defaults](#t17) until a packet advances it, or a packet or a deadline ends the attempt. When a packet advances the client from requesting cookie (1) to sending connection request (2), or from sending connection request (2) to sending connection response (3), the client MAY send the packet of the new state at its next protocol update without waiting for the send rate, at most once for each advance; the send rate then runs from that send. In those three states, apart from that one send for each advance, a client MUST NOT send a packet because a packet arrived, and it MUST NOT send from inside the processing of a received packet. Each state is entered at most once in an attempt, so an attempt sends at most two packets more than the send rate alone would send, whatever arrives. The first cookie the client accepts can be forged by anyone who sees its cookie request and echoes its salt, and such a forgery brings forward that one connection request and no more; a cookie that does not advance the client (a later cookie, forged or not: [t11.1 Cookie processing](#t11.1)) brings nothing forward. The packet brought forward is the one the next scheduled send would have carried, so no arrival can be turned into an amplifier.
8. In a positive state below connected (4), a client that has accepted no authenticated packet for the token's timeout MUST move to the state whose number is one less than the negation of its current state: requesting cookie (1) to cookie request timed out (-2), sending connection request (2) to connection request timed out (-3), sending connection response (3) to connection response timed out (-4). In connected (4) the same silence MUST move the client to connection timed out (-5). An authenticated packet is one that opens under the attempt's keys: a connection challenge or a session packet. The timeout runs from the attempt's start until the first one, and a connection cookie never restarts it ([t11.1 Cookie processing](#t11.1)). In connected (4) an authenticated probe reply ([t11.4 Path probe](#t11.4)) is an authenticated packet like any other.
9. A negative state MUST persist until the client disconnects or accepts a new connect token after any retiring transport from the ended attempt has finished stopping. A disconnect from any state MUST perform the per-connection reset of [t13 Session: keep-alive, timeout, disconnect, slot reset](#t13) and MUST return the client to disconnected (0). From disconnected (0), or from a negative state once any retiring transport has finished stopping, the client MAY connect again with a new token.

The state numbers:

| Name | Value | Meaning |
|---|---|---|
| mtu probe failed | `-14` | small probes came back but packets of the connection's own first size never did ([t11.4 Path probe](#t11.4)) |
| protocol violation | `-10` | the server sent what the protocol forbids: a challenge carrying a small-order key ([t11.2 Challenge and denial processing order](#t11.2) step 4) |
| connect token expired | `-7` | the attempt ended at the token's lifetime |
| invalid connect token | `-6` | the attempt never began: the token failed a pre-send check |
| connection timed out | `-5` | an established connection received nothing for the timeout |
| connection response timed out | `-4` | no answer to the response for the timeout |
| connection request timed out | `-3` | no answer to the request for the timeout |
| cookie request timed out | `-2` | no answer to the first request for the timeout |
| connection denied | `-1` | the server denied the attempt |
| disconnected | `0` | the client holds no connection and may connect |
| requesting cookie | `1` | the client waits for a cookie |
| sending connection request | `2` | the client waits for a challenge or a denial |
| sending connection response | `3` | the client waits for the server's first session packet |
| connected | `4` | the connection is established |

These are the states of the connection layer. An application interface MAY
report further negative states for ends that the layers above decide, and
none of them is on the wire. The reference implementation reports server
disconnected (-8) where this table moves to disconnected (0) on a received
disconnect; reliable timed out (-9), configuration mismatch (-11), message
memory exhausted (-12) and message not received (-13) for the ends of RN-2
and of its own interface; and protocol violation (-10) both for those ends
and where the integrity limit of [t9 Packet protection](#t9) rule 8 ends the
connection.

<a id="t11.1"></a>
### t11.1. Cookie processing

A connection cookie packet MUST be processed in requesting cookie (1) and sending connection request (2) and MUST be ignored in every other state. A client MUST refuse a packet whose size is not the cookie packet size of [t8 Packet formats](#t8), and MUST ignore one whose echoed connection salt is not the attempt's salt. A client that accepts a cookie MUST store its last 24 bytes and MUST NOT send a packet from its processing; the first accepted cookie of an attempt advances the client and MAY bring its next request forward to the next protocol update, once, as [t11 Handshake: client](#t11) rule 7 allows, and a later cookie brings nothing forward. The first cookie accepted in an attempt is the kept cookie, and no later cookie replaces it. A cookie accepted in sending connection request (2) MUST replace only the latest cookie, and once a latest cookie is stored the client's requests MUST alternate between the kept cookie and the latest cookie, starting with the kept cookie, so the kept cookie goes out on at least every second request. In requesting cookie (1) the accepted cookie MUST move the client to sending connection request (2); in sending connection request (2) the state MUST NOT change. The client trusts only the server: a cookie's salt rides in the clear, so anyone who sees the request can echo it, and an accepted cookie MUST NOT refresh the client's last-received time and MUST NOT be taken as a round-trip sample. Both come only from the connection challenge and the packets after it that open under the attempt's keys. For the same reason a cookie never displaces the kept cookie: a forged cookie can cost the client a request, but no packet that does not open under the attempt's keys moves the handshake backwards, and a genuine fresh cookie, sent by the server once the kept cookie has expired, still goes out on every second request.

<a id="t11.2"></a>
### t11.2. Challenge and denial processing order

A connection challenge packet MUST be processed only in sending connection request (2); in every other state it MUST be ignored. A connection denied packet MUST be processed in sending connection request (2) and sending connection response (3); in every other state it MUST be ignored.

Each packet MUST be checked in this order:

1. Its size MUST be the packet's wire size of [t8 Packet formats](#t8). A client MUST refuse a wrong-size packet as WRONG_SIZE before any state, sequence or cryptographic check, MUST NOT count an integrity failure for it, and MUST NOT change its state.
2. Its sequence MUST be nonzero; a sequence of zero MUST be refused with no state change.
3. In sending connection request (2), a challenge MUST derive the handshake keys from the carried session nonce and open under them. If it does not open, the client MUST refuse it, MUST count an integrity failure, and MUST NOT change its state.
4. An accepted challenge whose server ephemeral key is not small-order MUST derive the four connection keys from the ephemeral exchange, MUST erase the ephemeral secret, MUST build the response once, and MUST move to sending connection response (3), carrying its first packet size P0 ([t11.4 Path probe](#t11.4)). When the exchange reports a small-order server ephemeral key ([t7 Key schedule](#t7) rule 5), the challenge opened under the handshake keys, so the server (or a holder of the token's keys) sent what the protocol forbids: the client MUST count `CLIENT_CHALLENGE_SMALL_ORDER_KEY`, MUST NOT derive a session key, MUST release the connection state and MUST move to protocol violation (-10) at once, without waiting for a deadline.
5. A denial in sending connection request (2) MUST open under handshake keys derived from its carried session nonce; a denial in sending connection response (3) MUST open under the handshake server-to-client key the client already holds. If it does not open, the client MUST refuse it, MUST count an integrity failure, and MUST NOT change its state.
6. An accepted denial MUST release the connection state and MUST move to connection denied (-1).

The response of step 4 MUST be retransmitted byte for byte; a later challenge MUST NOT produce a second response.

<a id="t11.3"></a>
### t11.3. Session processing before connected

A session packet opens under the session keys from sending connection response (3) on. Every session packet that opens and passes the session checks of [t10 Receive processing](#t10), steps 15 to 17, MUST refresh the last-received time and MUST have its ack block applied, as step 18 states; one that opens and then fails one of those session checks refreshes nothing, and a type-specific refusal after them does not undo the refresh. A keep-alive received in sending connection response (3) MUST store the client index and the slot count it carries and MUST move the client to connected (4). A payload received in sending connection response (3) MUST be ignored and counted as the type's `WRONG_STATE`, before it is opened: the application is handed payloads only once connected (4), so its reply can be sent. The keep-alive that connects the client can arrive after the server's first payloads; the server's resend carries a reliable message again after it. A disconnect received in sending connection response (3) MUST release the connection state and MUST move the client to disconnected (0). An application message the client sends before connected (4) is dropped and counted, as [RN-2 m1.5 Sending on a connection that is not connected](MESSAGES.md#m1.5) states.

| State | Event | Guard | Action | Next state |
|---|---|---|---|---|
| disconnected (0) or any negative state | connect | retiring transport still stopping | ignore | unchanged |
| disconnected (0) or any negative state | connect | no retiring transport stopping; token invalid | per-connection reset; do not begin an attempt | invalid connect token (-6) |
| disconnected (0) or any negative state | connect | no retiring transport stopping; token expired | per-connection reset; do not begin an attempt | connect token expired (-7) |
| disconnected (0) or any negative state | connect | no retiring transport stopping; token valid | per-connection reset; fresh salt and ephemeral keypair; sequences at one | requesting cookie (1) |
| disconnected (0) | any other event | | ignore | disconnected (0) |
| any negative state | disconnect | | per-connection reset | disconnected (0) |
| any negative state | any other event | | ignore | unchanged |
| requesting cookie (1) | update, send due | | send request with a zero return cookie | requesting cookie (1) |
| requesting cookie (1) | cookie | size correct, salt matches | store the last 24 bytes as the kept cookie; a client that takes the early send of [t11 Handshake: client](#t11) rule 7 arms it | sending connection request (2) |
| requesting cookie (1) | cookie | size wrong or salt differs | ignore | requesting cookie (1) |
| requesting cookie (1) | timeout | no authenticated packet for the token timeout since the attempt began | | cookie request timed out (-2) |
| requesting cookie (1) | total deadline | token lifetime elapsed | | connect token expired (-7) |
| sending connection request (2) | update, send due or early send armed | | send request with the kept cookie, or, once a latest cookie is stored, with the kept and the latest cookie in turn; clear the early send | sending connection request (2) |
| sending connection request (2) | cookie | size correct, salt matches | replace the latest cookie; the kept cookie stays | sending connection request (2) |
| sending connection request (2) | cookie | size wrong or salt differs | ignore | sending connection request (2) |
| sending connection request (2) | challenge | size correct, opens, server key not small-order | derive keys; erase the ephemeral secret; build the response; a client that takes the early send of [t11 Handshake: client](#t11) rule 7 arms it | sending connection response (3) |
| sending connection request (2) | challenge | size correct, opens, small-order server key | count CLIENT_CHALLENGE_SMALL_ORDER_KEY; release the connection state | protocol violation (-10) |
| sending connection request (2) | challenge | size wrong | refuse as WRONG_SIZE | sending connection request (2) |
| sending connection request (2) | challenge | sequence zero or does not open | refuse; an unopened packet counts an integrity failure | sending connection request (2) |
| sending connection request (2) | denied | size correct, opens | release the connection state | connection denied (-1) |
| sending connection request (2) | denied | size wrong | refuse as WRONG_SIZE | sending connection request (2) |
| sending connection request (2) | denied | sequence zero or does not open | refuse; an unopened packet counts an integrity failure | sending connection request (2) |
| sending connection request (2) | timeout | no authenticated packet for the token timeout since the attempt began (a cookie does not count) | | connection request timed out (-3) |
| sending connection request (2) | total deadline | token lifetime elapsed | | connect token expired (-7) |
| sending connection response (3) | update, send due or early send armed | | send the stored response byte for byte; clear the early send | sending connection response (3) |
| sending connection response (3) | keep-alive | opens | store the client index and the slot count | connected (4) |
| sending connection response (3) | payload | | refuse as WRONG_STATE | sending connection response (3) |
| sending connection response (3) | ack | opens | refresh the last-received time; apply the ack block | sending connection response (3) |
| sending connection response (3) | denied | size correct, opens | release the connection state | connection denied (-1) |
| sending connection response (3) | denied | size wrong | refuse as WRONG_SIZE | sending connection response (3) |
| sending connection response (3) | denied | sequence zero or does not open | refuse; an unopened packet counts an integrity failure | sending connection response (3) |
| sending connection response (3) | disconnect | opens | release the connection state | disconnected (0) |
| sending connection response (3) | timeout | no authenticated packet for the token timeout | | connection response timed out (-4) |
| connected (4) | update, send due | | send a keep-alive with the client index and the slot count | connected (4) |
| connected (4) | session packet | opens | refresh the last-received time; deliver a payload; apply an ack block | connected (4) |
| connected (4) | disconnect | opens | release the connection state | disconnected (0) |
| connected (4) | timeout | no packet received for the token timeout | | connection timed out (-5) |

An event a state does not list is ignored in that state with no state change. A packet that fails a guard is refused and counted, with no state change except where the table states one.

```vector t11.client-transcript
input: the frozen connect token of 576 bytes and its protocol id
input: connection salt 53 41 4c 54 30 30 30 31
input: the published client ephemeral keypair and server ephemeral keypair
input: the published session nonce 4e 4f 4e 43 45 30 30 31
input: the cookie is the one the cookie vector of Handshake: server issues to 198.51.100.7:56789 at server time 1756166400 with cookie lifetime 3: expire 1756166403
input: updates at 1000.0, 1000.1, 1000.2 and 1000.31 seconds; the challenge is lost
input: bytes 1 to 518 are the first request, 519 to 1036 the request with the cookie, 1037 to 1554 the request retransmitted after the lost challenge, 1555 to 1604 the response
state after packet 1: requesting cookie (1)
state after packet 2: sending connection request (2)
state after packet 3: sending connection request (2), the challenge lost
state after packet 4: sending connection response (3)
00 00 b7 59 01 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 53 41
4c 54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b
9a 4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3
c0 fd a1 4c be 24 9c bc 37 17 88 77 66 55 44 33
22 11 00 f9 ac 68 00 00 00 00 2c fa ac 68 00 00
00 00 0a 00 00 00 01 cb 00 71 0a 40 9c 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 e7 fc ff d4 63 bf f9 25 30 31
32 33 34 35 36 37 38 39 3a 3b 3c 3d 3e 3f 40 41
42 43 44 45 46 47 d5 42 4d 63 74 56 17 5e d2 a9
40 2e 1d e5 ad d9 16 c6 d4 82 9e 33 be 58 1f 0a
56 a1 fe 04 e7 20 e2 d4 12 5b d6 5c be cb eb 95
d8 59 1b 92 19 69 5a 11 84 75 dd 2e b8 af 36 10
9b 3d 1e d5 66 47 b7 ce 6b 9c f3 bb 48 50 d0 ca
70 52 35 c8 55 a6 7f d7 45 31 3a 55 60 e1 7b 57
34 e8 0c 20 ac 7d aa 81 08 2a ce 36 fc 18 f2 63
82 2f dd 09 80 1b 3f 19 aa 62 a3 21 24 6a 6e 17
7d 9a 3c c9 4e 49 e5 77 cd 72 67 d2 07 fb c9 8a
04 56 cd be a6 9b e4 47 71 a2 74 7a fd 8b 00 00
b7 59 01 00 03 f9 ac 68 00 00 00 00 0f b2 b2 8f
32 db d6 c9 eb 36 4f 57 74 86 f3 e9 53 41 4c 54
30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a 4c
de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0 fd
a1 4c be 24 9c bc 37 17 88 77 66 55 44 33 22 11
00 f9 ac 68 00 00 00 00 2c fa ac 68 00 00 00 00
0a 00 00 00 01 cb 00 71 0a 40 9c 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 e7 fc ff d4 63 bf f9 25 30 31 32 33
34 35 36 37 38 39 3a 3b 3c 3d 3e 3f 40 41 42 43
44 45 46 47 d5 42 4d 63 74 56 17 5e d2 a9 40 2e
1d e5 ad d9 16 c6 d4 82 9e 33 be 58 1f 0a 56 a1
fe 04 e7 20 e2 d4 12 5b d6 5c be cb eb 95 d8 59
1b 92 19 69 5a 11 84 75 dd 2e b8 af 36 10 9b 3d
1e d5 66 47 b7 ce 6b 9c f3 bb 48 50 d0 ca 70 52
35 c8 55 a6 7f d7 45 31 3a 55 60 e1 7b 57 34 e8
0c 20 ac 7d aa 81 08 2a ce 36 fc 18 f2 63 82 2f
dd 09 80 1b 3f 19 aa 62 a3 21 24 6a 6e 17 7d 9a
3c c9 4e 49 e5 77 cd 72 67 d2 07 fb c9 8a 04 56
cd be a6 9b e4 47 71 a2 74 7a fd 8b 00 00 b7 59
01 00 03 f9 ac 68 00 00 00 00 0f b2 b2 8f 32 db
d6 c9 eb 36 4f 57 74 86 f3 e9 53 41 4c 54 30 30
30 31 3a 55 3d 74 79 2d 72 7e fa 9b 9a 4c de 3d
a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3 c0 fd a1 4c
be 24 9c bc 37 17 88 77 66 55 44 33 22 11 00 f9
ac 68 00 00 00 00 2c fa ac 68 00 00 00 00 0a 00
00 00 01 cb 00 71 0a 40 9c 00 00 00 00 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 e7 fc ff d4 63 bf f9 25 30 31 32 33 34 35
36 37 38 39 3a 3b 3c 3d 3e 3f 40 41 42 43 44 45
46 47 d5 42 4d 63 74 56 17 5e d2 a9 40 2e 1d e5
ad d9 16 c6 d4 82 9e 33 be 58 1f 0a 56 a1 fe 04
e7 20 e2 d4 12 5b d6 5c be cb eb 95 d8 59 1b 92
19 69 5a 11 84 75 dd 2e b8 af 36 10 9b 3d 1e d5
66 47 b7 ce 6b 9c f3 bb 48 50 d0 ca 70 52 35 c8
55 a6 7f d7 45 31 3a 55 60 e1 7b 57 34 e8 0c 20
ac 7d aa 81 08 2a ce 36 fc 18 f2 63 82 2f dd 09
80 1b 3f 19 aa 62 a3 21 24 6a 6e 17 7d 9a 3c c9
4e 49 e5 77 cd 72 67 d2 07 fb c9 8a 04 56 cd be
a6 9b e4 47 71 a2 74 7a fd 8b 03 00 b7 59 01 00
01 00 00 00 9c 08 60 98 96 b9 d4 05 d5 14 9e 1e
d9 da e4 dc 2b d2 4a e4 cd a1 93 10 da df 2a a8
8c 0a c1 d5 d2 a5 a1 cc c7 3d c3 0c
```
The cookie moves the client from requesting cookie (1) to sending connection request (2); the lost challenge leaves it in sending connection request (2) until the retransmitted request draws the same challenge again; the accepted challenge moves it to sending connection response (3); the server's keep-alive moves it to connected (4).

<a id="t11.4"></a>
### t11.4. Path probe

A link MTU list ([t2.3 Configuration surface](#t2.3)) gives each address family an ordered list of candidate packet sizes. The packet size of a link MTU m is m less 28 over IPv4 and m less 48 over IPv6, the IP and UDP headers, never above the maximum packet size. The candidates of a family are the list's entries in order, each mapped to its packet size, an entry whose size equals the candidate before it dropped; IPv6 skips every entry below the IPv6 minimum link MTU, and uses that minimum alone when no entry is left. The default list gives both families the one candidate 1452. The list 1500, 1492 gives IPv4 the one candidate 1452, so an IPv4 connection on it sends no probe, and gives IPv6 the candidates 1452 and 1444. The three-step list 1492, 1200, 576 gives IPv4 the candidates 1452, 1172 and 548, and IPv6 the one candidate 1444.

1. A client's first packet size P0 is the last candidate of its server's family, the smallest. On accepting the challenge it builds the response as [t11.2 Challenge and denial processing order](#t11.2) step 4 states, carrying P0 in its packet size field ([t8.4 Connection response packet (type 3)](#t8.4)), so every list joins exactly as the default list does: no probe is sent before connected (4).
2. A client whose server address family has one candidate MUST NOT send a connection probe. A client whose family has more than one candidate MUST, once connected, walk the candidates above P one step at a time, smallest first, always probing the next candidate above P, sending pairs: one small probe of the minimum wire size and one large probe of the wire size of the candidate, under one pair number, in the same update. The first pair MUST be sent in the update the client connects in. The next pair is due the probe first interval after it, or twice the round trip measured by the challenge when that is longer, never more than the probe maximum interval. The interval holds while the pairs' small replies come; each pair whose small reply did not come MUST double the interval, never past the probe maximum interval, so under any loss the client sends a pair at least once a probe maximum interval.
3. A pair resolves when the next pair is due. A small reply of the pair with no large reply at the candidate is a strike against the candidate, counting `CLIENT_PROBE_STRIKE`: evidence about the size, not loss, so it leaves the interval as it is. A pair whose small reply did not come is loss and no evidence: it MUST set the candidate's strikes back to zero. The probe strikes strikes in a row MUST rule the candidate out, counting `CLIENT_PROBE_RULED_OUT`, and the walk MUST then wait to re-try that same candidate: a client MUST NOT probe a candidate above one it has ruled out before it has raised P to it. Loss alone, which takes the small probe as well, never rules a candidate out; a loss of large packets only, while the small replies come, for fewer than the probe strikes pairs in a row never rules out a size the path carries, and for that many pairs does. When the first candidate above P0 is ruled out for the first time while P is still P0, the walk probes P0 itself before the wait, with no strike against it, at the probe first interval: its strikes MUST end the connection in mtu probe failed (-14), counting `CLIENT_PROBE_FAILED`, since small probes come back and packets of the connection's own size never do; a large reply at P0 keeps the connection at P0, which is not an error, and the walk waits. P0 is checked once on a connection; a re-try never checks it again and never ends the connection.
4. A ruled-out candidate MUST be re-tried, for as long as the connection lasts, at the times of its re-try schedule, measured from its first rule-out: every re-try first gap for the first re-try first gaps re-tries, then each gap twice the one before, never more than the re-try maximum gap; with the values below, at 10, 20 and 30 s, then 50, 90, 170 and 330 s, then every 300 s. A re-try is a step like any other: pairs at the probe first interval with no strike against the candidate, under rule 3. A re-try ruled out again waits for the first time of the schedule after it, and a time that passed while it ran is not taken. While the walk waits it sends no pair, and a large reply is `CLIENT_PROBE_WRONG_STATE`. A re-try's large reply raises P under rule 7, and if the next candidate is ruled out its schedule starts afresh.
5. The walk has no time limit while its pairs are not evidence: it ends only when P is raised to the largest candidate, when P0 fails as rule 3 states, or with the connection. Once it has ended the client MUST NOT send another probe on the connection; a connection whose P is the largest candidate never probes again.
6. A client MUST process a connection probe only in connected (4), counting `CLIENT_PROBE_RECEIVED`; in every other state it is `CLIENT_PROBE_WRONG_STATE`. It MUST then refuse, in this order, a probe whose wire size is neither the minimum wire size nor a candidate (`CLIENT_PROBE_SIZE_NOT_CANDIDATE`), one whose sequence is zero (`CLIENT_PROBE_ZERO_SEQUENCE`), one that does not open under the session server-to-client key (`CLIENT_PROBE_DID_NOT_OPEN`, an integrity failure), and one whose header is malformed or whose padding is not all zero (`CLIENT_PROBE_PADDING_NOT_ZERO`). A confirm's echo whose size is at least the size being confirmed ends the confirm. A probe reply while the walk has ended or waits for a re-try, of a pair number never sent, a small reply of an earlier pair, or a large reply at a candidate no longer probed is `CLIENT_PROBE_WRONG_STATE`. A small reply of the current pair marks it answered.
7. A large reply at the candidate being probed, from the current pair or any earlier one, proves that size carried both ways. Above P, the client MUST raise P to it at once, counting `CLIENT_PROBE_ACCEPTED`, and MUST send a confirm carrying the new P, then again every confirm interval until the server's echo of it arrives; a later raise replaces the size the confirm carries. A raise to the largest candidate MUST end the walk; below it the walk MUST move to the next candidate above the new P at once, with no strike against it, its first pair due at once and the next the probe first interval after; when a confirm and a pair are due together the confirm goes first. At P0, in its check, the walk waits for the re-try of the candidate above it. P never decreases.
8. A client MUST NOT send a session packet larger than P on the connection, and its payload capacity is C(P) of [t8.11 Packet sizes](#t8.11). A raise keeps the connection's block stride F(P0) of [RN-2 m2.2 Constants](MESSAGES.md#m2.2) and its CONFIG for the connection's life; only the payload capacity grows, so every record queued or in flight, built for a smaller capacity, still fits.

A client and a server on the default list exchange no probe and send the same bytes as an implementation with no link MTU list. On a path that carries the handshake but not a full packet, a client on a longer list connects at its smallest size, which the path carries when the list holds the path's MTU, and then rises a step at a time to the largest size the path carries both ways; it never sends at a size the path drops, and a connection whose own first size the path does not carry ends in mtu probe failed (-14) rather than hanging.

The probe's costs, with the reference implementation on a three-step list at a 50 ms round trip: the join is the default list's, on every path; both ends reach 1452 in 0.16 s on a lossless 1500 path, the client at 0.13 s, one round trip a step, the first pair at connect; at 10% loss each way, in 0.29 s on average and 1.26 s at worst over 50 seeds; at 50% loss for the first 10 s, every one of 50 seeds, in 3.58 s on average and 12.16 s at worst: the one seed that rules 1452 out under the loss takes it at its first re-try, 10 s after the rule-out, and the other 49 are at 1452 by 10.86 s; at 100% loss for the first 10 s, 0.66 s after the loss ends. A size the path does not carry is ruled out the probe strikes pairs after its first, 0.4 s on a lossless path: on a 1200 link both ends reach 1172 in 0.09 s and the walk waits there, 1452 ruled out, in 0.48 s; on a 576 path the walk waits at 548 in 0.46 s, 1172 ruled out and 1452 never sent; and a connection whose own size the path does not carry ends in mtu probe failed (-14) in 0.81 s. The re-try changes none of these times. A pair costs at most 1452 + 34 bytes each way, at most ten a second, none while the walk waits and none once it ends: on a clean path one pair and one confirm for each step. On a 1200 link, once the re-tries of 1452 are at the re-try maximum gap, each re-try is the probe strikes pairs every 300 s: 1189 bytes a minute up and 27 down.

The policy values of this section are below.

| Name | Value | Unit |
|---|---|---|
| link MTU list maximum entries | `8` | entries |
| smallest link MTU | `546` | bytes |
| IPv6 minimum link MTU | `1280` | bytes |
| probe first interval | `0.1` | seconds |
| probe maximum interval | `1` | seconds |
| probe strikes | `4` | strikes |
| confirm interval | `1` | seconds |
| re-try first gap | `10` | seconds |
| re-try first gaps | `3` | re-tries |
| re-try maximum gap | `300` | seconds |

<a id="t12"></a>
## t12. Handshake: server

The server turns a connection request into an encryption mapping, and a connection response into a client slot. It answers only traffic that has cleared the rung that provoked the answer.

1. On a connection request, a server MUST apply the checks below in the order given, and MUST stop at the first that refuses.
2. A server MUST ignore a request whose size is not the request wire size, counting `CONNECTION_REQUEST_WRONG_SIZE`.
3. A server MUST then ignore a request from a source address that is already connected, but for the case of rule 17, counting `CONNECTION_REQUEST_ALREADY_CONNECTED`. A request from a source address that holds a mapping without a connected slot, and whose connection salt or token identifier matches the mapping's, MUST be answered with that mapping's stored connection challenge packet, byte-identical, counting `CONNECTION_REQUEST_CHALLENGE_RESENT`, and it MUST NOT create a second mapping or derive new keys for that address. Only a request whose connection salt matches the mapping's refreshes the mapping's half-open idle deadline ([t17 Timing and defaults](#t17) rule 4). A request from that address whose connection salt and token identifier both differ from the mapping's is a new attempt: it MUST go through every later rule, and it MUST be refused, counting `CONNECTION_REQUEST_TOKEN_ALREADY_USED`, when its token identifier is bound to any source address, its own included. Only once it has passed every check, its sealed block opened, does it replace the half-open mapping: the server releases that mapping's request claim, removes it, and creates the new mapping in its place, which needs no free mapping slot. A refused request leaves the half-open mapping as it was. A mapping with a connected slot is never replaced.
4. A server MUST then ignore a request whose version is not the protocol version, and then one whose protocol id is not the server's.
5. A server MUST then refuse a token whose expire timestamp is not later than the server's current time, counting `CONNECTION_REQUEST_TOKEN_EXPIRED`, and then a token whose create timestamp is more than the creation skew after the server's current time, counting `CONNECTION_REQUEST_TOKEN_CREATED_IN_FUTURE`. Such a token MUST NOT be answered. A server places no limit on a token's lifetime.
6. A server MUST then ignore a request whose timeout is zero or negative, then one whose address flags name no family or set a bit above bit 1, then one whose connect data has a zero pad that is not all zero, counting `CONNECTION_REQUEST_WRONG_VERSION` ([t6.4 Verification and refusal order](#t6.4)), then one whose token address of the family the request arrived on (a v4-mapped source is IPv4) is not one this server advertises, the token's other-family address unread with one exception: a request arriving on IPv4 whose token sets no IPv4 flag is checked against the token's IPv6 address when that address is IPv4-mapped, taken as the IPv4 address it maps; and then one whose server key id is not the id of this server's key, counting `CONNECTION_REQUEST_WRONG_SERVER_KEY`. It MUST NOT answer a request that rules 2, 4, 5 or 6 refuse. A server advertises exactly the addresses it was created with, one for each family it serves, and a token address matches only when it equals one of them, port included: a server created at a family's wildcard advertises that wildcard, and accepts a token naming the loopback only when the loopback is an address it was created with.
7. A server MUST require a valid return cookie before it opens a sealed block or does any asymmetric work, and MUST answer a request without one, with a forged one, or with an expired one with a fresh connection cookie packet, at most one to each source address and port per update, checked before the cookie is computed. A request owed a cookie past that limit MUST be ignored, unanswered; it is counted once, by the counter of its cookie (`CONNECTION_REQUEST_NO_COOKIE`, `CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY` or `CONNECTION_REQUEST_COOKIE_EXPIRED`), and the refusal itself MUST be counted as `CONNECTION_REQUEST_COOKIE_REPLY_WITHHELD`, which is outside the request family. The client sends again at its send rate. The limit does not spend the handshake work budget of rule 8, does not refuse a request with a valid cookie, and MUST be reset at the start of each update. A server MUST NOT limit the cookie packets of one update in all below the connection requests that update processes. A server MUST hold the per-source limit in memory sized at creation that no source can grow: it MAY keep one bit per index of a keyed hash of the source address and port, the key drawn at server creation and kept secret, so that a collision refuses another source for that update only and cannot be aimed; such a bitmap SHOULD hold at least the cookie reply source bitmap policy value of bits for each connection request one update can process, so that a collision refuses an honest source with probability at most the reciprocal of that value. The value is a chosen bound, not a measured optimum.
8. A server MUST check the per-update handshake work budget after the cheap rungs of rule 9 and immediately before the open of rule 10, and MUST refuse, unanswered, a request that reaches that check when the budget is spent, counting `CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED`. Only a request that reaches the check spends budget; a request refused by an earlier rung spends none.
9. A server MUST apply the cheap rungs below in the order given, before it opens the sealed block in rule 10, and MUST stop at the first that refuses:
    1. Ignore, unanswered, a request whose token identifier is bound to a different source address, counting `CONNECTION_REQUEST_TOKEN_ALREADY_USED`.
    2. Ignore, unanswered, a request when the failed-verification budget of the current window is spent and the source has a recorded failure in that window, counting `CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT`. A source with no recorded failure in the window is not refused by that budget ([t17 Timing and defaults](#t17) item 12).
    3. Ignore, unanswered, a request whose token identifier carries a live request claim held by a different source address, counting `CONNECTION_REQUEST_TOKEN_ALREADY_USED`.
    4. Ignore, unanswered, a request that finds no free encryption mapping slot before the open and keypair rungs run, counting `CONNECTION_REQUEST_COULD_NOT_ADD_MAPPING` and `MAPPING_TABLE_FULL`.
    5. Ignore, unanswered, a request whose token identifier finds no free or expired slot in the request-claim table, counting `CONNECTION_REQUEST_CLAIM_TABLE_FULL`.
    6. Ignore, unanswered, a request whose token identifier a request earlier in the same update had verified and that rule 10 then refused because its client id already held a slot, that rule 11 denied because no slot was free, or that rule 17 refused because the connection at its source address is another client's, counting that earlier refusal's counter (`CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED`, `CONNECTION_REQUEST_NO_SLOTS` or `CONNECTION_REQUEST_ALREADY_CONNECTED`). A server MUST remember those token identifiers in memory sized at creation for the largest handshake work budget (one for each verification an update can make), and MUST forget them at the start of each update, so that one token costs at most one verification an update and its next update's request is verified again. With a work budget of one, such a token's first request in each update can still take that update's only verification; a budget of two or more leaves the rest to other requests.
The claim is checked, without being recorded, before the open; the first request whose sealed block opens records the claim for its source address before any keypair work, so a request whose seal does not open records nothing; the claim ends at the handshake deadline, when its half-open mapping is removed before that deadline (rule 14), when processing the request refuses it without retaining a mapping, or when a response binds the token ([t17 Timing and defaults](#t17) item 13). A client refused as `CONNECTION_REQUEST_TOKEN_ALREADY_USED` recovers by retrying from its own address within its token timeout once the claim is gone.
10. A server MUST open the sealed private block with its own server key, the token nonce and the token associated data ([t6.1 Private connect token data](#t6.1)), MUST ignore a request whose sealed block does not open, counting `CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK`, and MUST ignore a request whose client id already holds a slot, but for the case of rule 17.
11. A server MUST deny, with a connection denied packet sealed under the handshake server-to-client key, a request that finds no free slot, and MUST NOT create a mapping for it.
12. A server MUST generate a fresh session nonce and ephemeral keypair for each mapping, MUST derive the connection keys, MUST erase the ephemeral secret, and MUST store the connection challenge in the mapping so that a repeat is byte-identical. A request whose client ephemeral public key the derivation reports as a small-order point ([t7 Key schedule](#t7) rule 5) MUST be ignored, unanswered, counting `CONNECTION_REQUEST_SMALL_ORDER_KEY`, and recorded against its source as a failure ([t17 Timing and defaults](#t17) item 12).
13. A connection response MUST be processed only after it has opened under the mapping's handshake client-to-server key. A server MUST bind the token identifier to the source address at that point, MUST ignore a response when the source address or the client id already holds a slot (rule 17 says when the holder gives way), MUST deny one that finds no free slot, MUST ignore, without denying, one whose free slots are all still held under [t13.4 Slot reset](#t13.4), counting `CONNECTION_RESPONSE_NO_SLOTS`, the counter a denial uses, and otherwise MUST assign a slot, mark the client unconfirmed, and send the first keep-alive. A held slot counts as free for rule 11 and for the denial of this rule.
14. A mapping without a connected slot MUST be removed at its handshake deadline, which is fixed at creation and is never refreshed, or at the half-open idle deadline, which a request carrying the mapping's connection salt or a response that opens under the mapping's handshake key refreshes; whichever comes first. A connected slot MUST be removed at its idle timeout. A retransmitted connection response MUST NOT refresh a connected slot's receive time. The handshake deadline is the same on every link MTU list: the path probe runs after connect ([t11.4 Path probe](#t11.4)). A server MUST count these removals apart: the handshake deadline as `MAPPING_HANDSHAKE_DEADLINE_EXPIRED`, the half-open idle deadline as `MAPPING_IDLE_TIMEOUT`, and the connected idle timeout as both `MAPPING_IDLE_TIMEOUT` and `CLIENT_TIMED_OUT`, so the half-open removals are the difference of the last two. That shared `MAPPING_IDLE_TIMEOUT` is an exception of this revision to [t18 Error handling and counters](#t18) rule 2. When a server removes a half-open mapping before its handshake deadline -- at the half-open idle deadline, or because the integrity limit tears the mapping down -- it MUST release that mapping's request claim before removing the mapping, so a claim never outlives the mapping that holds it. The claim window is therefore min(handshake deadline, half-open idle deadline), and it stays open only while the holder keeps the mapping alive by sending its copied request. A client refused as `CONNECTION_REQUEST_TOKEN_ALREADY_USED` recovers by retrying from its own address within its token timeout once the claim is gone.
15. A server MUST process a connection probe in this order, counting `CONNECTION_PROBE_RECEIVED` on entry, and MUST stop at the first check that refuses: a wire size below the probe minimum or above the receive ceiling, `CONNECTION_PROBE_WRONG_SIZE`; a wire size above the minimum that is not a candidate packet size its own link MTU list gives the source's family ([t11.4 Path probe](#t11.4)), `CONNECTION_PROBE_SIZE_NOT_ALLOWED`; a source with no mapping, `CONNECTION_PROBE_NO_MAPPING`; a mapping that holds no connected slot, `CONNECTION_PROBE_NOT_CONNECTED`; a mapping that has opened a probe of the same kind in this update -- of the minimum wire size (a small probe or a confirm), or larger -- ignored unopened, `CONNECTION_PROBE_WITHHELD`; a sequence of zero, `CONNECTION_PROBE_ZERO_SEQUENCE`; a probe that does not open under the mapping's session client-to-server key, `CONNECTION_PROBE_DID_NOT_OPEN`, an integrity failure; a malformed header or padding that is not all zero ([t8.13 Connection probe packet (type 9)](#t8.13)), `CONNECTION_PROBE_PADDING_NOT_ZERO`; a confirm whose size is not a candidate its list gives the family, `CONNECTION_PROBE_SIZE_NOT_ALLOWED`. Only a probe that opened spends the mapping's one probe of its kind for the update: a probe that does not open spends nothing, so a probe forged at the client's address never withholds the client's own. A confirm whose size is above the slot's packet size MUST raise the slot's packet size to it, counting `CONNECTION_PROBE_CONFIRMED`; this is the only way a slot's packet size rises, and it never falls. A probe or confirm that passes MUST be answered with one connection probe of the same wire size and header, sealed under the session server-to-client key on the mapping's session sequence, counting `CONNECTION_PROBE_ANSWERED`, and refreshes the slot's receive time. A server MUST NOT answer a probe in any other way: a reply is never larger than the probe that provoked it, and is sent only to an address that holds the session key the probe opened under.
16. A connection response that opens MUST carry in its packet size field ([t8.4 Connection response packet (type 3)](#t8.4)) 0, read as the maximum packet size, or a candidate packet size the server's own link MTU list gives the source's family; any other value is ignored, counting `CONNECTION_RESPONSE_SIZE_NOT_ALLOWED`, and is not an integrity failure. The slot that rule 13 assigns starts at that packet size, which only a confirm of rule 15 raises, and a server MUST NOT send a session packet larger than the slot's packet size on that connection.
17. A server MAY offer takeover, which MUST be off until the application turns it on with a length of silence. It changes rules 3, 10, 11 and 13 in one case only: the client id's slot belongs to a connection that has not received a packet that opened for at least that silence. Then a request whose token identifier no response has bound MUST be treated as one whose client id holds no slot and that finds a free one. The response to that request's challenge MUST bind the token and MUST make the old connection due for removal at its idle timeout, in the same update unless a packet that opens arrives for it first; the response itself assigns no slot, and the client's next one is processed as rule 13 says. A server MUST NOT end a connection for a request, which proves no keys, and until the handshake deadline MUST NOT give the slot so freed to another client id. Everybody else is answered as rules 10, 11 and 13 say. The request may come from the old connection's own source address: a server that has a connection so silent there MUST take a request from that address through every later rule, MUST refuse it as `CONNECTION_REQUEST_TOKEN_ALREADY_USED` before the open when a response has bound its token, and, once it has opened, as `CONNECTION_REQUEST_ALREADY_CONNECTED` when the client id is not that connection's. The mapping it makes is a second one for that address, which rule 3 treats as it treats a mapping without a slot, and which MUST NOT change the first: until the old connection has ended, a connection response from the address belongs to the second mapping and every other packet to the first.

An application message the server sends to a slot that is not connected is dropped and counted, as [RN-2 m1.5 Sending on a connection that is not connected](MESSAGES.md#m1.5) states.

The policy values of this section are below.

| Name | Value | Unit |
|---|---|---|
| token creation skew | `30` | seconds |
| failed-verification source table | `64` | sources |
| cookie reply source bitmap | `16` | bits per connection request one update can process |

The cookie lifetime, the cookie key rotation period and the used-token history
capacity per slot are rows of [t3 Constants and registries](#t3). The
response-binding table and the request-claim table each hold that capacity
times max_clients entries. A new binding takes a free or expired entry, and
when the table holds only live bindings it replaces the oldest one: a token
whose binding was replaced that way is no longer refused for reuse from
another address. A new claim takes a free or expired entry and never
displaces a live claim; with none, the request is refused as rule 9 states.
The reference implementation sizes its mapping table at 2 x max_clients
entries. The handshake
deadline is the server configuration field of
[t2.3 Configuration surface](#t2.3). The handshake work budget, the
failed-verification budget and window, and the half-open idle deadline are rows of
[t17 Timing and defaults](#t17).

The cookie MAC of the connection cookie packet
([t8.8 Connection cookie packet (type 7)](#t8.8)) is keyed BLAKE2b
(`crypto_generichash`) with an output of the cookie MAC size below, keyed by
the server's cookie key (the BLAKE2b key size of
[t3 Constants and registries](#t3)), over the cookie MAC input: the fields of
the table below, back to back, with no padding. A server issues a cookie for
the source address and port the request came from and the request's
connection salt, with an expire timestamp of its token clock plus the cookie
lifetime. It verifies a returned cookie by computing the MAC over the same
input with the returned expire timestamp, under its current cookie key and
then, inside the period of [t17 Timing and defaults](#t17) item 7, under its
previous cookie key, and MUST compare the MACs in constant time. A server
checks a returned cookie in this order: a cookie field of all zero bytes is no
cookie, counted `CONNECTION_REQUEST_NO_COOKIE`, and no MAC is computed for it;
then a MAC that matches under neither key is forged, counted
`CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY`, whatever its expire timestamp;
then an expire timestamp at or below the token clock is expired, counted
`CONNECTION_REQUEST_COOKIE_EXPIRED`.

| Name | Size | Type | Meaning |
|---|---|---|---|
| address family | 1 | u8 | `1` for an IPv4 source, `2` for an IPv6 source |
| address | 4 or 16 | bytes[4] or u16[8] | an IPv4 address as its four octets in network order; an IPv6 address as its eight 16-bit groups, each little-endian |
| port | 2 | u16 | the source port, little-endian |
| connection salt | 8 | bytes[8] | the connection salt of the request |
| cookie expire timestamp | 8 | u64 | the cookie's expire timestamp, little-endian |

| Name | Value | Unit |
|---|---|---|
| cookie MAC size | `16` | bytes |
| cookie MAC input IPv4 | `23` | bytes |
| cookie MAC input IPv6 | `35` | bytes |

The states of one source address are below. An event that a state does not
list is ignored in that state.

| State | Event | Guard | Action | Next state |
|---|---|---|---|---|
| no mapping | request | size, version or protocol id check fails | ignore, count the reason | no mapping |
| no mapping | request | token expired | ignore, count | no mapping |
| no mapping | request | token created in the future | ignore, count | no mapping |
| no mapping | request | timeout, address flags, connect data zero pad, advertised address or server key id check fails | ignore, count the reason | no mapping |
| no mapping | request | cookie absent, forged or expired; one already sent to this source address and port this update | ignore, count the cookie's reason and `CONNECTION_REQUEST_COOKIE_REPLY_WITHHELD` | no mapping |
| no mapping | request | cookie absent, forged or expired | send a fresh cookie packet | no mapping |
| no mapping | request | token used from another address | ignore, count | no mapping |
| no mapping | request | failed-verification budget spent and the source has a recorded failure in the window | ignore, count | no mapping |
| no mapping | request | token claimed from another address until the handshake deadline or its half-open mapping's removal | ignore, count | no mapping |
| no mapping | request | encryption mapping table full | ignore, count | no mapping |
| no mapping | request | request-claim table full | ignore, count | no mapping |
| no mapping | request | token refused this update for a client id connected or no free slot | ignore, count that reason | no mapping |
| no mapping | request | handshake work budget spent | ignore, count | no mapping |
| no mapping | request | sealed block does not open | ignore, count | no mapping |
| no mapping | request | client id connected | ignore, count | no mapping |
| no mapping | request | no free slot | send connection denied | no mapping |
| no mapping | request | client ephemeral public key is a small-order point | ignore, count, record a failure against the source | no mapping |
| no mapping | request | all checks pass | create mapping, derive keys, send challenge | mapping |
| mapping | request | salt matches the mapping's | resend the stored challenge, refresh idle | mapping |
| mapping | request | salt differs, token matches the mapping's | resend the stored challenge | mapping |
| mapping | request | salt and token differ from the mapping's, any check refuses | as for no mapping; the mapping is kept | mapping |
| mapping | request | salt and token differ from the mapping's, token bound to no address, all checks pass | release the mapping's claim, replace the mapping, derive keys, send challenge | mapping |
| mapping | response | mapping has no connected slot, source or client id already connected | ignore, count | mapping |
| mapping | response | no free slot | send connection denied | mapping |
| mapping | response | every free slot still held under the slot reset rule | ignore, count | mapping |
| mapping | response | free slot | bind token, assign slot, send keep-alive | connected |
| mapping | handshake deadline reached | never refreshed | remove mapping, count | no mapping |
| mapping | idle deadline reached | no matching request inside the deadline | remove mapping, count | no mapping |
| connected | request | any | ignore, count | connected |
| connected | session packet | accepted under the receive checks | refresh idle | connected |
| connected | disconnect | accepted under the receive checks | reset slot, remove mapping | no mapping |
| connected | idle timeout | any | reset slot, remove mapping | no mapping |

```vector t12.cookie
input: source 198.51.100.7:56789
input: connection salt 53414c5430303031, server time 1756166400, cookie lifetime 3
input: cookie key 102030405060708090a0b0c0d0e0f0000f1f2f3f4f5f6f7f8f9fafbfcfdfefff
input: cookie MAC input 01 c6 33 64 07 d5 dd 53 41 4c 54 30 30 30 31 03 f9 ac 68 00 00 00 00
07 00 b7 59 01 00 53 41 4c 54 30 30 30 31 03 f9
ac 68 00 00 00 00 0f b2 b2 8f 32 db d6 c9 eb 36
4f 57 74 86 f3 e9
```

```vector t12.stale-cookie
input: source 203.0.113.44:40001
input: connection salt 53414c5430303031, server time 1756166400
input: return cookie expire 1756166300, a valid mac for this address and salt
input: cookie key 102030405060708090a0b0c0d0e0f0000f1f2f3f4f5f6f7f8f9fafbfcfdfefff, cookie lifetime 3
input: the fresh cookie's MAC input 01 cb 00 71 2c 41 9c 53 41 4c 54 30 30 30 31 03 f9 ac 68 00 00 00 00
07 00 b7 59 01 00 53 41 4c 54 30 30 30 31 03 f9
ac 68 00 00 00 00 59 2e 1f 69 fa 21 b0 74 4b 92
09 f7 9a 33 94 fb
```

```vector t12.challenge
input: connection salt 53414c5430303031, session nonce 4e4f4e4345303031
input: token keys 0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f20 and a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0
input: server ephemeral public key 489cebba7a166c619835fe12eedc581dbfc1b36de10c830e4f0bc1c48734864b
input: client ephemeral public key 3a553d74792d727efa9b9a4cde3da1ad93f1a2d0c09cb639b1a3c0fda14cbe24
input: protocol id 1122334455667788, filter value b7590100, sequence 1
02 00 b7 59 01 00 01 00 00 00 4e 4f 4e 43 45 30
30 31 68 6f b7 09 43 5f f0 0e 1a c2 60 ee ea fb
b2 91 20 20 10 86 c8 27 62 55 d7 d3 87 c3 92 32
94 7b 06 e1 33 62 32 d0 11 30 f4 ab b1 f5 75 42
70 86
```

```vector t12.keep-alive
input: connection salt 53414c5430303031, session nonce 4e4f4e4345303031
input: the ephemeral keypairs whose public keys are 3a553d74792d727efa9b9a4cde3da1ad93f1a2d0c09cb639b1a3c0fda14cbe24 and 489cebba7a166c619835fe12eedc581dbfc1b36de10c830e4f0bc1c48734864b
input: client index 0, max_clients 4, protocol id 1122334455667788, filter value b7590100, sequence 1
input: an empty receive replay state, so the ack block is the minimum
04 00 b7 59 01 00 01 00 00 00 d2 48 d8 10 b0 69
78 86 27 a0 51 3c 6d bc ea c6 46 9a cc 84 45 3a
5d 16 e5 c7 cf c5 58 c2 22
```

```vector t12.token-created-in-future
input: the request of [t8 Packet formats](#t8)
input: token create timestamp 1756166431, expire 1756166700, server time 1756166400
input: the return cookie is valid for the source and connection salt
00 00 b7 59 01 00 03 f9 ac 68 00 00 00 00 0f b2
b2 8f 32 db d6 c9 eb 36 4f 57 74 86 f3 e9 53 41
4c 54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b
9a 4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3
c0 fd a1 4c be 24 9c bc 37 17 88 77 66 55 44 33
22 11 1f f9 ac 68 00 00 00 00 2c fa ac 68 00 00
00 00 0a 00 00 00 01 cb 00 71 0a 40 9c 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 e7 fc ff d4 63 bf f9 25 30 31
32 33 34 35 36 37 38 39 3a 3b 3c 3d 3e 3f 40 41
42 43 44 45 46 47 d5 42 4d 63 74 56 17 5e d2 a9
40 2e 1d e5 ad d9 16 c6 d4 82 9e 33 be 58 1f 0a
56 a1 fe 04 e7 20 e2 d4 12 5b d6 5c be cb eb 95
d8 59 1b 92 19 69 5a 11 84 75 dd 2e b8 af 36 10
9b 3d 1e d5 66 47 b7 ce 6b 9c f3 bb 48 50 d0 ca
70 52 35 c8 55 a6 7f d7 45 31 3a 55 60 e1 7b 57
34 e8 0c 20 ac 7d aa 81 08 2a ce 36 fc 18 f2 63
82 2f dd 09 80 1b 3f 19 aa 62 a3 21 24 6a 6e 17
7d 9a 3c c9 4e 49 e5 77 cd 72 67 d2 07 fb 25 a2
ec c0 dd 77 45 41 87 b9 f8 01 ae 12 5f 1e
```

```vector t12.token-expired
input: the request of [t8 Packet formats](#t8)
input: token create timestamp 1756166300, expire 1756166350, server time 1756166400
input: the return cookie is valid for the source and connection salt
00 00 b7 59 01 00 03 f9 ac 68 00 00 00 00 0f b2
b2 8f 32 db d6 c9 eb 36 4f 57 74 86 f3 e9 53 41
4c 54 30 30 30 31 3a 55 3d 74 79 2d 72 7e fa 9b
9a 4c de 3d a1 ad 93 f1 a2 d0 c0 9c b6 39 b1 a3
c0 fd a1 4c be 24 9c bc 37 17 88 77 66 55 44 33
22 11 9c f8 ac 68 00 00 00 00 ce f8 ac 68 00 00
00 00 0a 00 00 00 01 cb 00 71 0a 40 9c 00 00 00
00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00
00 00 00 00 00 00 e7 fc ff d4 63 bf f9 25 30 31
32 33 34 35 36 37 38 39 3a 3b 3c 3d 3e 3f 40 41
42 43 44 45 46 47 d5 42 4d 63 74 56 17 5e d2 a9
40 2e 1d e5 ad d9 16 c6 d4 82 9e 33 be 58 1f 0a
56 a1 fe 04 e7 20 e2 d4 12 5b d6 5c be cb eb 95
d8 59 1b 92 19 69 5a 11 84 75 dd 2e b8 af 36 10
9b 3d 1e d5 66 47 b7 ce 6b 9c f3 bb 48 50 d0 ca
70 52 35 c8 55 a6 7f d7 45 31 3a 55 60 e1 7b 57
34 e8 0c 20 ac 7d aa 81 08 2a ce 36 fc 18 f2 63
82 2f dd 09 80 1b 3f 19 aa 62 a3 21 24 6a 6e 17
7d 9a 3c c9 4e 49 e5 77 cd 72 67 d2 07 fb d5 92
a3 0d 78 52 2b aa 99 79 2d 16 ec c9 11 a2
```


<a id="t13"></a>
## t13. Session: keep-alive, timeout, disconnect, slot reset

A connection enters the session when the server assigns its slot and sends
the first keep-alive. It ends by a deliberate disconnect by either endpoint,
by either endpoint's timeout, or by the server's stop.

1. An endpoint MUST generate keep-alives as
   [t13.1 Keep-alive generation](#t13.1) says, paced by elapsed time at the
   `send rate` row of [t17 Timing and defaults](#t17).
2. An endpoint MUST refresh the connection's idle clock when it accepts an
   opened session packet from the remote endpoint, whatever the packet type.
3. Every path that ends a connection MUST run exactly one reset on each side
   ([t13.4 Slot reset](#t13.4)).
4. An endpoint MUST ignore a session event in a state whose row of the state
   table does not list it.

The table is one endpoint's view. `sending connection response` is a client
state; a server holds a slot from the first keep-alive it sends.

| State | Event | Guard | Action | Next state |
|---|---|---|---|---|
| connected | keep-alive interval elapsed | this endpoint is a server, and no keep-alive it sent has been acknowledged | send a keep-alive and stamp the keep-alive clock | connected |
| connected | keep-alive interval elapsed | the interval has elapsed since the last send of anything, and this endpoint is a client or a keep-alive has been acknowledged | send a keep-alive | connected |
| connected | any session packet sent | | stamp the send clock | connected |
| connected | any session packet accepted from the remote endpoint | | refresh the idle clock | connected |
| connected | idle timeout elapsed | the timeout is positive, and no packet has been accepted for the timeout | reset | disconnected |
| connected | local disconnect | | send the redundant disconnect burst ([t13.3 Disconnect](#t13.3)) and reset | disconnected |
| connected | disconnect opened | | reset | disconnected |
| sending connection response | keep-alive opened | | store the client index and the client slot count, and refresh the idle clock | connected |
| sending connection response | disconnect opened | | reset | disconnected |
| sending connection response | local disconnect | | send the redundant disconnect burst ([t13.3 Disconnect](#t13.3)) and reset | disconnected |
| disconnected | connection established | | assign the slot and send the first keep-alive | connected |

<a id="t13.1"></a>
### t13.1. Keep-alive generation

A keep-alive is a sealed session packet of type `connection keep-alive packet` ([t3 Constants and registries](#t3)). Its type data names the client
index and the client slot count.

1. A server MUST send a keep-alive whenever the send rate interval has
   elapsed since it last sent that client a keep-alive, until a keep-alive it
   sent to that client has been acknowledged. Ordinary traffic MUST NOT
   suppress this keep-alive.
2. A server MUST send a keep-alive whenever the send rate interval has
   elapsed since it last sent that client anything, once a keep-alive it sent
   to that client has been acknowledged. Ordinary traffic suppresses this
   keep-alive, which appears only while the connection is otherwise idle.
3. A client in `connected` MUST send a keep-alive whenever the send rate
   interval has elapsed since it last sent the server anything. It keeps no
   acknowledgement latch, so its own traffic always suppresses its
   keep-alives. A client MUST NOT send a keep-alive in any other state.

An endpoint with low bandwidth mode enabled uses a one-second interval
for rules 2 and 3 when the connection timeout is at least five seconds.
Rule 1, the handshake and acknowledgement timers keep their usual rates.
The setting is local and defaults to off. The ClientConnection and
ServerConnection timing models cover the default interval.

A client that receives a keep-alive in `sending connection response` MUST
store the client index and the client slot count and MUST enter `connected`.
A client that receives a keep-alive in `connected` MUST refresh its idle
clock, as it does for any other accepted packet.

An acknowledgement of a keep-alive is the client's claim to have received it.
A server MUST take the claim at face value and MUST NOT wait for any other
evidence before entering the regime of rule 2.

The type data of a keep-alive is:

     0                   1                   2                   3
     0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
    |                          client index                         |
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
    |                       client slot count                       |
    +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---|---|---|---|---|
| client index | 0 | 4 | u32 | the slot the server assigned this connection | 0 to one less than the client slot count |
| client slot count | 4 | 4 | u32 | the server's configured number of client slots | 1 to the slot count maximum |

A keep-alive's type data is eight bytes and follows the ack block
([t15 Acknowledgement](#t15)). A keep-alive carries no application bytes.

The transcript below starts two clocks at 1000.0 with no keep-alive
acknowledged, sends a payload at 1000.10, checks the keep-alive rule at
1000.05, 1000.15, 1000.20 and 1000.30, acknowledges a keep-alive after
1000.30, sends a payload at 1000.40, and checks the rule again at 1000.35,
1000.45 and 1000.55. Each byte is one check: `01` sends a keep-alive, `00`
suppresses one. The payload before the acknowledgement does not suppress the
check at 1000.15; the payload after it suppresses the check at 1000.45.

```vector t13.keep-alive-suppression
input: send rate 10 hertz, both clocks at 1000.0, no keep-alive acknowledged
input: payload sent at 1000.10
input: due checks at 1000.05, 1000.15, 1000.20 and 1000.30
input: keep-alive acknowledged after 1000.30
input: payload sent at 1000.40
input: due checks at 1000.35, 1000.45 and 1000.55
input: one byte per due check, 01 sent and 00 suppressed
00 01 00 01 00 00 01
```

<a id="t13.2"></a>
### t13.2. Timeout

An established connection times out at either end when no packet has been
accepted from the remote endpoint for the connection timeout interval.

The interval is the token's `timeout seconds` field ([t6 Connect token](#t6)).
The server MUST refuse a connection request whose timeout is zero or
negative, and MUST clamp a positive timeout to the `server max_timeout_seconds`
row of [t2.3 Configuration surface](#t2.3). A client MUST refuse a token whose
timeout is zero or negative before it sends any packet
([t11 Handshake: client](#t11)). A positive timeout is the interval; no
timeout value disables it.

A server whose connection times out MUST reset its slot
([t13.4 Slot reset](#t13.4)) and MUST destroy the connection's encryption
mapping. A client whose connection times out MUST enter `connection timed out` and MUST release its connection state.

The timeout stands behind every lost disconnect: an endpoint that receives no
disconnect still ends the connection when the interval has elapsed.

<a id="t13.3"></a>
### t13.3. Disconnect

An endpoint that ends a connection deliberately MUST send the number of
sealed disconnect packets named by the `server redundant disconnect packets`
or `client redundant disconnect packets` row of
[t3 Constants and registries](#t3), at consecutive session sequence numbers,
each carrying the current ack block, a server within the send limits below.
It MUST then release its state immediately, without waiting for an
acknowledgement.

A server's burst is sent within its send limits, so it MAY leave over later
updates and MAY be withheld; the slot reset and the release of state are
never delayed by it. A server seals disconnect packets within a whole-server
allowance per update (an implementation field of
[t2.3 Configuration surface](#t2.3); the reference implementation's
`disconnect_packets_per_update`) and within its transport's send room. When
the whole burst does not fit in this update, or earlier bursts still wait,
the burst waits, holding the ack block, first sequence, salt and send key
taken at the disconnect, and later updates seal its packets at its
consecutive sequences. A running server keeps at most `max_clients` bursts
waiting; a burst beyond that is not sent and MUST be counted as
`DISCONNECT_BURST_DROPPED`. A burst packet the transport refuses is counted
under that refusal's counter of
[t18 Error handling and counters](#t18); when it refuses the destination,
the rest of that burst is not sent. A connected slot with no address to send
to ends with no burst. When a server stops, every connected client's burst
waits and each stop step seals what the send room takes. The timeout of
[t13.2 Timeout](#t13.2) stands behind every burst that is withheld.

A client MUST send the burst only when it holds session keys: from `sending connection response` and `connected`. Outside those states it releases its
state with no packet.

A disconnect packet is never answered and never retransmitted. An endpoint
that accepts one MUST treat the connection as ended and MUST reset.

The type data of a disconnect is empty; its sealed plaintext holds only the
ack block.

A client whose connection has ended MUST count each datagram it reads and
discards after its last send as `CLIENT_RECEIVE_DISCARDED_AT_STOP`, and MUST
NOT free a datagram queued for it unread. The reference implementation's I/O
worker, at its exit, reads every datagram still queued on its socket, counts
each, and closes the socket before the transport reports itself stopped; a
later datagram meets a closed port, which the operating system counts.

<a id="t13.4"></a>
### t13.4. Slot reset

Every path that ends a connection MUST run exactly one slot reset on each
side.

A server slot reset MUST clear the slot's client id, user data, confirmed
flag and mapping reference. It MUST destroy the associated encryption
mapping, and with it both key phases, both send sequences and both replay
windows. It MUST zero all key material rather than merely mark the slot
free. A server MUST NOT give the slot to another connection before the update
after the first update that ends with it free, so that update reports the
end; a connection later assigned to it MUST start with fresh keys and
sequences. A connection response that finds only such slots free is ignored,
not denied ([t12 Handshake: server](#t12) rule 13).

A client reset MUST release its connection state and MUST zero its derived
keys, its token keys and its ephemeral secret key. It ends in `disconnected`.

A slot reset MUST keep the used-token history
([t12 Handshake: server](#t12)). It MUST keep the disconnect reason until
the slot's next connection is established or the server stops, so an
application can read why the previous connection ended. A stopped server, and
one started again, reports no reason for any slot.

When a server stops it MUST disconnect every connected client with the
redundant burst of [t13.3 Disconnect](#t13.3), within the send limits that
section states, and reset every slot. A server
that starts again MUST begin with every slot free, no key or sequence from
the previous run, and a fresh used-token history.

<a id="t14"></a>
## t14. Replay protection

Each endpoint keeps one replay window per direction and key phase. A replay
window is a high-water mark and a ring of received bits, one bit per sequence.
The window depth is at least the `replay window depth minimum` and at most the
`replay window depth maximum` (both rows of
[t3 Constants and registries](#t3)). The depth is a count of sequences, never a
time span or a packet rate. The message layer reconstructs 24-bit numbers
against a reference and stays unambiguous only while a stale copy is bounded
by this window.

A receiver MUST perform these steps on every session packet, in this order:

1. Reconstruct the packet's 64-bit sequence from the 32-bit wire value and the
   window's high-water mark.
2. Refuse the packet without opening it when the high-water mark is at least
   one window depth and the sequence is at or below the high-water mark minus
   the window depth.
3. Refuse the packet without opening it when the sequence is at or below the
   high-water mark and its received bit is set.
4. Open the sealed packet.
5. Mark the sequence received only after the open succeeds; a packet that does
   not open MUST NOT change the window.

Marking a sequence ahead of the high-water mark clears every received bit
between the old high-water mark and the sequence, then sets the sequence's bit
and raises the high-water mark to it. When that forward jump is at least one
window depth, the receiver MUST clear the whole ring.

A receiver MUST apply the replay window to the four session packet types:
connection keep-alive, connection payload, connection disconnect and
connection ack. Handshake packet types are outside the
window. A server MUST NOT move the window of a session packet whose source
address has no assigned client slot: it ignores the packet before decryption,
as [t10 Receive processing](#t10) step 12 states, and does not mark it.

Each endpoint MUST count, per connection and across all of that connection's
keys, every sealed packet that fails to open, and MUST disconnect the
connection on reaching the `AEAD integrity limit` of
[t9 Packet protection](#t9), as its rule 8 states.

An implementation MAY drop session packets before decryption in a kernel
prefilter that holds, per source address and port, a high-water mark written
only by the endpoint after a packet opens. Such a prefilter MUST NOT drop a
packet fewer than the endpoint's replay window depth behind that high-water
mark, and it MAY drop any packet at or beyond that distance. The mark is never
ahead of the window's high-water mark, so the prefilter drops only packets the
window would refuse; a reordered packet the window accepts is never dropped
in the kernel. The prefilter never advances the mark.

Such a prefilter MAY also drop a session packet whose source address and port
holds no mark: no session the endpoint has greeted, so the endpoint would
refuse it unopened. It MAY do so only while the endpoint holds a session's
first keep-alive until that session's first mark is in the prefilter, since a
client sends no session packet before its first keep-alive, and only while it
keeps a mark for each greeted session for that session's life: a mark the
endpoint deletes or fails to write leaves a live session's packets dropped
until a later mark lands, which an implementation MUST confine to the paths
where its own mark storage is full. One packet the
endpoint would have acted on can then be dropped: a disconnect from a client
that gives up after the endpoint took its connection response and before the
first mark lands. The slot then ends at its timeout, the same outcome as a
lost disconnect, which this standard already allows.

| State | Event | Guard | Action | Next state |
|---|---|---|---|---|
| fresh | sequence received | open succeeds | set the bit; high-water mark = sequence | tracking |
| tracking | sequence received | high-water mark at least one depth and sequence at or below high-water mark minus depth | refuse; no change | tracking |
| tracking | sequence received | sequence at or below high-water mark and received bit set | refuse; no change | tracking |
| tracking | sequence received | within the window, received bit clear and sequence at or below high-water mark; open succeeds | set the bit; no change to the high-water mark | tracking |
| tracking | sequence received | sequence above high-water mark; open succeeds | clear the skipped bits, the whole ring when the jump is at least one depth; set the bit; high-water mark = sequence | tracking |
| any | open fails | none | no mark; count one integrity failure | unchanged |

A replay vector's bytes are the window depth as a 4-byte little-endian
unsigned integer, the final high-water mark as an 8-byte little-endian
unsigned integer, then one byte per probe in input order: `01` when the probe
is accepted, `00` when it is refused. A probe is accepted when its sequence is
ahead of the high-water mark, or when it is within the retained window and its
received bit is clear. A probe does not open a packet or mark its sequence;
it tests replay eligibility only.

```vector t14.in-window-duplicate
input: from an empty window, mark sequences 1000 and 1010 received
input: probe sequences 1000, 1005, 1010 and 1011 in that order
00 10 00 00 f2 03 00 00 00 00 00 00 00 01 00 01
```

```vector t14.behind-window
input: from an empty window, mark sequence 4140 received
input: probe sequences 44, 45 and 4140 in that order
00 10 00 00 2c 10 00 00 00 00 00 00 00 01 00
```

```vector t14.forward-jump-clears
input: from an empty window, mark sequences 1 and 4097 received
input: probe sequences 4097, 1 and 2 in that order
00 10 00 00 01 10 00 00 00 00 00 00 00 00 01
```

```vector t14.window-maximum
input: a window of depth 32768, from empty, mark sequences 1 and 32769 received
input: probe sequences 32769, 1 and 2 in that order
00 80 00 00 01 80 00 00 00 00 00 00 00 00 01
```

<a id="t15"></a>
## t15. Acknowledgement

A sender MUST place an acknowledgement block carrying its current receive
state at the start of every session packet's sealed plaintext. An
acknowledgement block reports received session sequences; it does not report handshake sequences or make a
claim about any sequence below its last range.

<a id="t15.1"></a>
### t15.1. Acknowledgement block

When both endpoints explicitly select compact low-bandwidth mode, use
the following alternate block in every session packet. Endpoints MUST
agree before connecting. There is no in-band negotiation.

The first seven bytes are the low 32 bits of largest received, a one-byte
tag, and a zero u16, in the usual packet byte order. A receiver MUST reject
a truncated block, an unknown tag or a nonzero u16. Tag 1 is empty and
requires a zero largest field. For all other tags reconstruct largest as
in the standard block and require a sequence from 1 through highest sent.

- Tags 2 through 65 report a contiguous run ending at largest. Its length
  is the tag minus one and MUST NOT exceed largest.
- Tag 66 adds a u64 bitmap, making 15 bytes in total. Bit i reports
  sequence largest minus i. Bit zero MUST be set. No set bit may refer
  to a sequence below 1.

When there is a gap and 15 bytes fit, send the bitmap. Otherwise send
only the contiguous run, up to 64 packets. Omitted sequences are unknown.
This block never confirms a complete earlier history. The standard block
and compact block reject one another's encodings.

The standard block is encoded in the fields below. Range entry index i starts at zero.

```
      0                   1                   2                   3
      0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     |             largest received (bytes 0-3)                     |
     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     | count | first range length (bytes 5-6) | first gap byte       |
     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
     | first gap byte | first range entry's length (bytes 9-10) | next gap ...|
     +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
```

| Name | Offset | Size | Type | Meaning | Valid values |
|---|---:|---:|---|---|---|
| largest received | 0 | 4 | u32 | Low 32 bits of the highest session sequence accepted for acknowledgement | Any u32; zero with a zero first range length and a zero range count is the empty block, which denotes no acknowledgement-eligible session packet at any highest sent session sequence |
| range count | 4 | 1 | u8 | Number of gap-and-received-range entries following the first range | Zero through [t15.2 Block limit](#t15.2) (range count maximum) |
| first range length | 5 | 2 | u16 | Length of the contiguous received run ending at largest received | Zero only in the empty block (all three fixed fields zero); otherwise nonzero and no greater than reconstructed largest received |
| gap | 7 + 4i | 2 | u16 | Number of unreceived sequences below the preceding received run, for entry i | Nonzero |
| range length | 9 + 4i | 2 | u16 | Length of the received run below entry i's gap | Nonzero |

The block length is the [t3 Constants and registries](#t3) (ack block minimum row) plus each declared range entry's gap and range-length fields. Bytes after that length belong to the packet type's
data, when present. The range count maximum is pinned below.

A sender MUST construct ranges from the acknowledgement-eligible session-sequence state it
maintains for the remote endpoint. The first range ends at largest received, inclusive.
Each later entry, in order from newest to oldest, describes a nonzero gap and
then a nonzero received run below the preceding run. The block is silent below
its last received run. A sender MUST NOT name a sequence that it did not open.

The empty block is the block whose largest received, range count and first
range length fields are all zero on the wire. A receiver MUST recognise it by
those wire fields, whatever its own highest sent session sequence, and MUST NOT
reconstruct its largest received. A block that names a sequence always has a
first range length of at least one, so the empty block is unambiguous: a
genuine largest received whose low 32 bits are zero is not the empty block.

In every other block, the largest received field is the low 32 bits of the
highest acknowledgement-eligible 64-bit session sequence. A receiver MUST
reconstruct it as the nonnegative 64-bit value with those low 32 bits that is
nearest to its own highest sent session sequence; the higher value wins an
equidistant tie. The receiver MUST evaluate every remaining validity rule on
that reconstructed value.

A receiver MUST reject the block when any of these conditions holds:

1. The opened plaintext does not contain the minimum block, or its declared
   range entries do not fit before the packet type's data.
2. First range length is zero and either the largest received field or the
   range count is nonzero on the wire (the block is neither the empty block
   nor a block naming a sequence).
3. First range length exceeds reconstructed largest received.
4. Any gap or range length is zero.
5. The sum of first range length and every gap and range length exceeds
   reconstructed largest received, so the lowest described sequence would be
   below sequence one.

A valid block describes only its named runs. A sequence below the last run is
unspoken, not reported as lost. When a block is malformed, a receiver MUST NOT
apply its acknowledgements, examine the packet type data, refresh connection
activity or add acknowledgement debt. The packet's sequence remains replay
marked as specified by [t14 Replay protection](#t14).

<a id="t15.2"></a>
### t15.2. Block limit

| Name | Value | Unit | Meaning |
|---|---:|---|---|
| range count maximum | `255` | entries | Maximum number of gap-and-received-range entries in one block |

<a id="t15.3"></a>
### t15.3. Building and processing

A sender MUST build a block from a separate acknowledgement-eligible history.
The security replay window in [t14 Replay protection](#t14) still marks every
successfully opened packet immediately; opening alone MUST NOT acknowledge it.
A session packet becomes eligible after its acknowledgement block and type data
pass validation. A type 5 payload delivered to a message layer MUST remain
ineligible until that layer confirms successful processing of the whole payload.
If receive storage is unavailable, the receiver MUST withhold that payload's
acknowledgement. A retransmitted message uses a fresh packet sequence; the
receiver MUST NOT undo security replay protection to permit a retry.
The eligible history has the same bounded depth as the replay window. It
MUST list the newest eligible run first and may include older
runs while its range-count and packet-capacity limits permit. When capacity
omits entries, it MUST drop the oldest entries first and MUST NOT emit a
trailing gap without a received run. Every session packet MUST have room for
the [t3 Constants and registries](#t3) (ack block minimum row). For payload packets, the sender
reserves room for their type data before choosing the block's range count.

After a valid block is opened, a receiver MUST process its named session
sequences in sent-packet history. It MUST silently ignore sequences below its
retained sent-history window. For a named sequence within that window which it
never sent, it MUST apply no acknowledgment effect and count that sequence in
ACK_UNKNOWN_SEQUENCE. A receiver MUST bound this processing by its retained
history, not by the number of sequence values asserted by the block. A block
is the sender's assertion about its receive state; the receiver cannot verify
that assertion and MUST process an in-window sent sequence as acknowledged.

<a id="t15.4"></a>
### t15.4. Elicitation and standalone acknowledgement

All session packet types can contribute to the eligible history represented
by a block after the acceptance conditions in [t15.3 Building and processing](#t15.3) hold. Acknowledgement debt is the number of accepted eliciting packets
received since a session packet last carried a block. A receiver MUST add debt
for each accepted connection keep-alive, connection payload or connection
disconnect packet listed in [t3 Constants and registries](#t3).
A connection ack packet listed there does not elicit an acknowledgement. A
connection ack packet is opened, replay-marked and processed for its block like
any other session packet, but MUST NOT add acknowledgement debt. This rule
prevents acknowledgements from eliciting acknowledgements.

An endpoint MUST send an acknowledgement block on its next protocol update
whenever acknowledgement debt is nonzero. If no other session packet carries
the block on that update, it MUST send a standalone connection ack packet. A sender MUST clear
the debt when it sends any session packet that carries a block. A standalone
acknowledgement contains the block and no packet-type data. A type 8 packet
does not add debt, so acknowledgements do not elicit acknowledgements.

<a id="t15.5"></a>
### t15.5. Round-trip sampling

When a valid block newly acknowledges a sent sequence, the sender MUST take
one round-trip sample for that sequence: receive time minus its recorded send
time. It MUST NOT sample that sequence again from a later block. A negative
elapsed value produces no sample, and neither does an elapsed value of
1000000 seconds (10^9 milliseconds) or more. The sample measures local
elapsed time and does not subtract the receiver's processing or
acknowledgement aggregation delay.
The reported RTT MUST be the minimum strictly positive retained first-ack
sample, in milliseconds. If no strictly positive first-ack sample is retained,
the reported RTT MUST be zero.

<a id="t15.6"></a>
### t15.6. Vectors

The all-zero block is the empty block of a fresh connection, at any highest
sent session sequence of the receiver, including one past 2^32:

```vector t15.fresh
input: largest received = 0; range count = 0; first range length = 0
00 00 00 00 00 00 00
```

One contiguous received run through sequence 1000:

```vector t15.fully-received
input: largest received = 1000; range count = 0; first range length = 1000
e8 03 00 00 00 e8 03
```

A missing sequence separates two received runs:

```vector t15.one-loss
input: largest received = 1000; first range length = 10; gap = 1; range length = 90
e8 03 00 00 01 0a 00 01 00 5a 00
```

Two loss events exercise the full largest-received field:

```vector t15.two-losses
input: largest received = 70000; first range length = 100; ranges = (gap 3, length 500), (gap 1000, length 2000)
70 11 01 00 02 64 00 03 00 f4 01 e8 03 d0 07
```

A genuine sequence whose low 32 bits are zero is not the fresh-connection
block:

```vector t15.sequence-wrap
input: highest sent = 0xfffffff0; reconstructed largest received = 0x100000000; first range length = 16
00 00 00 00 00 10 00
```

The declared geometry is truncated before its range entry is complete:

```vector t15.invalid-short
input: six zero bytes; the minimum block does not fit
00 00 00 00 00 00
```

The range count declares an entry that does not fit in the opened plaintext:

```vector t15.invalid-geometry
input: largest received = 100; declared range count = 1; opened plaintext ends after 10 bytes
64 00 00 00 01 01 00 01 00 01
```

A nonzero largest received cannot have a zero first range:

```vector t15.invalid-zero-first
input: largest received = 100; first range length = 0
64 00 00 00 00 00 00
```

A zero largest received cannot have a nonzero first range:

```vector t15.invalid-fresh-first
input: largest received = 0; first range length = 1
00 00 00 00 00 01 00
```

A fresh block cannot declare a range entry:

```vector t15.invalid-fresh-range
input: largest received = 0; range count = 1; first range length = 0; gap = 1; range length = 1
00 00 00 00 01 00 00 01 00 01 00
```

The first range cannot exceed the reconstructed largest received:

```vector t15.invalid-first-too-long
input: largest received = 10; first range length = 11
0a 00 00 00 00 0b 00
```

A gap cannot be empty:

```vector t15.invalid-zero-gap
input: largest received = 100; first range length = 10; gap = 0; range length = 5
64 00 00 00 01 0a 00 00 00 05 00
```

A received range cannot be empty:

```vector t15.invalid-zero-length
input: largest received = 100; first range length = 10; gap = 5; range length = 0
64 00 00 00 01 0a 00 05 00 00 00
```

The range walk cannot describe a sequence below one:

```vector t15.invalid-walk
input: largest received = 100; first range length = 10; gap = 5; range length = 86
64 00 00 00 01 0a 00 05 00 56 00
```

When block capacity keeps only the newest range, the older range is omitted:

```vector t15.truncated-oldest
input: replay state received 1-5, 7-8 and 10-11; block capacity = 11 bytes
0b 00 00 00 01 02 00 01 00 02 00
```
<a id="t17"></a>
## t17. Timing and defaults

Every rate in RN-1 is fixed and measured in elapsed seconds. No rate adapts to
the round trip time, and no rate is expressed per application update. Time is
an input ([t1.4 Conventions](#t1.4)).

1. A sender MUST retransmit a handshake packet, and a server MUST generate a
   keep-alive, at the send rate of [t17 Timing and defaults](#t17). The
   schedule is driven by elapsed time, not by the number of application
   updates. The one send that a handshake advance brings forward
   ([t11 Handshake: client](#t11) rule 7) is not a retransmission, and the
   schedule runs from it. A sender MAY treat a send interval as elapsed up to
   one microsecond before it has, so that a clock summed from a fixed
   application step (six steps of 1/60 second sum to just under 0.1 second)
   does not push every interval to the next update.
2. A sender MUST keep the send rate constant for the duration of one attempt.
   It MUST NOT back off after a retransmission and MUST NOT derive the rate
   from a round-trip estimate.
3. A server MUST discard the mapping of a handshake that is not established
   when the handshake deadline of [t2.3 Configuration surface](#t2.3) has
   elapsed since the mapping was created. The deadline is fixed at creation and
   is not refreshed.
4. A server MUST discard a half-open mapping when the half-open idle deadline
   has elapsed since the last matching connection request or authenticated
   connection response for that mapping, unless the handshake deadline elapses
   first. A request whose connection salt matches the mapping, or a response
   that opens under its handshake key, refreshes the idle deadline.
5. A client MUST NOT begin an attempt with a token whose expire timestamp is
   not later than its current time, and MUST send no packet for it. In
   requesting cookie (1) and sending connection request (2) the client MUST
   abandon the attempt for connect token expired (-7) once the token's
   lifetime, its expire timestamp less its create timestamp, has elapsed on the
   client's clock since the attempt began. The check does not apply in sending
   connection response (3) or connected (4), where the only clock that ends the
   client is the silence timeout of [t11 Handshake: client](#t11) rule 8.
6. An endpoint MUST end an established connection when the connection timeout
   has elapsed with no accepted authenticated packet from the remote endpoint. The connection timeout is
   the timeout seconds field of the connect token
   ([t6 Connect token](#t6)); a token whose timeout is zero or negative is
   refused at both ends, so every connection times out
   ([t13.2 Timeout](#t13.2)).
7. A server MUST accept a connection cookie for the cookie lifetime of
   [t3 Constants and registries](#t3). After the cookie key rotates, the server
   MUST accept a cookie minted under the previous key for one cookie key
   rotation period of [t3 Constants and registries](#t3) and no longer.
8. An endpoint MUST send the redundant disconnect packet count of
   [t3 Constants and registries](#t3) on a deliberate disconnect, a server
   within the send limits of [t13.3 Disconnect](#t13.3), which MAY defer or
   withhold part of its burst.
9. An endpoint MUST send an acknowledgement block on its next update when
   ack debt is nonzero, using a standalone ack if no other session packet
   carries it, and MUST NOT wait for a packet threshold or keep-alive cadence.
10. Message retransmission belongs to RN-2. An endpoint implementing RN-2
    MUST apply [RN-2 m9 Acknowledgement mapping, resend and send budget](MESSAGES.md#m9).
    RN-1 alone does not retransmit application payloads.
11. A server MUST enforce the handshake work budget after the cheap refusals
    of a connection request and immediately before it opens the token's sealed block,
    and MUST charge it only for a request that reaches that point. A request
    past the budget MUST be refused with no reply and counted as a refusal.
    The budget MUST be reset at the start of each update. The cheap refusals
    include the repeat of a token refused earlier in the update past the
    verification ([t12 Handshake: server](#t12) rule 9 item 6), which
    spends none of it.
12. A server MUST apply the failed-verification budget before it opens the
    token's sealed block (the verification). This budget MUST identify a source by its host address,
    excluding its port. Once the failed-verification budget is spent, a request
    from a source that has already failed in the current failed-verification window
    MUST be refused before verification and counted as a refusal. While that
    budget remains, the source's earlier failure MUST NOT by itself refuse
    another verification attempt. The budget MUST NOT refuse a
    request from a source with no recorded failure in the window, even when
    the budget is spent and the server can record no further sources; the
    verifications such requests cost are bounded by the handshake work budget
    of item 11.
    A request whose sealed block does not open is a failed verification. A
    request whose sealed block opens and that is then refused because its
    client ephemeral key is a small-order point MUST be recorded against its
    source as a failure, exactly as a failed verification is. A request refused because its client id already holds a
    slot, or denied because the server is full, MUST NOT be recorded; its
    token is instead refused before verification for the rest of that update
    ([t12 Handshake: server](#t12) rule 9 item 6), so it costs at most one verification an
    update.
13. A server MUST refuse a request whose token identifier is claimed by a
    different source address, and one that finds no free
    encryption mapping slot, before any open or keypair work. The
    first valid request for a token records its claim for the source address;
    the claim ends at the handshake deadline, when its half-open mapping is
    removed before that deadline, when a response binds the token, or
    immediately when processing the request refuses it without retaining a
    mapping. A full mapping table refuses with no reply and is counted as a
    refusal. The request-claim table and the response-binding table are
    independent capacities: claim pressure cannot consume or evict a still
    live response binding.

The values this section introduces are:

| Name | Value | Unit | Meaning |
|---|---|---|---|
| send rate | `10` | hertz | the handshake retransmission and keep-alive rate, one value for client and server |
| half-open idle deadline | `10` | seconds | a half-open mapping with no matching request from its address for this long is discarded |
| handshake work budget | `16` | requests per update | default connection requests one server takes to the verification, the open of the sealed block, in one update |
| failed-verification budget | `90` | failed verifications per window | default failed verifications (sealed blocks that do not open), and refusals recorded as failures by item 12, one server takes in one failed-verification window |
| failed-verification window | `10` | seconds | the period over which the failed-verification budget is counted |

The timing defaults of one implementation are, in this order, the send rate,
handshake deadline, half-open idle deadline, cookie lifetime, cookie key
rotation, server redundant disconnect packets, client redundant disconnect
packets, ack debt threshold, handshake work budget, failed-verification budget and
failed-verification window. Each default is written as an unsigned 64-bit
little-endian integer; a real default is truncated to its integer part. The
vector is their concatenation:

```vector t17.timing-defaults
input: the timing defaults above, in the order stated, each as a little-endian u64
0a 00 00 00 00 00 00 00 05 00 00 00 00 00 00 00
0a 00 00 00 00 00 00 00 03 00 00 00 00 00 00 00
3c 00 00 00 00 00 00 00 0a 00 00 00 00 00 00 00
0a 00 00 00 00 00 00 00 01 00 00 00 00 00 00 00
10 00 00 00 00 00 00 00 5a 00 00 00 00 00 00 00
0a 00 00 00 00 00 00 00
```

<a id="t18"></a>
## t18. Error handling and counters

1. An endpoint MUST increment the RECEIVED counter of a packet type once when a
   packet of that type enters processing, and then exactly one outcome counter
   for that packet. At a quiescent point, after an update returns, each RECEIVED
   counter MUST equal the sum of the counters whose family is that counter. A
   counter whose family is none is outside every family: an arrival or entry
   counter has no outcome, and a side counter moves without changing the
   packet's outcome.
2. An endpoint MUST maintain one counter per distinct reason a packet or a
   request is refused. It MUST NOT merge two reasons into one counter, rename a
   reason, or coin a synonym for a condition the registry below already names.
   A reason for one packet type and the same reason for another packet type are
   distinct counters, not one shared counter. The reasons that
   [t6.4 Verification and refusal order](#t6.4) and
   [t12 Handshake: server](#t12) rules 13 and 14 name as sharing a counter
   are the exceptions of this revision.
3. An endpoint MUST increment the outcome counter the observed condition
   names, and no other outcome counter for that packet. Storage MAY be per
   execution context and summed at readout; a counter MUST be monotonic and
   MUST NOT be reset.
4. An implementation that exposes counters as an array MUST assign each counter
   a unique index. Two counters MUST NOT share an index. Before the 1.0 release,
   a retired counter is removed and the rest are renumbered; from the 1.0
   release on, an index MUST NOT be renumbered once assigned, and a new counter
   MUST take an unused index at the end of its group.
5. An endpoint MUST expose the state of each connection and the reason a
   connection ended. A counter or a log entry is not a substitute for the state.
6. An endpoint SHOULD log every refused packet or request. The counter MUST be
   present whether or not logging is compiled in.
7. An implementation MAY add counters. An implementation MUST implement every
   counter in the registry below, in the family stated, and MUST NOT omit a
   reason the registry names.

Two rows of the registry are retired in this revision:
`CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY` and
`CONNECTION_REQUEST_SEALED_MISMATCH`. The version 3 connect token carries no
signature and no private copy of a public field, so neither condition exists.
Each keeps its index, by rule 4, and MUST stay zero; a test names each and
asserts it. A sealed block that does not open is
`CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK`.

The registry of counters, in index order, is:

| Name | Class | Family |
|---|---|---|
| `PACKETS_RECEIVED` | `arrival` | `none` |
| `PREFILTER_TOO_SHORT` | `refusal` | `none` |
| `PREFILTER_TOO_LARGE` | `refusal` | `none` |
| `PREFILTER_WRONG_EPOCH` | `refusal` | `none` |
| `PREFILTER_WRONG_VALUE` | `refusal` | `none` |
| `RESERVED_TYPE` | `refusal` | `none` |
| `WRONG_DIRECTION` | `refusal` | `none` |
| `CONNECTION_REQUEST_RECEIVED` | `arrival` | `none` |
| `CONNECTION_REQUEST_WRONG_SIZE` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_ALREADY_CONNECTED` | `expected` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_CHALLENGE_RESENT` | `expected` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_WRONG_VERSION` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_WRONG_PROTOCOL_ID` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_TOKEN_EXPIRED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_TIMEOUT_INVALID` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_BAD_ADDRESS_FLAGS` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_ADDRESS_NOT_ADVERTISED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_WRONG_SERVER_KEY` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_NO_COOKIE` | `expected` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_COOKIE_DID_NOT_VERIFY` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_COOKIE_EXPIRED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_TOKEN_ALREADY_USED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_SIGNATURE_DID_NOT_VERIFY` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_COULD_NOT_OPEN_SEALED_BLOCK` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_SEALED_MISMATCH` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_CLIENT_ID_ALREADY_CONNECTED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_SMALL_ORDER_KEY` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_NO_SLOTS` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_COULD_NOT_ADD_MAPPING` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_SENT_CHALLENGE` | `expected` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_INTERNAL_ERROR` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_RESPONSE_RECEIVED` | `arrival` | `none` |
| `CONNECTION_RESPONSE_WRONG_SIZE` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_NO_MAPPING` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_ZERO_SEQUENCE` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_DID_NOT_OPEN` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_ALREADY_CONNECTED` | `expected` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_CLIENT_ID_ALREADY_CONNECTED` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_NO_SLOTS` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_RESPONSE_CONNECTED` | `expected` | `CONNECTION_RESPONSE_RECEIVED` |
| `KEEP_ALIVE_RECEIVED` | `arrival` | `none` |
| `KEEP_ALIVE_NO_MAPPING` | `expected` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_ZERO_SEQUENCE` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_ALREADY_RECEIVED` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_DID_NOT_OPEN` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_NOT_CONNECTED` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_ACCEPTED` | `expected` | `KEEP_ALIVE_RECEIVED` |
| `PAYLOAD_RECEIVED` | `arrival` | `none` |
| `PAYLOAD_NO_MAPPING` | `expected` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_ZERO_SEQUENCE` | `refusal` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_ALREADY_RECEIVED` | `refusal` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_DID_NOT_OPEN` | `refusal` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_NOT_CONNECTED` | `refusal` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_DELIVERED` | `expected` | `PAYLOAD_RECEIVED` |
| `DISCONNECT_RECEIVED` | `arrival` | `none` |
| `DISCONNECT_NO_MAPPING` | `expected` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_ZERO_SEQUENCE` | `refusal` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_ALREADY_RECEIVED` | `refusal` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_DID_NOT_OPEN` | `refusal` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_NOT_CONNECTED` | `refusal` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_DISCONNECTED` | `expected` | `DISCONNECT_RECEIVED` |
| `MAPPING_CREATED` | `expected` | `none` |
| `MAPPING_IDLE_TIMEOUT` | `expected` | `none` |
| `MAPPING_HANDSHAKE_DEADLINE_EXPIRED` | `expected` | `none` |
| `MAPPING_TABLE_FULL` | `refusal` | `none` |
| `CLIENT_CONNECTED` | `expected` | `none` |
| `SEND_RING_FULL` | `refusal` | `none` |
| `SLOT_WITHOUT_MAPPING` | `refusal` | `none` |
| `CLIENT_DISCONNECTED` | `expected` | `none` |
| `SERVER_DISCONNECTED_CLIENT` | `expected` | `none` |
| `CLIENT_TIMED_OUT` | `expected` | `none` |
| `CLIENT_COOKIE_RECEIVED` | `arrival` | `none` |
| `CLIENT_COOKIE_WRONG_STATE` | `expected` | `CLIENT_COOKIE_RECEIVED` |
| `CLIENT_COOKIE_SALT_MISMATCH` | `refusal` | `CLIENT_COOKIE_RECEIVED` |
| `CLIENT_COOKIE_STORED` | `expected` | `CLIENT_COOKIE_RECEIVED` |
| `CLIENT_CHALLENGE_RECEIVED` | `arrival` | `none` |
| `CLIENT_CHALLENGE_WRONG_STATE` | `expected` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_CHALLENGE_ZERO_SEQUENCE` | `refusal` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_CHALLENGE_DID_NOT_OPEN` | `refusal` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_CHALLENGE_SMALL_ORDER_KEY` | `refusal` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_CHALLENGE_ACCEPTED` | `expected` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_DENIED_RECEIVED` | `arrival` | `none` |
| `CLIENT_DENIED_WRONG_STATE` | `refusal` | `CLIENT_DENIED_RECEIVED` |
| `CLIENT_DENIED_ZERO_SEQUENCE` | `refusal` | `CLIENT_DENIED_RECEIVED` |
| `CLIENT_DENIED_DID_NOT_OPEN` | `refusal` | `CLIENT_DENIED_RECEIVED` |
| `CLIENT_DENIED_ACCEPTED` | `refusal` | `CLIENT_DENIED_RECEIVED` |
| `CLIENT_KEEP_ALIVE_RECEIVED` | `arrival` | `none` |
| `CLIENT_KEEP_ALIVE_WRONG_STATE` | `expected` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_KEEP_ALIVE_ZERO_SEQUENCE` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_KEEP_ALIVE_ALREADY_RECEIVED` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_KEEP_ALIVE_DID_NOT_OPEN` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_KEEP_ALIVE_ACCEPTED` | `expected` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_PAYLOAD_RECEIVED` | `arrival` | `none` |
| `CLIENT_PAYLOAD_WRONG_STATE` | `expected` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_PAYLOAD_ZERO_SEQUENCE` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_PAYLOAD_ALREADY_RECEIVED` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_PAYLOAD_DID_NOT_OPEN` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_PAYLOAD_DELIVERED` | `expected` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_DISCONNECT_RECEIVED` | `arrival` | `none` |
| `CLIENT_DISCONNECT_WRONG_STATE` | `expected` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_DISCONNECT_ZERO_SEQUENCE` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_DISCONNECT_ALREADY_RECEIVED` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_DISCONNECT_DID_NOT_OPEN` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_DISCONNECT_ACCEPTED` | `expected` | `CLIENT_DISCONNECT_RECEIVED` |
| `KEEP_ALIVE_WRONG_SIZE` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `KEEP_ALIVE_BAD_ACK_BLOCK` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `PAYLOAD_WRONG_SIZE` | `refusal` | `PAYLOAD_RECEIVED` |
| `PAYLOAD_BAD_ACK_BLOCK` | `refusal` | `PAYLOAD_RECEIVED` |
| `DISCONNECT_WRONG_SIZE` | `refusal` | `DISCONNECT_RECEIVED` |
| `DISCONNECT_BAD_ACK_BLOCK` | `refusal` | `DISCONNECT_RECEIVED` |
| `ACK_RECEIVED` | `arrival` | `none` |
| `ACK_WRONG_SIZE` | `refusal` | `ACK_RECEIVED` |
| `ACK_NO_MAPPING` | `expected` | `ACK_RECEIVED` |
| `ACK_ZERO_SEQUENCE` | `refusal` | `ACK_RECEIVED` |
| `ACK_ALREADY_RECEIVED` | `refusal` | `ACK_RECEIVED` |
| `ACK_DID_NOT_OPEN` | `refusal` | `ACK_RECEIVED` |
| `ACK_NOT_CONNECTED` | `refusal` | `ACK_RECEIVED` |
| `ACK_BAD_ACK_BLOCK` | `refusal` | `ACK_RECEIVED` |
| `ACK_ACCEPTED` | `expected` | `ACK_RECEIVED` |
| `ACK_UNKNOWN_SEQUENCE` | `expected` | `none` |
| `ACKED_BATCH_FULL` | `refusal` | `none` |
| `CLIENT_KEEP_ALIVE_WRONG_SIZE` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_KEEP_ALIVE_BAD_ACK_BLOCK` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_PAYLOAD_WRONG_SIZE` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_PAYLOAD_BAD_ACK_BLOCK` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_DISCONNECT_WRONG_SIZE` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_DISCONNECT_BAD_ACK_BLOCK` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_ACK_RECEIVED` | `arrival` | `none` |
| `CLIENT_ACK_WRONG_STATE` | `expected` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_WRONG_SIZE` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_ZERO_SEQUENCE` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_ALREADY_RECEIVED` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_DID_NOT_OPEN` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_BAD_ACK_BLOCK` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_ACCEPTED` | `expected` | `CLIENT_ACK_RECEIVED` |
| `CLIENT_ACK_UNKNOWN_SEQUENCE` | `expected` | `none` |
| `CLIENT_ACKED_BATCH_FULL` | `refusal` | `none` |
| `KEEP_ALIVE_WRONG_OPENED_SIZE` | `refusal` | `KEEP_ALIVE_RECEIVED` |
| `PAYLOAD_WRONG_OPENED_SIZE` | `refusal` | `PAYLOAD_RECEIVED` |
| `DISCONNECT_WRONG_OPENED_SIZE` | `refusal` | `DISCONNECT_RECEIVED` |
| `ACK_WRONG_OPENED_SIZE` | `refusal` | `ACK_RECEIVED` |
| `CLIENT_KEEP_ALIVE_WRONG_OPENED_SIZE` | `refusal` | `CLIENT_KEEP_ALIVE_RECEIVED` |
| `CLIENT_PAYLOAD_WRONG_OPENED_SIZE` | `refusal` | `CLIENT_PAYLOAD_RECEIVED` |
| `CLIENT_DISCONNECT_WRONG_OPENED_SIZE` | `refusal` | `CLIENT_DISCONNECT_RECEIVED` |
| `CLIENT_ACK_WRONG_OPENED_SIZE` | `refusal` | `CLIENT_ACK_RECEIVED` |
| `RECEIVE_CURSOR_TOO_SMALL` | `refusal` | `none` |
| `SEND_HISTORY_OVERFLOW` | `refusal` | `none` |
| `SEND_LEASE_FULL` | `refusal` | `none` |
| `INTEGRITY_LIMIT_REACHED` | `refusal` | `none` |
| `CLIENT_COOKIE_WRONG_SIZE` | `refusal` | `CLIENT_COOKIE_RECEIVED` |
| `MESSAGE_SEND_STORE_FULL` | `refusal` | `none` |
| `MESSAGE_SEND_QUEUE_FULL` | `refusal` | `none` |
| `CONNECTION_REQUEST_HANDSHAKE_BUDGET_EXCEEDED` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `CONNECTION_REQUEST_SIGNATURE_VERIFY_LIMIT` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `MESSAGE_UNRELIABLE_DELIVERY_FULL` | `refusal` | `none` |
| `MESSAGE_UNRELIABLE_SEND_FAILED` | `refusal` | `none` |
| `MESSAGE_DUPLICATE` | `path_loss` | `none` |
| `MESSAGE_WINDOW_STALL` | `refusal` | `none` |
| `MESSAGE_SENT_MAP_EVICTED` | `refusal` | `none` |
| `MESSAGE_RESENT` | `path_loss` | `none` |
| `MESSAGE_MEMORY_EXHAUSTED` | `refusal` | `none` |
| `MESSAGE_SEND_TYPE_NOT_ENABLED` | `refusal` | `none` |
| `MESSAGE_TYPE_NOT_ENABLED` | `refusal` | `none` |
| `MESSAGE_UNRELIABLE_OVER_BUDGET` | `refusal` | `none` |
| `MESSAGE_ORDERING_BEHIND` | `refusal` | `none` |
| `MESSAGE_SEQUENCED_STALE` | `path_loss` | `none` |
| `MESSAGE_SEQUENCED_SUPERSEDED` | `path_loss` | `none` |
| `MESSAGE_SEQUENCED_HOLD_FULL` | `refusal` | `none` |
| `MESSAGE_RECEIPT_RING_FULL` | `refusal` | `none` |
| `MESSAGE_RECEIPT_ACKED` | `expected` | `none` |
| `MESSAGE_RECEIPT_LOSS` | `path_loss` | `none` |
| `CONNECTION_RESPONSE_INTERNAL_ERROR` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `SEND_HISTORY_LOST` | `path_loss` | `none` |
| `MESSAGE_BAD_CHANNEL` | `refusal` | `none` |
| `MESSAGE_BAD_BLOCK` | `refusal` | `none` |
| `MESSAGE_BAD_RING` | `refusal` | `none` |
| `MESSAGE_ORDERING_AHEAD` | `refusal` | `none` |
| `MESSAGE_PROTOCOL_VIOLATION` | `refusal` | `none` |
| `MESSAGE_SEND_REFUSED` | `refusal` | `none` |
| `MESSAGE_STALE_CONNECTION_ENTRY` | `expected` | `none` |
| `MESSAGE_NOT_RELEASED` | `refusal` | `none` |
| `XDP_KERNEL_REDIRECTED` | `expected` | `none` |
| `XDP_KERNEL_DROPPED_TOO_SMALL` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_TOO_LARGE` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_WRONG_FILTER` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_INVALID_TYPE` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_WRONG_EPOCH` | `refusal` | `none` |
| `XDP_KERNEL_PASSED_IPV6_EXTENSION` | `expected` | `none` |
| `CLIENT_SEND_DEFERRED` | `expected` | `none` |
| `XDP_KERNEL_DROPPED_REPLAYED` | `refusal` | `none` |
| `CLIENT_CHALLENGE_WRONG_SIZE` | `refusal` | `CLIENT_CHALLENGE_RECEIVED` |
| `CLIENT_DENIED_WRONG_SIZE` | `refusal` | `CLIENT_DENIED_RECEIVED` |
| `CONNECTION_REQUEST_TOKEN_CREATED_IN_FUTURE` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `SEND_NO_LINK_ADDRESS` | `refusal` | `none` |
| `MESSAGE_PROMOTED_UNRELIABLE` | `expected` | `none` |
| `MESSAGE_PROMOTED_UNRELIABLE_SEQUENCED` | `expected` | `none` |
| `MESSAGE_PROMOTED_UNRELIABLE_WITH_ACK_RECEIPT` | `expected` | `none` |
| `MESSAGE_UNRELIABLE_IN_PLACE_FALLBACK` | `expected` | `none` |
| `SEND_FAILED` | `refusal` | `none` |
| `XDP_KERNEL_PASSED_FRAGMENT` | `expected` | `none` |
| `XDP_KERNEL_DROPPED_FIRST_FRAGMENT` | `refusal` | `none` |
| `MESSAGE_SEND_NOT_CONNECTED` | `expected` | `none` |
| `MESSAGE_BAD_FORM` | `refusal` | `none` |
| `MESSAGE_TRUNCATED` | `refusal` | `none` |
| `MESSAGE_BAD_FLAGS` | `refusal` | `none` |
| `MESSAGE_BAD_LENGTH` | `refusal` | `none` |
| `MESSAGE_BAD_SIZE` | `refusal` | `none` |
| `MESSAGE_BAD_CONTROL` | `refusal` | `none` |
| `MESSAGE_NUMBER_OUTSIDE_WINDOW` | `refusal` | `none` |
| `MESSAGE_SLOT_COLLISION` | `refusal` | `none` |
| `MESSAGE_DUPLICATE_ORDERING` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_NO_SOCKET` | `refusal` | `none` |
| `CLIENT_RECEIVE_FOREIGN_SOURCE` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_IP_OPTIONS_OR_EXTENSION` | `refusal` | `none` |
| `MESSAGE_NOT_RECEIVED` | `refusal` | `none` |
| `CONNECTION_RESPONSE_PADDING_NOT_ZERO` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CONNECTION_REQUEST_CLAIM_TABLE_FULL` | `refusal` | `CONNECTION_REQUEST_RECEIVED` |
| `PAYLOAD_BATCH_FULL` | `refusal` | `none` |
| `XDP_RECEIVE_FRAME_DROPPED` | `refusal` | `none` |
| `DISCONNECT_BURST_DROPPED` | `refusal` | `none` |
| `CLIENT_RECEIVE_DISCARDED_AT_STOP` | `refusal` | `none` |
| `CONNECTION_REQUEST_COOKIE_REPLY_WITHHELD` | `refusal` | `none` |
| `XDP_REPLAY_COMMIT_FAILED` | `refusal` | `none` |
| `XDP_REPLAY_GREETING_HELD` | `expected` | `none` |
| `RECEIVE_DROPPED_FULL` | `refusal` | `none` |
| `RECEIVE_FAILED` | `refusal` | `none` |
| `GSO_PACKETS_SENT` | `expected` | `none` |
| `GSO_PACKETS_RECEIVED` | `expected` | `none` |
| `GSO_SEND_SYSCALLS` | `expected` | `none` |
| `GSO_RECEIVE_SYSCALLS` | `expected` | `none` |
| `GSO_SEND_DROPPED` | `refusal` | `none` |
| `GSO_RECEIVE_DROPPED_SIZE` | `refusal` | `none` |
| `GSO_RECEIVE_DROPPED_OVERFLOW` | `refusal` | `none` |
| `GSO_GSO_SENDS` | `expected` | `none` |
| `GSO_GRO_BATCHES` | `expected` | `none` |
| `GSO_RECEIVE_DROPPED_SOURCE` | `refusal` | `none` |
| `GSO_RECEIVE_ERRORS` | `refusal` | `none` |
| `GSO_GRO_CMSG_FAULTS` | `refusal` | `none` |
| `URING_PACKETS_SENT` | `expected` | `none` |
| `URING_PACKETS_RECEIVED` | `expected` | `none` |
| `URING_SUBMIT_SYSCALLS` | `expected` | `none` |
| `URING_SEND_DROPPED` | `refusal` | `none` |
| `URING_RECEIVE_DROPPED_SIZE` | `refusal` | `none` |
| `URING_RECEIVE_DROPPED_OVERFLOW` | `refusal` | `none` |
| `URING_RECEIVE_DROPPED_SOURCE` | `refusal` | `none` |
| `URING_RECEIVE_NO_BUFFERS` | `refusal` | `none` |
| `URING_RECEIVE_REARMS` | `expected` | `none` |
| `URING_REAP_DEFERRED` | `expected` | `none` |
| `URING_SEND_DEFERRED` | `expected` | `none` |
| `URING_RECEIVE_DROPPED_NO_BUFFER` | `refusal` | `none` |
| `URING_RECEIVE_REARM_FAILED` | `refusal` | `none` |
| `URING_GSO_SENDS` | `expected` | `none` |
| `URING_GSO_FALLBACKS` | `expected` | `none` |
| `URING_GRO_BATCHES` | `expected` | `none` |
| `URING_GRO_CMSG_FAULTS` | `refusal` | `none` |
| `IOCP_SEND_COMPLETED` | `expected` | `none` |
| `IOCP_SEND_FAILED` | `refusal` | `none` |
| `IOCP_RECEIVE_COMPLETED` | `expected` | `none` |
| `IOCP_RECEIVE_DROPPED` | `refusal` | `none` |
| `IOCP_RECEIVE_TOO_SHORT` | `refusal` | `none` |
| `IOCP_RECEIVE_TOO_LARGE` | `refusal` | `none` |
| `IOCP_RECEIVE_REPOST_FAILED` | `refusal` | `none` |
| `IOCP_COMPLETION_BATCHES` | `expected` | `none` |
| `IOCP_USO_SENDS` | `expected` | `none` |
| `IOCP_URO_BATCHES` | `expected` | `none` |
| `IOCP_USO_FALLBACKS` | `expected` | `none` |
| `RIO_PACKETS_SENT` | `expected` | `none` |
| `RIO_PACKETS_RECEIVED` | `expected` | `none` |
| `RIO_SEND_FULL` | `refusal` | `none` |
| `RIO_SEND_FAILED` | `refusal` | `none` |
| `RIO_SEND_WAITS` | `expected` | `none` |
| `RIO_RECEIVE_FAILED` | `refusal` | `none` |
| `RIO_RECEIVE_DROPPED_SIZE` | `refusal` | `none` |
| `RIO_RECEIVE_TOO_SHORT` | `refusal` | `none` |
| `RIO_RECEIVE_TOO_LARGE` | `refusal` | `none` |
| `RIO_RECEIVE_REPOST_FAILED` | `refusal` | `none` |
| `RIO_COMMITS` | `expected` | `none` |
| `SEND_RESERVE_REFUSED` | `refusal` | `none` |
| `MAIN_THREAD_CALL_OVERLAP` | `refusal` | `none` |
| `CLIENT_SEND_TWO_THREADS` | `refusal` | `none` |
| `SEND_RESERVE_REFUSED_TAILS_HELD` | `refusal` | `none` |
| `MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY` | `refusal` | `none` |
| `RECEIVE_DROPPED_STOPPED` | `expected` | `none` |
| `RIO_PIN_REFUSALS` | `refusal` | `none` |
| `IOCP_PIN_REFUSALS` | `refusal` | `none` |
| `GSO_PIN_REFUSALS` | `refusal` | `none` |
| `XDP_PIN_REFUSALS` | `refusal` | `none` |
| `URING_PIN_REFUSALS` | `refusal` | `none` |
| `URING_RECEIVE_DROPPED_SOCKET` | `refusal` | `none` |
| `RECEIVE_DROPPED_RETIRED` | `expected` | `none` |
| `PORTABLE_PIN_REFUSALS` | `refusal` | `none` |
| `XDP_KERNEL_DROPPED_NO_SESSION` | `expected` | `none` |
| `CONNECTION_PROBE_RECEIVED` | `arrival` | `none` |
| `CONNECTION_PROBE_WRONG_SIZE` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_SIZE_NOT_ALLOWED` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_NO_MAPPING` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_NOT_CONNECTED` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_WITHHELD` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_ZERO_SEQUENCE` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_DID_NOT_OPEN` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_PADDING_NOT_ZERO` | `refusal` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_PROBE_ANSWERED` | `expected` | `CONNECTION_PROBE_RECEIVED` |
| `CONNECTION_RESPONSE_SIZE_NOT_ALLOWED` | `refusal` | `CONNECTION_RESPONSE_RECEIVED` |
| `CLIENT_PROBE_RECEIVED` | `arrival` | `none` |
| `CLIENT_PROBE_WRONG_STATE` | `expected` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_SIZE_NOT_CANDIDATE` | `refusal` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_ZERO_SEQUENCE` | `refusal` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_DID_NOT_OPEN` | `refusal` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_PADDING_NOT_ZERO` | `refusal` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_ACCEPTED` | `expected` | `CLIENT_PROBE_RECEIVED` |
| `CLIENT_PROBE_SENT` | `expected` | `none` |
| `CLIENT_PROBE_STRIKE` | `expected` | `none` |
| `CLIENT_PROBE_FAILED` | `refusal` | `none` |
| `CLIENT_PROBE_RULED_OUT` | `expected` | `none` |
| `CONNECTION_PROBE_CONFIRMED` | `expected` | `CONNECTION_PROBE_RECEIVED` |

`MESSAGE_MEMORY_EXHAUSTED` moves only once the receive side has exhausted a
connection's message memory, which only a broken invariant of the receiver
reaches, and on each start refused after that; a start that finds no room in
the send queue or the send store counts `MESSAGE_SEND_QUEUE_FULL` or
`MESSAGE_SEND_STORE_FULL`, and the connection goes on
([RN-2 m1.7 Send refusal](MESSAGES.md#m1.7)).

`CLIENT_DENIED_WRONG_STATE` and `CLIENT_DENIED_ACCEPTED` are of class
`refusal`, where the client's other `WRONG_STATE` and `ACCEPTED` counters are
`expected`. The class is part of the registry and its vector, so this
revision keeps the two classes as registered.

The shared rows and a transport's own rows (`GSO_`, `URING_`, `IOCP_`, `RIO_`)
count some of the same events, by design: the shared row is the transport-blind
total, the transport row says where it happened. A sum over every refusal row of
a block is therefore not a count of distinct dropped datagrams or refused
frames. These rows alias, one event moving each named row once:

| Shared row | Transport rows counting the same events |
|---|---|
| `PREFILTER_TOO_SHORT`, `PREFILTER_TOO_LARGE` | `GSO_RECEIVE_DROPPED_SIZE`; `URING_RECEIVE_DROPPED_SIZE`; `IOCP_RECEIVE_TOO_SHORT` or `IOCP_RECEIVE_TOO_LARGE`; `RIO_RECEIVE_DROPPED_SIZE` and `RIO_RECEIVE_TOO_SHORT` or `RIO_RECEIVE_TOO_LARGE` |
| `RECEIVE_DROPPED_FULL` | `GSO_RECEIVE_DROPPED_OVERFLOW` (which also counts the kernel's drops at a full gso queue socket, SO_RXQ_OVFL, which no shared row counts, as `URING_RECEIVE_DROPPED_SOCKET` does for io_uring) |
| `RECEIVE_FAILED` | `GSO_RECEIVE_DROPPED_SOURCE`; `URING_RECEIVE_DROPPED_SOURCE`; `URING_RECEIVE_DROPPED_NO_BUFFER`; `RIO_RECEIVE_FAILED` |
| `SEND_FAILED` | `GSO_SEND_DROPPED`; `URING_SEND_DROPPED`; `IOCP_SEND_FAILED`; `RIO_SEND_FAILED` |
| `SEND_RING_FULL` | `RIO_SEND_FULL` |

`IOCP_RECEIVE_DROPPED` counts every datagram the iocp transport drops as its
receive completes, whatever the reason, and each of those drops also moves
the shared row of its reason: the size and prefilter rows,
`RECEIVE_DROPPED_FULL`, `RECEIVE_FAILED` or `RECEIVE_DROPPED_STOPPED`. It does
not count the datagrams a stop leaves banked and unread, which were counted as
received when banked and which move only `RECEIVE_DROPPED_STOPPED`. A shared row can count events
its transport rows do not: on gso, `SEND_FAILED` also counts a frame whose
send was refused before it was staged, and on uring, `RECEIVE_FAILED` counts
the receives the kernel refused, which no uring row counts.
`URING_RECEIVE_DROPPED_OVERFLOW` counts the datagrams of one coalesced receive
past the most one receive takes; no shared row counts these, so it aliases no
shared row. `URING_RECEIVE_DROPPED_SOURCE` and
`URING_RECEIVE_DROPPED_NO_BUFFER` count the receives dropped for an unreadable
source address or a completion naming no buffer, one for each receive however
many datagrams it held, and each also moves `RECEIVE_FAILED`.

To count distinct events, sum the shared rows and leave out the aliasing
transport rows and `IOCP_RECEIVE_DROPPED`; every other transport row aliases
no shared row. That sum leaves out the kernel's drops at the gso queue
sockets, which only `GSO_RECEIVE_DROPPED_OVERFLOW` counts, together with the
drops its shared row also counts, so this revision gives no exact count of
them alone.

The vector below encodes the registry in index order. For each counter it holds
the little-endian u32 FNV-1a hash of the ASCII name, the class as one byte
(`0` refusal, `1` expected, `2` path loss, `3` arrival), and the family index
plus one as a little-endian u16, where zero means no family. The counters
appear in the order of the table above.

```vector t18.counter-registry
input: every counter of the registry above, in index order, encoded as stated
84 72 d4 02 03 00 00 64 f9 15 d0 00 00 00 ed 4b
cc 7f 00 00 00 d0 a5 f5 ee 00 00 00 a0 f3 31 3d
00 00 00 b6 f1 b5 1a 00 00 00 c4 cd 1c f7 00 00
00 7b 0a 16 79 03 00 00 9f 6c 53 a8 00 08 00 f4
31 8e a9 01 08 00 e9 bb 27 a7 01 08 00 e2 b4 41
47 00 08 00 a6 f4 da 6d 00 08 00 8f be 18 58 00
08 00 07 8a 62 f3 00 08 00 38 1e 6d 9d 00 08 00
74 ad 3d 54 00 08 00 d9 13 3a 06 00 08 00 86 7d
97 ae 01 08 00 f2 c0 a8 31 00 08 00 b0 54 ce 7a
00 08 00 76 5c 65 f4 00 08 00 c6 3a 5e 6b 00 08
00 83 ac 97 18 00 08 00 39 2d b3 8a 00 08 00 ca
b3 52 27 00 08 00 d4 48 33 55 00 08 00 2d 71 85
d4 00 08 00 9e 68 81 e9 00 08 00 bc 8f a1 e8 01
08 00 3c 90 b3 08 00 08 00 8d 40 41 06 03 00 00
dd a2 ee 3d 00 20 00 78 5d 38 66 00 20 00 44 c9
d6 31 00 20 00 0e 50 9b 52 00 20 00 12 66 6f 95
01 20 00 10 4e 2a f9 00 20 00 c3 8d 49 3f 00 20
00 2d cb 1d e3 01 20 00 14 2d 62 74 03 00 00 dd
09 38 74 01 29 00 a7 18 c3 61 00 29 00 7d 7e 14
78 00 29 00 23 9f e3 9f 00 29 00 e4 d5 7b 22 00
29 00 0e ad 34 f4 01 29 00 ed c0 b2 22 03 00 00
58 82 f2 00 01 30 00 e4 5a 4f d7 00 30 00 a0 c9
d1 a9 00 30 00 ee d1 5a 44 00 30 00 03 62 93 d9
00 30 00 32 36 a2 08 01 30 00 0f 0d 2e 81 03 00
00 ea c2 5d fe 01 37 00 a2 a8 d3 d1 00 37 00 32
33 cd 4e 00 37 00 ac 22 92 17 00 37 00 45 68 ca
46 00 37 00 b7 e2 2f b2 01 37 00 aa 41 97 7f 01
00 00 e8 16 dd d1 01 00 00 ce 68 d7 b2 01 00 00
82 b4 9c 08 00 00 00 46 2e a2 74 01 00 00 aa 0c
f9 d4 00 00 00 83 bb 10 c2 00 00 00 90 a2 72 92
01 00 00 4a 5a 6e f5 01 00 00 41 14 e7 e9 01 00
00 05 ef 7a fd 03 00 00 41 c7 d8 79 01 48 00 93
c7 db 0b 00 48 00 39 0d a1 71 01 48 00 4e 97 94
f8 03 00 00 c8 f0 ed d4 01 4c 00 d5 c9 a8 e0 00
4c 00 d1 50 6e b9 00 4c 00 ef 25 50 d4 00 4c 00
e4 bc 59 85 01 4c 00 4a 27 35 c2 03 00 00 14 27
17 91 00 52 00 81 ec df 6c 00 52 00 85 60 5f 2c
00 52 00 28 d5 7e 91 00 52 00 02 c6 94 a6 03 00
00 9c f4 48 b7 01 57 00 59 0f 01 f8 00 57 00 f3
6f 06 86 00 57 00 3d 94 80 96 00 57 00 90 0e 20
d4 01 57 00 57 9e e8 34 03 00 00 af 3f fc 5c 01
5d 00 0a f3 97 98 00 5d 00 2a aa 48 00 00 5d 00
d4 c6 3f 68 00 5d 00 ac 22 c8 ca 01 5d 00 39 ab
6d 3b 03 00 00 e5 6b 74 99 01 63 00 80 f2 50 98
00 63 00 bc fd cd 35 00 63 00 e2 f8 90 b5 00 63
00 93 ae 2e 5f 01 63 00 70 4a ee ba 00 29 00 ae
73 6c 4b 00 29 00 bd bd d0 30 00 30 00 29 8b cc
0a 00 30 00 bb af 99 b0 00 37 00 7f 4a 29 11 00
37 00 48 12 55 58 03 00 00 ec 98 a5 af 00 6f 00
e9 82 82 0e 01 6f 00 4b dd b8 35 00 6f 00 11 fb
6f a7 00 6f 00 af ca d6 4a 00 6f 00 c0 d9 e3 57
00 6f 00 1a 2f 7e 36 00 6f 00 ca 98 66 b0 01 6f
00 ed f3 7c 75 01 00 00 50 0c 6a de 00 00 00 fa
02 ec a4 00 57 00 c8 4b e0 1e 00 57 00 83 6c 60
12 00 5d 00 07 32 aa 00 00 5d 00 81 24 96 67 00
63 00 4d 51 b5 f9 00 63 00 be 45 d6 10 03 00 00
58 52 df 2f 01 80 00 0e dc 53 ed 00 80 00 a5 1c
a6 87 00 80 00 ef 8c 72 ea 00 80 00 01 8c 3c 77
00 80 00 3c 00 08 3b 00 80 00 54 9b f7 7f 01 80
00 9f c8 27 da 01 00 00 32 bd 59 34 00 00 00 20
8d 29 eb 00 29 00 1f 85 bd 3d 00 30 00 95 2e 8f
a2 00 37 00 14 6d 25 e0 00 6f 00 da 2f c9 1f 00
57 00 fd 2f af ea 00 5d 00 9b d7 db 8e 00 63 00
36 4c 15 f1 00 80 00 b8 11 00 f3 00 00 00 3b c4
a0 c5 00 00 00 7e d1 94 cb 00 00 00 c9 35 a9 56
00 00 00 95 84 42 e9 00 48 00 87 ed 87 5f 00 00
00 61 30 e8 50 00 00 00 c9 57 7e 86 00 08 00 72
48 0e 32 00 08 00 e3 c7 97 df 00 00 00 41 af 4d
ad 00 00 00 12 05 76 0d 02 00 00 5c 34 ae 7c 00
00 00 dd 1a c8 5c 00 00 00 ea 22 62 4a 02 00 00
6e 2d 52 bb 00 00 00 68 59 e8 28 00 00 00 a1 b5
72 18 00 00 00 55 a4 ca 83 00 00 00 d2 8a a7 48
00 00 00 fe a3 8f b7 02 00 00 fd 92 bd 5f 02 00
00 bc 11 09 05 00 00 00 2a 62 77 0c 00 00 00 28
65 77 12 01 00 00 9f ad 65 96 02 00 00 c2 2f db
2c 00 20 00 6b c6 a4 41 02 00 00 88 ed b1 56 00
00 00 d6 92 db 95 00 00 00 d7 6a 4d f9 00 00 00
eb 03 7f 49 00 00 00 11 1a 37 e1 00 00 00 9c 47
5e e7 00 00 00 8c 5c 05 26 01 00 00 44 5b fe 0f
00 00 00 ff 64 f7 fa 01 00 00 75 4f 7d 3a 00 00
00 b1 eb 07 8c 00 00 00 e9 53 9e 77 00 00 00 b9
17 2c 07 00 00 00 34 b4 85 d8 00 00 00 b0 cb 42
af 01 00 00 bd b0 38 5c 01 00 00 9f 8d 1d fd 00
00 00 be a9 a8 b8 00 4c 00 22 20 3f b1 00 52 00
6a c0 70 be 00 08 00 8b 6d 57 dc 00 00 00 bf 7a
1a af 01 00 00 9b 86 1b 95 01 00 00 79 87 fe 4c
01 00 00 f9 84 f0 6e 01 00 00 25 11 95 dc 00 00
00 df ff a1 97 01 00 00 7e 01 4f a1 00 00 00 1d
39 f1 61 01 00 00 ab 9f e2 5c 00 00 00 7d 98 4f
4e 00 00 00 58 b6 0b 73 00 00 00 f9 25 ca 24 00
00 00 50 9a 50 f5 00 00 00 0a 04 26 b7 00 00 00
dd 1a 04 77 00 00 00 ee 4e 50 1b 00 00 00 37 af
52 db 00 00 00 7a 31 93 22 00 00 00 79 b8 15 e7
00 00 00 39 5f f8 12 00 00 00 a4 58 a7 b3 00 00
00 98 21 4f fa 00 20 00 49 b0 ba 62 00 08 00 3a
68 d4 24 00 00 00 da 28 8a a6 00 00 00 d3 5c c1
a1 00 00 00 2d 17 2e 45 00 00 00 b9 92 87 1d 00
00 00 e3 12 7a fb 00 00 00 43 67 11 59 01 00 00
51 8b 57 c4 00 00 00 b2 57 b6 3d 00 00 00 65 49
cc 1d 01 00 00 3c c1 dc 99 01 00 00 a2 dc 5f 4e
01 00 00 2d 51 77 64 01 00 00 2e 8d cf ce 00 00
00 4d 0f e9 bf 00 00 00 72 01 67 0e 00 00 00 a4
dc a2 4d 01 00 00 ce f0 27 50 01 00 00 31 98 e4
c3 00 00 00 e4 9c 37 6b 00 00 00 68 09 2e e5 00
00 00 0f c9 48 b4 01 00 00 82 1f 85 6d 01 00 00
d2 cb e0 04 01 00 00 8c 73 05 28 00 00 00 0b 08
c6 d9 00 00 00 18 62 20 fd 00 00 00 3f 54 16 85
00 00 00 d6 b3 6f 47 00 00 00 a7 b8 3d 12 01 00
00 9b d6 0d f4 01 00 00 11 ae 54 4d 01 00 00 34
c7 86 56 00 00 00 de bd d7 13 00 00 00 de 1b fe
8a 01 00 00 0a 8a 1e 7f 01 00 00 78 1a 4f 7d 01
00 00 46 6a 51 94 00 00 00 af a7 9e 56 01 00 00
8b 78 7a f1 00 00 00 f6 62 a5 c4 01 00 00 b1 a1
85 38 00 00 00 98 9f b0 ca 00 00 00 d9 6d c2 32
00 00 00 d6 08 07 de 00 00 00 96 08 d9 fc 01 00
00 9c ce fc 4d 01 00 00 c6 51 bf 7f 01 00 00 00
b0 c8 9c 01 00 00 da 8a 2b 51 01 00 00 37 df 03
d7 01 00 00 1c 31 f2 57 00 00 00 d4 1f 4d 66 00
00 00 69 7d ae d0 01 00 00 05 4c ed e0 00 00 00
2a 63 c3 16 00 00 00 6f 54 6f 12 00 00 00 62 5c
63 05 00 00 00 a1 e9 0d d3 00 00 00 2c 79 8c cf
01 00 00 83 0e ee 6b 00 00 00 86 ee 14 9c 00 00
00 da 28 2c b9 00 00 00 9f ba 38 0a 00 00 00 c1
13 1f ae 00 00 00 ad 33 2a 98 01 00 00 67 05 9a
de 00 00 00 d2 0c a4 a8 00 00 00 48 5b 6f 96 00
00 00 11 00 6a 39 00 00 00 2a 89 85 22 00 00 00
8b 63 94 cc 00 00 00 dd 5b 1f d0 01 00 00 4a 27
5c 44 00 00 00 65 b8 a7 43 01 00 00 6e 86 85 b7
03 00 00 de 1b dd 80 00 25 01 59 61 eb 79 00 25
01 47 61 af d4 00 25 01 d6 ac 47 87 00 25 01 26
58 e6 cf 00 25 01 35 f7 c2 54 00 25 01 71 29 4e
4a 00 25 01 23 ac 0a 08 00 25 01 9a 4d 5a c7 01
25 01 26 6f ab 79 00 20 00 e3 56 66 44 03 00 00
7b e2 d0 0e 01 30 01 0d 30 13 26 00 30 01 a6 e6
93 bf 00 30 01 78 0e a7 13 00 30 01 76 1a 1f c8
00 30 01 d1 19 6d ff 01 30 01 26 5e b5 77 01 00
00 12 25 78 db 01 00 00 6d e0 75 be 00 00 00 ed
51 e2 5f 01 00 00 fa 24 8d 97 01 25 01
```
<a id="t19"></a>
## t19. Security considerations

An implementation MUST provide the defences the table below names, each by the
mechanism its row names. A change to any mechanism MUST be re-checked against
the property its row names.

| Property | Mechanism |
|---|---|
| Only backend-authorized clients connect | XChaCha20-Poly1305 seal under the server's own server key; the open is the authorization ([t6.4 Verification and refusal order](#t6.4)) |
| Session keys confidential in transit | sealed under the server key, a 256-bit symmetric key; no elliptic curve stands between a recorded handshake and the session keys |
| Client identity hidden from observers | client id inside the sealed block |
| Token fields unmodifiable | every public field is AEAD associated data of the seal |
| A token for one server is refused by every other | one server key per server, never shared; the key id check, then the open |
| No downgrade to an earlier token | one version accepted; an earlier version is refused at the first check, never interpreted |
| No token work for a spoofed source | MAC cookie before the open of the sealed block and before any asymmetric work |
| No slot for a client that is not there | challenge answered from the claimed address before any slot |
| Packet type and salt unmodifiable | AEAD associated data |
| Packet replay refused | per-phase, per-direction sequence window; the sequence is the nonce |
| Token reuse from another address refused while its binding is held | used-token history keyed on a hash of the connect data; a full history replaces its oldest live binding ([t12 Handshake: server](#t12)) |
| An on-path replay of a first request cannot hold a token past its mapping | the request claim is released with its half-open mapping; the claim window is min(handshake deadline, half-open idle deadline), and a refused client retries from its own address within its token timeout |
| Working keys are scoped to one connection | keys derived per connection from a fresh salt and a fresh session nonce; teardown erases the keys |
| No response larger than what provoked it | the amplification table, re-checked whenever any size changes |
| One source draws a bounded number of cookies | per update, at most one cookie to each source address and port, held in memory sized at creation ([t12 Handshake: server](#t12) rule 7); a flood of distinct sources draws at most one cookie per request the update processes, each smaller than its request |
| Recorded session traffic resists later compromise of long-term keys | ephemeral X25519 exchange; ephemeral and shared secrets erased after derivation, and session keys erased at teardown. The session keys are keyed by the token keys ([t7 Key schedule](#t7)); the server reads them from the sealed block, which only the server key opens, but the client receives them in the clear inside its connect token v3, so a recorded session is only as safe as the channel that delivered the connect token v3, which SHOULD be TLS 1.3 with X25519MLKEM768 ([t6 Connect token](#t6) rule 3) |
| A compromised server mints only for itself | each server holds only its own server key; a leaked key admits tokens to that one server, and the master key never leaves the backend |

<a id="t19.1"></a>
### t19.1. Amplification

A server MUST NOT send a response larger than the packet that provoked it. Each
row of the table below names a provoking packet and the response it can elicit,
at most; a change to any packet size MUST be re-checked against every row.

| Provoking packet | Response |
|---|---|
| connection request | connection cookie |
| connection request | connection challenge, fresh or resent |
| connection request | connection denied |
| connection challenge | connection response |
| connection response | connection keep-alive, minimum |
| connection response | connection denied |
| connection cookie | nothing |

The sizes that keep every row true are the pinned rows below. The keep-alive row
uses its minimum fresh-block size; a keep-alive grows only when the client's own
session packets added ranges for it to report, so a larger keep-alive is always
answered traffic, never an amplifier.

| Name | Value | Unit | Meaning |
|---|---|---|---|
| connection request wire size | `318` | bytes | the whole connection request packet |
| connection cookie wire size | `38` | bytes | the answer to a request without a valid cookie |
| connection challenge wire size | `66` | bytes | a fresh or resent connection challenge |
| connection response wire size | `50` | bytes | the whole connection response packet |
| connection keep-alive minimum wire size | `41` | bytes | a first keep-alive with a fresh block |
| connection denied wire size | `34` | bytes | the whole connection denied packet |

Two rules keep the table true rather than merely accurate. Padding used to
satisfy a row MUST be checked on read, for length and content. A server MUST NOT
answer a request it has rejected; the connection cookie and the connection
denied packet of a full server ([t12 Handshake: server](#t12) rule 11) are the
two exceptions, and each is smaller than the request. A source that has not returned a valid cookie
is sent at most that cookie, only for a datagram of the request wire size, at
most once per update ([t12 Handshake: server](#t12) rules 2 and 7). The
connection challenge and the connection denied packet go only to a source
address that has returned a valid cookie; a resent challenge (rule 3) goes to
an address whose mapping a request with a valid cookie created.

```vector t19.amplification
input: each row's packet type (u8) and wire size (u16), in the rows' order
00 3e 01 07 26 00 02 42 00 03 32 00 04 29 00 01
22 00
```

The connection probe of [t8.13 Connection probe packet (type 9)](#t8.13) is the one answer that can be larger than the challenge, and it is not a row above: a server answers a probe only from a connected client, so an address the whole handshake reached, only after the probe opened under the session key that the two ends of the ephemeral exchange alone derive, at most once per kind per mapping per update, and never larger than the probe itself ([t12 Handshake: server](#t12) rule 15). It amplifies nothing, and a forged probe costs the server one failed open and spends nothing of the client's allowance.

<a id="t19.2"></a>
### t19.2. Development keys

The published development key is a fixed server key. It is printed below
for development use, so anyone can mint a token a server using it accepts and
open every token sealed under it. It exists so a first wiring works without a
backend, and it MUST NOT be load-bearing in production. A development token
still needs a nonzero protocol id.

The development key of this revision is printed here. It is compiled into a
development build only, and a build without the development flag refuses it
(rule 2).

* The development server key is
  `d7 80 35 84 ca 62 86 1b 1f 23 22 1b c1 c0 ac de b0 48 17 51 11 ea 1b da 15 4f 74 8e 65 08 4e 80`.
  Its server key id is the output of the server key id vector of
  [t6.6 Server keys](#t6.6).

The frozen connect token of [t6 Connect token](#t6) is sealed under the
development server key.

1. A development key MUST NOT be used unless a deployment configured it
   explicitly. An endpoint whose configuration supplies no key MUST NOT inherit
   a development credential.
2. An implementation MUST refuse an endpoint that would use a development key
   when it is compiled without the development flag, and MUST NOT allow
   configuration alone to override that refusal. A server refuses when it
   starts, and a client refuses a token whose server key id is the
   development server key's id at connect, before any packet. The published test filter is refused at
   create ([t2.3 Configuration surface](#t2.3)).
3. Every start that uses a development key MUST log a warning, at warn level or
   louder, saying the keys are public and not for production. A server logs it
   from its own key; a client logs it when its token's server key id is the
   development server key's id.
4. A server holds one server key. A server configured with its own key MUST
   NOT accept a token sealed under the development server key: it fails the
   key id check and the open, as a token for any other server does.
5. Nothing else is relaxed. A development connection runs the same handshake,
   cookie exchange, address validation, sealing, key derivation, replay
   protection and erasure as a production connection.

<a id="t19.3"></a>
### t19.3. What this section does not defend

RN-1 does not defend against a volumetric flood large enough to fill a link:
once the link is saturated, nothing a server does with a packet matters, and
that is answered by capacity and by upstream scrubbing. Nor does RN-1 defend
against an attacker holding many genuinely issued connect tokens; such an
attacker is past every bar this protocol has by definition. Both are the
backend's to answer, and a deployment's denial-of-service posture lives in how
its backend issues tokens, not in how its servers parse packets.

<a id="t20"></a>
## t20. Conformance

An implementation conforms to RN-1 when it produces and accepts the exact binary
formats the sections specify, performs the processing steps in the order given,
and holds the key inventory of [t2 Architecture and key inventory](#t2); in
particular, one server key per server, shared with the backend and no one
else, and the open of the sealed block, under that key with the public fields
as associated data, before any byte of the token is trusted.

<a id="t20.1"></a>
### t20.1. Conformance classes

Conformance is claimed per role: client, server, or backend. A claim names the
role and the revision of RN-1 it meets.

* A client implementation MUST reproduce the client handshake, the sealed
  packets, replay protection and acknowledgement, and the client's receive
  checks.
* A server implementation MUST reproduce the server handshake, cookie issue and
  validation, slot assignment, session teardown, and the server's receive
  checks.
* A backend implementation MUST mint connect tokens whose bytes match
  [t6 Connect token](#t6), sealed under the named server's own server key,
  and derive or accept server keys as [t6.6 Server keys](#t6.6) states.

<a id="t20.2"></a>
### t20.2. Demonstrating conformance

A conforming implementation MUST publish, and check itself against, fixed
known-answer vectors covering: a connect token built from fixed keys, the four
derived per-connection keys, one sealed packet of each type with its exact
associated data bytes, and one cookie MAC. Matching known-answer vectors
establishes agreement on those cases. It does not establish agreement on
every state transition, malformed input, resource limit or packet schedule.

A negative test of a receive check MUST assert two counters: the reason counter,
and the packet type's received counter. The reason alone does not show that a
packet reached the check. A positive test MUST assert the success counter and
independently observe the result: the bytes on the wire, the state transition, or
the slot assigned. A counter with no test that names it is an untested branch;
the counter list and the test list MUST be the same list.

<a id="ta"></a>
## ta. Appendix A: test vectors

The vectors of RN-1 appear in their defining sections. Each vector has a
unique section-qualified identifier, declared inputs and expected output bytes.
The vector identifier stays with the case when surrounding prose changes.

<a id="tc"></a>
## tc. Appendix C (informative): implementation notes

This appendix is informative. It records implementation choices that the wire
format does not require; a conforming implementation may choose otherwise.
Each note points to the section whose rule it serves.

<a id="tc.1"></a>
### tc.1. Transport selection

An implementation offers a set of transports for one endpoint role on one
platform, and `auto` expands to its documented order for that role and
platform. An explicit list is tried in order, nothing is appended or
reordered, and a list of one applicable name is a pin that refuses rather
than falls; a list that names no applicable transport falls to `auto` with a
warning. The endpoint reports the transport that carries it and logs each earlier
candidate's skip or refusal. A transport never changes a byte on the wire, so
transport selection is a deployment and diagnosis surface rather than a
protocol one. See [t2.4 Transport selection](#t2.4).

<a id="tc.2"></a>
### tc.2. Segmented sends

A Linux server transport may coalesce a run of one destination's packets into
one UDP segmented send. A route that cannot carry one (an IPsec policy, say)
makes the kernel refuse it for that destination alone. The transport resends
that run unsegmented and remembers the
destination, so its later runs go unsegmented without a refusal, while every
other destination keeps segmenting. It stops segmenting for all destinations
only when a threshold of destinations refused and no segmented send was ever
accepted, which is a kernel that cannot segment. See
[t2.4 Transport selection](#t2.4), rule 7.

Every Linux socket, server or client, never fragments a datagram (IPv4 sets
DF) and sizes it by the interface MTU, never by a path MTU the kernel learned
from ICMP (`IP_PMTUDISC_PROBE`, `IPV6_PMTUDISC_PROBE`): one forged fragmentation-needed
or packet-too-big message naming the server's address would otherwise make
the kernel refuse every larger datagram to that client until the route
exception expires.

<a id="tc.3"></a>
### tc.3. Kernel prefilter and XDP

A Linux server may place the prefilter and an early replay check in an XDP
program so that traffic the connection layer would refuse is dropped before
it is queued to userspace. The kernel path makes the drops that
[t10 Receive processing](#t10) rule 2 lists, each under its own kernel
counter. Apart from the fragments and IP options below, the runt frames and
malformed lengths that rule names, and a datagram it has no socket to hand to
(`XDP_KERNEL_DROPPED_NO_SOCKET`), it drops only what the full sequence refuses, and the userspace path still performs the checks on
what survives. Traffic the kernel
does not see is not counted there, so the transport imports the kernel
counters beside its own. See [t10 Receive processing](#t10) and
[t14 Replay protection](#t14).

A server assumes a path MTU of at least 1500 bytes and no packet it accepts
needs IP fragmentation, so an IP fragment addressed to it is hostile or
misconfigured. A kernel path that sees IP fragments drops the first fragment
of a datagram addressed to the server's address and port (the fragment at
offset zero with more fragments to follow, carrying the UDP header) and counts
it in `XDP_KERNEL_DROPPED_FIRST_FRAGMENT`, before any size, epoch, filter or
replay check. Every other fragment, and every fragment whose UDP header it
cannot read, it hands to the host stack and counts in
`XDP_KERNEL_PASSED_FRAGMENT`: without its first fragment the host never
reassembles the datagram, and fragments for other services are untouched.

A server never sends IPv4 options or IPv6 extension headers. A kernel path
that finds the UDP header of a datagram addressed to the server's address and
port behind IPv4 options, or behind IPv6 extension headers it can walk
(hop-by-hop, routing, destination options, authentication header, a first
fragment header), drops it and counts it in
`XDP_KERNEL_DROPPED_IP_OPTIONS_OR_EXTENSION`, before any size, epoch, filter or
replay check. An IPv6 extension-header frame it does not drop it hands to the
host stack and counts in `XDP_KERNEL_PASSED_IPV6_EXTENSION`.

A kernel path takes a datagram before the host stack, so it does not have
the stack's checksum checks: the IPv4 header checksum and the UDP checksum
of a datagram it takes are not verified, and an IPv6 datagram with a zero
UDP checksum, which the stack refuses, is taken. The packet's contents need
no checksum, since a changed byte fails its authentication
([t9 Packet protection](#t9)) or the prefilter. What a corrupted header can
change is the source address and port, which a reply and the replay key are
taken from: a reply to a handshake goes to that address, as it would to a
spoofed one, and the protocol's defences against spoofed sources apply to it
unchanged.

<a id="tc.4"></a>
### tc.4. Check placement

Every check this standard specifies is defined by what it rejects and in what
order, never by where it runs. A transport may perform any prefix of the
sequence as early as it can, including in a kernel program, and a transport
without such a path performs the same checks in userspace. Pushing work down
reduces the volume that reaches userspace rather than removing the check from
it, which keeps one implementation of the logic rather than one per transport.
See [t10 Receive processing](#t10).

<a id="tc.5"></a>
### tc.5. Configuration surface

Each configuration field is declared once with its type, default and valid
range, and the environment variable name derives from the field name. The
precedence is default, then configuration struct, then environment; every
override is logged with the value it displaced, and an out-of-range or
unparsable value refuses the create rather than being clamped or corrected.
The message layer's fields follow the same surface in the section that owns
each one. See [t2.3 Configuration surface](#t2.3).

<a id="tc.6"></a>
### tc.6. Counters per execution context

A multithreaded implementation keeps a counter block per execution context,
padded and aligned so that no two contexts share a cache line, and sums the
blocks at readout. In a kernel dataplane the context is a CPU; in userspace
it is a thread. Counters are monotonic and never reset, so a rate is derived
by differencing two reads and a zero still means that the event never
happened. See [t18 Error handling and counters](#t18).


<a id="tc.7"></a>
### tc.7. Create-time maximum-resend delay message reserve

This note is about the message layer of
[RN-2 m9.4 Send budget](MESSAGES.md#m9.4); it sits here because RN-2 has no
informative appendix. Each connection adds a local payload reserve to its
configured message-region headroom at CREATE. Let `R = ceil(send_kbps * 125 * message_resend_delay_max_ms / 1000)` bytes.
Client and server creation use their respective resolved per-connection budgets,
including an explicit creation override. Generic connection sizing conservatively
uses the larger configured budget. The value that means no send budget
([RN-2 m9.4 Send budget](MESSAGES.md#m9.4)) has no finite reserve.

The descriptor pool adds `ceil(R / 128)` entries. The 128-, 512-, and 1152-byte
fixed pools add `ceil(R / 128)`, `ceil(R / 512)`, and `ceil(R / 1024)` chunks,
respectively, including each chunk's four bytes of metadata, its four-byte free-stack
entry and alignment. The send-span
arena adds R plus up to 15 padding bytes per 1153 payload bytes, rounded to 64.
Receive-ring and reliable-window wire parameters do not change. The reserve
adds to the message region the implementation sizes from the message layer's
configuration fields; runtime sizing reports the resulting total. All parts
remain in the single allocator-hook allocation.

The capacity guarantee assumes typical payload sizes of 128/512/1024 bytes in
the corresponding fixed pools, or larger messages in the span arena. Arbitrarily
tiny records can exhaust bounded descriptors or padding capacity; a start that
then finds no room is refused and counted, and the connection goes on
([RN-2 m1.7 Send refusal](MESSAGES.md#m1.7)). Raising the runtime send budget
after CREATE does not enlarge this allocation; configure the intended maximum
budget before creation.
