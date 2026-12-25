/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

/// RocketNet provides a C API for clients and servers exchanging UDP messages.
///
/// Buffer sizes use size_t.
/// Message sizes, counts, and client indexes use int.
/// Destination IDs use uint64_t.
///
/// Lookup and time calls are thread-safe. Client and server objects are not.

#ifndef ROCKETNET_H
#define ROCKETNET_H

// The preprocessor groups below are indented by hand, one level per #if,
// which the format configuration cannot express (.clang-format).
// clang-format off

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/// Select one clock for the whole build, including every client and server.
/// The default retains the double-seconds API and ABI.

#ifndef ROCKETNET_FIXED_POINT
    /// Use 1 for Q32.32 seconds. All participants select the same mode.
    #define ROCKETNET_FIXED_POINT 0
#endif // #ifndef ROCKETNET_FIXED_POINT

#if ROCKETNET_FIXED_POINT
    /// Q32.32 seconds and Q48.16 rates or percentages.
    typedef int64_t rocketnet_time_t;
    typedef int64_t rocketnet_fixed_t;
    #define ROCKETNET_TIME_ONE ( INT64_C( 1 ) << 32 )
    #define ROCKETNET_FIXED_ONE ( INT64_C( 1 ) << 16 )
#else // #if ROCKETNET_FIXED_POINT
    /// Default clock type in seconds.
    typedef double rocketnet_time_t;
    /// One second in the selected clock units.
    #define ROCKETNET_TIME_ONE 1.0
#endif // #if ROCKETNET_FIXED_POINT

/// Disable the harmless MSVC C4514 warning for unused inline functions.

#if defined( _MSC_VER )
    #pragma warning( disable : 4514 )
#endif // #if defined( _MSC_VER )

/// ROCKETNET_DEV is 1 by default: a development build. Development builds
/// provide rocketnet_create_dev_connect_token and ROCKETNET_DEV_SERVER_KEY,
/// and accept the published development server key and the test packet filter.
/// Production builds define ROCKETNET_DEV 0 (CMake: -DROCKETNET_DEV=OFF), which
/// compiles all of that out. A production build refuses the development server
/// key at server start and at connect token creation, a token sealed under it
/// at client connect, and the test packet filter at create. Portable
/// clients and servers are available in both modes.

#if !defined( ROCKETNET_DEV )
    #define ROCKETNET_DEV 1
#endif // !defined( ROCKETNET_DEV )

#if !ROCKETNET_DEV

    /// The SDK version as text. Development builds use "dev" and 255 for each
    /// numeric component.

    #define ROCKETNET_VERSION_FULL                         "v1.9.0"

    /// The major component of the SDK version.

    #define ROCKETNET_VERSION_MAJOR                        1

    /// The minor component of the SDK version.

    #define ROCKETNET_VERSION_MINOR                        9

    /// The patch component of the SDK version.

    #define ROCKETNET_VERSION_PATCH                        0

#else // !ROCKETNET_DEV

    /// The SDK version as text: "dev" in a development build.

    #define ROCKETNET_VERSION_FULL                         "dev"

    /// The major component of the SDK version: 255 in a development build.

    #define ROCKETNET_VERSION_MAJOR                        255

    /// The minor component of the SDK version: 255 in a development build.

    #define ROCKETNET_VERSION_MINOR                        255

    /// The patch component of the SDK version: 255 in a development build.

    #define ROCKETNET_VERSION_PATCH                        255

#endif // !ROCKETNET_DEV

/// Comparable version: major * 10000 + minor * 100 + patch (1.0.0 is 10000).
/// Prerelease labels are omitted; ROCKETNET_VERSION_FULL distinguishes them.
/// Development builds use 2575755. rocketnet_version returns the library's value.

#define ROCKETNET_VERSION   ( ROCKETNET_VERSION_MAJOR * 10000 + ROCKETNET_VERSION_MINOR * 100 + ROCKETNET_VERSION_PATCH )

/// Define ROCKETNET_SHARED when linking the shared library DLL. Static links
/// define nothing. ROCKETNET_BUILDING_DLL is for library builds.

#if defined( _WIN32 ) && defined( ROCKETNET_BUILDING_DLL )
    #define ROCKETNET_EXPORT __declspec(dllexport)
#elif defined( _WIN32 ) && defined( ROCKETNET_SHARED )
    #define ROCKETNET_EXPORT __declspec(dllimport)
#elif ( defined( ROCKETNET_SHARED ) || defined( ROCKETNET_BUILDING_DLL ) ) && ( defined( __GNUC__ ) || defined( __clang__ ) )
    #define ROCKETNET_EXPORT __attribute__((visibility("default")))
#else
    /// Marks each library function for export or import. Empty in a static
    /// build.
    #define ROCKETNET_EXPORT
#endif // #if defined( _WIN32 ) && defined( ROCKETNET_BUILDING_DLL )

#ifndef ROCKETNET_MAX_CLIENTS
    /// Maximum clients per server: 1000 unless the build defines another value
    /// from 512 .. 262144 (-DROCKETNET_MAX_CLIENTS=10000, or the CMake option of
    /// the same name). The limits that serve every client derive from it
    /// (BUILDING.md, "Maximum clients"). Build the library and every file that
    /// includes this header with the same value.
    #define ROCKETNET_MAX_CLIENTS                                   1000
#endif // #ifndef ROCKETNET_MAX_CLIENTS

// The bounds are the transports' fixed geometry: below 512 a server's
// per-update receive budget is smaller than its largest send ring allows,
// and only low-bandwidth servers may exceed the regular queue geometry.

/// Maximum client count for a server using regular bandwidth.
#define ROCKETNET_REGULAR_MAX_CLIENTS 32768

/// Maximum client count in a low bandwidth build on transports supporting the larger layout.
#define ROCKETNET_LOW_BANDWIDTH_MAX_CLIENTS 262144

#if ROCKETNET_MAX_CLIENTS < 512 || ROCKETNET_MAX_CLIENTS > ROCKETNET_LOW_BANDWIDTH_MAX_CLIENTS
    #error ROCKETNET_MAX_CLIENTS must be between 512 and 262144
#endif // #if ROCKETNET_MAX_CLIENTS < 512 || ROCKETNET_MAX_CLIENTS > ROCKETNET_LOW_BANDWIDTH_MAX_CLIENTS

/// A destination ID is a uint64_t client index. This bit is reserved;
/// rocketnet_server_start_message refuses an ID with it set.

#define ROCKETNET_FLOW_ID_BIT                                       ( 1ULL << 63 )

/// Absolute maximum application message bytes. Configured message limits
/// also require sufficient receive-buffer, reliable-window and send-store capacity.

#define ROCKETNET_MAX_MESSAGE_BYTES                       ( 1 << 20 )

/// Maximum UDP payload bytes per packet.
/// This fits an IPv6 datagram within a 1500-byte MTU.

#define ROCKETNET_MAX_PACKET_BYTES                     ( 1500 - 40 - 8 )

/// The most entries a config's link MTU list holds (link_mtus in the client
/// and server configs).

#define ROCKETNET_MAX_LINK_MTUS                            8

/// Maximum requested server payload ring size, in packets.

#define ROCKETNET_SERVER_MAX_PAYLOAD_RING_PACKETS          32768

/// Maximum application payload bytes per packet, excluding RocketNet overhead.
/// A multiple of eight. This is the value at ROCKETNET_MAX_PACKET_BYTES, the
/// ceiling; a connection whose link MTU list gave it a smaller packet size
/// carries less per packet.

#define ROCKETNET_MAX_PACKET_PAYLOAD_BYTES                 1416

/// Maximum message bytes that fit in one packet, for UNRELIABLE and
/// UNRELIABLE_WITH_ACK_RECEIPT. UNRELIABLE_SEQUENCED carries a longer header,
/// so its limit is 1405 bytes, or 1404 on a channel of 256 or more.
/// Larger unreliable messages use the matching reliable type.
/// UNRELIABLE becomes RELIABLE.
/// UNRELIABLE_SEQUENCED becomes RELIABLE_SEQUENCED on its channel.
/// UNRELIABLE_WITH_ACK_RECEIPT becomes RELIABLE_WITH_ACK_RECEIPT.
/// This is the value at the ceiling packet size; one connection's own limit
/// is rocketnet_client_max_unreliable_message_bytes or
/// rocketnet_server_client_max_unreliable_message_bytes.

#define ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES             1411

/// Connect-token buffer bytes: 416 base64 characters plus the terminating NUL.

#define ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES           417

/// Connect-token user-data bytes. User data is for small items: an index or
/// key into the backend's own records (a session key or a user hash), not
/// the data itself. The game server uses that key to fetch whatever else it
/// needs from the backend after connect, so 64 bytes is enough, and the
/// connection request stays inside a 576-byte MTU.

#define ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES            64

/// Maximum outstanding event descriptors in low bandwidth mode.

#define ROCKETNET_LOW_BANDWIDTH_EVENTS                     64

/// Default local number of outstanding events per connection.
#define ROCKETNET_LOW_BANDWIDTH_DEFAULT_OUTSTANDING        32

/// Compact acknowledgments and a 64-packet window. Both endpoints must select this mode.
#define ROCKETNET_LOW_BANDWIDTH_COMPACT                    2

/// Maximum payload bytes per event in low bandwidth mode.

#define ROCKETNET_LOW_BANDWIDTH_EVENT_BYTES                64

/// Packet-filter bytes in each config.

#define ROCKETNET_PACKET_FILTER_BYTES                       4

/// Server key bytes: the 256-bit symmetric key a server's connect tokens are
/// sealed under. Each server has its own.

#define ROCKETNET_SERVER_KEY_BYTES                          32

/// Master key bytes: the backend's 256-bit key that server keys are derived
/// from with rocketnet_derive_server_key.

#define ROCKETNET_MASTER_KEY_BYTES                          32

/// The most bytes of a server id rocketnet_derive_server_key takes.

#define ROCKETNET_SERVER_ID_MAX_BYTES                       64

/// Maximum address-string bytes including the NUL.
/// IPv4 uses "a.b.c.d:port". IPv6 uses "[v6]:port".
/// Longer input is refused.

#define ROCKETNET_MAX_ADDRESS_STRING_BYTES                 256

/// Required memory alignment in bytes.

#define ROCKETNET_ALLOCATION_ALIGNMENT                     64

#ifndef ROCKETNET_MAX_CHANNELS
    /// Maximum channels: 32 unless the build defines another value from
    /// 1 .. 65536 before it includes this header. Build the library and every
    /// file that includes this header with the same value.
    #define ROCKETNET_MAX_CHANNELS                         32
#endif // #ifndef ROCKETNET_MAX_CHANNELS

#if ROCKETNET_MAX_CHANNELS < 1 || ROCKETNET_MAX_CHANNELS > 65536
    #error ROCKETNET_MAX_CHANNELS must be between 1 and 65536
#endif // #if ROCKETNET_MAX_CHANNELS < 1 || ROCKETNET_MAX_CHANNELS > 65536

/// The default client to server send budget, in kbps.

#define ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS            1000

/// The default server to client send budget per client, in kbps.

#define ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS            10000

/// The send_kbps value for no send budget on a connection.

#define ROCKETNET_SEND_KBPS_UNLIMITED                      0x7fffffff

/// The values of the server config's gso_reserve_cpu_0,
/// io_uring_reserve_cpu_0 and portable_reserve_cpu_0. Zero, the default,
/// reads as ROCKETNET_CPU_0_RESERVED.

/// Cpu 0 is kept for the operating system: network thread q runs on cpu
/// num_os_cpus + q.

#define ROCKETNET_CPU_0_RESERVED                           1

/// Cpu 0 is not reserved: network thread q runs on cpu q, cpu 0 included,
/// and num_os_cpus is not applied to that transport.

#define ROCKETNET_CPU_0_NOT_RESERVED                       2

#ifdef __cplusplus
extern "C"
{
#endif // #ifdef __cplusplus

/// Status-returning calls use these values. OK is zero and the only success;
/// every failure is negative. Test status < 0 for failure.

enum rocketnet_status_t
{
    /// Success.

    ROCKETNET_STATUS_OK = 0,

    /// rocketnet_init came after the library was initialized, or while it is
    /// initializing or terminating. Nothing changed; call rocketnet_term
    /// first to initialize again.

    ROCKETNET_STATUS_ALREADY_INITIALIZED = -1,

    /// A call that needs rocketnet_init came before it, or a term found nothing
    /// to terminate. Call rocketnet_init first.

    ROCKETNET_STATUS_NOT_INITIALIZED = -2,

    /// Term, or init with a new allocator, refused. The library still holds
    /// allocations. Destroy every client and server, then retry.

    ROCKETNET_STATUS_LIVE_ALLOCATIONS = -3,

    /// Init refused: the platform's socket layer did not start. The library
    /// stays uninitialized. Correct the platform setup before retrying.

    ROCKETNET_STATUS_PLATFORM_INIT_FAILED = -4,

    /// The crypto library failed. Init returns it when the library did not
    /// start, and the library stays uninitialized. The connect token makers
    /// return it when a token could not be sealed; nothing is created. The
    /// key generators return it when the crypto library did not start.
    /// rocketnet_server_create returns it when the server's key could not be
    /// made; nothing is created. Retrying will not help unless the cause is corrected. An unavailable OS
    /// random source is not a status: the crypto library aborts the process,
    /// after one error line once rocketnet_init has run (no line in a
    /// ROCKETNET_USE_SYSTEM_SODIUM build).

    ROCKETNET_STATUS_CRYPTO_INIT_FAILED = -5,

    /// An argument, or a combination of arguments, is NULL, out of range, or
    /// inconsistent with another. Nothing changed. Correct the argument.

    ROCKETNET_STATUS_INVALID_ARGUMENT = -6,

    /// Create refused: an environment override did not parse. The log names
    /// the variable. Correct or unset it.

    ROCKETNET_STATUS_CONFIG_ENV_INVALID = -7,

    /// Create refused: a config field, from the struct or the environment, is
    /// out of its supported range or inconsistent with another field. The log
    /// names the field and the rule it broke. Correct the value.

    ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE = -8,

    // -9 is unassigned: no call returns it, and the codes after it keep
    // their values.

    /// Start refused. The server config's server_key is all zeros. Set it,
    /// or set ROCKETNET_SERVER_SERVER_KEY.

    ROCKETNET_STATUS_MISSING_KEYS = -10,

    /// The protocol id is 0. Server start refuses a server config with
    /// protocol_id 0. Set the title's nonzero protocol id.

    ROCKETNET_STATUS_INVALID_PROTOCOL_ID = -11,

    /// Start or rocketnet_create_connect_token refused. A production build
    /// (ROCKETNET_DEV=0) was given the published development server key, in
    /// the server config's server_key or a token config's server_key. Supply
    /// a production server key.

    ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION = -12,

    /// An address string did not parse or cannot be used. Pass "a.b.c.d:port"
    /// for IPv4 or "[v6]:port" for IPv6, within
    /// ROCKETNET_MAX_ADDRESS_STRING_BYTES. A string with no port parses, as
    /// port 0.

    ROCKETNET_STATUS_INVALID_ADDRESS = -13,

    /// Create refused: the transport candidate list did not parse. The list
    /// is refused only for an unknown name, an empty element, or "auto"
    /// inside a list. A list whose every name is skipped for this endpoint
    /// on this platform falls back to auto with a warning. The log names
    /// the problem, and an unknown name is logged with the valid names.

    ROCKETNET_STATUS_INVALID_TRANSPORT_LIST = -14,

    /// The connect token fails the client's pre-send checks. It did not parse,
    /// or is not for this protocol. Obtain a new token from the backend.

    ROCKETNET_STATUS_INVALID_CONNECT_TOKEN = -15,

    /// The connect token expired before the first packet was sent. Obtain a
    /// fresh token before connecting.

    ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED = -16,

    /// Start refused: the server address has port 0, an ephemeral port, and no
    /// listed transport can report the port it was granted. Give the server a
    /// real port, or list a transport that can.

    ROCKETNET_STATUS_TRANSPORT_PORT_ZERO_UNSUPPORTED = -17,

    /// No transport found: every transport this server or client was allowed
    /// to try failed to start, including any over the
    /// ROCKETNET_CLIENT_MEMORY_BUDGET_BYTES or
    /// ROCKETNET_SERVER_MEMORY_BUDGET_BYTES budget. A client returns this
    /// whatever the reasons. A server start returns it when the transports it
    /// opened failed for different reasons, or when none was opened; when
    /// every open failed for one reason, the status names it instead
    /// (TRANSPORT_FAMILIES_UNSUPPORTED, TRANSPORT_NOT_BUILT, INVALID_ADDRESS),
    /// a transport skipped for the budget not counting as an open. A server
    /// start that opened nothing because the port-zero rule refused returns
    /// TRANSPORT_PORT_ZERO_UNSUPPORTED, and one where at least one transport
    /// was refused its bind and every other refusal was the xdp transport's
    /// returns TRANSPORT_BIND_REFUSED. Set the log level to
    /// ROCKETNET_LOG_LEVEL_WARN to read why each one failed.

    ROCKETNET_STATUS_NO_TRANSPORT_FOUND = -18,

    /// An allocation the operation needs failed. Nothing it allocated stays
    /// live, except a server start's transport whose worker had not exited a
    /// second after the stop: the server holds it, reports not stopped, and
    /// frees it at the next start or destroy once the worker has exited
    /// (rocketnet_server_start). Free memory or lower the config's sizes,
    /// then retry.

    ROCKETNET_STATUS_OUT_OF_MEMORY = -19,

    /// Connect or start refused: the platform refused a mutex. Retry after
    /// freeing system resources.

    ROCKETNET_STATUS_MUTEX_CREATE_FAILED = -20,

    /// Connect refused: the platform refused a thread. Retry after freeing
    /// system resources. Server start reports a transport that cannot start
    /// its thread as ROCKETNET_STATUS_NO_TRANSPORT_FOUND.

    ROCKETNET_STATUS_THREAD_CREATE_FAILED = -21,

    // -22 is reserved: no call returns it, and the codes after it keep
    // their values.

    /// Connect refused: an attempt is active, or an earlier attempt's worker
    /// still owns its storage. Call rocketnet_client_disconnect, then connect
    /// again once rocketnet_client_disconnected returns true.

    ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED = -23,

    /// Start refused, nothing changed. The server is running, or a stop has
    /// not finished. Call rocketnet_server_stop, then start again once
    /// rocketnet_server_stopped returns true.

    ROCKETNET_STATUS_SERVER_NOT_STOPPED = -24,

    /// A destination id has the reserved ROCKETNET_FLOW_ID_BIT set. No call
    /// returns it: rocketnet_server_start_message returns NULL and logs this
    /// name. Use a client index.

    ROCKETNET_STATUS_FLOW_ID_RESERVED = -25,

    /// Start refused: every transport that opened cannot serve both named
    /// address families on this machine. Serve one family, or list a
    /// transport that serves both.

    ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED = -26,

    /// A config's config_bytes is 0 or too small. Fill the config with its
    /// default_config call first.

    ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED = -27,

    /// A transport the candidate list names is compiled out of this build:
    /// the xdp server transport in a Linux build configured with
    /// ROCKETNET_XDP=OFF, or without a clang that has the BPF target, libbpf
    /// or libxdp. List a transport this build has, or rebuild with it.

    ROCKETNET_STATUS_TRANSPORT_NOT_BUILT = -28,

    /// Create refused. A production build (ROCKETNET_DEV=0) was given the
    /// published test packet filter. Set your own packet_filter.

    ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION = -29,

    /// Connect refused. A production build (ROCKETNET_DEV=0) was given a
    /// connect token sealed under the published development server key. Use a
    /// token from the production backend.

    ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION = -30,

    /// Connect refused. The connect token names a server address with port 0,
    /// where no server can be reached. Mint the token with the server's bound
    /// port.

    ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO = -31,

    /// Create refused. The transport list is the loopback pin and the config's
    /// loopback_hub is NULL. Create a hub with rocketnet_loopback_hub_create
    /// and set loopback_hub in the server and client configs.

    ROCKETNET_STATUS_LOOPBACK_HUB_MISSING = -32,

    /// The loopback hub was made by another build of the library: its magic,
    /// version or layout differ from this library's. Create and use the hub
    /// with copies of the library from one build.

    ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH = -33,

    /// rocketnet_loopback_hub_destroy refused, the hub kept: a server or client
    /// endpoint is still registered with it. Destroy every server and client
    /// that uses the hub, then destroy the hub.

    ROCKETNET_STATUS_LOOPBACK_HUB_IN_USE = -34,

    /// Start refused: the platform refused the transport's bind. Another
    /// socket holds the address and port, or the address is not one this host
    /// can bind. Free the port or choose another, or set a local address of
    /// this host.

    ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED = -35,

    /// Create refused: the config's link MTU list has no entry, or more than
    /// ROCKETNET_MAX_LINK_MTUS. Set num_link_mtus from 1 to
    /// ROCKETNET_MAX_LINK_MTUS; the default is the one entry 1500.

    ROCKETNET_STATUS_LINK_MTUS_EMPTY = -36,

    /// Create refused: an entry of the link MTU list is not below the one
    /// before it. List the link MTUs largest first, each one once.

    ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING = -37,

    /// Create refused: an entry of the link MTU list is above 1500, the
    /// largest link MTU.

    ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE = -38,

    /// Create refused: the smallest entry of the link MTU list is below 546,
    /// the smallest IPv4 link that carries the connection request.

    ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL = -39,

    /// Create refused: at the packet size of the smallest entry of the link
    /// MTU list, one max_message_bytes message needs more fragments than
    /// reliable_messages_in_flight holds. Raise reliable_messages_in_flight
    /// (and packets_in_flight with it), lower max_message_bytes, or drop the
    /// smallest entry.

    ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES = -40
};

/// The process-wide log levels, least to most verbose. A log callback may
/// receive an integer outside these named levels.

#if defined( __cplusplus ) && __cplusplus >= 201103L
    #if defined( __clang__ )
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wc++98-compat"
    #endif // #if defined( __clang__ )
enum rocketnet_log_level_t : int
#else // #if defined( __cplusplus ) && __cplusplus >= 201103L
enum rocketnet_log_level_t
#endif // #if defined( __cplusplus ) && __cplusplus >= 201103L
{
    /// As the maximum level, only lines logged at NONE are emitted. Quiet mode
    /// suppresses every line.

    ROCKETNET_LOG_LEVEL_NONE = 0,

    /// Errors, the least verbose emitted level.

    ROCKETNET_LOG_LEVEL_ERROR = 1,

    /// Warnings.

    ROCKETNET_LOG_LEVEL_WARN = 2,

    /// Information.

    ROCKETNET_LOG_LEVEL_INFO = 3,

    /// Debugging.

    ROCKETNET_LOG_LEVEL_DEBUG = 4,

    /// The most verbose level.

    ROCKETNET_LOG_LEVEL_SPAM = 5
};
#if defined( __cplusplus ) && __cplusplus >= 201103L && defined( __clang__ )
    #pragma clang diagnostic pop
#endif // #if defined( __cplusplus ) && __cplusplus >= 201103L && defined( __clang__ )

/// The address family of an endpoint.

enum rocketnet_address_type_t
{
    /// No address family.

    ROCKETNET_ADDRESS_NONE = 0,

    /// IPv4.

    ROCKETNET_ADDRESS_IPV4 = 1,

    /// IPv6.

    ROCKETNET_ADDRESS_IPV6 = 2
};

/// A send's delivery, ordering, and acknowledgement behavior.
/// Ordered and sequenced types require the send's channel below num_channels.
/// Other types accept any channel value, ignore it and use channel 0.

#if defined( __cplusplus ) && __cplusplus >= 201103L
    #if defined( __clang__ )
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wc++98-compat"
    #endif // #if defined( __clang__ )
enum rocketnet_reliability_t : int
#else // #if defined( __cplusplus ) && __cplusplus >= 201103L
enum rocketnet_reliability_t
#endif // #if defined( __cplusplus ) && __cplusplus >= 201103L
{
    /// Sent once without a delivery guarantee, order, or receipt.
    /// Delivered at most once; a lost packet loses the message.

    ROCKETNET_RELIABILITY_UNRELIABLE = 0,

    /// Sent once without a delivery guarantee. The receiver delivers only
    /// newer messages on the channel and drops older messages.

    ROCKETNET_RELIABILITY_UNRELIABLE_SEQUENCED = 1,

    /// Resent until acknowledged.
    /// Delivered once without channel ordering.

    ROCKETNET_RELIABILITY_RELIABLE = 2,

    /// Resent until acknowledged.
    /// Delivered once in channel order.
    /// The receiver holds later messages until earlier ones arrive.

    ROCKETNET_RELIABILITY_RELIABLE_ORDERED = 3,

    /// Resent until acknowledged. The receiver delivers only the
    /// newest message on the channel and can drop a stale one.

    ROCKETNET_RELIABILITY_RELIABLE_SEQUENCED = 4,

    /// As UNRELIABLE, with a receipt. ACKED or LOSS.

    ROCKETNET_RELIABILITY_UNRELIABLE_WITH_ACK_RECEIPT = 5,

    /// As RELIABLE, with an ACKED receipt.

    ROCKETNET_RELIABILITY_RELIABLE_WITH_ACK_RECEIPT = 6,

    /// As RELIABLE_ORDERED, with an ACKED receipt.

    ROCKETNET_RELIABILITY_RELIABLE_ORDERED_WITH_ACK_RECEIPT = 7
};
#if defined( __cplusplus ) && __cplusplus >= 201103L && defined( __clang__ )
    #pragma clang diagnostic pop
#endif // #if defined( __cplusplus ) && __cplusplus >= 201103L && defined( __clang__ )

/// A receipt's outcome, the status field of struct rocketnet_receipt_t.
/// LOSS is negative, like every failure.

enum rocketnet_receipt_status_t
{
    /// The message was not acknowledged, and it is not resent.

    ROCKETNET_RECEIPT_STATUS_LOSS = -1,

    /// A zero-filled receipt. No outcome has been written.

    ROCKETNET_RECEIPT_STATUS_NONE = 0,

    /// The connection layer acknowledged the send that carried the message.
    /// The receiver's message layer may still have dropped the message
    /// (counted by the SDK-internal counter MESSAGE_UNRELIABLE_DELIVERY_FULL
    /// or the sequenced drop counters, which no call in this header reads),
    /// and its application may not have read it.

    ROCKETNET_RECEIPT_STATUS_ACKED = 1
};

/// Why a server slot's connection ended, returned by
/// rocketnet_server_disconnect_reason. Ended connections have negative reasons.
/// Clients use rocketnet_client_state instead.

enum rocketnet_disconnect_reason_t
{
    /// No connection has ended, or the connection is up.

    ROCKETNET_DISCONNECT_REASON_NONE = 0,

    /// The two ends' configs differ in a field that must match on both ends.

    ROCKETNET_DISCONNECT_REASON_CONFIG_MISMATCH = -1,

    /// The client sent what the protocol forbids, data for the connection
    /// failed authentication 2^36 times (the AEAD integrity limit), or the
    /// server found its own state for the client inconsistent, a fault
    /// nothing the client sends can cause.

    ROCKETNET_DISCONNECT_REASON_PROTOCOL_VIOLATION = -2,

    /// A reliable message went unacknowledged past reliable_message_timeout_ms
    /// (only when the game set it nonzero; the default 0 never ends this way).

    ROCKETNET_DISCONNECT_REASON_RELIABLE_TIMED_OUT = -3,

    /// The connection's receive-side message memory broke its invariant (a
    /// delivery table full). A send never ends a connection.

    ROCKETNET_DISCONNECT_REASON_MESSAGE_MEMORY_EXHAUSTED = -4,

    /// The server disconnected the client. A server that stops or is
    /// destroyed ends its clients the same way, but its own slots then read
    /// NONE (see rocketnet_server_disconnect_reason); the client state reads
    /// SERVER_DISCONNECTED.

    ROCKETNET_DISCONNECT_REASON_SERVER_DISCONNECTED = -5,

    /// A message from this client was still in the receive queue at update.
    /// See rocketnet_server_update.

    ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED = -6,

    /// Nothing arrived from the client within its connection timeout.

    ROCKETNET_DISCONNECT_REASON_TIMED_OUT = -7,

    /// The client disconnected. See rocketnet_client_disconnect.

    ROCKETNET_DISCONNECT_REASON_CLIENT_DISCONNECTED = -8
};

/// rocketnet_client_state returns one of these values.
/// A connect attempt moves from DISCONNECTED through the handshake states to
/// CONNECTED. Negative values describe how an attempt or connection ended.

enum rocketnet_client_state_t
{
    /// The path does not carry the smallest packet size of the client's link
    /// MTU list, the size the connection started at: after connect, probes
    /// at that size went unanswered while smaller probes came back. Only a
    /// client whose list gives more than one packet size probes. See
    /// rocketnet_client_config_t link_mtus.

    ROCKETNET_CLIENT_STATE_MTU_PROBE_FAILED = -14,

    /// A message was still in the receive queue at update. See
    /// rocketnet_client_update.

    ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED = -13,

    /// The connection's receive-side message memory broke its invariant (a
    /// delivery table full). A send never ends a connection.

    ROCKETNET_CLIENT_STATE_MESSAGE_MEMORY_EXHAUSTED = -12,

    /// The two ends' configs differ in a field that must match on both ends.

    ROCKETNET_CLIENT_STATE_CONFIG_MISMATCH = -11,

    /// The server sent what the protocol forbids, or the connection reached
    /// its integrity limit of received data that failed authentication.

    ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION = -10,

    /// A reliable message went unacknowledged past reliable_message_timeout_ms
    /// (only when the game set it nonzero; the default 0 never ends this way).

    ROCKETNET_CLIENT_STATE_RELIABLE_TIMED_OUT = -9,

    /// The server disconnected the client, stopped, or was destroyed.

    ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED = -8,

    /// The connect token expired before the server accepted the client.

    ROCKETNET_CLIENT_STATE_CONNECT_TOKEN_EXPIRED = -7,

    /// The connect token was refused before the first packet was sent.

    ROCKETNET_CLIENT_STATE_INVALID_CONNECT_TOKEN = -6,

    /// A connection heard nothing from the server for the token's timeout.

    ROCKETNET_CLIENT_STATE_CONNECTION_TIMED_OUT = -5,

    /// The server did not answer the third handshake leg in time.

    ROCKETNET_CLIENT_STATE_CONNECTION_RESPONSE_TIMED_OUT = -4,

    /// The server did not answer the connection request in time.

    ROCKETNET_CLIENT_STATE_CONNECTION_REQUEST_TIMED_OUT = -3,

    /// The server did not answer the cookie request in time.

    ROCKETNET_CLIENT_STATE_COOKIE_REQUEST_TIMED_OUT = -2,

    /// The server refused the client.

    ROCKETNET_CLIENT_STATE_CONNECTION_DENIED = -1,

    /// After create, and after rocketnet_client_disconnect.

    ROCKETNET_CLIENT_STATE_DISCONNECTED = 0,

    /// Handshake, first leg.

    ROCKETNET_CLIENT_STATE_REQUESTING_COOKIE = 1,

    /// Handshake, second leg.

    ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_REQUEST = 2,

    /// Handshake, third leg.

    ROCKETNET_CLIENT_STATE_SENDING_CONNECTION_RESPONSE = 3,

    /// Connected. Messages flow both ways.

    ROCKETNET_CLIENT_STATE_CONNECTED = 4
};

// Counter names in this header written in capitals, such as
// MESSAGE_NOT_RECEIVED or SEND_RESERVE_REFUSED, are the SDK's internal
// counters, the registry of the standard's error handling section. No call
// in this header reads them: an application sees their effect through the
// stats structs below, the client state and the disconnect reason.

/// Cumulative counts for one connection, reset on reconnect or slot reuse.
/// Both sides count outgoing traffic, with or without ACK confirmation.

struct rocketnet_ack_stats_t
{
    /// Reliable messages resent, counted the same way as messages_resent
    /// in the client and server stats.

    uint64_t messages_resent;

    /// Datagrams sent solely to acknowledge receipt.

    uint64_t standalone_acks_sent;

    /// Bytes of ACK blocks sent both alone and with other data. The
    /// protocol counts both ACK totals when it seals each datagram,
    /// before simulated loss or duplication.

    uint64_t ack_block_bytes_sent;
};

/// rocketnet_client_stats fills this struct.
/// Packet, byte, payload, resend, duplicate, receipt and budget counts are
/// the connection that is held. They start at 0 when that connection starts,
/// including a reconnect to the same or a different server, and they read 0
/// when no connection is held. Disconnect clears the held connection, so
/// they read 0 while the old connection is still finishing.
/// messages_dropped_not_connected stays on the
/// client handle. Byte counts include the IP and UDP headers of the
/// connection's address family. Rates cover the trailing second.
/// Connection measurements are 0 without a connection.

struct rocketnet_client_stats_t
{
    /// UDP datagrams sent, handshake included.

    uint64_t packets_sent;

    /// UDP datagrams received, handshake included.

    uint64_t packets_received;

    /// Bytes sent.

    uint64_t bytes_sent;

    /// Bytes received.

    uint64_t bytes_received;

    /// Packets from the server that opened and carried messages.

    uint64_t payloads_received;

    /// Reliable messages resent.

    uint64_t messages_resent;

    /// Reliable messages received a second time and dropped.

    uint64_t messages_duplicated;

    /// Sends with a receipt that the server acknowledged.

    uint64_t receipts_acked;

    /// Sends with a receipt that were lost.

    uint64_t receipts_lost;

    /// Outcomes dropped oldest first because the receipt queue was full.

    uint64_t receipts_dropped;

    /// Unreliable messages dropped because the send budget was spent.

    uint64_t messages_dropped_over_budget;

    /// Sends dropped because the connection was not CONNECTED.

    uint64_t messages_dropped_not_connected;

    /// Process-wide. API misuses since the process started. Reading it with
    /// a NULL client or server counts that call as one more misuse, so poll
    /// it through a live object.

    uint64_t api_misuses;

    /// Process-wide. Thread priority and timer period calls the operating
    /// system refused since the process started.

    uint64_t thread_priority_refusals;

#if ROCKETNET_FIXED_POINT
    /// Round-trip time, rocketnet_time_t (Q32.32 seconds).

    rocketnet_time_t rtt;

    /// Round-trip jitter, rocketnet_time_t (Q32.32 seconds).
    /// Mean excess of retained positive first-ACK RTT samples over their
    /// minimum. Zero without positive samples; samples do not expire with time.

    rocketnet_time_t jitter;

    /// Outbound session packets not yet acknowledged, as a percentage of
    /// eligible retained sends, rocketnet_fixed_t (Q48.16). Excludes the newest
    /// half-window of sequences; zero without eligible sends. Delayed or lost
    /// ACKs affect this estimate. The window advances with sent sequences, not
    /// elapsed time.

    rocketnet_fixed_t packet_loss_percent_q16;

    /// Packets per second sent, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t packets_sent_per_second_q16;

    /// Packets per second received, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t packets_received_per_second_q16;

    /// Kilobits per second sent, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_sent_kbps_q16;

    /// Kilobits per second received, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_received_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
    /// Round-trip time in milliseconds.

    double rtt_ms;

    /// Round-trip jitter in milliseconds.
    /// Mean excess of retained positive first-ACK RTT samples over their
    /// minimum. Zero without positive samples; samples do not expire with time.

    double jitter_ms;

    /// Outbound session packets not yet acknowledged, as a percentage of
    /// eligible retained sends. Excludes the newest half-window of sequences;
    /// zero without eligible sends. Delayed or lost ACKs affect this estimate.
    /// The window advances with sent sequences, not elapsed time.

    double packet_loss_percent;

    /// Packets per second sent.

    double packets_sent_per_second;

    /// Packets per second received.

    double packets_received_per_second;

    /// Kilobits per second sent.

    double bandwidth_sent_kbps;

    /// Kilobits per second received.

    double bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
};

/// rocketnet_server_stats fills this struct for all clients.
/// Per-server counts start at 0 on create and accumulate across starts and stops.
/// Byte counts are as in rocketnet_client_stats_t.
/// Rates cover the whole server over the trailing second.
/// Rates are 0 while the server is stopped.

struct rocketnet_server_stats_t
{
    /// UDP datagrams sent.

    uint64_t packets_sent;

    /// UDP datagrams received.

    uint64_t packets_received;

    /// Bytes sent.

    uint64_t bytes_sent;

    /// Bytes received.

    uint64_t bytes_received;

    /// Clients that completed the handshake.

    uint64_t connections_accepted;

    /// Connection requests refused because every client slot was taken. A
    /// client that retries counts once per request. Since v1.1.2 it also
    /// counts a connection response ignored, not denied, because the only free
    /// slots were freed in that same update; that client's resend connects in
    /// the next update.

    uint64_t connections_denied_full;

    /// Connection requests dropped by the per-update handshake budget. A
    /// client that retries counts once per request.

    uint64_t handshakes_dropped_over_budget;

    /// Packets from clients that opened and carried messages.

    uint64_t payloads_received;

    /// Reliable messages resent.

    uint64_t messages_resent;

    /// Reliable messages received a second time and dropped.

    uint64_t messages_duplicated;

    /// Sends with a receipt that a client acknowledged.

    uint64_t receipts_acked;

    /// Sends with a receipt that were lost.

    uint64_t receipts_lost;

    /// Outcomes dropped oldest first because a client's receipt queue was
    /// full.

    uint64_t receipts_dropped;

    /// Unreliable messages dropped because a client's send budget was spent.

    uint64_t messages_dropped_over_budget;

    /// Sends dropped because the connection was not CONNECTED.

    uint64_t messages_dropped_not_connected;

    /// Process-wide. API misuses since the process started. Reading it with
    /// a NULL client or server counts that call as one more misuse, so poll
    /// it through a live object.

    uint64_t api_misuses;

    /// Process-wide. Thread priority and timer period calls the operating
    /// system refused since the process started.

    uint64_t thread_priority_refusals;

#if ROCKETNET_FIXED_POINT
    /// Packets per second sent, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t packets_sent_per_second_q16;

    /// Packets per second received, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t packets_received_per_second_q16;

    /// Kilobits per second sent, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_sent_kbps_q16;

    /// Kilobits per second received, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_received_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
    /// Packets per second sent.

    double packets_sent_per_second;

    /// Packets per second received.

    double packets_received_per_second;

    /// Kilobits per second sent.

    double bandwidth_sent_kbps;

    /// Kilobits per second received.

    double bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
};

/// rocketnet_server_client_stats fills this struct for one client slot.
/// Values cover the current connection; a new connection resets them to 0.
/// Byte counts, rtt, jitter and loss are as in rocketnet_client_stats_t.
/// Rates cover the trailing second.

struct rocketnet_server_client_stats_t
{
    /// UDP datagrams sent to this client.

    uint64_t packets_sent;

    /// UDP datagrams received from this client.

    uint64_t packets_received;

    /// Bytes sent to this client.

    uint64_t bytes_sent;

    /// Bytes received from this client.

    uint64_t bytes_received;

#if ROCKETNET_FIXED_POINT
    /// Round-trip time, the smallest recent sample, rocketnet_time_t (Q32.32 seconds).

    rocketnet_time_t rtt;

    /// Round-trip jitter, rocketnet_time_t (Q32.32 seconds).

    rocketnet_time_t jitter;

    /// The loss estimate, as a percentage, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t packet_loss_percent_q16;

    /// Kilobits per second sent to this client, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_sent_kbps_q16;

    /// Kilobits per second received from this client, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_received_kbps_q16;

    /// Kilobits per second of sent packets this client acknowledged, rocketnet_fixed_t (Q48.16).

    rocketnet_fixed_t bandwidth_acked_kbps_q16;
#else // #if ROCKETNET_FIXED_POINT
    /// Round-trip time in milliseconds, the smallest recent sample.

    double rtt_ms;

    /// Round-trip jitter in milliseconds.

    double jitter_ms;

    /// The loss estimate, as a percentage.

    double packet_loss_percent;

    /// Kilobits per second sent to this client.

    double bandwidth_sent_kbps;

    /// Kilobits per second received from this client.

    double bandwidth_received_kbps;

    /// Kilobits per second of sent packets this client acknowledged.

    double bandwidth_acked_kbps;
#endif // #if ROCKETNET_FIXED_POINT
};

/// Network conditions of one connection, for the game's own policy
/// (rocketnet_client_conditions, rocketnet_server_client_conditions). The
/// library refuses and reports; it does not end a heard connection for these.
/// Fields are only ever appended: pass sizeof your struct, and the library
/// fills the fields that fit and zeroes any it does not know.

struct rocketnet_conditions_t
{
#if ROCKETNET_FIXED_POINT
    /// Time since the remote endpoint was last heard from, rocketnet_time_t (Q32.32
    /// seconds); -ROCKETNET_TIME_ONE (-1 second) when it has not been heard from.

    rocketnet_time_t since_heard;

    /// Time since a reliable message was last acknowledged, counted from
    /// the oldest waiting message's first send when that is later, rocketnet_time_t
    /// (Q32.32 seconds); -ROCKETNET_TIME_ONE (-1 second) when no reliable
    /// message is waiting for its acknowledgement.

    rocketnet_time_t since_progress;
#else // #if ROCKETNET_FIXED_POINT
    /// Seconds since the remote endpoint was last heard from; -1 when it has
    /// not been heard from.

    double seconds_since_heard;

    /// Seconds since a reliable message was last acknowledged, counted from
    /// the oldest waiting message's first send when that is later; -1 when
    /// no reliable message is waiting for its acknowledgement.

    double seconds_since_progress;
#endif // #if ROCKETNET_FIXED_POINT

    /// Reliable message pieces (a fragmented message counts once per piece)
    /// from the oldest unacknowledged to the newest numbered, acknowledged
    /// ones above the oldest included; at most the window. A message is
    /// numbered when its first piece is planned for sending, and all its
    /// pieces are numbered then, so pieces not yet sent are counted; messages
    /// queued but not yet numbered are not.

    uint64_t reliable_in_flight;

    /// Starts refused on this connection because its send memory was full.

    uint64_t send_refused;

    /// Unreliable messages finished on this connection and then dropped by its
    /// own send budget before the wire. Finish returned a serial for each. A
    /// pass's drops are all counted once its send has returned.

    uint64_t unreliable_over_budget;

    /// Client only, 0 on the server. The sequence of the newest packet from the
    /// server. The server numbers what it sends from 1, one number a packet, so
    /// two readings and packets_received between them are what the path lost.

    uint64_t newest_received;
};

/// Every public enum has the same size as int.

#if defined( __cplusplus ) && __cplusplus >= 201103L
    #if defined( __clang__ )
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wunknown-warning-option"
        #pragma clang diagnostic ignored "-Wc++98-compat"
    #endif // #if defined( __clang__ )
static_assert( sizeof( enum rocketnet_status_t ) == sizeof( int ) && sizeof( enum rocketnet_log_level_t ) == sizeof( int ) &&
                   sizeof( enum rocketnet_reliability_t ) == sizeof( int ) && sizeof( enum rocketnet_receipt_status_t ) == sizeof( int ) &&
                   sizeof( enum rocketnet_disconnect_reason_t ) == sizeof( int ) && sizeof( enum rocketnet_client_state_t ) == sizeof( int ),
               "RocketNet's public enums are the size of int: build without -fshort-enums" );
    #if defined( __clang__ )
        #pragma clang diagnostic pop
    #endif // #if defined( __clang__ )
#elif defined( __STDC_VERSION__ ) && __STDC_VERSION__ >= 201112L
    #if defined( __clang__ )
        #pragma clang diagnostic push
        #pragma clang diagnostic ignored "-Wunknown-warning-option"
        #pragma clang diagnostic ignored "-Wpre-c11-compat"
    #endif // #if defined( __clang__ )
_Static_assert( sizeof( enum rocketnet_status_t ) == sizeof( int ) && sizeof( enum rocketnet_log_level_t ) == sizeof( int ) &&
                    sizeof( enum rocketnet_reliability_t ) == sizeof( int ) && sizeof( enum rocketnet_receipt_status_t ) == sizeof( int ) &&
                    sizeof( enum rocketnet_disconnect_reason_t ) == sizeof( int ) && sizeof( enum rocketnet_client_state_t ) == sizeof( int ),
                "RocketNet's public enums are the size of int: build without -fshort-enums" );
    #if defined( __clang__ )
        #pragma clang diagnostic pop
    #endif // #if defined( __clang__ )
#endif // #if defined( __cplusplus ) && __cplusplus >= 201103L

/// An opaque client. rocketnet_client_create makes one and
/// rocketnet_client_destroy frees it. Use each client from one thread at a
/// time.
struct rocketnet_client_t;
/// An opaque server. rocketnet_server_create makes one and
/// rocketnet_server_destroy frees it.
///
/// By default, make every call on a server from one thread. Every server
/// call works that way and the rest of this comment is not needed. In either
/// use a message is finished or aborted before the next
/// rocketnet_server_update or rocketnet_server_send_packets: one still open
/// there is cancelled and counted as API misuse, and its finish asserts in a
/// debug build and returns 0 in a release build.
///
/// A server may also be sent to from several threads at once. Then one
/// thread at a time, the main thread, makes the server's calls, and between
/// one main thread call and the next the game threads may make three calls:
/// rocketnet_server_start_message, rocketnet_server_finish_client_message
/// and rocketnet_server_abort_client_message. The main thread may make them
/// too. Every other server call is a main thread call. A thread here is an
/// operating system thread. The rules:
///
/// - The game threads have returned from their calls before the main thread
///   makes its next call, and the main thread has returned from its call
///   before a game thread calls again. Join the game threads' work, or pass
///   a barrier, in both directions.
/// - Between one main thread call and the next, every one of the three calls
///   for one client index comes from one thread, so a message is finished or
///   aborted by the thread that started it. (rocketnet_server_finish_message
///   and rocketnet_server_abort_message, the calls of a server used one
///   thread at a time, may come from another thread: once the check has
///   begun they always count as a main thread call.) Different clients may
///   be sent to from different threads at the same time. The thread that
///   sends to a
///   client may change after a main thread call that is checked (below);
///   messages two threads write to one client between two
///   rocketnet_server_send_packets calls may then leave in either order.
///
/// The check. It begins at the server's first
/// rocketnet_server_finish_client_message,
/// rocketnet_server_abort_client_message or rocketnet_server_update_receive:
/// a server that never makes those calls is used one thread at a time, as
/// ever, its threads may send to one client in turn, and nothing is checked,
/// refused or counted. From that call on, in every build, the three calls,
/// rocketnet_server_update_client and the main thread calls that change
/// the server (update, the split update's receive and finish, send_packets,
/// receive_messages, receipts, a client's send rate, ACK confirmation,
/// the disconnects, stop and rocketnet_server_stopped, whose poll takes
/// a stop step) are checked,
/// and between rocketnet_server_update_receive and
/// rocketnet_server_update_finish only rocketnet_server_update_client and
/// the update calls may run (see rocketnet_server_update_receive). One that
/// breaks a rule is refused: it does nothing, it is counted
/// (MAIN_THREAD_CALL_OVERLAP for a main thread call and another call at
/// once, CLIENT_SEND_TWO_THREADS for a second thread on one client), and it
/// asserts in a debug build. A refused start returns NULL and a refused
/// finish 0; a refused abort leaves its message for the next update to
/// cancel; a refused main thread call returns as if it had found nothing to
/// do (rocketnet_server_set_send_kbps returns
/// ROCKETNET_STATUS_INVALID_ARGUMENT), a refused stop leaves the server
/// running, and a refused rocketnet_server_stopped returns false. The calls
/// that only
/// read the server are main thread calls too and are not checked: one made
/// while game threads send is not refused, counted or safe. Nor is
/// rocketnet_server_destroy: join the game threads before it.
struct rocketnet_server_t;
/// An opaque loopback hub. rocketnet_loopback_hub_create makes one and
/// rocketnet_loopback_hub_destroy frees it. Servers and clients on the
/// loopback transport name it in their config and share it from any thread.
struct rocketnet_loopback_hub_t;

/// Lifecycle and logging

/// Returns the version this library was built with. Compare it with
/// ROCKETNET_VERSION to detect a header and library mismatch.
/// This function works before init.
///
/// @return The library's ROCKETNET_VERSION value.

ROCKETNET_EXPORT uint32_t rocketnet_version( void );

/// Initializes the library, platform and crypto state. Call before creating
/// clients or servers. Do not race this call with term.
///
/// All allocations go through this allocator, except the memory the operating
/// system must own: AF_XDP UMEM (page-aligned and registered with the kernel),
/// io_uring rings (mapped by the kernel and liburing) and thread stacks
/// (created at the platform's default size). The RIO registered region comes
/// from this allocator: RIO registration takes committed memory at the
/// allocator's ROCKETNET_ALLOCATION_ALIGNMENT (64-byte) alignment and locks
/// the pages it spans, so it needs no page alignment of its own.
/// NULL for both selects the system allocator. Passing only one
/// returns ROCKETNET_STATUS_INVALID_ARGUMENT. Both must be thread-safe.
/// malloc_function returns memory aligned for any fundamental type, or NULL.
/// The library aligns its blocks to ROCKETNET_ALLOCATION_ALIGNMENT itself, so
/// each request is larger than the bytes it uses. free_function receives the
/// pointer malloc_function returned.
///
/// Init allocates nothing, and its context is not used. Each create call
/// (client, server and loopback hub) passes its own context to the
/// allocator calls rocketnet makes for that object.
///
/// Returns ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT,
/// ROCKETNET_STATUS_ALREADY_INITIALIZED,
/// ROCKETNET_STATUS_LIVE_ALLOCATIONS only when another thread calls into the
/// library while init installs a different allocator,
/// ROCKETNET_STATUS_PLATFORM_INIT_FAILED, or
/// ROCKETNET_STATUS_CRYPTO_INIT_FAILED when sodium_init cannot take its own
/// lock. Init installs a sodium misuse handler that logs one error line
/// before sodium aborts the process; sodium aborts when the OS random source
/// is unavailable (its first read is inside init). A
/// ROCKETNET_USE_SYSTEM_SODIUM build installs no handler and logs no line.
///
/// ROCKETNET_LOG_LEVEL sets the maximum level before init logs. Values are
/// 0 .. 5, from ROCKETNET_LOG_LEVEL_NONE to ROCKETNET_LOG_LEVEL_SPAM. Other
/// values are ignored with a warning.
///
/// @param context Unused: init allocates nothing. May be NULL.
/// @param malloc_function Allocates bytes, or NULL for the system allocator.
/// @param free_function Frees a pointer malloc_function returned, or NULL for
/// the system allocator.
/// @return ROCKETNET_STATUS_OK, or one of the failures above.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_init( void * context, void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) );

/// Terminates the library after every client and server is destroyed. Do not
/// call while other library calls are running. A refusal logs one error.
///
/// Returns ROCKETNET_STATUS_OK, ROCKETNET_STATUS_NOT_INITIALIZED while not
/// initialized or while initializing or terminating, or
/// ROCKETNET_STATUS_LIVE_ALLOCATIONS while any allocation is still held.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_term( void );

/// Returns a status name without the ROCKETNET_STATUS_ prefix. Returns
/// "UNKNOWN" for other values and never returns NULL. It allocates nothing.
/// It works before init, and its strings last for the process.
///
/// @param status The status to name.
/// @return The status name, or "UNKNOWN". Never NULL.

ROCKETNET_EXPORT const char * rocketnet_status_name( enum rocketnet_status_t status );

/// Receives the condition, function and file for a failed library assert,
/// plus its source line. The strings are borrowed. The callback runs on the
/// thread that fires the assert.

typedef void ( *rocketnet_assert_function_t )( const char * condition, const char * function, const char * file, int line );

/// Installs the callback for failed library asserts. NULL restores the
/// default, which logs and traps. The callback runs only in debug builds with
/// asserts enabled. Install before concurrent library calls because reads are
/// not synchronized.
///
/// @param function The callback for failed asserts, or NULL for the default.

ROCKETNET_EXPORT void rocketnet_assert_function( rocketnet_assert_function_t function );

/// Suppresses all logs when true. When false, logs follow the current level.
/// This process-wide setting does not change the log level. Safe to call from
/// any thread, and before init.
///
/// @param flag true to suppress every log line, false to resume them.

ROCKETNET_EXPORT void rocketnet_quiet( bool flag );

/// Sets the process-wide maximum log level. Values must be from
/// ROCKETNET_LOG_LEVEL_NONE through ROCKETNET_LOG_LEVEL_SPAM. Other values are
/// ignored. The default is ROCKETNET_LOG_LEVEL_INFO. Safe to call from any
/// thread, and before init.
///
/// @param level The most verbose level to emit.

ROCKETNET_EXPORT void rocketnet_log_level( enum rocketnet_log_level_t level );

/// Enables or disables network thread priority changes. Enabled by default.
/// On Windows, init also requests a 1 ms timer period until term. Disable this
/// if the game sets thread priorities itself.
///
/// Set before init to skip the timer request. New threads use the current
/// setting. Running threads keep their existing priority. OS refusal never
/// fails create or init. The thread keeps its default priority. The first
/// refusal of each kind logs one warning. Stats count the refusals. Safe to
/// call from any thread.
///
/// @param enabled true to let the library raise its network threads'
/// priority, false to leave every thread at its default.

ROCKETNET_EXPORT void rocketnet_thread_priority( bool enabled );

/// Returns the log level name, such as "ERROR" or "SPAM". Returns "UNKNOWN"
/// for other values and never returns NULL. The strings last for the process.
/// Use this to format a level like the default log sink.
///
/// @param level The level to name.
/// @return The level name, or "UNKNOWN". Never NULL.

ROCKETNET_EXPORT const char * rocketnet_log_level_name( enum rocketnet_log_level_t level );

/// Receives one formatted log line on the thread that logs it. This may be a
/// network thread, so the callback must be thread-safe. It must not call any
/// rocketnet function. context is the installed pointer. message is
/// NUL-terminated and length excludes the NUL. The message is at most 1023
/// bytes and is valid only until the callback returns.

typedef void ( *rocketnet_log_function_t )( void * context, enum rocketnet_log_level_t level, const char * message, size_t length );

/// Installs the log callback and its context. NULL restores the default sink,
/// which prints to stdout, and clears the context. An in-flight call may still
/// use the old callback, so keep its context valid until that call returns.
/// Safe to call from any thread.
///
/// @param function The callback for every log line, or NULL for the default
/// sink.
/// @param context Passed to every call of function. Ignored when function is
/// NULL.

ROCKETNET_EXPORT void rocketnet_log_function( rocketnet_log_function_t function, void * context );

/// API misuse

/// The stats structs' api_misuses field counts these errors.
///
/// - A required argument is NULL. Both server addresses of
///   rocketnet_create_dev_connect_token and of rocketnet_create_connect_token's
///   config count as one required argument.
/// - A client index or destination id is outside 0 .. max_clients - 1. This
///   includes a destination id with ROCKETNET_FLOW_ID_BIT set.
/// - Create runs before rocketnet_init, or init refuses its allocator: one
///   function NULL, live allocations, or a library already initialized with
///   another allocator.
#if ROCKETNET_FIXED_POINT
/// - Update receives a negative time (every one, not only the first), a time
///   above 2^29 seconds, or a time below the time before it, with or without
///   a connection. The last good time is kept, and the call logs. A negative
///   time or one above 2^29 seconds never moves the clock; later times move it
///   on by the caller's steps.
#else // #if ROCKETNET_FIXED_POINT
/// - Update receives a non-finite time, a negative time (every one, not only
///   the first), a time above 2^52 seconds, or a time below the time before
///   it, with or without a connection. The last good time is kept, and the
///   call logs. A negative time or one above 2^52 seconds never moves the
///   clock; later times move it on by the caller's
///   steps.
#endif // #if ROCKETNET_FIXED_POINT
/// - A started message stays open at update or send_packets. On the server
///   every open message is aborted there. On the client an in-place start is
///   aborted there (an unreliable message of at most
///   ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES that start wrote in place for
///   sending) and a start that took the queue instead stays pending; which
///   path start took is not visible. Finish or abort every start before
///   update or send_packets.
/// - A message is still in the receive queue at update. That connection ends
///   with MESSAGE_NOT_RECEIVED.
/// - Connect runs from a state other than DISCONNECTED or a connection-ended
///   state.
/// - Server start runs while the server is already running.
/// - rocketnet_loopback_hub_destroy is refused: an endpoint is still
///   registered with the hub, or another build of the library made it.
/// - A development network simulator call is given a value outside its range.
///
/// A NULL object or NULL required argument asserts first in a debug build,
/// where the default assert handler logs and traps. In a release build, or
/// past an assert handler that returns, it and an out-of-range client index
/// make the call do nothing and return zero, false, NULL,
/// ROCKETNET_DISCONNECT_REASON_NONE or
/// ROCKETNET_STATUS_INVALID_ARGUMENT.
///
/// Exceptions follow.
/// - rocketnet_client_state returns ROCKETNET_CLIENT_STATE_DISCONNECTED.
/// - rocketnet_client_index returns -1.
/// - Stats for a NULL client or server still fill process-wide fields and
///   zero the rest.
/// - NULL destroy does nothing and is not counted, like free(NULL).
///
/// These errors are not API misuse.
/// - A send with invalid arguments returns NULL or 0 and logs. Examples are a
///   second start while one is pending, bytes_written outside the valid range,
///   or an invalid channel or reliability value.
/// - A send while not CONNECTED (see the start_message calls).
/// - Update or send_packets on a stopped server does nothing.
/// - A setter for a disconnected client or empty server slot returns OK and
///   does nothing. An invalid value returns INVALID_ARGUMENT.

/// Returns monotonic elapsed seconds from an unspecified origin, or 0 before
/// the first rocketnet_init has set up the clock.
///
/// The clock is CLOCK_BOOTTIME on Linux (required: a build whose headers lack
/// it fails), CLOCK_MONOTONIC on macOS and the other POSIX systems, and
/// QueryPerformanceCounter on Windows. On Linux and macOS it runs at the rate
/// the host's time sync (NTP, chrony, timesyncd) sets, the boot-calibrated
/// rate without one, and counts time the machine was suspended or asleep.
/// Windows' counter also counts sleep, standby and hibernate (Microsoft,
/// "Acquiring high-resolution time stamps") but runs at the hardware
/// oscillator's rate, calibrated at boot and not synchronized to any time
/// reference. No clock here follows a wall-clock step.
///
/// A server whose token_epoch_unix_seconds is 0 checks connect tokens against
/// the wall clock read once, at its first update, plus the time elapsed on
/// the clock passed to update since that first update
/// (ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS).
/// Passing this clock keeps that check on the wall clock's rate and
/// across a suspend. What stays the operator's: a wall-clock step after
/// the first update (the server started before time sync set the clock, or
/// the clock was set by hand) is not followed until the server restarts; on
/// Windows the oscillator's rate error accumulates over the server's life
/// (at 50 ppm, the token checks' 30-second margin, the creation skew or a
/// default 30-second token lifetime, is used up in about a week: restart
/// within that); and a game that passes its own clock owns that clock's drift.
///
/// After a suspend the clock jumps forward by the time slept. The update
/// functions take any forward step as elapsed time: it behaves as an outage
/// of that length. A connection whose other end went silent meanwhile times
/// out within one timeout of resume (what had already arrived for this end is
/// still taken first). A connect attempt still requesting a cookie or sending
/// connection requests whose token lifetime has passed ends as expired; from
/// sending the connection response on, the timeout alone ends it (TRANSPORT.md
/// t11 rule 6).

ROCKETNET_EXPORT rocketnet_time_t rocketnet_time( void );

/// Sleeps for at most 2000 seconds. Non-positive durations and NaN return immediately.
///
/// @param seconds Duration in seconds in the selected clock format.

ROCKETNET_EXPORT void rocketnet_sleep( rocketnet_time_t seconds );

/// Loopback hub

/// The loopback transport carries datagrams between a server and its clients
/// in one process through memory, with no socket. Its endpoints find each
/// other through a hub the application creates and names in each config's
/// loopback_hub. The hub holds everything the endpoints share, and nothing is
/// kept in library globals, so a server and its clients built into separate
/// shared objects, each with its own copy of the library, share one hub. The
/// copies must come from one build: every use checks the hub's magic, version
/// and layout, and refuses a hub from another build with
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH.
///
/// Create allocates the hub as one block through the configured allocator:
/// one server endpoint and max_clients client endpoints, each with its full
/// datagram queue. A slot is 1476 bytes: the largest datagram the library
/// receives (1452 bytes, a 1500-byte link less the IPv6 and UDP headers)
/// with its source address and length. Each client endpoint's queue is 2048
/// slots. The server endpoint's queue is 16 slots for each client,
/// rounded up to a power of two and never fewer than a client's 2048 (16384
/// slots at max_clients 1000). At
/// max_clients 1000 the block is about 3.05 GB, nearly all of it the client
/// queues. It sits
/// outside rocketnet_client_required_memory and
/// rocketnet_server_required_memory. The endpoint records and queues are
/// preallocated there: server start registers an endpoint and allocates
/// nothing. Client connect registers one too, and also creates the client's
/// own wake (a small allocation through the configured allocator and, on
/// platforms with one, an operating-system event), which its I/O thread
/// sleeps on until a datagram is queued for it; the wake is counted in
/// rocketnet_client_required_memory. Stop, disconnect and destroy unregister
/// the endpoint, and a client's destroy frees its wake. Traffic never
/// allocates. A server or client past the hub's capacity is
/// refused at start or connect. Create it once rocketnet_init has run, and
/// destroy it with the same library copy that created it, after every server
/// and client that uses it is destroyed and before rocketnet_term.
///
/// Thread: create and destroy on any thread. The endpoints may use the hub
/// from any thread at once; a mutex in the hub guards it.
///
/// @param context Passed to the allocator callbacks. May be NULL.
/// @param max_clients The client endpoints the hub holds, 1 ..
/// ROCKETNET_MAX_CLIENTS.
/// @param status Receives the result, or NULL.
/// @return The hub, or NULL on failure. The status is ROCKETNET_STATUS_OK,
/// ROCKETNET_STATUS_NOT_INITIALIZED before rocketnet_init,
/// ROCKETNET_STATUS_INVALID_ARGUMENT for max_clients outside 1 ..
/// ROCKETNET_MAX_CLIENTS, ROCKETNET_STATUS_OUT_OF_MEMORY or
/// ROCKETNET_STATUS_MUTEX_CREATE_FAILED.

ROCKETNET_EXPORT struct rocketnet_loopback_hub_t * rocketnet_loopback_hub_create( void * context, int max_clients, enum rocketnet_status_t * status );

/// Frees the hub. Refused while any server or client endpoint is registered
/// with it: the hub is kept, one error is logged and the call counts as API
/// misuse.
///
/// @param hub The hub, or NULL to do nothing.
/// @return ROCKETNET_STATUS_OK, including for NULL;
/// ROCKETNET_STATUS_LOOPBACK_HUB_IN_USE while an endpoint is registered; or
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH for a hub from another build.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_loopback_hub_destroy( struct rocketnet_loopback_hub_t * hub );

/// Config

/// Initialize each config with its default_config function, then set the
/// fields the game needs. Environment values override config values. Every
/// field except callbacks, loopback_hub, reserved fields and
/// config_bytes names its environment variable.
/// Overrides are logged with the displaced value. Invalid values refuse
/// create. Values are not clamped. Empty variables are ignored and logged.
/// Create reads the environment once, before it validates the config and
/// sizes memory; connect and start use that resolved config and never read
/// the environment again.
///
/// Integers use decimal. Byte arrays use base64 with exactly the field's
/// length. Strings are used as-is. Lists (link_mtus) use decimal entries
/// joined by commas.
///
/// Transport is a comma-separated list tried from left to right at client
/// connect or server start. The first transport that starts wins. "auto" is
/// the default, including NULL or an empty string. Servers try
/// xdp,io_uring,gso,portable on Linux; msgx,portable on macOS; and
/// iocp,rio,portable on Windows, in development and production builds
/// alike: the most efficient transport first, portable last.
/// io_uring requires build support. Linux clients try gso,portable; macOS
/// clients try msgx,portable; and Windows clients try iocp,portable.
/// Loopback is selected only as the sole name of a list, never by auto, and
/// is skipped with a log in a longer list. It needs the config's
/// loopback_hub: a loopback pin with a NULL hub refuses create with
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISSING. An
/// explicit server pin of "portable" is available in either build.
/// A known name that this build does not offer for this endpoint on this
/// platform (xdp on a client, for example) is skipped with a log.
/// A list with at least one name that is not skipped is a strict pin: only
/// those transports are tried, and if all of them refuse, connect or start
/// fails. A list whose every name is skipped falls back to this endpoint's
/// auto order with a warning, so one fleet-wide list deploys unchanged to
/// mixed machines.
/// Unknown names, empty elements and "auto" inside a list refuse the
/// list; an unknown name reports the valid names.
///
/// Fields marked "must match on both ends" are checked during connection. A
/// mismatch ends the connection with CONFIG_MISMATCH. Create checks field
/// ranges and related message limits, such as max_message_bytes not exceeding
/// receive_message_buffer_bytes. Create copies strings, so they need only live
/// until create returns.
///
/// config_bytes is the size of the struct used by the caller. It lets newer
/// versions add fields at the end while older programs keep working. The
/// default_config functions set it to sizeof(*config) and fill every field.
///
/// Other config calls check config_bytes first. A zero or too-small size is
/// refused and logged. A larger size is read only as far as this library
/// knows. A smaller size uses defaults for fields beyond the caller's struct;
/// it must end where one of its fields ends, as an older struct does, and a
/// size that ends inside a field is refused.
/// The library never accesses bytes past config_bytes. NULL means defaults
/// where accepted.

struct rocketnet_client_config_t
{
    /// The size of the caller's struct. Set by
    /// rocketnet_client_default_config. Zero is refused.

    size_t config_bytes;

    /// ROCKETNET_CLIENT_TRANSPORT sets the candidate list. NULL means "auto".
    /// The list is at most 63 characters; a longer one is refused at create
    /// with ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE, and a longer
    /// ROCKETNET_CLIENT_TRANSPORT value returns
    /// ROCKETNET_STATUS_CONFIG_ENV_INVALID. Default is NULL.

    const char * transport;

    /// Called when rocketnet_client_state changes, once for each change, with
    /// the value it last reported and the value a poll reads now: every
    /// public state, the negative ones included. NULL disables the callback.
    /// It runs on the caller thread at the end of connect, update,
    /// disconnect (the one an early destroy makes included), and a start
    /// message that ends the connection. Do not call client
    /// functions from it: a call that changes the client (connect, destroy,
    /// update, send_packets, disconnect, the message, receipt and send rate
    /// calls, network_simulator) made from it is refused at once, leaves the
    /// client as it was, and counts one api_misuse. Default is NULL.

    void ( *state_change_callback )( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state );

    /// ROCKETNET_CLIENT_PACKET_FILTER is the title packet filter. It must match
    /// the server's value. Default is the published test packet filter, which
    /// a production build refuses at create.

    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];

    /// ROCKETNET_CLIENT_SEND_KBPS sets the starting send budget per
    /// connection, in kbps. Range is 1 .. ROCKETNET_SEND_KBPS_UNLIMITED - 1.
    /// The unlimited value means no send budget. Zero selects
    /// ROCKETNET_DEFAULT_CLIENT_TO_SERVER_KBPS, which is also the default.
    /// Negative values return ROCKETNET_STATUS_INVALID_ARGUMENT.

    int send_kbps;

    /// ROCKETNET_CLIENT_NUM_CHANNELS sets the number of channels. Both ends
    /// must use the same value. Range is 1 .. ROCKETNET_MAX_CHANNELS. Default
    /// is 32, or ROCKETNET_MAX_CHANNELS when that is smaller.

    int num_channels;

    /// ROCKETNET_CLIENT_RELIABLE_MESSAGES_IN_FLIGHT sets the reliable-message
    /// window. Both ends must match. It must be a power of two from 64 ..
    /// 1048576, and at least the fragments of one max_message_bytes message,
    /// one per 1152 bytes (911 at the default). Default is 1024.

    int reliable_messages_in_flight;

    /// ROCKETNET_CLIENT_RECEIVE_MESSAGE_BUFFER_BYTES sets the reassembly
    /// buffer. Both ends must match. It must be a multiple of 16 from 4096 ..
    /// 1048576. Default is 1048576.

    int receive_message_buffer_bytes;

    /// ROCKETNET_CLIENT_MAX_MESSAGE_BYTES sets the largest message. Both ends
    /// must match. It cannot exceed receive_message_buffer_bytes. Range is
    /// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 .. ROCKETNET_MAX_MESSAGE_BYTES.
    /// Default is 1048576. It is the one size limit for every reliability
    /// type: an unreliable message larger than
    /// ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES is sent as its reliable twin,
    /// so it is held to max_message_bytes too.

    int max_message_bytes;

    /// ROCKETNET_CLIENT_SEND_MESSAGE_BUFFER_BYTES sets queued message bytes.
    /// Range is 12288 .. 268435456. It holds queued messages of up to 1152
    /// bytes; a larger message is held in send space sized from
    /// receive_message_buffer_bytes, so this field has no size relation to
    /// max_message_bytes. Default is 4194304.

    int send_message_buffer_bytes;

    /// ROCKETNET_CLIENT_SEND_QUEUE_MESSAGES sets the queued message limit.
    /// Range is 16 .. 1048576. Default is 1024.

    int send_queue_messages;

    /// ROCKETNET_CLIENT_PACKETS_IN_FLIGHT sets the sent map: the
    /// unacknowledged packets tracked for their acks. Range is 64 .. 1048576
    /// and at least reliable_messages_in_flight. Packets with reliable
    /// messages and packets with only unreliable receipt sends share it.
    /// No entry is evicted before its ack lands while it holds every tracked
    /// packet, of both kinds and resends included, sent from any packet's
    /// send, that packet included, until the processing of its ack: the
    /// packets_in_flight-th tracked packet sent after an entry evicts it
    /// unless its ack was processed first. Past that the
    /// oldest entry can be evicted with its ack on the way: the late ack is
    /// ignored, a reliable entry's messages are resent, and a receipt-only
    /// entry's unreliable receipts report LOSS early. Default is 1024.

    int packets_in_flight;

    /// ROCKETNET_CLIENT_PACKETS_PER_UPDATE sets the send limit per update.
    /// Range is 1 .. 1024. Default is 256. The send budget also limits
    /// sending.

    int packets_per_update;

    /// ROCKETNET_CLIENT_UNRELIABLE_MESSAGES_PER_UPDATE sets how many
    /// unreliable messages can be delivered per update. Range is 1 .. 65536.
    /// Default is 1024.

    int unreliable_messages_per_update;

    /// ROCKETNET_CLIENT_SEQUENCED_MESSAGES_HELD sets how many sequenced
    /// messages are held for ordering. Range is 0 .. 4096. Default is 16.

    int sequenced_messages_held;

    /// ROCKETNET_CLIENT_MAX_MESSAGE_RECEIPTS sets the outcomes held for
    /// rocketnet_client_receipts. Range is 16 .. 65536. Default is 256.

    int max_message_receipts;

    /// ROCKETNET_CLIENT_MESSAGE_RESEND_DELAY_INITIAL_MS sets the resend delay
    /// before the first RTT sample; the transport's measured round trip, once
    /// it has one, is that sample. Units are milliseconds. Range is 10 ..
    /// 60000, and from message_resend_delay_min_ms to
    /// message_resend_delay_max_ms. Default is 2000.

    int message_resend_delay_initial_ms;

    /// ROCKETNET_CLIENT_MESSAGE_RESEND_DELAY_MIN_MS sets the minimum resend
    /// delay. Units are milliseconds. Zero means no minimum. Range is 0 ..
    /// 60000, and no more than message_resend_delay_max_ms. Default is 0.

    int message_resend_delay_min_ms;

    /// ROCKETNET_CLIENT_MESSAGE_RESEND_DELAY_MAX_MS sets the maximum resend
    /// delay. Units are milliseconds. Range is 10 .. 60000, and at least
    /// message_resend_delay_initial_ms. Default is 2000.

    int message_resend_delay_max_ms;

    /// ROCKETNET_CLIENT_RELIABLE_MESSAGE_TIMEOUT_MS, when nonzero, disconnects
    /// with RELIABLE_TIMED_OUT once the oldest reliable message has waited
    /// this long since it was first sent, outage or not. Units are
    /// milliseconds. 0 turns it off: a connection is then ended only by
    /// silence for the connect token's timeout_seconds, and an outage shorter
    /// than that is survived. A nonzero value is 1000 .. 600000, and at least
    /// four times message_resend_delay_initial_ms (8000 at the default);
    /// choose it well above the token's timeout. Default is 0 (off).

    int reliable_message_timeout_ms;

    /// The loopback hub the loopback transport connects through. Required
    /// when the transport list is the loopback pin; otherwise unused. It has no
    /// environment form. Default is NULL.

    struct rocketnet_loopback_hub_t * loopback_hub;

    /// Development and browser builds only: the clock that stamps each receive time, in
    /// seconds. NULL, the default, is the platform clock. A threaded
    /// client calls it on its network thread, a step-driven client on the
    /// caller's thread. A native production build (ROCKETNET_DEV=0) refuses a
    /// non-NULL value at create with ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE.

    rocketnet_time_t ( *time_callback )( void * context );

    /// Development and browser builds only: ROCKETNET_CLIENT_STEP_DRIVEN. True runs the
    /// client with no network thread: update and send_packets do its I/O on
    /// the caller's thread, so over the loopback transport a message sent in
    /// one update arrives in the next update on that thread. For
    /// single-thread debugging and for unit tests with no threads, sockets or
    /// real time. The granted transport must have a non-blocking I/O step
    /// (loopback has one). Default is false. A native production build refuses true
    /// at create with ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE and has no
    /// environment form.

    bool step_driven;

    /// ROCKETNET_CLIENT_TOKEN_EPOCH_UNIX_SECONDS is the Unix time, in seconds,
    /// at zero of the time the caller passes to rocketnet_client_update. The
    /// client checks the connect token's expiry once, at connect, against this
    /// epoch plus the time of the client's most recent update (zero if it has
    /// never been updated), in whole seconds, and never reads the wall clock.
    /// A connect before the client's first update is checked against the
    /// epoch alone, so a game whose clock does not start at zero updates the
    /// client at least once before connect (a normal frame loop does). During
    /// the handshake the client measures the token's lifetime on the caller's
    /// clock, so pausing that clock (a breakpoint during the handshake, a
    /// debug clock) pauses it. The client makes no check of the token's create
    /// time against now; the server makes one. 0 reads the wall clock once, at
    /// connect. Production builds may set it. Default is 0.

    uint64_t token_epoch_unix_seconds;

    /// ROCKETNET_CLIENT_LINK_MTUS sets the link MTU list: the IP MTUs, in
    /// bytes, of the links the path to the server may cross, largest first.
    /// Use the same list on the client and the server. The default is the
    /// one entry 1500, exactly the behaviour of earlier builds: no probe and
    /// nothing new on the wire. A longer list, for example the three steps
    /// { 1492, 1200, 576 }, starts the connection at the list's smallest
    /// size, so it joins as fast as the default, then the client probes the
    /// larger sizes one step at a time, smallest first, and the connection's
    /// packet size rises with each size the path carries both ways. At the
    /// first size it does not carry the probe waits, then tries that size
    /// again 10, 20 and 30 s later, then at gaps doubling to 300 s and every
    /// 300 s after, so a size ruled out by heavy loss is taken once the loss
    /// ends; sizes above it are never tried before the connection is at it.
    /// The packet size never falls (rocketnet_client_max_packet_bytes;
    /// rocketnet_client_state MTU_PROBE_FAILED when even the smallest is not
    /// carried). An entry's packet size is the
    /// MTU less 28 bytes over IPv4 or 48 over IPv6, at most
    /// ROCKETNET_MAX_PACKET_BYTES; an IPv6 connection skips the entries below
    /// 1280. The variable is a comma list with no spaces, "1492,1200,576";
    /// a value that does not parse, or has more than ROCKETNET_MAX_LINK_MTUS
    /// entries, returns ROCKETNET_STATUS_CONFIG_ENV_INVALID. Create refuses
    /// num_link_mtus outside 1 .. ROCKETNET_MAX_LINK_MTUS with
    /// ROCKETNET_STATUS_LINK_MTUS_EMPTY, an entry not below the one before it
    /// with ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING, an entry above 1500
    /// with ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE, a smallest entry below 546
    /// with ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL, and a list whose smallest
    /// entry fragments one max_message_bytes message into more than
    /// reliable_messages_in_flight blocks with
    /// ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES: below a 1237-byte
    /// IPv4 link a block carries less than 1152 bytes, and below 1109 less
    /// than 1024, so there the default 1048576-byte message needs more than
    /// the default window of 1024 (4096 at 576, where a block carries 480).

    int link_mtus[ROCKETNET_MAX_LINK_MTUS];

    /// The number of entries of link_mtus in use, 1 .. ROCKETNET_MAX_LINK_MTUS.
    /// Set by ROCKETNET_CLIENT_LINK_MTUS with the list. Default is 1.

    int num_link_mtus;

    /// Preserve the previous config's trailing padding. Leave zero.
    int reserved_0;

    /// ROCKETNET_CLIENT_LOW_BANDWIDTH defaults to 0 (normal). Set to 1 for
    /// reliable ordered events on channel zero with the legacy wire format,
    /// or ROCKETNET_LOW_BANDWIDTH_COMPACT (2) for compact acknowledgments.
    /// Select the same mode at both ends.
    int low_bandwidth;

    /// Reserved for compatibility with the previous layout. Leave zero.
    int low_bandwidth_padding;

    /// ROCKETNET_CLIENT_LOW_BANDWIDTH_OUTSTANDING_EVENTS sets the local
    /// send slots per connection. Default 32, range 1..64. A slot stays occupied
    /// until acknowledged. Each endpoint may choose a different limit.
    int low_bandwidth_outstanding_events;
};

/// The server config starts without a server key or protocol id. Supply both
/// in config or with ROCKETNET_SERVER_SERVER_KEY and
/// ROCKETNET_SERVER_PROTOCOL_ID.
///
/// The server key is the server's own 256-bit key: derived by the backend
/// from its master key (rocketnet_derive_server_key), or drawn by the host
/// (rocketnet_generate_key) and registered with the backend over TLS
/// (KEYS.md). Destroy wipes the server's copy. After start, read the server
/// addresses and register them with the backend; the backend mints tokens
/// for that key and those addresses.

struct rocketnet_server_config_t
{
    /// The size of the caller's struct. Set by
    /// rocketnet_server_default_config. Zero is refused.

    size_t config_bytes;

    /// ROCKETNET_SERVER_PROTOCOL_ID is the title's protocol id. Connect
    /// tokens must use it. Default is 0, which start refuses with
    /// ROCKETNET_STATUS_INVALID_PROTOCOL_ID.

    uint64_t protocol_id;

    /// ROCKETNET_SERVER_MAX_CLIENTS sets the client limit. Range is 1 ..
    /// ROCKETNET_MAX_CLIENTS. Default is 1000, or ROCKETNET_MAX_CLIENTS when
    /// that is smaller. Above 32768, low_bandwidth must be enabled.
    /// Loopback hubs remain limited to 32768 clients.
    ///
    /// It also sizes the server socket's receive buffer request to hold one
    /// update's inbound traffic: ceil( max_clients x 1000 kbps x 125 x 2 /
    /// 10 Hz ) bytes, at least 1,000,000 and at most INT_MAX (25,000,000 at
    /// 1000 clients). Linux silently clamps it to net.core.rmem_max (about
    /// 208 KB by default) and macOS to kern.ipc.maxsockbuf; the server reads
    /// the grant back and logs one line with it, a warning naming the limit
    /// to raise when the grant is below the request (USAGE.md, "Receive
    /// buffer sizing").

    int max_clients;

    /// ROCKETNET_SERVER_PACKET_FILTER is the title packet filter. It must
    /// match the clients' value. Default is the published test packet filter,
    /// which a production build refuses at create.

    uint8_t packet_filter[ROCKETNET_PACKET_FILTER_BYTES];

    /// ROCKETNET_SERVER_SERVER_KEY is the server's key, base64 in the
    /// environment, logged redacted. Tokens sealed under it are the only ones
    /// the server accepts. Start requires a nonzero value or returns
    /// ROCKETNET_STATUS_MISSING_KEYS. A production build (ROCKETNET_DEV=0)
    /// refuses the published development server key at start with
    /// ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION. Create copies it; the caller
    /// wipes its own copy once create returns, and destroy wipes the
    /// server's. Default is all zeros.

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];

    /// ROCKETNET_SERVER_NUM_XDP_THREADS sets the xdp transport's network
    /// threads: one XDP thread per NIC queue. Default is 1 (zero selects it).
    /// At that count the server held 1000 players at 60 Hz, about 900,000
    /// messages a second at peak (an estimated 9.39 Gb/s), on the machine
    /// PERFORMANCE.md records. Range is 1 .. 1024. The NIC's
    /// combined queue count must equal it: otherwise the xdp pre-flight
    /// refuses, with a warning naming both counts and both fixes, and start
    /// takes the next transport in the list (with xdp alone,
    /// ROCKETNET_STATUS_NO_TRANSPORT_FOUND). Set the NIC with
    /// scripts/rocketnet-provision, which reads this same variable. Thread q
    /// runs on cpu num_os_cpus + q, never cpu 0: its provisioning keeps cpu 0
    /// for the OS and the interrupts (xdp has no reserve_cpu_0 setting). Each
    /// server transport has its own count; this one is read by xdp only.

    int num_xdp_threads;

    /// ROCKETNET_SERVER_NUM_OS_CPUS sets the cpus left for the operating
    /// system on Linux, from cpu 0: the xdp, gso and io_uring transports'
    /// network thread q runs on cpu num_os_cpus + q, and the portable
    /// transport's send and receive workers on cpus num_os_cpus and
    /// num_os_cpus + 1. Zero,
    /// the default, reads as 1. Range is 1 .. 256. Start the game's own
    /// threads, the main thread first, past the network threads. A gso,
    /// io_uring or portable transport whose reserve_cpu_0 setting below is
    /// ROCKETNET_CPU_0_NOT_RESERVED does not apply it. Windows and macOS do
    /// not read it.

    int num_os_cpus;

    /// ROCKETNET_SERVER_MAX_TIMEOUT_SECONDS sets the maximum timeout. Units
    /// are seconds. Range is 1 .. 3600. Default is 60. It caps a connect
    /// token's timeout_seconds on this server only: the client keeps the
    /// token's value, so mint timeout_seconds at or below this cap.

    int max_timeout_seconds;

    /// ROCKETNET_SERVER_HANDSHAKE_DEADLINE_SECONDS sets the handshake
    /// deadline. Units are seconds. Range is 1 .. 60. Default is 5.

    int handshake_deadline_seconds;

    /// ROCKETNET_SERVER_TRANSPORT sets the candidate list. NULL means "auto".
    /// The list is at most 63 characters; a longer one is refused at create
    /// with ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE, and a longer
    /// ROCKETNET_SERVER_TRANSPORT value returns
    /// ROCKETNET_STATUS_CONFIG_ENV_INVALID. Every transport serves IPv4,
    /// IPv6, or both. Default is NULL.

    const char * transport;

    /// ROCKETNET_SERVER_PER_CLIENT_SEND_KBPS sets each connection's starting
    /// send budget, in kbps. Range is 1 .. ROCKETNET_SEND_KBPS_UNLIMITED - 1.
    /// The unlimited value means no send budget. Zero selects
    /// ROCKETNET_DEFAULT_SERVER_TO_CLIENT_KBPS, which is also the default.
    /// Negative values return ROCKETNET_STATUS_INVALID_ARGUMENT.

    int per_client_send_kbps;

    /// ROCKETNET_SERVER_NUM_CHANNELS sets the number of channels. Both ends
    /// must use the same value. Range is 1 .. ROCKETNET_MAX_CHANNELS. Default
    /// is 32, or ROCKETNET_MAX_CHANNELS when that is smaller.

    int num_channels;

    /// ROCKETNET_SERVER_RELIABLE_MESSAGES_IN_FLIGHT sets the reliable-message
    /// window. Both ends must match. It must be a power of two from 64 ..
    /// 1048576, and at least the fragments of one max_message_bytes message,
    /// one per 1152 bytes (911 at the default). Default is 1024.

    int reliable_messages_in_flight;

    /// ROCKETNET_SERVER_RECEIVE_MESSAGE_BUFFER_BYTES sets the reassembly
    /// buffer. Both ends must match. It must be a multiple of 16 from 4096 ..
    /// 1048576. Default is 1048576.

    int receive_message_buffer_bytes;

    /// ROCKETNET_SERVER_MAX_MESSAGE_BYTES sets the largest message. Both ends
    /// must match. It cannot exceed receive_message_buffer_bytes. Range is
    /// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 .. ROCKETNET_MAX_MESSAGE_BYTES.
    /// Default is 1048576. It is the one size limit for every reliability
    /// type: an unreliable message larger than
    /// ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES is sent as its reliable twin,
    /// so it is held to max_message_bytes too.

    int max_message_bytes;

    /// ROCKETNET_SERVER_SEND_MESSAGE_BUFFER_BYTES sets queued message bytes
    /// per client. Range is 12288 .. 268435456. It holds queued messages of
    /// up to 1152 bytes; a larger message is held in send space sized from
    /// receive_message_buffer_bytes, so this field has no size relation to
    /// max_message_bytes. Default is 4194304.

    int send_message_buffer_bytes;

    /// ROCKETNET_SERVER_SEND_QUEUE_MESSAGES sets queued messages per client.
    /// Range is 16 .. 1048576. Default is 1024.

    int send_queue_messages;

    /// ROCKETNET_SERVER_PACKETS_IN_FLIGHT sets the sent map per client: the
    /// unacknowledged packets tracked for their acks. Range is 64 .. 1048576
    /// and at least reliable_messages_in_flight. Packets with reliable
    /// messages and packets with only unreliable receipt sends share it.
    /// No entry is evicted before its ack lands while it holds every tracked
    /// packet, of both kinds and resends included, sent from any packet's
    /// send, that packet included, until the processing of its ack: the
    /// packets_in_flight-th tracked packet sent after an entry evicts it
    /// unless its ack was processed first. Past that the
    /// oldest entry can be evicted with its ack on the way: the late ack is
    /// ignored, a reliable entry's messages are resent, and a receipt-only
    /// entry's unreliable receipts report LOSS early. Default is 1024.

    int packets_in_flight;

    /// ROCKETNET_SERVER_PACKETS_PER_UPDATE sets the send limit per update and
    /// per client. Range is 1 .. 1024. Default is 256. The send budget also
    /// limits sending.

    int packets_per_update;

    /// ROCKETNET_SERVER_UNRELIABLE_MESSAGES_PER_UPDATE sets how many
    /// unreliable messages can be delivered per update and per client. Range
    /// is 1 .. 65536. Default is 1024.

    int unreliable_messages_per_update;

    /// ROCKETNET_SERVER_SEQUENCED_MESSAGES_HELD sets how many sequenced
    /// messages are held for ordering. Range is 0 .. 4096. Default is 16.

    int sequenced_messages_held;

    /// ROCKETNET_SERVER_MAX_MESSAGE_RECEIPTS sets outcomes held for
    /// rocketnet_server_receipts, per client. Range is 16 .. 65536. Default
    /// is 256.

    int max_message_receipts;

    /// ROCKETNET_SERVER_MESSAGE_RESEND_DELAY_INITIAL_MS sets the resend delay
    /// before the first RTT sample; the transport's measured round trip, once
    /// it has one, is that sample. Units are milliseconds. Range is 10 ..
    /// 60000, and from message_resend_delay_min_ms to
    /// message_resend_delay_max_ms. Default is 2000.

    int message_resend_delay_initial_ms;

    /// ROCKETNET_SERVER_MESSAGE_RESEND_DELAY_MIN_MS sets the minimum resend
    /// delay. Units are milliseconds. Zero means no minimum. Range is 0 ..
    /// 60000, and no more than message_resend_delay_max_ms. Default is 0.

    int message_resend_delay_min_ms;

    /// ROCKETNET_SERVER_MESSAGE_RESEND_DELAY_MAX_MS sets the maximum resend
    /// delay. Units are milliseconds. Range is 10 .. 60000, and at least
    /// message_resend_delay_initial_ms. Default is 2000.

    int message_resend_delay_max_ms;

    /// ROCKETNET_SERVER_RELIABLE_MESSAGE_TIMEOUT_MS, when nonzero, disconnects
    /// the client with RELIABLE_TIMED_OUT once the oldest reliable message to
    /// it has waited this long since it was first sent, outage or not. Units
    /// are milliseconds. 0 turns it off: a client is then ended only by
    /// silence for the connection timeout, and an outage shorter than that is
    /// survived. A nonzero value is 1000 .. 600000, and at least four times
    /// message_resend_delay_initial_ms (8000 at the default); choose it well
    /// above the connection timeout. Default is 0 (off).

    int reliable_message_timeout_ms;

    /// ROCKETNET_SERVER_DISCONNECT_PACKETS_PER_UPDATE sets the whole-server
    /// allowance for sealing redundant disconnect-notification datagrams in
    /// one update. Range is 1 .. 1024. Default is 64. A disconnect still
    /// closes its local slot immediately; a value below the 10-copy burst
    /// spreads that burst across updates, as does a transport whose send
    /// staging has no room for the whole burst. If every deferred-burst slot
    /// is occupied, the server keeps the older work and drops the new
    /// redundant notification copies rather than exceeding this allowance.
    /// Stop does not use this allowance: each stop step seals as many of
    /// every client's burst as the transport has room for.

    int disconnect_packets_per_update;

    /// ROCKETNET_SERVER_HANDSHAKES_PER_UPDATE sets the handshake work budget:
    /// the most connection requests the server takes to the token open in one
    /// update, each one open of a sealed block and, for a valid token, the key
    /// exchange. Range is 1 .. 1024. Default is 16. A request past it
    /// is dropped unanswered and counted in handshakes_dropped_over_budget;
    /// the client sends it again and a later update processes it, so a mass
    /// join or a flood of requests spreads across updates. The game backend
    /// is expected to spread connect token issue over time when many clients
    /// join at once (the production guide, "Spread joins over time").

    int handshakes_per_update;

    /// The loopback hub the loopback transport serves through. Required when
    /// the transport list is the loopback pin; otherwise unused. It has no
    /// environment form. Default is NULL.

    struct rocketnet_loopback_hub_t * loopback_hub;

    /// Reserved. It keeps every later field at the offset it had in 1.3, so
    /// a program built against an earlier 1.x header still loads. The library
    /// never reads it. Leave it zero. It has no environment form.

    uint8_t reserved_0[32];

    /// ROCKETNET_SERVER_TOKEN_EPOCH_UNIX_SECONDS is the Unix time, in seconds,
    /// at zero of the time the caller passes to rocketnet_server_update. The connect
    /// token's create and expire checks read this epoch plus that time, in
    /// whole seconds, and never read the wall clock, so pausing the caller's
    /// clock (a breakpoint during the handshake, a debug clock) pauses token
    /// expiry. 0 reads the wall clock once, at the first update after start,
    /// and takes the epoch as that Unix time less the caller's time. Production builds may set it.
    /// Default is 0.

    uint64_t token_epoch_unix_seconds;

    /// ROCKETNET_SERVER_BIND_IPV4_ADDRESS is the local IPv4 address the
    /// server binds, as "a.b.c.d" with no port: an address of one of this
    /// machine's interfaces. The ipv4_address passed to rocketnet_server_create
    /// is the address clients connect to, the one connect tokens name; this is
    /// the address the server binds. Behind NAT they differ: an EC2
    /// instance's public address reaches it at its private address, which is
    /// the one to bind. The server binds it on the served port, so a datagram
    /// to any other address of the machine does not reach the server. NULL or
    /// "", the default, binds the IPv4 wildcard (0.0.0.0) on the served port,
    /// which receives on every address.
    ///
    /// rocketnet_server_start refuses with ROCKETNET_STATUS_INVALID_ADDRESS,
    /// one log line each, an address that does not parse, is not IPv4,
    /// carries a port (":0" too), or is multicast or the broadcast address; a
    /// bind address for a family the server does not serve; and any bind
    /// address on a server that serves both families, whose one dual-stack
    /// socket binds the IPv6 wildcard: to bind a specific address, serve one
    /// family. The environment form is ambient, set once for a host or a test
    /// run, so it applies only to a server that serves IPv4 alone: an
    /// IPv6-only server and a server of both families ignore it, with one
    /// log line, where they refuse the field. The xdp transport binds no
    /// socket and does not read it: it serves the interface that holds the
    /// served address, but a value that would be refused above still refuses
    /// its start. rocketnet_server_create copies the string, so the caller's
    /// pointer is not kept; a string of 256 characters or more is refused at
    /// create with ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE. If the platform
    /// refuses the bind itself (another socket holds the address and port, or
    /// the address is not one of this machine's), start returns
    /// ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED.

    const char * bind_ipv4_address;

    /// ROCKETNET_SERVER_BIND_IPV6_ADDRESS is the local IPv6 address the
    /// server binds, as "2001:db8::5" or "[2001:db8::5]" with no port. As
    /// bind_ipv4_address, for the ipv6_address passed to create: NULL or "",
    /// the default, binds the IPv6 wildcard ([::]) on the served port, and
    /// start refuses the same cases, with an IPv6 multicast address
    /// (ff00::/8), an IPv4-mapped address (::ffff:a.b.c.d: set
    /// bind_ipv4_address instead) and a link-local address (fe80::/10, whose
    /// bind needs an interface scope the field cannot carry) among them. Its
    /// environment form applies only to a server that serves IPv6 alone, as
    /// above.

    const char * bind_ipv6_address;

    /// ROCKETNET_SERVER_NUM_GSO_WORKERS sets the gso transport's network
    /// threads: queue workers, each with its own socket on the port. Default
    /// is 2 (zero selects it). At that count the server held 1000 players at
    /// 60 Hz, about 900,000 messages a second at peak (an estimated 9.39
    /// Gb/s), with the game threads half busy, on the machine PERFORMANCE.md
    /// records; 1 worker held it only with the game threads idle.
    /// Range is 1 .. 32. Worker q runs on cpu num_os_cpus +
    /// q, so not on cpu 0 by default (gso_reserve_cpu_0). No machine setting
    /// has to match it.

    int num_gso_workers;

    /// ROCKETNET_SERVER_NUM_IO_URING_WORKERS sets the io_uring transport's
    /// network threads: workers, each with its own ring and socket. Default
    /// is 2 (zero selects it). At that count the server held 1000 players at
    /// 60 Hz, about 900,000 messages a second at peak (an estimated 9.39
    /// Gb/s), on the machine PERFORMANCE.md records.
    /// Range is 1 .. 32. Worker q runs on cpu num_os_cpus + q,
    /// so not on cpu 0 by default (io_uring_reserve_cpu_0). No machine
    /// setting has to match it.

    int num_io_uring_workers;

    /// ROCKETNET_SERVER_NUM_RIO_LANES sets the Windows rio transport's
    /// network threads: lanes, each a socket, a registered region and an I/O
    /// worker. Default is 6 (zero selects it). At that count the server held
    /// 1000 players at 60 Hz, about 900,000 messages a second at peak (an
    /// estimated 9.39 Gb/s), with and without the game threads busy, on an
    /// AWS m7i.16xlarge measured on 2026-11-14.
    /// Range is 1 .. 32. More
    /// than one lane needs a specific local address in bind_ipv4_address or
    /// bind_ipv6_address: the sockets share the port, one per processor, and
    /// Windows has no exclusive form of that sharing (a process that asks for
    /// the same sharing can join the port). On the wildcard (0.0.0.0 or ::)
    /// with this field and its variable unset, rio runs one lane and logs a
    /// warning saying so; a value above 1 on the wildcard is refused at start
    /// with ROCKETNET_STATUS_INVALID_ADDRESS.

    int num_rio_lanes;

    /// ROCKETNET_SERVER_NUM_IOCP_COMPLETION_WORKERS sets the Windows iocp
    /// transport's receive threads: completion workers, each with its own
    /// socket and completion port. Default is 2 (zero selects it), with 2
    /// send threads below. At those counts the server held 1000 players at
    /// 60 Hz, about 900,000 messages a second at peak (an estimated 9.39
    /// Gb/s), on the machine PERFORMANCE.md records.
    /// Range is 1 .. 32. More than
    /// one worker needs a specific local address, as num_rio_lanes: on the
    /// wildcard with this field and its variable unset, iocp runs one worker
    /// and logs a warning saying so; a value above 1 on the wildcard is
    /// refused at start with ROCKETNET_STATUS_INVALID_ADDRESS.

    int num_iocp_completion_workers;

    /// ROCKETNET_SERVER_NUM_IOCP_SEND_THREADS sets the Windows iocp
    /// transport's send threads. Default is 2 (zero selects it), or the send
    /// lanes when there are fewer. Range is 1 .. 16, and at most the send
    /// lanes max_clients gives (8 at 1000 clients, fewer for a smaller
    /// server): with a larger value the iocp transport refuses at start, with
    /// a warning naming the limit, and start takes the next transport in the
    /// list (with iocp alone, ROCKETNET_STATUS_NO_TRANSPORT_FOUND).

    int num_iocp_send_threads;

    /// ROCKETNET_SERVER_NUM_MSGX_TRANSMIT_WORKERS sets the macOS msgx
    /// transport's send threads: transmit workers, each sending with
    /// sendmsg_x; one receive worker beside them is fixed. Default is 3 (zero
    /// selects it). Measure the count on your server: PERFORMANCE.md
    /// has no macOS record yet. Range is 1 .. 16.
    ///
    /// The portable transport has no count to choose: one send and one
    /// receive thread.

    int num_msgx_transmit_workers;

    /// ROCKETNET_SERVER_GSO_RESERVE_CPU_0 keeps cpu 0 for the operating
    /// system on the gso transport (Linux), the recommended layout: the OS on
    /// cpu 0, the network threads next, then the game's threads with the main
    /// thread first. Zero, the default, and ROCKETNET_CPU_0_RESERVED reserve
    /// it: worker q runs on cpu num_os_cpus + q. ROCKETNET_CPU_0_NOT_RESERVED
    /// lets the workers use cpu 0: worker q runs on cpu q, num_os_cpus is not
    /// applied to gso (an info line at start says so when it is set), and a
    /// worker whose pin is refused stays on the cpus it was created on. Any
    /// other value is refused at create with
    /// ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE. Where a reserved placement cannot
    /// be kept (a cpuset or permissions refuse the pin), the server still
    /// runs: the worker is warned about, counted in GSO_PIN_REFUSALS, and asks
    /// for no real-time priority.
    ///
    /// Only the Linux transports whose threads the library places from cpu 0
    /// up have this setting. xdp has none: its provisioning
    /// (scripts/rocketnet-provision) keeps cpu 0 as the housekeeping and
    /// interrupt cpu and isolates the cpus its threads run on. Windows (rio,
    /// iocp) has none: lane or worker i runs on core i to match the NIC's
    /// receive-side scaling, cpu 0 included. macOS (msgx) has none: the OS
    /// places the threads.

    int gso_reserve_cpu_0;

    /// ROCKETNET_SERVER_IO_URING_RESERVE_CPU_0 is gso_reserve_cpu_0 for the
    /// io_uring transport (Linux): zero, the default, and
    /// ROCKETNET_CPU_0_RESERVED put worker q on cpu num_os_cpus + q;
    /// ROCKETNET_CPU_0_NOT_RESERVED on cpu q. A refused pin is counted in
    /// URING_PIN_REFUSALS.

    int io_uring_reserve_cpu_0;

    /// ROCKETNET_SERVER_PORTABLE_RESERVE_CPU_0 is gso_reserve_cpu_0 for the
    /// portable transport on Linux: zero, the default, and ROCKETNET_CPU_0_RESERVED put its
    /// send worker on cpu num_os_cpus and its receive worker on cpu
    /// num_os_cpus + 1; ROCKETNET_CPU_0_NOT_RESERVED on cpus 0 and 1. A
    /// refused pin is counted in PORTABLE_PIN_REFUSALS. Other platforms do not
    /// place the portable workers and do not read it.

    int portable_reserve_cpu_0;

    /// ROCKETNET_SERVER_LINK_MTUS sets the link MTU list: the IP MTUs, in
    /// bytes, of the links the paths to the clients may cross, largest
    /// first. Use the same list on the server and its clients: the server
    /// answers a client's probe only at a size its own list gives the
    /// client's family. The default is the one entry 1500, exactly the
    /// behaviour of earlier builds: no probe and nothing new on the wire. A
    /// longer list, for example the three steps { 1492, 1200, 576 }, starts
    /// each connection at the list's smallest size, and the client then
    /// probes upward: the connection's packet size rises to the largest size
    /// its path carries both ways, and never falls. An
    /// entry's packet size is the MTU less 28 bytes over IPv4 or 48 over
    /// IPv6, at most ROCKETNET_MAX_PACKET_BYTES; an IPv6 connection skips
    /// the entries below 1280. The variable is a comma list with no spaces,
    /// "1492,1200,576"; a value that does not parse, or has more than
    /// ROCKETNET_MAX_LINK_MTUS entries, returns
    /// ROCKETNET_STATUS_CONFIG_ENV_INVALID. Create refuses the list as the
    /// client's link_mtus does: ROCKETNET_STATUS_LINK_MTUS_EMPTY,
    /// ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING,
    /// ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE,
    /// ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL and
    /// ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES.

    int link_mtus[ROCKETNET_MAX_LINK_MTUS];

    /// The number of entries of link_mtus in use, 1 .. ROCKETNET_MAX_LINK_MTUS.
    /// Set by ROCKETNET_SERVER_LINK_MTUS with the list. Default is 1.

    int num_link_mtus;
#if ROCKETNET_FIXED_POINT

    /// ROCKETNET_SERVER_PAYLOAD_RING_PACKETS sets a minimum number of game
    /// packets per flush on buffered transports. Range 0 .. 32768. Zero
    /// keeps the default of one per configured client with a floor of 256.
    /// Storage is reserved at create. Control batches, per-client budgets
    /// and transports with their own staging retain their usual limits.

    int payload_ring_packets;
#endif // #if ROCKETNET_FIXED_POINT

#if ROCKETNET_FIXED_POINT
    /// Preserve the previous config's trailing padding. Leave zero.
    int reserved_1;
#endif // #if ROCKETNET_FIXED_POINT

    /// ROCKETNET_SERVER_LOW_BANDWIDTH defaults to 0 (normal). Set to 1 for
    /// reliable ordered events on channel zero with the legacy wire format,
    /// or ROCKETNET_LOW_BANDWIDTH_COMPACT (2) for compact acknowledgments.
    /// Select the same mode at both ends.
    int low_bandwidth;

    /// Reserved for compatibility with the previous layout. Leave zero.
    int low_bandwidth_padding;

    /// ROCKETNET_SERVER_LOW_BANDWIDTH_OUTSTANDING_EVENTS sets the local
    /// send slots per connection. Default 32, range 1..64. A slot stays occupied
    /// until acknowledged. Each endpoint may choose a different limit.
    int low_bandwidth_outstanding_events;
};

/// Messages

/// Create allocates the client or server as one block through the configured
/// allocator. Connect and start then allocate transport memory through the
/// same allocator, before any traffic: sockets, worker threads, I/O rings and
/// buffers, and on the server its per-client protocol tables. Nothing in the
/// frame loop below allocates. Disconnect and stop retire the transport; the
/// next connect or start frees it before it allocates the next, and destroy
/// frees it, so a reconnect or restart takes the same bytes again and the
/// peak never grows across cycles. The required_memory calls report that
/// peak plus a fixed 1 MiB (1,048,576-byte) allowance for caller-allocator
/// overhead: the peak accounts for the SDK's planned allocations and existing
/// create-time overlap over create, connect or start, disconnect or stop,
/// reconnect or restart, and destroy, each allocation with its alignment
/// header, for whichever transport of the config's list is granted (the
/// largest of them). The number is deliberately conservative, not exact. For
/// the planned built-in transports, with unchanged configuration and
/// environment overrides, additional caller-allocator metadata or
/// fragmentation beyond that 1 MiB allowance must be included in the
/// application's budget, and custom arena sufficiency must be verified for the
/// actual allocator and configuration. The development link simulator is
/// included in development builds.
///
/// Not counted, because the operating system owns it: each worker thread's
/// stack (the platform default: pthread's default attribute, or the
/// executable's /STACK reserve, 1 MiB by default, on Windows); on the xdp
/// transport the page-aligned UMEM, 384 MiB per queue (98304 frames of 4096
/// bytes), and the AF_XDP rings; on the
/// io_uring transport its rings and each queue's provided buffer ring; kernel
/// socket buffers. A custom transport's own memory and a
/// ROCKETNET_SERVER_ or ROCKETNET_CLIENT_ environment
/// override changed after the call are not counted either. Connect and start
/// log each candidate's plan at info level ("client memory plan",
/// "server memory plan").
///
/// Pass the same game clock to every update, in seconds.
/// By default run each frame on one thread. Update first, receive until NULL,
/// simulate, write messages with start and finish, then send packets. A
/// server may have its messages written by several game threads between
/// rocketnet_server_update and rocketnet_server_send_packets; see
/// rocketnet_server_t.
///
/// Reliable messages wait for send budget. Unreliable messages over budget are
/// dropped and counted in messages_dropped_over_budget.
/// A start that finds no message memory is refused (NULL) and counted; the
/// connection stays up. Ask first with rocketnet_client_can_send_message
/// or rocketnet_server_can_send_message.

struct rocketnet_message_batch_t;

/// A delivery outcome copied by the client or server receipts call.

struct rocketnet_receipt_t
{
    /// The receipt serial finish message returned for the send.

    uint32_t serial;

    /// ROCKETNET_RECEIPT_STATUS_ACKED or ROCKETNET_RECEIPT_STATUS_LOSS.
    /// Zero means ROCKETNET_RECEIPT_STATUS_NONE.

    enum rocketnet_receipt_status_t status;
};

/// Connect tokens

/// A connect token is an opaque base64 string identifying one server.
/// It is exactly ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1 (416)
/// characters, followed by a NUL terminator. Any other length is refused.
/// Production tokens come from your backend. Development tokens come from
/// rocketnet_create_dev_connect_token.

/// Keys and token minting

/// A connect token is sealed with XChaCha20-Poly1305 under the server key of
/// the one server it names, and only that key opens it (KEYS.md). Each
/// server has its own 256-bit server key, either derived by the backend from
/// its master key with rocketnet_derive_server_key, or drawn by the server's
/// host with rocketnet_generate_key and registered with the backend.
/// rocketnet_generate_key, rocketnet_derive_server_key and
/// rocketnet_create_connect_token are available in production builds: for a
/// title's own backend written in C or C++, test and build tools, and an
/// endpoint that mints and connects in one process (singleplayer, and a
/// listen server's own client). Every client in another process gets its
/// token from the backend. Never compile a master key or another server's
/// key into a shipped program.

/// Generates a fresh 256-bit key from the OS random source: a master key, or
/// a server key for a host that registers its key with the backend.
///
/// Needs no client, server or library state: it runs before rocketnet_init
/// too. Thread: any thread; it writes only its argument.
///
/// @param key Receives ROCKETNET_SERVER_KEY_BYTES (the same size as
/// ROCKETNET_MASTER_KEY_BYTES). Wipe it when done.
/// An unavailable OS random source aborts the process after one error line
/// (rocketnet_init installs the line; a ROCKETNET_USE_SYSTEM_SODIUM build has
/// none).
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL buffer, or ROCKETNET_STATUS_CRYPTO_INIT_FAILED when the crypto
/// library did not start.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_generate_key( uint8_t * key );

/// Derives a server's key from the backend's master key and the server's
/// id: BLAKE2b with a 32-byte output, keyed by the master key, over
/// "RKTNSKEY" then the id (TRANSPORT.md t6.6). The same master key and id
/// always give the same key; different ids give unrelated keys. The backend
/// gives the derived key to the server as configuration; the master key
/// never leaves the backend.
///
/// Needs no client, server or library state: it runs before rocketnet_init
/// too. Thread: any thread; it writes only its arguments.
///
/// @param master_key ROCKETNET_MASTER_KEY_BYTES.
/// @param server_id The backend's name for the server, any bytes.
/// @param server_id_bytes 1 .. ROCKETNET_SERVER_ID_MAX_BYTES.
/// @param server_key Receives ROCKETNET_SERVER_KEY_BYTES. Wipe it when done.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL argument or an id length out of range, or
/// ROCKETNET_STATUS_CRYPTO_INIT_FAILED when the crypto library did not
/// start.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_derive_server_key( const uint8_t * master_key, const uint8_t * server_id, int server_id_bytes, uint8_t * server_key );

/// The inputs of one connect token. Initialize it with
/// rocketnet_connect_token_default_config, then set the fields. No field has
/// an environment form: minting reads only this struct. config_bytes follows
/// the config rules above (Config).

struct rocketnet_connect_token_config_t
{
    /// The size of the caller's struct. Set by
    /// rocketnet_connect_token_default_config. Zero is refused.

    size_t config_bytes;

    /// The server key of the server the token names: the key that server's
    /// config holds. All zeros, the default, is refused with
    /// ROCKETNET_STATUS_INVALID_ARGUMENT. A production build refuses the
    /// published development server key. The config holds a copy of the
    /// secret: wipe it when done.

    uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES];

    /// Reserved. It keeps every later field at the offset it had in 1.3. The
    /// library never reads it. Leave it zero.

    uint8_t reserved_0[32];

    /// The server's IPv4 address as "a.b.c.d:port", or NULL. Pass the address
    /// rocketnet_server_ipv4_address returns. Default is NULL.

    const char * server_address_ipv4;

    /// The server's IPv6 address as "[v6]:port", or NULL. Pass the address
    /// rocketnet_server_ipv6_address returns. At least one address is
    /// required. An IPv4-mapped address ([::ffff:a.b.c.d]:port) is refused
    /// with ROCKETNET_STATUS_INVALID_ADDRESS: it goes in server_address_ipv4.
    /// Default is NULL.

    const char * server_address_ipv6;

    /// Reserved. It keeps every later field at the offset it had in 1.3. The
    /// library never reads it. Leave it zero.

    uint8_t reserved_1[32];

    /// The client's id, carried to the server. Default is 0.

    uint64_t client_id;

    /// The title's protocol id. Must be nonzero and match the server.
    /// Default is 0, which is refused: set it.

    uint64_t protocol_id;

    /// User data carried to the server: ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES
    /// (64) bytes for small items, an index or key into the backend's own
    /// records (a session key or a user hash), not the data itself. The game
    /// server uses that key to fetch whatever else it needs from the backend
    /// after connect. Default is all zeros.

    uint8_t user_data[ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES];

    /// The token lifetime in seconds from unix_timestamp. Must be positive.
    /// Default is 30.

    int expire_seconds;

    /// The longest silence the connection allows, in seconds. Must be
    /// positive. Default is 10. The client uses it as given; the server
    /// caps it at its max_timeout_seconds. When many clients join one server
    /// at once, spread their tokens' issue over time so each handshake ends
    /// inside this timeout (the production guide, "Spread joins over time").

    int timeout_seconds;

    /// The token's creation time in Unix seconds. Minting reads no clock:
    /// this field is the only time, so a debug clock can drive it. Pair it
    /// with the server's token_epoch_unix_seconds to mint tokens on a game
    /// clock. Default is 0.

    uint64_t unix_timestamp;
};

/// Fills defaults within config_bytes and leaves config_bytes unchanged.
/// Returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED if the size is too small.
/// Use rocketnet_connect_token_default_config to initialize a config.
///
/// Needs no client and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to fill. Its config_bytes must already be set.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL
/// config, or ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED when config_bytes is
/// smaller than the config_bytes field itself or ends inside a field.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_connect_token_default_config_internal( struct rocketnet_connect_token_config_t * config );

/// Initializes every config field to its default and sets config_bytes.
/// Returns ROCKETNET_STATUS_OK on success.
///
/// Needs no client and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to initialize.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL config.

static inline enum rocketnet_status_t rocketnet_connect_token_default_config( struct rocketnet_connect_token_config_t * config )
{
    if ( config )
    {
        config->config_bytes = sizeof( *config );
    }

    return rocketnet_connect_token_default_config_internal( config );
}

/// Writes a production connect token for rocketnet_client_connect, sealed
/// under the config's server key with a fresh random nonce.
/// The output buffer must hold ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES. It
/// allocates nothing and reads no clock.
///
/// For a title's own C or C++ backend, tools, and an endpoint that mints and
/// connects in one process (singleplayer, a listen server's own client).
/// Never compile a master key or another server's key into a shipped
/// program.
///
/// Returns ROCKETNET_STATUS_OK on success. A NULL argument, an all-zero
/// server_key, no address,
/// a non-positive expire_seconds or timeout_seconds, a zero protocol_id, or an
/// expiry past the range of a Unix time returns
/// ROCKETNET_STATUS_INVALID_ARGUMENT, as rocketnet_create_dev_connect_token
/// does. An address that
/// does not parse, is overlong, is of the other family, or has port 0 returns
/// ROCKETNET_STATUS_INVALID_ADDRESS. In a production build, the published
/// development server key returns
/// ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION. A crypto failure returns
/// ROCKETNET_STATUS_CRYPTO_INIT_FAILED. A config_bytes that is too small
/// returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED. Failure leaves the
/// output unchanged.
///
/// Needs no client, server or library state: it runs before rocketnet_init
/// too. Thread: any thread; it writes only its arguments.
///
/// @param config The token's inputs, filled by
/// rocketnet_connect_token_default_config and then set.
/// @param connect_token Receives the NUL-terminated token string. Holds
/// ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES.
/// @return ROCKETNET_STATUS_OK, or one of the failures above.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_create_connect_token( const struct rocketnet_connect_token_config_t * config, char * connect_token );

/// Decoded and authenticated fields of a connect token returned by
/// rocketnet_verify_connect_token.

struct rocketnet_verified_connect_token_t
{
    /// Connect token format version.
    uint32_t version;
    /// Application protocol identifier.
    uint64_t protocol_id;
    /// Creation time in Unix seconds.
    uint64_t create_timestamp;
    /// Expiry time in Unix seconds. Check this against the current time.
    uint64_t expire_timestamp;
    /// Connection timeout in seconds.
    int32_t timeout_seconds;
    /// Client identifier assigned by the issuer.
    uint64_t client_id;
    /// Application data supplied by the issuer.
    uint8_t user_data[ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES];
    /// Address families present in the token.
    uint8_t address_flags;
    /// One when the token has an IPv4 address.
    uint8_t has_ipv4;
    /// One when the token has an IPv6 address.
    uint8_t has_ipv6;
};

/// Decodes, validates, and authenticates a base64 connect token against
/// server_key, filling out on success. Checks exact base64 length, wire
/// version, zero pad bytes, server key id, AEAD seal, matching session keys,
/// and address flags. Reads no clock, opens no socket, and allocates nothing.
/// On failure a non-NULL output is cleared. The caller checks expiry and protocol ID.
///
/// @param connect_token NUL-terminated base64 connect token string.
/// @param server_key ROCKETNET_SERVER_KEY_BYTES server key.
/// @param out Receives the verified fields on ROCKETNET_STATUS_OK.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT, or
/// ROCKETNET_STATUS_INVALID_CONNECT_TOKEN.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_verify_connect_token( const char * connect_token,
                                                                         const uint8_t server_key[ROCKETNET_SERVER_KEY_BYTES],
                                                                         struct rocketnet_verified_connect_token_t * out );

/// Message sizing

/// Returns the largest message, in bytes, that the reliability sends as one
/// record in a single datagram: an unreliable message at or below it is written in
/// place and never promoted to its reliable twin; a reliable message at or
/// below it is never split into fragments. A larger message is still legal up
/// to the configured max_message_bytes; it is promoted or fragmented.
///
/// The values are the one-record limits of the message standard:
/// 1411 for UNRELIABLE and UNRELIABLE_WITH_ACK_RECEIPT
/// (ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES); for UNRELIABLE_SEQUENCED 1405,
/// or 1404 on a channel of 256 or more; 1408 for RELIABLE and
/// RELIABLE_WITH_ACK_RECEIPT; 1401 for RELIABLE_ORDERED and
/// RELIABLE_ORDERED_WITH_ACK_RECEIPT; for RELIABLE_SEQUENCED 1399, or 1398 on
/// a channel of 256 or more. Every one is at most
/// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES. Size a per-packet game message against
/// the value for the mode and channel it is sent on. These are the values at
/// the ceiling packet size ROCKETNET_MAX_PACKET_BYTES; on a connection with a
/// smaller packet size each is smaller by the same amount
/// (rocketnet_client_max_unreliable_message_bytes).
///
/// A pure function: it reads and changes no state, counts nothing and works
/// before init. Thread: any thread.
///
/// @param reliability The reliability mode the message is sent with.
/// @param channel The channel it is sent on, 0 to ROCKETNET_MAX_CHANNELS - 1.
/// The channel matters only to the sequenced modes; it is checked for every
/// mode.
/// @return The limit in bytes, or 0 for an unknown reliability or a channel
/// out of range.

ROCKETNET_EXPORT int rocketnet_max_unfragmented_message_bytes( enum rocketnet_reliability_t reliability, int channel );

/// Client

/// Each connection starts fresh.
/// The last failure state remains until disconnect or the next connect.
/// Connect opens a socket for the address family in the token. When the token
/// names both families and the host can use both, connect opens a socket for
/// each, the cookie request goes to both servers, and the first cookie commits
/// the connection to the family that answered; the other socket is closed
/// then. The token's lifetime and timeout bound the attempt as before.

/// Fills defaults within config_bytes and leaves config_bytes unchanged.
/// Returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED if the size is too small.
/// Use rocketnet_client_default_config to initialize a config.
///
/// Needs no client and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to fill. Its config_bytes must already be set.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL
/// config, or ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED when config_bytes is
/// smaller than the config_bytes field itself or ends inside a field.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_client_default_config_internal( struct rocketnet_client_config_t * config );

/// Initializes every config field to its default and sets config_bytes.
/// Returns ROCKETNET_STATUS_OK on success.
///
/// Needs no client and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to initialize.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL config.

static inline enum rocketnet_status_t rocketnet_client_default_config( struct rocketnet_client_config_t * config )
{
    if ( config )
    {
        config->config_bytes = sizeof( *config );
    }

    return rocketnet_client_default_config_internal( config );
}

/// Fills the light profile within config_bytes and leaves config_bytes
/// unchanged. Returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED if the size
/// is too small. Use rocketnet_client_light_config to initialize a config.
///
/// @param config The config to fill. Its config_bytes must already be set.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL
/// config, or ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED when config_bytes is
/// smaller than the config_bytes field itself or ends inside a field.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_client_light_config_internal( struct rocketnet_client_config_t * config );

/// Initializes every config field to its default, then sets the light-client
/// geometry: messages of at most 1415 bytes, each sent in at most two parts, one
/// per 100 ms, 10 Hz, with a 256-kbps send budget. Use it in place of
/// rocketnet_client_default_config. It changes no default and adds no field.
/// Returns ROCKETNET_STATUS_OK on success.
///
/// Needs no client and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to initialize. Its config_bytes is set here.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL config.

static inline enum rocketnet_status_t rocketnet_client_light_config( struct rocketnet_client_config_t * config )
{
    if ( config )
    {
        config->config_bytes = sizeof( *config );
    }

    return rocketnet_client_light_config_internal( config );
}

/// Returns the most memory the allocator holds for this config over the
/// client's lifecycle: create's block plus the transport each connect
/// allocates, plus 1 MiB of slack for the caller's heap (see Messages above).
/// It is conservative, not exact, and at least the block create needs.
/// Applies the same environment overrides as create.
/// NULL config selects defaults. Invalid config returns 0.
///
/// Needs no client. Thread: any thread; it reads only config and the
/// environment.
///
/// @param config The config to size, or NULL for the defaults.
/// @return The most bytes the allocator holds for the client over its
/// lifecycle plus the slack, or 0 when the config, its config_bytes or an environment
/// override is invalid.

ROCKETNET_EXPORT size_t rocketnet_client_required_memory( const struct rocketnet_client_config_t * config );

#if ROCKETNET_DEV

    /// The published development server key (TRANSPORT.md t19.2). Copy it
    /// into the server config's server_key to run a development server that
    /// accepts the tokens rocketnet_create_dev_connect_token mints, or into a
    /// token config's server_key to mint them from your own backend code.
    ///
    ///     static const uint8_t dev_key[ROCKETNET_SERVER_KEY_BYTES] =
    ///         ROCKETNET_DEV_SERVER_KEY;
    ///     memcpy( config.server_key, dev_key, sizeof( dev_key ) );
    ///
    /// It is printed in the standard, so anyone can mint a token a server
    /// using it accepts and open every token sealed under it. A server never
    /// uses it unless its config names it. A production build compiles it
    /// out, refuses it at server start and token creation with
    /// ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION, and refuses a token sealed
    /// under it at client connect with
    /// ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION.

    #define ROCKETNET_DEV_SERVER_KEY { 0xd7, 0x80, 0x35, 0x84, 0xca, 0x62, 0x86, 0x1b, 0x1f, 0x23, 0x22, 0x1b, 0xc1, 0xc0, 0xac, 0xde, \
                                       0xb0, 0x48, 0x17, 0x51, 0x11, 0xea, 0x1b, 0xda, 0x15, 0x4f, 0x74, 0x8e, 0x65, 0x08, 0x4e, 0x80 }

    /// Writes a development token for rocketnet_client_connect, sealed under
    /// ROCKETNET_DEV_SERVER_KEY. The output buffer must hold
    /// ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES. The server's config must
    /// hold ROCKETNET_DEV_SERVER_KEY as its server_key.
    ///
    /// Supply the addresses returned by the server's address getters.
    /// Pass NULL for an unavailable address family. At least one is required.
    ///
    /// expire_seconds is the token lifetime from unix_timestamp.
    /// timeout_seconds is the maximum time the connection may be silent.
    /// Both durations must be positive. unix_timestamp is the creation time
    /// in Unix seconds.
    /// protocol_id must be nonzero and match the server. client_id identifies the
    /// client. user_data holds ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES or is NULL
    /// for zeros.
    ///
    /// Returns ROCKETNET_STATUS_OK on success. An invalid or overlong address
    /// returns ROCKETNET_STATUS_INVALID_ADDRESS. Invalid arguments return
    /// ROCKETNET_STATUS_INVALID_ARGUMENT. A crypto failure returns
    /// ROCKETNET_STATUS_CRYPTO_INIT_FAILED. Failure leaves the output unchanged.
    ///
    /// Needs no client or server. Thread: any thread; it touches only its
    /// arguments.
    ///
    /// @param server_address_ipv4 The server's IPv4 address as "a.b.c.d:port", or
    /// NULL.
    /// @param server_address_ipv6 The server's IPv6 address as "[v6]:port", or
    /// NULL.
    /// @param expire_seconds The token lifetime in seconds. Must be positive.
    /// @param timeout_seconds The longest silence the connection allows, in
    /// seconds. Must be positive.
    /// @param client_id The client's id, carried to the server.
    /// @param protocol_id The title's protocol id. Must be nonzero.
    /// @param unix_timestamp The creation time in Unix seconds.
    /// @param user_data ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES carried to the
    /// server, or NULL for zeros.
    /// @param connect_token Receives the NUL-terminated token string. Holds
    /// ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES.
    /// @return ROCKETNET_STATUS_OK, or one of the failures above.

    ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_create_dev_connect_token( const char * server_address_ipv4,
                                                                                 const char * server_address_ipv6,
                                                                                 int expire_seconds,
                                                                                 int timeout_seconds,
                                                                                 uint64_t client_id,
                                                                                 uint64_t protocol_id,
                                                                                 uint64_t unix_timestamp,
                                                                                 const uint8_t * user_data,
                                                                                 char * connect_token );

    /// Simulates latency, jitter, packet loss and duplication on outgoing packets.
    /// latency_ms and jitter_ms range from 0 to 60000.
    /// packet_loss_percent and duplicate_percent range from 0 to 100.
    /// Set all values to zero to disable the simulator.
    ///
    /// In a development build the settings apply at once to a live connection, on
    /// and off, in either direction. Every development connection owns a
    /// simulator from the start, so a zero setting costs the memory of one and
    /// neither latency nor a copy. Out-of-range values count as API misuse and
    /// leave the settings unchanged.
    ///
    /// These environment variables set the values at create.
    /// ROCKETNET_DEV_CLIENT_LATENCY_MS
    /// ROCKETNET_DEV_CLIENT_JITTER_MS
    /// ROCKETNET_DEV_CLIENT_PACKET_LOSS_PERCENT
    /// ROCKETNET_DEV_CLIENT_DUPLICATE_PERCENT
    ///
    /// Callable in every client state. While DISCONNECTED the settings are kept
    /// for the next connect. Thread: not thread-safe; the caller owns the client
    /// one thread at a time.
    ///
    /// @param client The client whose outgoing traffic is simulated.
    /// @param latency_ms Added delay in milliseconds, 0 .. 60000.
    /// @param jitter_ms Most random extra delay in milliseconds, 0 .. 60000.
    /// @param packet_loss_percent Percentage of packets dropped, 0 .. 100.
    /// @param duplicate_percent Percentage delivered twice, 0 .. 100.

    ROCKETNET_EXPORT void rocketnet_client_network_simulator( struct rocketnet_client_t * client, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent );

    /// Simulates outgoing server packets with the same ranges as the client call.
    /// In a development build the settings apply at once to a running server, on
    /// and off, in either direction. Every development server owns a simulator
    /// from the start, so a zero setting costs the memory of one and neither
    /// latency nor a copy. Invalid values count as API misuse and leave the
    /// settings unchanged.
    /// Use the ROCKETNET_DEV_SERVER_LATENCY_MS, ROCKETNET_DEV_SERVER_JITTER_MS,
    /// ROCKETNET_DEV_SERVER_PACKET_LOSS_PERCENT and
    /// ROCKETNET_DEV_SERVER_DUPLICATE_PERCENT environment variables at create.
    ///
    /// Callable running or stopped. While stopped the settings are kept for the
    /// next start. Thread: not thread-safe; the caller owns the server one thread
    /// at a time.
    ///
    /// @param server The server whose outgoing traffic is simulated.
    /// @param latency_ms Added delay in milliseconds, 0 .. 60000.
    /// @param jitter_ms Most random extra delay in milliseconds, 0 .. 60000.
    /// @param packet_loss_percent Percentage of packets dropped, 0 .. 100.
    /// @param duplicate_percent Percentage delivered twice, 0 .. 100.

    ROCKETNET_EXPORT void rocketnet_server_network_simulator( struct rocketnet_server_t * server, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent );

#endif // ROCKETNET_DEV

/// Creates a DISCONNECTED client without opening a socket.
/// Validates the config and logs any failure. NULL config selects defaults.
/// context is passed to the allocator and state_change_callback.
/// Keep the client and context valid until destroy.
///
/// Returns NULL on failure. If status is supplied, it receives
/// ROCKETNET_STATUS_OK on success or the failure code.
/// Call rocketnet_init before create.
///
/// Thread: any thread. The caller then owns the returned client and uses it
/// from one thread at a time.
///
/// @param context Passed to the allocator and state_change_callback. May be
/// NULL.
/// @param config The config, filled by rocketnet_client_default_config or
/// rocketnet_client_light_config, or NULL for the defaults.
/// @param status Receives the result, or NULL.
/// @return The client, or NULL on failure. The status is
/// ROCKETNET_STATUS_OK, ROCKETNET_STATUS_NOT_INITIALIZED before rocketnet_init,
/// ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED, ROCKETNET_STATUS_CONFIG_ENV_INVALID,
/// ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE, ROCKETNET_STATUS_INVALID_ARGUMENT for
/// a negative send_kbps, ROCKETNET_STATUS_INVALID_TRANSPORT_LIST,
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISSING or
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH for a loopback pin,
/// ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION or
/// ROCKETNET_STATUS_OUT_OF_MEMORY.

ROCKETNET_EXPORT struct rocketnet_client_t * rocketnet_client_create( void * context, const struct rocketnet_client_config_t * config, enum rocketnet_status_t * status );

/// Starts a connection using a token string.
/// The string must be exactly ROCKETNET_MAX_CONNECT_TOKEN_STRING_BYTES - 1
/// (768) base64 characters followed by a NUL; any other length is refused.
/// Malformed strings return ROCKETNET_STATUS_INVALID_CONNECT_TOKEN without
/// changing the client.
///
/// Connect accepts DISCONNECTED and every negative terminal state. From a
/// terminal state with an old transport it first requests shutdown; while its
/// worker still owns that attempt it returns ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED
/// and retains the terminal state. Poll rocketnet_client_disconnected and retry
/// with the token. After completion connect joins and frees the old attempt,
/// then starts the new one. A connect from a negative state starts a fresh
/// attempt that carries no key, replay window, sequence, cookie or message
/// state of the earlier one. A negative state stays until disconnect or the
/// next connect; explicit disconnect clears it to DISCONNECTED. Active
/// handshake and CONNECTED states are refused.
///
/// Failed token checks set INVALID_CONNECT_TOKEN or CONNECT_TOKEN_EXPIRED.
/// A token naming a server address with port 0 returns
/// ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO and leaves the client DISCONNECTED.
/// A socket or thread failure leaves the client DISCONNECTED.
/// The connection clock starts at the next update.
/// Returns ROCKETNET_STATUS_OK on success or a failure status.
///
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client.
/// @param connect_token The NUL-terminated base64 connect token string.
/// @return ROCKETNET_STATUS_OK once the attempt has started, or
/// ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL argument,
/// ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED during a handshake, while
/// CONNECTED or while an old attempt still stops,
/// ROCKETNET_STATUS_INVALID_CONNECT_TOKEN, ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED,
/// ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO,
/// ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION for a development token in a
/// production build, ROCKETNET_STATUS_NO_TRANSPORT_FOUND when no
/// transport can open,
/// ROCKETNET_STATUS_OUT_OF_MEMORY, ROCKETNET_STATUS_MUTEX_CREATE_FAILED or
/// ROCKETNET_STATUS_THREAD_CREATE_FAILED.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_client_connect( struct rocketnet_client_t * client, const char * connect_token );

/// Expects rocketnet_client_disconnected(client) to be true; asserts otherwise.
/// Called early, it logs one error naming the skipped completion poll, records
/// the misuse, requests disconnect, then steps the transport and polls for the
/// worker's exit, sleeping 1 ms between polls, for at most one second. Once
/// disconnected it joins, wipes and frees; if the worker has not exited by
/// then it logs a second error and keeps the client, which
/// stays owned by that worker. Client pointers become invalid only when destroy frees
/// the client; on the keep path the client and its pointers stay valid.
///
/// Call it once rocketnet_client_disconnected is true, in any client state.
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client, or NULL to do nothing.

ROCKETNET_EXPORT void rocketnet_client_destroy( struct rocketnet_client_t * client );

/// Processes incoming messages and connection timeouts at the supplied time.
/// Read the client state and stats after updating.
///
/// Every message delivered by the previous update must already be taken:
/// loop rocketnet_client_receive_messages until it returns NULL before the
/// next update. A message still in the receive queue at update is API
/// misuse: it asserts in a debug build, counts the SDK-internal counter
/// MESSAGE_NOT_RECEIVED, and the connection ends in the client state of
/// that name, ROCKETNET_CLIENT_STATE_MESSAGE_NOT_RECEIVED.
///
/// Callable in every client state. Before the first connect it only checks
/// the time; after disconnect it steps the old attempt's shutdown. Thread: not
/// thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and does nothing.
/// @param time The same game clock in seconds on every call, non-negative and
/// nondecreasing. Maximum 2^52 seconds with the default clock or 2^29 seconds
/// with the fixed clock. Invalid samples count as API misuse and keep the
/// last good time. The fixed internal clock saturates at 2^30 seconds.

ROCKETNET_EXPORT void rocketnet_client_update( struct rocketnet_client_t * client, rocketnet_time_t time );

/// Sends queued messages in packets, subject to the send budget.
///
/// Callable in every client state. Before the first connect and after
/// disconnect it does nothing. Thread: not thread-safe; the caller owns the
/// client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_client_send_packets( struct rocketnet_client_t * client );

/// Ends the connection and returns the client to DISCONNECTED.
/// Sends disconnect packets when the connection has session keys.
/// Requests worker shutdown without waiting. Poll rocketnet_client_disconnected
/// before reconnecting or destroying.
///
/// Callable in every client state. From a negative state it clears that
/// state to DISCONNECTED. Thread: not thread-safe; the caller owns the client
/// one thread at a time.
///
/// @param client The client. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_client_disconnect( struct rocketnet_client_t * client );

/// Returns true after disconnection has completed and workers no longer access
/// client storage. Never waits, joins or frees. Caller-stepped clients progress
/// via update.
///
/// Callable in every client state. It stays false from a connect that
/// returns ROCKETNET_STATUS_OK until disconnect, a negative state included,
/// and then until the workers stop. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return True once the client is disconnected and its workers have
/// stopped. False otherwise, and for a NULL client, which counts as API
/// misuse.
ROCKETNET_EXPORT bool rocketnet_client_disconnected( const struct rocketnet_client_t * client );

/// The client's state.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The current state. A NULL client logs an error, counts as API
/// misuse and returns ROCKETNET_CLIENT_STATE_DISCONNECTED.

ROCKETNET_EXPORT enum rocketnet_client_state_t rocketnet_client_state( const struct rocketnet_client_t * client );

/// Returns a state name such as "CONNECTED" or "DISCONNECTED".
/// Returns "UNKNOWN" for an invalid value.
///
/// Needs no client. Thread: any thread.
///
/// @param state The state to name.
/// @return A static string, valid for the process lifetime.

ROCKETNET_EXPORT const char * rocketnet_client_state_name( enum rocketnet_client_state_t state );

/// Returns the client's server slot index while CONNECTED.
/// The index ranges from 0 to max_clients - 1. Otherwise returns -1.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The slot index while CONNECTED, or -1 in every other state and
/// for a NULL client, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_client_index( const struct rocketnet_client_t * client );

/// Returns the connection's current packet size: the most wire bytes any
/// datagram of the connection carries, in either direction. It is
/// ROCKETNET_MAX_PACKET_BYTES (1452) on the default link MTU list. With a
/// longer list (link_mtus) the connection starts at the list's smallest size
/// and rises as the client's probe finds a larger size the path carries: the
/// value only grows while the connection lasts, so read it again rather than
/// keeping the first value.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The packet size in bytes while CONNECTED, or 0 in every other
/// state and for a NULL client, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_client_max_packet_bytes( struct rocketnet_client_t * client );

/// Returns the largest UNRELIABLE message the connection sends in one packet,
/// without promoting it to RELIABLE: ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES
/// (1411) at the default packet size, less on a connection with a smaller one
/// (rocketnet_client_max_packet_bytes). It follows the current packet size,
/// so it only grows while the connection lasts. A larger UNRELIABLE message
/// is still sent, as RELIABLE.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The limit in bytes while CONNECTED, or 0 in every other state and
/// for a NULL client, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_client_max_unreliable_message_bytes( struct rocketnet_client_t * client );

/// Returns the entry of the client's link MTU list (link_mtus) the
/// connection's current packet size comes from: 1500 on the default list.
/// Where several entries give the same packet size, such as 1500 and 1492
/// over IPv4 (both 1452 after the 1452 cap), it is the first, largest, of
/// them. It follows the packet size (rocketnet_client_max_packet_bytes), so
/// it only grows while the connection lasts: on a longer list it starts at
/// the entry of the list's smallest size and rises with each size the probe
/// finds the path carries.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The link MTU in bytes while CONNECTED, or 0 in every other state
/// and for a NULL client, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_client_link_mtu( struct rocketnet_client_t * client );

/// Returns the selected transport name, or NULL when no transport is
/// selected: while DISCONNECTED, and in a negative state that holds no
/// connection, such as a token refused at connect.
/// The string remains valid for the process lifetime.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client.
/// @return The transport name, or NULL when no transport is selected and for
/// a NULL client, which counts as API misuse.

ROCKETNET_EXPORT const char * rocketnet_client_transport_name( const struct rocketnet_client_t * client );

/// Reserves up to max_bytes for a message. Returns NULL on failure.
/// Write directly into the returned memory, then finish or abort the message.
///
///     uint8_t * p = rocketnet_client_start_message( client, channel,
///                                                 reliability, max_bytes );
///     if ( p )
///     {
///         int bytes = write_player_input( p, max_bytes, &input );
///         serial = rocketnet_client_finish_message( client, bytes );
///     }
///
/// Only one message can be open per client. The pointer remains valid until
/// finish or abort. max_bytes must not exceed the config's max_message_bytes.
///
/// Sends outside CONNECTED are dropped. Start returns NULL without logging
/// and increments messages_dropped_not_connected. Do not call finish after a
/// NULL start. Dropped messages are not queued for a later connection.
///
/// Needs CONNECTED. A message already open or a bad argument is refused with
/// NULL. Any send (reliable, or unreliable that finds no room in the send
/// region) that finds no message memory is refused: it returns NULL, is
/// counted, and the connection stays up. Thread: not thread-safe;
/// the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns NULL.
/// @param channel The channel, below the config's num_channels. The ordered
/// and sequenced modes use it; the others ignore it.
/// @param reliability The reliability mode.
/// @param max_bytes The most bytes the message may hold, from 1 to the
/// config's max_message_bytes.
/// @return Memory for max_bytes of message, or NULL when the message is
/// dropped or refused.

ROCKETNET_EXPORT uint8_t * rocketnet_client_start_message( struct rocketnet_client_t * client, int channel, enum rocketnet_reliability_t reliability, int max_bytes );

/// Queues bytes_written from the open message and returns its nonzero serial.
/// bytes_written must be between 1 and the reserved size.
/// An invalid size logs an error, aborts the message and returns 0.
/// Calling finish without an open message asserts in a debug build and
/// returns 0 in a release build.
///
/// Needs a message opened by rocketnet_client_start_message; in every other
/// state it asserts in a debug build and returns 0 in a release build.
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns 0.
/// @param bytes_written The bytes written into the open message.
/// @return The message's nonzero receipt serial, or 0 when nothing was
/// queued.

ROCKETNET_EXPORT uint32_t rocketnet_client_finish_message( struct rocketnet_client_t * client, int bytes_written );

/// Cancels the open message and releases its memory.
/// Does nothing if no message is open.
///
/// Callable in every client state. Thread: not thread-safe; the caller owns
/// the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_client_abort_message( struct rocketnet_client_t * client );

/// Returns true if rocketnet_client_start_message with the same channel,
/// reliability and max_bytes would be given room now. Returns false if it
/// would not: the message memory is full, or the start would be dropped or
/// refused (not CONNECTED, a message already open, a bad argument).
///
/// Ask before a start you cannot afford to lose. Only start and update take
/// room, so a true answer holds until the next of either. Room returns as the
/// server acknowledges messages. A false answer never ends the connection, and
/// neither does the start it predicts: that start is refused and counted
/// (rocketnet_conditions_t send_refused), and the game decides what to do.
///
/// For valid arguments, changes no state, counts nothing and allocates nothing.
/// Constant time: a message that needs a send store chunk is answered from
/// the free stack of that size class or its next unused chunk, however many
/// chunks are held. It does not reserve wire bandwidth or guarantee immediate
/// transmission.
/// A false answer may be pessimistic for a small unreliable message: start
/// can write it straight into a transport frame without message memory.
///
/// Callable in every client state; false in every state but CONNECTED.
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns false.
/// @param channel The channel the start would use.
/// @param reliability The reliability mode the start would use.
/// @param max_bytes The max_bytes the start would reserve.
/// @return True if the start would be given room now.

ROCKETNET_EXPORT bool rocketnet_client_can_send_message( const struct rocketnet_client_t * client, int channel, enum rocketnet_reliability_t reliability, int max_bytes );

/// Returns the next batch of messages from the server, or NULL when the
/// queue is empty. Each message has client_index 0. Call until NULL before the
/// next update (see rocketnet_client_update).
///
/// Callable in every client state; with no connect attempt it returns NULL.
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns NULL.
/// @return The client's batch, valid until the next receive or update, or
/// NULL when no message is waiting.

ROCKETNET_EXPORT const struct rocketnet_message_batch_t * rocketnet_client_receive_messages( struct rocketnet_client_t * client );

/// Returns the number of available receipt outcomes and copies up to capacity
/// entries into out. Only min(returned_count, capacity) entries are written.
/// Pass NULL and zero capacity to query the count without copying.
/// A negative capacity, or NULL out with positive capacity, returns 0.
///
/// Use each receipt's serial to identify its send.
/// Only the three _WITH_ACK_RECEIPT reliability modes produce receipts.
/// LOSS comes only from unreliable receipt messages. Reliable ones, including
/// unreliable sends that became reliable, report ACKED only; ending a
/// connection produces no LOSS for them.
/// A connection ended by rocketnet_client_disconnect, or by the message
/// layer at the end of an update or between updates (a reliable timeout, a
/// protocol violation, a CONFIG mismatch, memory exhausted), keeps the
/// outcomes recorded for it readable until the next update or until a
/// connect ends it, whichever comes first; a connect refused with
/// ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED, or for a token string that does
/// not decode, leaves them. A connection the transport ends inside an update
/// (timed out, disconnected by the server), or that an update ends because a
/// delivered message was not received, reports no outcomes from that update
/// on: outcomes recorded since the previous update are dropped. A
/// receipt-bearing send, reliable or
/// UNRELIABLE_WITH_ACK_RECEIPT, that is still in flight when its connection
/// ends gets no terminal outcome.
///
/// Read receipts after update. They remain until the next update.
/// Reading does not consume them. Repeated reads copy the same first entries.
/// If the returned count exceeds capacity, use a larger buffer and read again
/// before the next update to get every available receipt.
/// The queue holds max_message_receipts entries; when full it drops its
/// oldest receipt.
///
/// Callable in every client state; with no connect attempt it returns 0.
/// Thread: not thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns 0.
/// @param out The array to fill, or NULL with zero capacity.
/// @param capacity The entries out holds.
/// @return The number of receipts available, which may exceed capacity.

ROCKETNET_EXPORT int rocketnet_client_receipts( struct rocketnet_client_t * client, struct rocketnet_receipt_t * out, int capacity );

/// Sets the connection's send budget in kbps and returns ROCKETNET_STATUS_OK.
/// Takes the values the config's send_kbps takes, which sets each
/// connection's starting rate; a negative value returns
/// ROCKETNET_STATUS_INVALID_ARGUMENT and changes nothing.
///
/// Takes effect while CONNECTED. In every other state it returns
/// ROCKETNET_STATUS_OK and changes nothing; each new connection starts at the
/// config's rate. Thread: not thread-safe; the caller owns the client one
/// thread at a time.
///
/// @param client The client.
/// @param kbps The budget in kbps, 0 for the default rate, or
/// ROCKETNET_SEND_KBPS_UNLIMITED for no budget.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL client, a negative kbps or a rate the config's send_kbps refuses.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_client_set_send_kbps( struct rocketnet_client_t * client, int kbps );

/// Controls ACK confirmation for this and future connections. When enabled,
/// the client can omit older ACK ranges once the server confirms receipt
/// of those ranges. This is on by default. The server can choose independently.
/// Thread: the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse.
/// @param enabled True to omit confirmed ranges, false to keep repeating them.

ROCKETNET_EXPORT void rocketnet_client_set_ack_of_ack( struct rocketnet_client_t * client, bool enabled );

/// Sends a plain unreliable message that travels alone in three bytes less,
/// the single form the standard has for it. Every RocketNet receiver reads both
/// forms, so the server needs no setting. Reliable, sequenced and receipted
/// messages, and several sent together, are as before. For this and future
/// connections.
/// Off by default.
/// Thread: the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse.
/// @param enabled True to send the shorter form.

ROCKETNET_EXPORT void rocketnet_client_set_short_messages( struct rocketnet_client_t * client, bool enabled );

/// Copies the client's outgoing ACK and resend counts. The counts are zero
/// while disconnected. Thread: the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and zeroes stats.
/// @param stats The stats to fill. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_client_ack_stats( const struct rocketnet_client_t * client, struct rocketnet_ack_stats_t * stats );

/// Fills stats with the client's current stats.
///
/// Callable in every client state. Packet, byte, payload, resend, duplicate,
/// receipt and budget counts cover only the connection that is held and read
/// zero without one, including while an ended connection is retiring.
/// messages_dropped_not_connected remains on the client handle across
/// connections. Rates, round trip time, jitter and loss have the same session
/// boundary and read zero without a held connection. Thread: not thread-safe;
/// the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and fills only
/// api_misuses and thread_priority_refusals.
/// @param stats The stats to fill. NULL counts as API misuse and does
/// nothing.

ROCKETNET_EXPORT void rocketnet_client_stats( const struct rocketnet_client_t * client, struct rocketnet_client_stats_t * stats );

/// Reads the client's network conditions (rocketnet_conditions_t). Zeroes
/// conditions and returns false while not connected. Thread: not
/// thread-safe; the caller owns the client one thread at a time.
///
/// @param client The client. NULL counts as API misuse and returns false.
/// @param conditions The conditions to fill. NULL counts as API misuse,
/// returns false and fills nothing.
/// @param conditions_bytes sizeof( struct rocketnet_conditions_t ) as the
/// caller was built. Zero or less returns false and fills nothing.
/// @return True if the connected client's conditions were read.

ROCKETNET_EXPORT bool rocketnet_client_conditions( const struct rocketnet_client_t * client, struct rocketnet_conditions_t * conditions, int conditions_bytes );

/// Server

/// Clients occupy slots from 0 to max_clients - 1.
/// Only start_message takes the destination index as uint64_t.
/// A per-slot query on a free slot or a stopped server returns 0, false, NULL
/// or ROCKETNET_DISCONNECT_REASON_NONE, and a per-slot action does nothing.

/// Fills defaults within config_bytes and leaves config_bytes unchanged.
/// Returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED if the size is too small.
/// Use rocketnet_server_default_config to initialize a config.
///
/// Needs no server and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to fill. Its config_bytes must already be set.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL
/// config, or ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED when config_bytes is
/// smaller than the config_bytes field itself or ends inside a field.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_server_default_config_internal( struct rocketnet_server_config_t * config );

/// Initializes every config field to its default and sets config_bytes.
/// Leaves server_key empty. Returns ROCKETNET_STATUS_OK on success.
///
/// Needs no server and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to initialize.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL config.

static inline enum rocketnet_status_t rocketnet_server_default_config( struct rocketnet_server_config_t * config )
{
    if ( config )
    {
        config->config_bytes = sizeof( *config );
    }

    return rocketnet_server_default_config_internal( config );
}

/// Fills the light profile within config_bytes and leaves config_bytes
/// unchanged. Returns ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED if the size
/// is too small. Use rocketnet_server_light_config to initialize a config.
///
/// @param config The config to fill. Its config_bytes must already be set.
/// @return ROCKETNET_STATUS_OK, ROCKETNET_STATUS_INVALID_ARGUMENT for a NULL
/// config, or ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED when config_bytes is
/// smaller than the config_bytes field itself or ends inside a field.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_server_light_config_internal( struct rocketnet_server_config_t * config );

/// Initializes every config field to its default, then sets the light-client
/// geometry: messages of at most 1415 bytes, each sent in at most two parts, one
/// per 100 ms to each client, 10 Hz, with a 256-kbps send budget per client.
/// Use it in place of rocketnet_server_default_config. The caller still sets
/// its protocol id and server key. It changes no default and adds no field.
/// Returns ROCKETNET_STATUS_OK on success.
///
/// Needs no server and no library state. Thread: any thread, one config at a
/// time.
///
/// @param config The config to initialize. Its config_bytes is set here.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL config.

static inline enum rocketnet_status_t rocketnet_server_light_config( struct rocketnet_server_config_t * config )
{
    if ( config )
    {
        config->config_bytes = sizeof( *config );
    }

    return rocketnet_server_light_config_internal( config );
}

/// Returns the most memory the allocator holds for this config and
/// max_clients over the server's lifecycle: create's block plus the
/// transport and per-client tables each start allocates, plus 1 MiB of slack
/// for the caller's heap (see Messages above). It is conservative, not exact,
/// and at least the block create needs.
/// Applies the same environment overrides as create.
/// NULL config selects defaults. Invalid config returns 0, including the
/// defaults' test filter in a production build. A named transport memory
/// estimate is diagnostic and does not grant that transport at create or start.
///
/// Needs no server. Thread: any thread; it reads only config and the
/// environment.
///
/// @param config The config to size, or NULL for the defaults.
/// @return The most bytes the allocator holds for the server over its
/// lifecycle plus the slack, or 0 when the config, its config_bytes or an environment
/// override is invalid.

ROCKETNET_EXPORT size_t rocketnet_server_required_memory( const struct rocketnet_server_config_t * config );

/// Creates a stopped server. No address is bound until start.
/// Validates the config and logs any failure. The server key is checked at
/// start. NULL config selects defaults, which lack a server key.
///
/// ipv4_address accepts "a.b.c.d:port". ipv6_address accepts "[v6]:port".
/// Either may be NULL. That family is then not served. Both NULL is refused.
/// With both, the two share one port.
/// The given addresses are the advertised addresses that connect tokens are
/// checked against, not the addresses the server binds. By default every
/// transport except xdp binds the wildcard address of the family (0.0.0.0
/// or [::], or [::] for both families) on the given port. To bind one local
/// address instead, set bind_ipv4_address or bind_ipv6_address in the
/// config, on a server that serves one family. xdp attaches to the
/// interface that carries the given address.
/// ROCKETNET_SERVER_IPV4_ADDRESS overrides ipv4_address.
/// ROCKETNET_SERVER_IPV6_ADDRESS overrides ipv6_address.
/// Port 0 requests an ephemeral port. Read it after start with
/// rocketnet_server_port. An address with no port ("a.b.c.d" or "[v6]") is
/// not refused: it is port 0.
///
/// context is passed to allocator callbacks. Returns, status and lifetime
/// follow rocketnet_client_create.
///
/// Thread: any thread. The caller then owns the returned server and uses it
/// from one thread at a time.
///
/// @param context Passed to the allocator callbacks. May be NULL.
/// @param ipv4_address The IPv4 address to serve, as "a.b.c.d:port", or NULL.
/// @param ipv6_address The IPv6 address to serve, as "[v6]:port", or NULL.
/// An IPv4-mapped address ([::ffff:a.b.c.d]:port) is refused with
/// ROCKETNET_STATUS_INVALID_ADDRESS: pass it as ipv4_address instead.
/// @param config The config, filled by rocketnet_server_default_config or
/// rocketnet_server_light_config, or NULL for the defaults.
/// @param status Receives the result, or NULL.
/// @return The server, or NULL on failure. The status is ROCKETNET_STATUS_OK,
/// ROCKETNET_STATUS_NOT_INITIALIZED before rocketnet_init,
/// ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED, ROCKETNET_STATUS_CONFIG_ENV_INVALID,
/// ROCKETNET_STATUS_INVALID_ARGUMENT for no address or a negative
/// per_client_send_kbps, ROCKETNET_STATUS_INVALID_ADDRESS,
/// ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE, ROCKETNET_STATUS_INVALID_TRANSPORT_LIST,
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISSING or
/// ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH for a loopback pin,
/// ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION,
/// or ROCKETNET_STATUS_OUT_OF_MEMORY.

ROCKETNET_EXPORT struct rocketnet_server_t * rocketnet_server_create( void * context, const char * ipv4_address, const char * ipv6_address, const struct rocketnet_server_config_t * config, enum rocketnet_status_t * status );

/// Binds the transport and accepts up to max_clients clients.
/// Returns ROCKETNET_STATUS_OK on success.
/// A running or still-stopping server returns ROCKETNET_STATUS_SERVER_NOT_STOPPED.
/// Once stopped is true, start synchronously finalizes the old run before binding.
/// Other failures return their status and leave the server stopped, with
/// one exception: a failure after the transport's worker started, when that
/// worker has not exited a second after it was told to stop, leaves the
/// server stopping. The server keeps that transport, never freeing it under
/// its worker: rocketnet_server_stopped is false and start returns
/// ROCKETNET_STATUS_SERVER_NOT_STOPPED until the worker exits, and the next
/// start or destroy then frees it.
///
/// Needs a stopped server. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL server, ROCKETNET_STATUS_SERVER_NOT_STOPPED,
/// ROCKETNET_STATUS_MISSING_KEYS without a server key,
/// ROCKETNET_STATUS_INVALID_PROTOCOL_ID, ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION,
/// ROCKETNET_STATUS_INVALID_ADDRESS,
/// ROCKETNET_STATUS_TRANSPORT_PORT_ZERO_UNSUPPORTED,
/// ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED,
/// ROCKETNET_STATUS_TRANSPORT_NOT_BUILT,
/// ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED when the platform refused the
/// bind of at least one transport and no other transport tried, except the
/// xdp transport, failed for another reason (a server whose port another
/// socket holds reads this where it read
/// ROCKETNET_STATUS_NO_TRANSPORT_FOUND, whether or not it sets
/// bind_ipv4_address or bind_ipv6_address),
/// ROCKETNET_STATUS_NO_TRANSPORT_FOUND when no transport can start for
/// other reasons,
/// ROCKETNET_STATUS_OUT_OF_MEMORY or ROCKETNET_STATUS_MUTEX_CREATE_FAILED.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_server_start( struct rocketnet_server_t * server );

/// Requests shutdown and queues best-effort disconnect packets to all clients.
/// Does not wait for workers. Poll rocketnet_server_stopped before restart or
/// destroy. Repeated requests do nothing.
///
/// Stop is the whole shutdown flush; there is no separate disconnect or send
/// step to call first. In this call every connected client's slot is ended
/// and its redundant disconnect packets (a fixed number per client) wait to
/// be sealed. This call and each rocketnet_server_stopped poll after it is a
/// stop step: it seals and hands the transport as many of those copies as
/// the transport's send staging has room for, one per client in turn before
/// any client's next copy. Once every client's copies are handed over and
/// the transport reports every send it was handed finished, its I/O is told
/// to stop, so they go out before the workers exit.
/// Messages queued and not yet sent are dropped. A client that receives one
/// of them moves to ROCKETNET_CLIENT_STATE_SERVER_DISCONNECTED; one that loses
/// every copy times out under its token's timeout. Each step's work is
/// bounded by the transport's staging and never waits on the network.
///
/// Needs a running server; stopped or stopping it does nothing. Running is
/// false as soon as it returns. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_stop( struct rocketnet_server_t * server );

/// Returns true once the stop request has completed. Never waits or joins.
/// While a stop still has disconnect packets to hand the transport, each
/// call is the next stop step (rocketnet_server_stop), so keep polling.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return True when the server is stopped and its workers have exited,
/// including a server never started. False while running or stopping (a
/// failed start whose transport's worker has not exited is stopping), and
/// for a NULL server, which counts as API misuse.
ROCKETNET_EXPORT bool rocketnet_server_stopped( const struct rocketnet_server_t * server );

/// true while running, false while stopped.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return True between a successful start and the next stop. False
/// otherwise, and for a NULL server, which counts as API misuse.

ROCKETNET_EXPORT bool rocketnet_server_running( const struct rocketnet_server_t * server );

/// As rocketnet_client_destroy, with rocketnet_server_stopped and stop in place
/// of disconnected and disconnect. Freeing also wipes the server's keys.
///
/// Call it once rocketnet_server_stopped is true. After a failed start that
/// left the server stopping (rocketnet_server_start), destroy is not misuse:
/// it waits up to a second for that worker, then frees, or keeps the server
/// (logged) if the worker still has not exited. Thread: not thread-safe;
/// the caller owns the server one thread at a time.
///
/// @param server The server, or NULL to do nothing.

ROCKETNET_EXPORT void rocketnet_server_destroy( struct rocketnet_server_t * server );

/// Processes incoming messages and connection timeouts for every client.
/// Read the client slot queries and stats after updating.
///
/// Every message delivered by the previous update must already be taken:
/// loop rocketnet_server_receive_messages until it returns NULL before the
/// next update. A message still in the receive queue at update is API
/// misuse: it asserts in a debug build, counts the SDK-internal counter
/// MESSAGE_NOT_RECEIVED, and the sending client's slot is disconnected with
/// ROCKETNET_DISCONNECT_REASON_MESSAGE_NOT_RECEIVED.
///
/// Needs a running server; stopped or stopping it does nothing. Thread: not
/// thread-safe; the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and does nothing.
/// @param time The same game clock in seconds on every call, non-negative and
/// nondecreasing. Maximum 2^52 seconds with the default clock or 2^29 seconds
/// with the fixed clock. Invalid samples count as API misuse and keep the
/// last good time. The fixed internal clock saturates at 2^30 seconds.

ROCKETNET_EXPORT void rocketnet_server_update( struct rocketnet_server_t * server, rocketnet_time_t time );

/// By default a server is updated by one call, rocketnet_server_update, on
/// one thread, and needs nothing below.
///
/// These three calls are rocketnet_server_update split up, for a game that
/// wants its game threads to apply the acknowledgements received from each
/// client: rocketnet_server_update_receive on the main thread, then
/// rocketnet_server_update_client once for each client index on the game
/// threads, then rocketnet_server_update_finish on the main thread. The
/// result is rocketnet_server_update's exactly; a client nobody calls
/// rocketnet_server_update_client for is applied by
/// rocketnet_server_update_finish.
///
/// Thread: rocketnet_server_update_receive and rocketnet_server_update_finish
/// on the main thread. Between them, the main thread and the game threads
/// may call rocketnet_server_update_client at once, one call per client
/// index (a second call for the same index finds nothing to do), and nothing
/// else may be called on the server. The game joins its game threads (a join
/// or a barrier, not a wall-clock wait) before
/// rocketnet_server_update_finish.
///
/// rocketnet_server_update_receive starts the check (see
/// rocketnet_server_t); rocketnet_server_update stays unchecked until one of
/// the calls that start it. Checked, any other call between
/// rocketnet_server_update_receive and rocketnet_server_update_finish (a
/// start, a finish, an abort, send_packets, receive_messages, receipts, a
/// client's send rate, a disconnect, stop) is refused and counted as
/// MAIN_THREAD_CALL_OVERLAP; so are rocketnet_server_update_client during a
/// main thread call, and rocketnet_server_update_finish while a game thread
/// is still in rocketnet_server_update_client. rocketnet_server_update or
/// rocketnet_server_update_receive called while the update is open (no
/// rocketnet_server_update_finish, or a refused one) is not refused: it
/// counts as API misuse once, finishes the open update and begins none.
/// Nobody is disconnected: the messages that finish delivers wait for
/// rocketnet_server_receive_messages, and the call's time is not taken. A
/// rocketnet_server_update_receive that finished the open update this way
/// is followed by the game's update_client and update_finish calls as
/// usual: update_client finds nothing, and update_finish returns.
///
/// @param server The server. NULL counts as API misuse and does nothing.
/// @param time As rocketnet_server_update's.

ROCKETNET_EXPORT void rocketnet_server_update_receive( struct rocketnet_server_t * server, rocketnet_time_t time );

/// Applies one client's received acknowledgements. See
/// rocketnet_server_update_receive.
///
/// @param server The server update_receive was called on. NULL counts as API
/// misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Another index, or a
/// call outside update_receive .. update_finish, counts as API misuse and
/// returns 0, except on a server never started, stopping or stopped, where
/// it returns 0 and is not counted.
/// @return The number of acknowledgement blocks applied, 0 when the client
/// had none.

ROCKETNET_EXPORT int rocketnet_server_update_client( struct rocketnet_server_t * server, int client_index );

/// Finishes the update rocketnet_server_update_receive began. See
/// rocketnet_server_update_receive.
///
/// @param server The server. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_update_finish( struct rocketnet_server_t * server );

/// Sends each client's queued messages in packets under its send budget.
///
/// The gso, io_uring, xdp, iocp, rio and msgx server transports hold what they send
/// in a send room of fixed size. Part of that room is kept each update for
/// the library's own traffic: connection replies, keep-alives and
/// disconnects. The part kept is the config's handshakes_per_update plus
/// disconnect_packets_per_update plus one place a client slot (1080 places
/// at the defaults with 1000 clients), and never more than half the room.
/// Messages use the rest, and a connected client that has acknowledged a
/// keep-alive is given one place an update out of the kept part. A message
/// that would take more is not lost by that: it waits in its queue, as a
/// message does when the transport is full, and goes out in a later call
/// once the transport has sent what it holds. The SDK-internal counters
/// SEND_RESERVE_REFUSED and SEND_RESERVE_REFUSED_TAILS_HELD count the sends
/// held back this way, and SEND_RING_FULL counts a send room that is full.
/// The portable and loopback transports keep nothing back.
///
/// Needs a running server; stopped or stopping it does nothing. Thread: not
/// thread-safe; the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_send_packets( struct rocketnet_server_t * server );

/// Returns the bound port or 0 while stopped.
/// Use this to read the assigned port when the address requested port 0.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return The bound port, or 0 while stopped and for a NULL server, which
/// counts as API misuse.

ROCKETNET_EXPORT uint16_t rocketnet_server_port( const struct rocketnet_server_t * server );

/// Writes the server's IPv4 address and bound port as "a.b.c.d:port".
/// Returns true if the running server serves IPv4.
/// Use a buffer of ROCKETNET_MAX_ADDRESS_STRING_BYTES.
///
/// Returns false while stopped, without IPv4, or if address_bytes is too small.
/// Failure writes an empty string if address_bytes is positive.
/// A short buffer logs an error. A zero-sized buffer is left untouched.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param address The output buffer. NULL counts as API misuse and returns
/// false.
/// @param address_bytes The size of address in bytes.
/// @return True if the address was written.

ROCKETNET_EXPORT bool rocketnet_server_ipv4_address( const struct rocketnet_server_t * server, char * address, size_t address_bytes );

/// Like rocketnet_server_ipv4_address, but writes IPv6 as "[v6]:port".
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param address The output buffer. NULL counts as API misuse and returns
/// false.
/// @param address_bytes The size of address in bytes.
/// @return True if the address was written.

ROCKETNET_EXPORT bool rocketnet_server_ipv6_address( const struct rocketnet_server_t * server, char * address, size_t address_bytes );

/// Returns the selected transport name or NULL while stopped.
/// The string remains valid for the process lifetime.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return The transport name, or NULL while stopped and for a NULL server,
/// which counts as API misuse.

ROCKETNET_EXPORT const char * rocketnet_server_transport_name( const struct rocketnet_server_t * server );

/// The config's max_clients, running or stopped.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return max_clients, or 0 for a NULL server, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_server_max_clients( const struct rocketnet_server_t * server );

/// Returns the number of connected clients. Returns 0 while stopped.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @return The connected client count, or 0 while stopped and for a NULL
/// server, which counts as API misuse.

ROCKETNET_EXPORT int rocketnet_server_num_connected_clients( const struct rocketnet_server_t * server );

/// Returns true if the slot has a connected client.
///
/// Callable running or stopped; false while stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return True if a client is connected in the slot.

ROCKETNET_EXPORT bool rocketnet_server_client_connected( const struct rocketnet_server_t * server, int client_index );

/// Returns the current packet size of the slot's connection: the most wire
/// bytes any datagram of the connection carries, in either direction. It is
/// ROCKETNET_MAX_PACKET_BYTES (1452) on the default link MTU list. With a
/// longer list (link_mtus) the connection starts at the list's smallest size
/// and rises when the client confirms a larger size its probe found the path
/// carries: the value only grows while the connection lasts.
///
/// Callable running or stopped; 0 while stopped. Thread: not thread-safe; the
/// caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return The packet size in bytes, or 0 for a slot with no connected client.

ROCKETNET_EXPORT int rocketnet_server_client_max_packet_bytes( struct rocketnet_server_t * server, int client_index );

/// Returns the largest UNRELIABLE message the slot's connection sends in one
/// packet, without promoting it to RELIABLE:
/// ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES (1411) at the default packet size,
/// less on a connection with a smaller one
/// (rocketnet_server_client_max_packet_bytes). It follows the current packet
/// size, so it only grows while the connection lasts. A larger UNRELIABLE
/// message is still sent, as RELIABLE.
///
/// Callable running or stopped; 0 while stopped. Thread: not thread-safe; the
/// caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return The limit in bytes, or 0 for a slot with no connected client.

ROCKETNET_EXPORT int rocketnet_server_client_max_unreliable_message_bytes( struct rocketnet_server_t * server, int client_index );

/// Returns the entry of the server's link MTU list (link_mtus) the slot's
/// current packet size comes from, for the client's address family: 1500 on
/// the default list. Where several entries give the same packet size, such
/// as 1500 and 1492 over IPv4, it is the first, largest, of them. It follows
/// the packet size (rocketnet_server_client_max_packet_bytes), so it only
/// grows while the connection lasts.
///
/// Callable running or stopped; 0 while stopped. Thread: not thread-safe; the
/// caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return The link MTU in bytes, or 0 for a slot with no connected client.

ROCKETNET_EXPORT int rocketnet_server_client_link_mtu( struct rocketnet_server_t * server, int client_index );

/// Returns the client ID from the slot's connect token.
/// Zero is also a valid ID. Check rocketnet_server_client_connected first.
///
/// Callable running or stopped; 0 while stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return The client ID, or 0.

ROCKETNET_EXPORT uint64_t rocketnet_server_client_id( const struct rocketnet_server_t * server, int client_index );

/// Returns the id of the connection that holds the slot: nonzero while a
/// client is connected in it, and 0 when the slot is free or the server is
/// stopped.
///
/// Every connection gets a new id, unique for the server's lifetime: a client
/// that disconnects and reconnects into the same slot reads a different id,
/// and no id repeats across slots, stops and starts. The ids are a 64-bit
/// count from 1 and never wrap in practice.
///
/// A freed slot is given to another client no sooner than the update after
/// the first update that ends with it free, so every end is seen: after that
/// update the slot reads not connected, with the ended connection's
/// rocketnet_server_disconnect_reason. Compare the id per slot after each
/// update to reset your per-connection state when it changes.
///
/// Callable running or stopped, any time between updates. Thread: not
/// thread-safe; the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error, counts as API misuse and returns 0.
/// @return The connection id, or 0.

ROCKETNET_EXPORT uint64_t rocketnet_server_client_connection_id( const struct rocketnet_server_t * server, int client_index );

/// Copies the user data from the slot's connect token into user_data.
///
/// The bytes are the ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES the backend put
/// in the token, exactly as sealed. They are readable from the moment the slot
/// connects, the same moment rocketnet_server_client_id reads the token's
/// client ID, until the slot is released: a disconnect, a timeout, or the
/// server stopping. Release wipes the server's copy, so a later read of the
/// slot writes zeros, and a new client in the slot reads its own token's
/// bytes. The copy written here is the caller's to keep.
///
/// Callable running or stopped. A slot without a connected client, and any
/// slot while stopped, writes zeros and returns false; that is not misuse.
/// Thread: not thread-safe; the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse, zeroes user_data and
/// returns false.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error, counts as API misuse, zeroes user_data and returns false.
/// @param user_data The output buffer of
/// ROCKETNET_CONNECT_TOKEN_USER_DATA_BYTES. NULL counts as API misuse and
/// writes nothing.
/// @return True if the slot holds a connected client and its user data was
/// copied.

ROCKETNET_EXPORT bool rocketnet_server_client_user_data( const struct rocketnet_server_t * server, int client_index, uint8_t * user_data );

/// Writes the address and port the connected client sends from, as the
/// server sees them: "a.b.c.d:port" for IPv4, "[v6]:port" for IPv6. The
/// port is the client's source port, so two clients behind one address read
/// different strings.
/// Returns true if the slot holds a connected client and the address fits.
/// Use a buffer of ROCKETNET_MAX_ADDRESS_STRING_BYTES.
///
/// The address is for diagnostics, support and logging. To look a client up
/// or key per-client state fast, use client_index or
/// rocketnet_server_client_id, not the address. Do not ban by it: banning by
/// IP address does not work. A player changes address easily, by changing
/// networks or through a VPN, and many players share one address behind
/// carrier-grade NAT, so an IP ban misses the player it is for and locks out
/// strangers. Ban the authenticated account by its user hash, the slot's
/// rocketnet_server_client_id, and enforce it with per-server whitelists:
/// see the bans and whitelists guide, BANS-AND-WHITELISTS.md ("Why IP bans
/// fail" and "How to enforce an account ban").
///
/// With a buffer of ROCKETNET_MAX_ADDRESS_STRING_BYTES it returns true
/// exactly when rocketnet_server_client_connected does: from the moment the
/// slot connects until it is released (a disconnect, a timeout, or the server
/// stopping). A slot without a connected client, and any slot while stopped,
/// returns false; that is not misuse.
///
/// Failure is handled as rocketnet_server_ipv4_address handles it: every
/// failure writes an empty string if address_bytes is positive, never part
/// of an address. A buffer too small for the address logs an error. A
/// zero-sized buffer is left untouched.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time. It is a main thread call: between
/// rocketnet_server_update_receive and rocketnet_server_update_finish, and
/// while game threads send, it must not run.
///
/// @param server The server. NULL counts as API misuse, writes an empty
/// string and returns false.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error, counts as API misuse, writes an empty string and returns false.
/// @param address The output buffer. NULL counts as API misuse, writes
/// nothing and returns false.
/// @param address_bytes The size of address in bytes.
/// @return True if the slot holds a connected client and its address was
/// written.

ROCKETNET_EXPORT bool rocketnet_server_client_address( const struct rocketnet_server_t * server, int client_index, char * address, size_t address_bytes );

/// Disconnects a client and frees its slot.
///
/// Needs a running server and a connected slot; otherwise it does nothing.
/// The slot reads not connected at once. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and does nothing.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.

ROCKETNET_EXPORT void rocketnet_server_disconnect_client( struct rocketnet_server_t * server, int client_index );

/// Disconnects all clients. The server keeps running.
///
/// Needs a running server; stopped it does nothing. A client still in the
/// handshake is left as it is. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_disconnect_all_clients( struct rocketnet_server_t * server );

/// Returns why the slot's last connection ended.
/// The reason remains until the slot's next connection or the server stops;
/// a server stopped, or started again, reads ROCKETNET_DISCONNECT_REASON_NONE
/// for every slot.
///
/// Callable running or stopped; ROCKETNET_DISCONNECT_REASON_NONE while
/// stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns
/// ROCKETNET_DISCONNECT_REASON_NONE.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @return The slot's last disconnect reason.

ROCKETNET_EXPORT enum rocketnet_disconnect_reason_t rocketnet_server_disconnect_reason( const struct rocketnet_server_t * server, int client_index );

/// Returns a reason name such as "NONE" or "RELIABLE_TIMED_OUT".
/// Returns "UNKNOWN" for an invalid value.
///
/// Needs no server. Thread: any thread.
///
/// @param reason The reason to name.
/// @return A static string, valid for the process lifetime.

ROCKETNET_EXPORT const char * rocketnet_disconnect_reason_name( enum rocketnet_disconnect_reason_t reason );

/// Reserves a message for the client at destination_id.
/// Use it like rocketnet_client_start_message.
///
/// Only one message can be open per client index. A server used from one
/// thread keeps one message open at a time, and its finish and abort need no
/// destination (rocketnet_server_finish_message,
/// rocketnet_server_abort_message). Game threads that each hold a message
/// open on their own clients finish and abort by client index
/// (rocketnet_server_finish_client_message,
/// rocketnet_server_abort_client_message). The returned memory is the
/// caller's until finish or abort, and no later than the next
/// rocketnet_server_update or rocketnet_server_send_packets, which aborts a
/// message still open. A call that ends the client's connection
/// (rocketnet_server_disconnect_client, rocketnet_server_disconnect_all_clients
/// or rocketnet_server_stop) aborts its open message at once: the memory is
/// no longer the caller's, and the finish that would have followed is refused.
/// To broadcast, send to each connected client index.
///
/// An index at or above max_clients is refused.
/// A destination with ROCKETNET_FLOW_ID_BIT set is refused and logs
/// ROCKETNET_STATUS_FLOW_ID_RESERVED.
/// Sends to a slot without a connected client are dropped as on the client,
/// including while stopped.
///
/// Needs a running server and a connected client in the slot. A message
/// already open on that client or a bad argument is refused with NULL. Any
/// send (reliable, or unreliable that finds no room in the send region) that
/// finds no message memory is refused: it returns NULL, is counted for that
/// client, and the connection stays up.
/// Thread: by default the caller owns the server one thread at a time. The
/// main thread or a game thread may call it between two main thread calls,
/// one thread per client index; see rocketnet_server_t.
///
/// @param server The server. NULL counts as API misuse and returns NULL.
/// @param destination_id The client's slot index, 0 to max_clients - 1. Any
/// other value counts as API misuse and returns NULL.
/// @param channel The channel, below the config's num_channels. The ordered
/// and sequenced modes use it; the others ignore it.
/// @param reliability The reliability mode.
/// @param max_bytes The most bytes the message may hold, from 1 to the
/// config's max_message_bytes.
/// @return Memory for max_bytes of message, or NULL when the message is
/// dropped or refused.

ROCKETNET_EXPORT uint8_t * rocketnet_server_start_message( struct rocketnet_server_t * server, uint64_t destination_id, int channel, enum rocketnet_reliability_t reliability, int max_bytes );

/// Finishes the server's open message.
/// Uses the same size, return and abort rules as
/// rocketnet_client_finish_message.
///
/// Needs a message opened by rocketnet_server_start_message on a running
/// server; otherwise it asserts in a debug build and returns 0 in a release
/// build. It names no client: it finishes the one message open on the whole
/// server, whichever thread started it. With more than one open it cannot
/// tell which is meant: that counts as API misuse, asserts in a debug build
/// and returns 0 in a release build. Thread: not thread-safe; the caller owns
/// the server one thread at a time. Once the check has begun (see
/// rocketnet_server_t) it always counts as a main thread call, wherever the
/// message was started: no other thread may be inside a server call, and
/// between rocketnet_server_update_receive and
/// rocketnet_server_update_finish it is refused. Game threads use
/// rocketnet_server_finish_client_message.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param bytes_written The bytes written into the open message.
/// @return The message's nonzero receipt serial, or 0 when nothing was
/// queued.

ROCKETNET_EXPORT uint32_t rocketnet_server_finish_message( struct rocketnet_server_t * server, int bytes_written );

/// Cancels the open message and releases its memory.
/// It names no client: it cancels the one message open on the whole server,
/// whichever thread started it. Does nothing if no message is open; with
/// more than one open it cannot tell which is meant, counts as API misuse
/// and does nothing.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time. Once the check has begun (see
/// rocketnet_server_t) it always counts as a main thread call, as
/// rocketnet_server_finish_message. Game threads use
/// rocketnet_server_abort_client_message.
///
/// @param server The server. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_abort_message( struct rocketnet_server_t * server );

/// Finishes the message open on client_index.
/// Uses the same size, return and abort rules as
/// rocketnet_server_finish_message. Use it when game threads each hold a
/// message open on their own clients; a server used from one thread may
/// use it too.
///
/// One difference: an unreliable message small enough to fit in one packet
/// is sent alone from this call, on the calling thread, rather than waiting
/// for rocketnet_server_send_packets to pack it with others. If the update's send limits leave no room to send it, the call
/// returns 0, the message is dropped and the SDK-internal counter
/// ROCKETNET_COUNTER_MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY counts it. Every
/// other message is queued as by rocketnet_server_finish_message: a larger
/// one, a reliable one, one that must keep its order behind a message already
/// queued, and, on the in-memory and plain socket transports, one their send
/// ring had no slot for.
///
/// Needs a message opened by rocketnet_server_start_message on client_index
/// of a running server; otherwise it asserts in a debug build and returns 0
/// in a release build. Thread: by default the caller owns the server one
/// thread at a time. The main thread or a game thread may call it between
/// two main thread calls, on the thread that started the message; see
/// rocketnet_server_t.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot the message was opened on, 0 to
/// max_clients - 1. Any other value counts as API misuse and returns 0.
/// @param bytes_written The bytes written into the open message.
/// @return The message's nonzero receipt serial, or 0 when nothing was
/// queued.

ROCKETNET_EXPORT uint32_t rocketnet_server_finish_client_message( struct rocketnet_server_t * server, int client_index, int bytes_written );

/// Cancels the message open on client_index and releases its memory.
/// Does nothing if no message is open there.
///
/// Callable running or stopped. Thread: as
/// rocketnet_server_finish_client_message.
///
/// @param server The server. NULL counts as API misuse and does nothing.
/// @param client_index The slot, 0 to max_clients - 1. Any other value
/// counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_abort_client_message( struct rocketnet_server_t * server, int client_index );

/// Returns true if rocketnet_server_start_message to client_index with the
/// same channel, reliability and max_bytes would be given room now.
/// Use it like rocketnet_client_can_send_message. Each client has its own
/// message memory.
///
/// Callable running or stopped; false while stopped and for a slot without a
/// connected client. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param client_index The slot, 0 to max_clients - 1. Any other index counts
/// as API misuse and returns false.
/// @param channel The channel the start would use.
/// @param reliability The reliability mode the start would use.
/// @param max_bytes The max_bytes the start would reserve.
/// @return True if the start would be given room now.

ROCKETNET_EXPORT bool rocketnet_server_can_send_message( const struct rocketnet_server_t * server, int client_index, int channel, enum rocketnet_reliability_t reliability, int max_bytes );

/// Returns the next batch of messages from all clients, or NULL when the
/// queue is empty. Each message names its sender in client_index. Call until
/// NULL before the next update (see rocketnet_server_update). Returns NULL
/// while stopped.
///
/// Callable running or stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns NULL.
/// @return The server's batch, valid until the next receive or update, or
/// NULL when no message is waiting.

ROCKETNET_EXPORT const struct rocketnet_message_batch_t * rocketnet_server_receive_messages( struct rocketnet_server_t * server );

/// Copies receipts for the client in this slot.
/// Uses the same rules as rocketnet_client_receipts. For a slot kicked by
/// rocketnet_server_disconnect_client, or by the message layer at the end of
/// an update or between updates (a reliable timeout, a protocol violation, a
/// CONFIG mismatch, memory exhausted), the outcomes recorded for it remain
/// readable until that slot's next update. A slot whose connection the
/// transport ends inside an update (timed out, disconnected by the client),
/// or that an update ends because a delivered message was not received,
/// reports no outcomes from that update on: outcomes recorded since the
/// previous update are dropped. A receipt-bearing send still in flight at the end gets no
/// terminal outcome.
///
/// Callable running or stopped; 0 while stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns 0.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @param out The array to fill, or NULL with zero capacity.
/// @param capacity The entries out holds.
/// @return The number of receipts available for the slot, which may exceed
/// capacity.

ROCKETNET_EXPORT int rocketnet_server_receipts( struct rocketnet_server_t * server, int client_index, struct rocketnet_receipt_t * out, int capacity );

/// As rocketnet_client_set_send_kbps, for this client, with the values the
/// config's per_client_send_kbps takes.
///
/// Takes effect for a connected client of a running server. Stopped, or for
/// a slot without a connected client, it returns ROCKETNET_STATUS_OK and
/// changes nothing; each new connection starts at the config's rate.
/// Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server.
/// @param client_index The slot, 0 to max_clients - 1.
/// @param kbps The budget in kbps, 0 for the default rate, or
/// ROCKETNET_SEND_KBPS_UNLIMITED for no budget.
/// @return ROCKETNET_STATUS_OK, or ROCKETNET_STATUS_INVALID_ARGUMENT for a
/// NULL server, a negative kbps, an index outside 0 to max_clients - 1 or a
/// rate the config's per_client_send_kbps refuses.

ROCKETNET_EXPORT enum rocketnet_status_t rocketnet_server_set_send_kbps( struct rocketnet_server_t * server, int client_index, int kbps );

/// Controls ACK confirmation for all current and future clients, including
/// after a server restart. As with rocketnet_client_set_ack_of_ack, each
/// side can choose independently. This is on by default.
/// Thread: the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse.
/// @param enabled True to omit confirmed ranges, false to keep repeating them.

ROCKETNET_EXPORT void rocketnet_server_set_ack_of_ack( struct rocketnet_server_t * server, bool enabled );

/// Sends a plain unreliable message that travels alone in three bytes less,
/// the single form the standard has for it. Every RocketNet receiver reads both
/// forms, so the clients need no setting. Reliable, sequenced and receipted
/// messages, and several sent together, are as before. To every client, now
/// and after a restart.
/// Off by default.
/// Thread: the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse.
/// @param enabled True to send the shorter form.

ROCKETNET_EXPORT void rocketnet_server_set_short_messages( struct rocketnet_server_t * server, bool enabled );

/// Lets a client that lost its connection come back at once. Without this a
/// client id is refused until its old connection has timed out, and on a full
/// server so is everybody. With it, a client that proves a fresh token for the
/// same client id takes the place of its old connection, if nothing was heard
/// on that for silence_milliseconds. The old connection ends as TIMED_OUT, and
/// the freed slot goes to nobody else while the handshake lasts. A connection
/// that is heard keeps its place, and a token that has connected before cannot
/// take one. The new connection may come from any address and port, the old
/// connection's own too. So a client id has to be one client's: whoever has a
/// token for the same id can take the place when its owner falls silent.
///
/// Off by default. Holds for the running server and after a restart. Thread:
/// the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse.
/// @param silence_milliseconds How long the old connection must have been
/// silent. Zero or less turns takeover off.

ROCKETNET_EXPORT void rocketnet_server_set_takeover( struct rocketnet_server_t * server, int silence_milliseconds );
/// One part of a job: does items begin up to end, end not included.

typedef void ( *rocketnet_parallel_task_function_t )( void * data, int begin, int end );

/// The game's job system. Calls task( data, begin, end ) on any threads until
/// every item from 0 up to count is done exactly once, and returns when all of
/// those calls have returned.

typedef void ( *rocketnet_parallel_for_function_t )( void * context, rocketnet_parallel_task_function_t task, void * data, int count );

/// Does each client's part of an update on the game's threads, one item for each
/// client slot: its packets are decrypted and processed, acknowledgements applied,
/// timers run and messages delivered. The server calls parallel_for on the main
/// thread, at most once in each rocketnet_server_update or
/// rocketnet_server_update_receive. One client's packets keep their order, and
/// nothing one client does waits on another, so the result is the same with any
/// number of threads. Holds after a server restart. Off by default, and
/// without effect with low_bandwidth.
/// Thread: the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse.
/// @param parallel_for The function, or NULL for the main thread alone.
/// @param context Passed to parallel_for.

ROCKETNET_EXPORT void rocketnet_server_set_parallel_for( struct rocketnet_server_t * server, rocketnet_parallel_for_function_t parallel_for, void * context );

/// Copies the server's outgoing ACK and resend counts for this client slot.
/// The counts are zero while stopped or for a slot without a connected client.
/// Thread: the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and zeroes stats.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error, counts as API misuse and zeroes stats.
/// @param stats The stats to fill. NULL counts as API misuse and does nothing.

ROCKETNET_EXPORT void rocketnet_server_client_ack_stats( const struct rocketnet_server_t * server, int client_index, struct rocketnet_ack_stats_t * stats );

/// Fills stats with the server's current stats.
///
/// Callable running or stopped. Counts cover the server's whole life, across
/// starts. Rates are zero while stopped. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and fills only
/// api_misuses and thread_priority_refusals.
/// @param stats The stats to fill. NULL counts as API misuse and does
/// nothing.

ROCKETNET_EXPORT void rocketnet_server_stats( const struct rocketnet_server_t * server, struct rocketnet_server_stats_t * stats );

/// Copies the current stats for this client slot.
///
/// Callable running or stopped. The stats are zero while stopped and for a
/// slot without a connected client. Thread: not thread-safe; the caller owns the
/// server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and zeroes stats.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error and counts as API misuse.
/// @param stats The stats to fill. NULL counts as API misuse and does
/// nothing.

ROCKETNET_EXPORT void rocketnet_server_client_stats( const struct rocketnet_server_t * server, int client_index, struct rocketnet_server_client_stats_t * stats );

/// Reads one client's network conditions (rocketnet_conditions_t). Zeroes
/// conditions and returns false for a slot without a connected client.
/// Thread: not thread-safe; the caller owns the server one thread at a time.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param client_index The slot, 0 to max_clients - 1. Any other index logs
/// an error, counts as API misuse and returns false.
/// @param conditions The conditions to fill. NULL counts as API misuse,
/// returns false and fills nothing.
/// @param conditions_bytes sizeof( struct rocketnet_conditions_t ) as the
/// caller was built. Zero or less returns false and fills nothing.
/// @return True if a connected client's conditions were read.

ROCKETNET_EXPORT bool rocketnet_server_client_conditions( const struct rocketnet_server_t * server, int client_index, struct rocketnet_conditions_t * conditions, int conditions_bytes );

/// Takes one packet out of a datagram that carries several. The address and
/// port are in host order, and data stays the caller's.

typedef void ( *rocketnet_datagram_emit_function_t )( void * emit_context, uint32_t ipv4, uint16_t port, const uint8_t * data, int bytes );

/// The game's own carrier for some of a server's datagrams: for example one
/// loopback datagram that holds the packets of many clients, to and from a
/// relay on the same machine. Only the carrying changes. What the functions see
/// is sealed, and what receive hands back is checked as any datagram from that
/// address is. For the io_uring transport, and for IPv4 addresses.
///
/// Fields are only ever appended: pass sizeof your struct to
/// rocketnet_server_set_datagram_hooks.

struct rocketnet_server_datagram_hooks_t
{
    /// Passed to each function.

    void * context;

    /// Called for each datagram as it is finished, on any thread that sends,
    /// several at once. True when the function has copied the datagram and will
    /// send it itself, false to have the transport send it.

    bool ( *send )( void * context, uint32_t ipv4, uint16_t port, const uint8_t * data, int bytes );

    /// Called on the main thread in each rocketnet_server_send_packets, while
    /// no thread sends: whatever send has taken is to leave now.

    void ( *flush )( void * context );

    /// Called on a network thread for each datagram that arrives. True when it
    /// was one of the game's own, whose packets the function has given to emit
    /// before it returned. False to have the server take it as it is.

    bool ( *receive )( void * context, uint32_t ipv4, uint16_t port, const uint8_t * data, int bytes, rocketnet_datagram_emit_function_t emit, void * emit_context );
};

/// Installs the hooks on a running server, which keeps a copy of the struct.
/// Network threads may call receive after rocketnet_server_stop has returned: the
/// context must live until rocketnet_server_stopped returns true. Ends with the
/// server's run: call it again after a restart.
///
/// Thread: a main thread call, after rocketnet_server_start and before the
/// first rocketnet_server_update.
///
/// @param server The server. NULL counts as API misuse and returns false.
/// @param hooks The hooks, with every function set. NULL counts as API misuse
/// and returns false.
/// @param hooks_bytes sizeof( struct rocketnet_server_datagram_hooks_t ) as the
/// caller was built. Too small to hold the four fields above returns false.
/// @return True when installed. False, with nothing installed, when the server
/// is not running, its transport is not io_uring, or it has hooks already.

ROCKETNET_EXPORT bool rocketnet_server_set_datagram_hooks( struct rocketnet_server_t * server, const struct rocketnet_server_datagram_hooks_t * hooks, int hooks_bytes );

/// Receiving messages

/// The most messages one receive call fills.

#define ROCKETNET_RECEIVE_BATCH_MESSAGES                   65536

/// A batch of received messages. Entry i in each array describes message i.
///
/// A batch holds up to ROCKETNET_RECEIVE_BATCH_MESSAGES.
/// Each client and server owns one batch allocated at create.
///
/// Ordered and sequenced messages keep their order within each channel and
/// sender. A server returns each client's messages in client index order.
///
///     const struct rocketnet_message_batch_t * batch;
///     while ( ( batch = rocketnet_server_receive_messages( server ) ) )
///     {
///         for ( int i = 0; i < batch->num_messages; i++ )
///         {
///             handle( batch->client_index[i], batch->data[i],
///                     batch->bytes[i] );
///         }
///     }
///
/// The batch and its data remain valid until the next receive or update on
/// the same endpoint. Copy anything needed longer. There is no release call.

struct rocketnet_message_batch_t
{
    /// The entries filled.

    int num_messages;

    /// The sender's client index when receiving on a server.
    /// Zero when receiving on a client.

    int client_index[ROCKETNET_RECEIVE_BATCH_MESSAGES];

    /// The ordering channel for ordered or sequenced messages.
    /// Zero for other reliability modes.

    int channel[ROCKETNET_RECEIVE_BATCH_MESSAGES];

    /// The received reliability mode. Receipt modes arrive without the receipt
    /// flag, and an unreliable message that became reliable arrives as its
    /// reliable type.

    enum rocketnet_reliability_t reliability[ROCKETNET_RECEIVE_BATCH_MESSAGES];

    /// The message's length in bytes.

    int bytes[ROCKETNET_RECEIVE_BATCH_MESSAGES];

    /// The message's bytes, in the library's memory.

    const uint8_t * data[ROCKETNET_RECEIVE_BATCH_MESSAGES];
};

#ifdef __cplusplus
}
#endif // #ifdef __cplusplus

// clang-format on

#endif // ROCKETNET_H
