/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// the SDK's layers under the public client and server: the transports, the
// message objects, the counter blocks, the logging emitters and the
// allocator helpers. Not for callers and not exported: the library's own
// sources, its tests and its tools include it through rocketnet_internal.h.
// rocketnet.h is the public API

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_LAYERS_H
#define ROCKETNET_SDK_ROCKETNET_LAYERS_H

#include "rocketnet_time.h"
#include "rocketnet.h"

#ifdef __cplusplus
extern "C"
{
#endif // #ifdef __cplusplus

/// Config revision sizes (docs/ABI-EVOLUTION.md): the end of a revision's last
/// field rounded up to that revision's alignment. A public config_bytes below
/// the current size is accepted when it ends where one of the struct's fields
/// ends: that prefix is read and the fields past it take their defaults. A
/// size inside a field, or below the config_bytes field, is refused.
#define ROCKETNET_CONFIG_REVISION_BYTES( end, align ) ( ( ( end ) + ( align ) - 1 ) / ( align ) * ( align ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_1 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, reliable_message_timeout_ms ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_1 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, reliable_message_timeout_ms ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_2 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, loopback_hub ) + sizeof( void * ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_2 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, handshakes_per_update ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_3 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, loopback_hub ) + sizeof( void * ), sizeof( void * ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_3 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, step_driven ) + sizeof( bool ), sizeof( void * ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_4 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, token_epoch_unix_seconds ) + sizeof( uint64_t ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_4 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, reserved_0 ) + 32, sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_5 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, token_epoch_unix_seconds ) + sizeof( uint64_t ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_6 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, bind_ipv6_address ) + sizeof( const char * ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_7 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, num_msgx_transmit_workers ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_8 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, portable_reserve_cpu_0 ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_5 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, num_link_mtus ) + sizeof( int ), sizeof( void * ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_7 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, low_bandwidth_outstanding_events ) + sizeof( int ), sizeof( uint64_t ) )
#define ROCKETNET_CLIENT_CONFIG_BYTES_6 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_client_config_t, low_bandwidth ) + sizeof( int ), sizeof( uint64_t ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_12 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, low_bandwidth_outstanding_events ) + sizeof( int ), sizeof( uint64_t ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_11 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, low_bandwidth ) + sizeof( int ), sizeof( uint64_t ) )
#define ROCKETNET_SERVER_CONFIG_BYTES_9 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, num_link_mtus ) + sizeof( int ), sizeof( void * ) )
#if ROCKETNET_FIXED_POINT
#define ROCKETNET_SERVER_CONFIG_BYTES_10 ROCKETNET_CONFIG_REVISION_BYTES( offsetof( struct rocketnet_server_config_t, payload_ring_packets ) + sizeof( int ), sizeof( uint64_t ) )
#endif // #if ROCKETNET_FIXED_POINT

/// Receive bounds match the sender's datagram and payload limits.
#define ROCKETNET_RECEIVE_PACKET_BYTES                     ROCKETNET_MAX_PACKET_BYTES
#define ROCKETNET_RECEIVE_PAYLOAD_BYTES                    ROCKETNET_MAX_PACKET_PAYLOAD_BYTES

/// The largest message one packet carries, written in place: the payload
/// capacity less the one form byte.
#define ROCKETNET_MESSAGE_SINGLE_BYTES                     ( ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 )

/// What the message layer's update returns. The public update returns void.
enum rocketnet_update_result_t
{
    ROCKETNET_UPDATE_OK = 0,  ///< The update ran
    ROCKETNET_UPDATE_MESSAGE_NOT_RELEASED = -1   ///< A received message view was still held at update
};

/// The process-wide log level in force: a relaxed atomic read for the SDK's
/// own tests, which save and restore it. Not exported.
enum rocketnet_log_level_t rocketnet_log_level_current( void );

/// The process-wide reads the public stats structs carry (api_misuses,
/// thread_priority_refusals) and the thread priority setting, for the SDK's
/// own code and tests. Not exported.
uint64_t rocketnet_api_misuse_count( void );
uint64_t rocketnet_get_thread_priority_refusals( void );
#if ROCKETNET_DEV
bool rocketnet_get_thread_priority( void );
#endif // #if ROCKETNET_DEV

/** @brief Capacity in bytes of transport address strings, including the terminating NUL. */
#define ROCKETNET_MAX_ADDRESS_STRING_LENGTH                256

/** @brief Address-family value for no address family. */
#define ROCKETNET_ADDRESS_NONE                             0
/** @brief Address-family value for IPv4. */
#define ROCKETNET_ADDRESS_IPV4                             1
/** @brief Address-family value for IPv6. */
#define ROCKETNET_ADDRESS_IPV6                             2

/** @brief Sets the storage capacity for a transport candidate list.
 *
 * The value includes the terminating NUL byte; a configured string must fit
 * within this many bytes.
 */
#define ROCKETNET_TRANSPORT_STRING_LENGTH                     64

/** @brief The path does not carry the smallest packet size of the client's link MTU list, the size the connection started at: probes at that size went unanswered while smaller ones came back (the transport value of ROCKETNET_CLIENT_STATE_MTU_PROBE_FAILED). */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_MTU_PROBE_FAILED           (-14)
/** @brief The server sent what the protocol forbids: the attempt ended at a connection challenge whose server ephemeral key is a small-order point (the transport value of ROCKETNET_CLIENT_STATE_PROTOCOL_VIOLATION). */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_PROTOCOL_VIOLATION         (-10)
/** @brief The connect token expired: its expire time was not after the current Unix time when the connect began, or its lifetime (expire minus create) ran out before the handshake reached CONNECTED. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECT_TOKEN_EXPIRED         -7
/** @brief The connect token failed the client's checks at connect: no or unknown address flags, a create time after its expire time, or a wrong format version. The client cannot open the token's sealed block; the server does. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_INVALID_CONNECT_TOKEN         -6
/** @brief The established connection has timed out. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_TIMED_OUT          -5
/** @brief The server did not answer the connection response in time. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_RESPONSE_TIMED_OUT -4
/** @brief The server did not answer the connection request in time. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_REQUEST_TIMED_OUT  -3
/** @brief The server did not answer the cookie request in time. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_COOKIE_REQUEST_TIMED_OUT      -2
/** @brief The server denied the connection. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTION_DENIED             -1
/** @brief The client is disconnected or has not started connecting. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_DISCONNECTED                   0
/** @brief The client is requesting a connection cookie. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_REQUESTING_COOKIE              1
/** @brief The client is sending its connection request. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_REQUEST     2
/** @brief The client is answering the server's challenge. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_SENDING_CONNECTION_RESPONSE    3
/** @brief The client connection is established. */
#define ROCKETNET_CLIENT_TRANSPORT_STATE_CONNECTED                      4

/** @brief Server transport state while its receive and update work is active. */
#define ROCKETNET_SERVER_TRANSPORT_RUNNING                              0
/** @brief Server transport state while shutdown is in progress. */
#define ROCKETNET_SERVER_TRANSPORT_STOPPING                             1
/** @brief Server transport state after shutdown completes. */
#define ROCKETNET_SERVER_TRANSPORT_STOPPED                              2

/** @brief Maximum number of explanatory exclusions in a host-memory estimate. */
#define ROCKETNET_HOST_MEMORY_MAX_EXCLUSIONS                            8

#define ROCKETNET_PRIORITY_IMMEDIATE                                    0
#define ROCKETNET_PRIORITY_HIGH                                         1
#define ROCKETNET_PRIORITY_MEDIUM                                       2
#define ROCKETNET_PRIORITY_LOW                                          3

// the block stride, a wire constant

#define ROCKETNET_MESSAGE_FRAGMENT_BYTES                             1152

// the reliable resend schedule adapts to the measured round trip, with no
// per-resend back-off. The resend delay uses 2*srtt + 4*rttvar + 30 ms and is
// capped at the configured maximum (message_resend_delay_max_ms).
// Validation reserves four sends of the configured initial resend delay

#define ROCKETNET_MESSAGE_MIN_RESEND_ATTEMPTS                        4

// what a clean run shows of a counter. Every counter has exactly one class.
//   refusal    reads 0 on a clean path at any round trip (a resource
//              exhaustion is a refusal)
//   expected   moves on a clean path by design (success outcomes, lifecycle
//              and side counters)
//   path_loss  moves only when the path loses or reorders packets
//   arrival    a RECEIVED counter: a packet of the type arrived
/** @brief Classifies counters by the change expected on clean and lossy paths. */
enum
{
    ROCKETNET_COUNTER_CLASS_REFUSAL = 0,
    ROCKETNET_COUNTER_CLASS_EXPECTED,
    ROCKETNET_COUNTER_CLASS_PATH_LOSS,
    ROCKETNET_COUNTER_CLASS_ARRIVAL,
    /** @brief Sentinel and number of counter classifications. */
    ROCKETNET_NUM_COUNTER_CLASSES
};

/** Opaque client endpoint created and destroyed by the transport API. */
struct rocketnet_client_transport_t;
/** Opaque server endpoint created and destroyed by the transport API. */
struct rocketnet_server_transport_t;
struct rocketnet_message_client_t;
struct rocketnet_message_server_t;
struct rocketnet_counters_t;            // read through rocketnet_counter_value
struct rocketnet_packet_context_t;      // defined below, with the send surface

// printf format checking for the log functions below: every call's format
// and arguments are checked by GCC and Clang at the call site
#if defined( __GNUC__ ) || defined( __clang__ )
#define ROCKETNET_PRINTF_FORMAT( format_index, first_argument ) __attribute__(( format( printf, format_index, first_argument ) ))
#else
#define ROCKETNET_PRINTF_FORMAT( format_index, first_argument )
#endif // #if defined( __GNUC__ ) || defined( __clang__ )

/**
 * @brief Formats and emits a message at the supplied log level.
 *
 * Quiet mode and the configured level filter the message before formatting.
 * Formatting uses printf rules; output is truncated to 1023 bytes. Unknown
 * levels are passed to the sink, and the default sink labels them "???".
 * @param level A log level, normally 0 through 5.
 * @param format NUL-terminated printf format; NULL is a counted no-op.
 * The remaining arguments must match the conversion specifiers in format.
 */
ROCKETNET_PRINTF_FORMAT( 2, 3 )
void rocketnet_printf( int level, const char * format, ... );

/** @brief Emits a message at ROCKETNET_LOG_LEVEL_INFO. @param format Printf format; NULL is a counted no-op. The remaining arguments must match format specifiers. */
ROCKETNET_PRINTF_FORMAT( 1, 2 )
void rocketnet_info( const char * format, ... );

/** @brief Emits a message at ROCKETNET_LOG_LEVEL_WARN. @param format Printf format; NULL is a counted no-op. The remaining arguments must match format specifiers. */
ROCKETNET_PRINTF_FORMAT( 1, 2 )
void rocketnet_warn( const char * format, ... );

/** @brief Emits a message at ROCKETNET_LOG_LEVEL_ERROR. @param format Printf format; NULL is a counted no-op. The remaining arguments must match format specifiers. */
ROCKETNET_PRINTF_FORMAT( 1, 2 )
void rocketnet_error( const char * format, ... );

/** @brief Emits a message at ROCKETNET_LOG_LEVEL_DEBUG. @param format Printf format; NULL is a counted no-op. The remaining arguments must match format specifiers. */
ROCKETNET_PRINTF_FORMAT( 1, 2 )
void rocketnet_debug( const char * format, ... );

/** @brief Emits a message at ROCKETNET_LOG_LEVEL_SPAM. @param format Printf format; NULL is a counted no-op. The remaining arguments must match format specifiers. */
ROCKETNET_PRINTF_FORMAT( 1, 2 )
void rocketnet_spam( const char * format, ... );

/** @brief Returns a cryptographically generated 64-bit value. @return Value in [0, UINT64_MAX]. */
uint64_t rocketnet_random_uint64( void );

/** @brief Fills a buffer with cryptographically generated bytes. @param data Writable destination; NULL is a counted no-op that writes nothing. @param bytes Number of bytes to write. The caller owns the buffer. */
void rocketnet_random_bytes( uint8_t * data, size_t bytes );

/** @brief Copies a NUL-terminated string into a bounded caller buffer. @param dest Writable destination; NULL is a counted no-op. @param source NUL-terminated source; NULL is a counted no-op. @param dest_size Destination capacity in bytes; zero writes nothing. @return Bytes copied, excluding NUL; returns 0 for null pointers or zero capacity. For nonzero capacity, output is always terminated; source and destination must not overlap. */
size_t rocketnet_copy_string( char * dest, const char * source, size_t dest_size );

/**
 * @brief Allocates SDK-counted storage aligned to ROCKETNET_ALLOCATION_ALIGNMENT (64 bytes).
 * @param context Opaque allocator context; NULL is allowed.
 * @param bytes Requested byte count.
 * @return Aligned pointer, or NULL on overflow or allocation failure. Free only
 * through rocketnet_free; the original allocator and context are retained for release.
 */
void * rocketnet_malloc( void * context, size_t bytes );

/** @brief Releases storage returned by rocketnet_malloc. @param context Ignored; the allocation's original context and deallocator are retained. @param p Pointer to release; NULL is a no-op. Do not use p after this call. */
void rocketnet_free( void * context, void * p );

// -----------------------------------------
//                   transport config
// -----------------------------------------

// each transport's config is a plain struct. Precedence at create is
// DEFAULT < CONFIG STRUCT < ENVIRONMENT: the app ships what it means in code,
// and an operator standing at an already-built binary overrides any field with
// an environment variable, no rebuild -- the ROCKETNET_ prefix plus the
// endpoint and field name uppercased (cfg.transport -> ROCKETNET_SERVER_TRANSPORT or
// ROCKETNET_CLIENT_TRANSPORT). Every env override is logged loudly at create with
// the variable name and the value it displaced (secret fields log redacted).
// Validation refuses loudly at create on any out-of-range value -- never
// clamps, never silently corrects.
//
// Env encodings: integers are decimal; byte fields are base64 of exactly
// the field's length (keygen prints keys in base64); the transport field is
// the ordered candidate list below. An env var set to the empty string is
// ignored as if unset, with a log line. The pointer fields (the client's
// callbacks) have no env form.
//
// The transport field: an ORDERED CANDIDATE LIST, comma separated, tried left
// to right at create -- first grant wins, and a list exhausted by REFUSAL
// fails loudly. "auto" (the default, also the empty string) expands to
// this platform's recommended order for the endpoint, ranked by
// sdk/rocketnet_drivers.inc (the table in sdk/rocketnet_config.h). A
// one-element list is a pin: that transport or loud failure, never a silent
// fall. A name in the known transport set (rocketnet_drivers.inc) but absent
// on this platform -- or not applicable to this endpoint, like xdp for a
// client -- is IGNORED with one soft log line, so one fleet-wide config line deploys
// unmodified to heterogeneous boxes; a list whose EVERY name is ignored
// names no transport for this endpoint at all and falls to the endpoint's own
// auto order, loudly, rather than bricking an endpoint the line was not
// addressing. A name in no transport set anywhere is a typo and fails
// loudly at parse, listing the valid names.
//
// Sized configs (docs/ABI-EVOLUTION.md). Each config struct has sized entry
// points beside its unsized ones: the caller passes sizeof the struct it was
// compiled against. A struct only grows at its end; a known size reads the
// caller's prefix and defaults the rest, and an unknown size is refused with a
// log line and nothing is read or written. The unsized entry points read and
// write the whole struct of this header

// -----------------------------------------
//                   client transport
// -----------------------------------------

/** @brief Return the stable text name for a client transport state.
 * @param state [in] One of the ROCKETNET_CLIENT_TRANSPORT_STATE_* values.
 * @return A static string naming a known state. An unknown value asserts in assertion builds and returns `???`; do not free the result.
 */
const char * rocketnet_client_transport_state_name( int state );

// the client connects with a token, never an address: the token names the
// server, carries the keys, and is the credential -- minted by a backend in
// production, or locally by rocketnet_write_test_connect_token against the
// internal test keys. The config carries what the token does not:
// the per-title filter value, the transport candidate list, and an
// optional state-change callback. NULL config is the development posture:
// the published test filter, the defaults, no callback

/** @brief Settings and callbacks for one client transport.
 * @details Members use the defaults and ranges documented below. A NULL config to create selects the default test filter, table defaults, and no callbacks. At creation, defaults are overlaid by this struct and then by nonempty environment overrides; invalid values are refused. The caller owns this value and may modify it before creation.
 * @par Threading
 * Do not mutate the config concurrently with a create call.
 */
struct rocketnet_client_transport_config_t
{
    /** @brief Per-title 4-byte packet filter; clients with a different value cannot connect. */
    uint8_t packet_filter[4];
    /** @brief Ordered transport candidate list; defaults to auto. */
    char transport[ROCKETNET_TRANSPORT_STRING_LENGTH];    // the candidate list; default "auto"
    /** @brief Optional state transition callback; NULL disables it. It receives the create context and previous and current states. */
    void ( *state_change_callback )( void * context, enum rocketnet_client_state_t previous_state, enum rocketnet_client_state_t current_state );
    /** @brief Optional monotonic receive timestamp clock in seconds; NULL selects the platform clock. */
    rocketnet_time_t ( *time_callback )( void * context );     // the receive stamp clock, read once at create; NULL is the platform clock
    uint64_t token_epoch_unix_seconds;                      // unix seconds at the game clock's zero for the token check; 0 reads the wall clock
    uint64_t step_driven;                           // development only: 1 runs the I/O step on the caller; production leaves this 0
    int simulated_loss_percent;                     // development only: simulated loss 0..100, 0 off
    int simulated_latency_ms;                       // development only: simulated latency ms, 0 off
    int simulated_jitter_ms;                        // development only: simulated jitter ms, 0 off
    int simulated_duplicate_percent;                // development only: simulated duplicate 0..100, 0 off
    int simulated_drop_every_nth;                   // development only: drop every Nth outgoing datagram (2 .. 1000000), counted from the first send; 0 off
    int simulated_reverse_window;                   // development only: reverse each window of W outgoing datagrams (2 .. 64), flushed whole at the end of each send_packets; 0 off
    /** @brief The loopback hub the loopback transport connects through; NULL refuses the loopback transport. */
    struct rocketnet_loopback_hub_t * loopback_hub;
    /** @brief The link MTU list, IP MTUs in bytes, largest first; default the one entry 1500 (sdk/rocketnet_link_mtu.h). */
    int link_mtus[ROCKETNET_MAX_LINK_MTUS];
    /** @brief The entries of link_mtus in use, 1 through ROCKETNET_MAX_LINK_MTUS; default 1. */
    int num_link_mtus;
#if UINTPTR_MAX == UINT64_MAX
    uint32_t revision_3_padding;
#endif
    /** @brief Use low-bandwidth socket buffers from the first open. */
    int low_bandwidth;
};

// a NULL config is a counted no-op
/** @brief Fill a client transport config with its defaults.
 * @param[out] config Receives the defaults; NULL is a counted no-op.
 * @details This function only writes caller-owned storage and does not require library initialization. The caller may edit the result before create. Do not mutate it concurrently with a create call.
 */
void rocketnet_client_transport_default_config( struct rocketnet_client_transport_config_t * config );

// allocation-free constructor memory plan for one built-in transport name.
// Includes SDK allocator requests (alignment/ownership overhead). Excludes OS
// stacks, kernel/libc resources and application memory; this is not a host RAM
// limit. Uses the supplied numeric config exactly (NULL means defaults); no
// environment overlay, key validation, socket probe or budget refusal. Zero
// means invalid geometry, overflow, unknown/custom transport, or transport not built
// for this platform. Query each candidate separately: "auto" and transport lists
// are not concrete plans
/** @brief Measure SDK allocator bytes for one client transport.
 * @param[in] config Numeric settings to measure, or NULL for defaults. Environment overrides are not applied.
 * @param[in] transport One concrete built-in transport name; `auto` and comma-separated candidate lists are not plans.
 * @return The planned SDK allocator bytes, including its alignment and ownership overhead, or 0 for invalid geometry, overflow, an unknown/custom transport, or a transport not built for this platform.
 * @details This is allocation-free and does not validate keys, inspect the environment, probe a socket, or enforce a host memory budget. It excludes OS stacks, kernel, libc, and application memory. Query each candidate separately before choosing a transport. The result is a plan, not a reservation or grant.
 */
uint64_t rocketnet_client_transport_required_memory( const struct rocketnet_client_transport_config_t * config, const char * transport );

// the defaults for a caller whose struct is config_bytes long, a known size of
// the struct. 1 written; 0 refused, nothing written. a NULL config is a
// counted no-op that returns 0
/** @brief Write defaults into a known client config revision.
 * @param[out] config Receives the defaults; NULL is a counted no-op and returns 0.
 * @param[in] config_bytes Size, in bytes, of the caller's config revision.
 * @return 1 when config_bytes is a known revision and the bytes are written; 0 when it is unknown or config is NULL. An unknown size leaves config untouched.
 * @details A known prefix receives defaults for that revision only. This function is allocation-free and may be called before initialization. The caller owns config.
 */
int rocketnet_client_transport_default_config_sized( struct rocketnet_client_transport_config_t * config, size_t config_bytes );

#if ROCKETNET_FIXED_POINT
// time is the game's clock, a rocketnet_time_t (Q32.32 seconds), monotonic; pass the same
#else // #if ROCKETNET_FIXED_POINT
// time is the game's clock, a double in seconds, monotonic; pass the same
#endif // #if ROCKETNET_FIXED_POINT
// clock to every call that takes one. The library never reads a clock of
// its own on these paths, so a game owns time and a test can hold it still

// a NULL connect_token is a counted no-op that returns NULL; a NULL config is
// the default shape
/** @brief Create a client transport using the standard NULL-or-pointer result.
 * @param context [in] Caller-provided allocator context passed to allocations for this transport; NULL is allowed if supported by the configured allocator.
 * @param connect_token [in] Non-NULL complete token of ROCKETNET_CONNECT_TOKEN_BYTES; NULL is a counted no-op and returns NULL.
 * @param config [in] Optional full configuration; NULL selects defaults.
 * @param time [in] Finite monotonic time in seconds.
 * @return A caller-owned transport or NULL on any creation failure. Use create_internal to obtain the specific refusal status.
 */
struct rocketnet_client_transport_t * rocketnet_client_transport_create( void * context, const uint8_t * connect_token, const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time );

// the _ex form: same contract, and when status is not NULL it is written with
// ROCKETNET_STATUS_OK on success and the section-2.1 code of the refusal on
// every failure exit. The non-_ex form is a thin wrapper passing NULL
/** @brief Create a client transport and report the exact refusal status.
 * @param context [in] Caller-provided allocator context passed to allocations for this transport; NULL is allowed if supported by the configured allocator.
 * @param connect_token [in] Non-NULL complete token buffer of ROCKETNET_CONNECT_TOKEN_BYTES.
 * @param config [in] Optional full config; NULL selects defaults.
 * @param time [in] Finite, monotonic time in seconds for the initial update clock.
 * @param status [out] Optional status destination; receives OK on success or the specific failure code on every failure.
 * @return A caller-owned transport on success, or NULL. Failures report INVALID_ARGUMENT, NOT_INITIALIZED, CONFIG_ENV_INVALID, CONFIG_OUT_OF_RANGE, INVALID_TRANSPORT_LIST, INVALID_CONNECT_TOKEN, CONNECT_TOKEN_EXPIRED, NO_TRANSPORT_FOUND, OUT_OF_MEMORY, MUTEX_CREATE_FAILED, or THREAD_CREATE_FAILED. A transport whose open fails an allocation ends the create with OUT_OF_MEMORY and the transport order tries no later candidate (sdk/rocketnet_client_transport.cpp); nothing the create allocated stays live. Call rocketnet_init first and correct the reported cause before retrying.
 * @code
 * // token, context, config, time, and status are supplied by the game.
 * rocketnet_init( NULL, NULL, NULL );
 * struct rocketnet_client_transport_t *client = rocketnet_client_transport_create_internal(context, token, config, time, &status);
 * if (client) { rocketnet_client_transport_update(client, time); rocketnet_client_transport_destroy(client); }
 * rocketnet_term();
 * @endcode
 */
struct rocketnet_client_transport_t * rocketnet_client_transport_create_internal( void * context, const uint8_t * connect_token, const struct rocketnet_client_transport_config_t * config, rocketnet_time_t time, int * status );

// create with a config config_bytes long: a known size is read over the
// defaults and created as above; an unknown size is refused with a log line and
// returns NULL before any other check. a NULL config is the default shape,
// whatever config_bytes says
/** @brief Create a client transport from a versioned config prefix.
 * @param[in] context Opaque pointer passed to callbacks; may be NULL.
 * @param[in] connect_token Server-issued connection token; NULL is a counted misuse and returns NULL.
 * @param[in] config Config prefix to read over defaults; NULL selects defaults regardless of config_bytes.
 * @param[in] config_bytes Size in bytes of config; non-NULL configs require a known revision.
 * @param[in] time Monotonic game-clock time in seconds, using the same clock as later timed calls.
 * @return The transport on success, or NULL when a size is unknown or transport creation is refused.
 * @details The library must be initialized first. An unknown config size is refused before other argument checks. A known-size config follows the ordinary create path, including environment overrides and validation. Destroy the returned object with rocketnet_client_transport_destroy; the object owns its internal allocations.
 * @code
 * struct rocketnet_client_transport_config_t config;
 * rocketnet_client_transport_default_config_sized(&config, sizeof(config));
 * struct rocketnet_client_transport_t * client =
 *     rocketnet_client_transport_create_sized(context, token, &config, sizeof(config), now);
 * @endcode
 */
struct rocketnet_client_transport_t * rocketnet_client_transport_create_sized( void * context, const uint8_t * connect_token, const struct rocketnet_client_transport_config_t * config, size_t config_bytes, rocketnet_time_t time );

/** @brief Request transport shutdown without waiting for worker completion.
 * Call disconnect first to stage a graceful disconnect burst. No producers may
 * access send storage after stop. A caller-stepped transport progresses shutdown
 * through update; a threaded transport progresses on its worker.
 */
void rocketnet_client_transport_stop( struct rocketnet_client_transport_t * client_transport );
/** @brief Check worker quiescence without joining or freeing resources. */
bool rocketnet_client_transport_stopped( const struct rocketnet_client_transport_t * client_transport );
/** @brief Join completed workers and release transport resources synchronously.
 * Requires stopped to be true. Premature calls assert and retain the object.
 */
void rocketnet_client_transport_destroy( struct rocketnet_client_transport_t * client_transport );

// a NULL client_transport is a counted no-op
/** @brief Advance client networking and publish the next receive and acknowledgement batches.
 * @param client_transport [in,out] Created transport; NULL is a counted no-op.
 * @param time [in] Finite monotonic time in seconds, using the same game clock as other timed transport calls.
 * @return Nothing. Call on the main thread, outside concurrent packet-fill phases.
 */
void rocketnet_client_transport_update( struct rocketnet_client_transport_t * client_transport, rocketnet_time_t time );

// a NULL client_transport or packet_data is a counted no-op
/**
 * @brief Queues and flushes one client payload.
 *
 * @param client_transport Client transport; NULL is a counted no-op.
 * @param packet_data Bytes to copy; NULL is a counted no-op.
 * @param packet_bytes Payload length in bytes, from 1 through ROCKETNET_MAX_PACKET_PAYLOAD_BYTES.
 */
void rocketnet_client_transport_send_packet( struct rocketnet_client_transport_t * client_transport, const uint8_t * packet_data, int packet_bytes );

// the copying cursor: pops the next delivered payload into packet_data,
// returning its length, or zero when the update's batch is drained.
// packet_capacity is the caller's buffer size: a payload larger than it is
// refused whole and counted on RECEIVE_CURSOR_TOO_SMALL, never truncated, and the cursor moves on to
// the next payload that fits. Size the buffer by
// rocketnet_client_transport_max_payload_bytes to never refuse

// a NULL client_transport or packet_data is a counted no-op that returns 0
/**
 * @brief Copies the next delivered client payload into a caller buffer.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning zero.
 * @param packet_data Destination buffer; NULL is a counted no-op returning zero.
 * @param packet_capacity Destination capacity in bytes.
 * @return Copied byte count, or zero when drained or no payload fits; oversize payloads are skipped whole and counted.
 */
int rocketnet_client_transport_receive_packet( struct rocketnet_client_transport_t * client_transport, uint8_t * packet_data, int packet_capacity );

// the maximum payload this transport sends -- the connection's payload
// capacity C(P) from its packet size P (sdk/rocketnet_link_mtu.h), which is
// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES at the default packet size and before a
// size is decided -- so a caller can size its buffers without carrying the
// constant around. A start above it is refused; no payload the server sends
// on the connection is larger.

// a NULL client_transport is a counted no-op that returns 0
/**
 * @brief Returns the client payload limit.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning zero.
 * @return The connection's payload capacity in bytes (ROCKETNET_MAX_PACKET_PAYLOAD_BYTES at the default packet size), or zero for NULL.
 */
int rocketnet_client_transport_max_payload_bytes( struct rocketnet_client_transport_t * client_transport );

// the connection's packet size P in wire bytes (sdk/rocketnet_link_mtu.h):
// the size the handshake decided, ROCKETNET_MAX_PACKET_BYTES on the default
// link MTU list, from sending connection response through connected; 0 in
// every other state

// a NULL client_transport is a counted no-op that returns 0
int rocketnet_client_transport_packet_bytes( struct rocketnet_client_transport_t * client_transport );

// the entry of the client's link MTU list that a connection to its server
// at packet_bytes is using (rocketnet_link_mtu_entry): the first, largest,
// entry that gives the server's address family that size; 0 for none.
// A NULL client_transport is a counted no-op that returns 0
int rocketnet_client_transport_link_mtu( struct rocketnet_client_transport_t * client_transport, int packet_bytes );

// the batch behind the copying cursor above: by count and index, and as
// parallel arrays in one call. valid until the next update.

// a NULL client_transport is a counted no-op that returns 0
/**
 * @brief Returns the number of payloads delivered by the last client update.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning zero.
 * @return Payload count; the batch remains valid until the next update.
 */
int rocketnet_client_transport_num_payloads( struct rocketnet_client_transport_t * client_transport );

// a NULL client_transport or payload_bytes is a counted no-op that returns NULL
/**
 * @brief Returns one payload from the last client update.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning NULL.
 * @param payload_index Zero-based index in the latest batch.
 * @param payload_bytes Receives payload length; NULL is a counted no-op returning NULL.
 * @return Borrowed view valid until next update, or NULL for invalid input or index.
 */
uint8_t * rocketnet_client_transport_payload( struct rocketnet_client_transport_t * client_transport, int payload_index, int * payload_bytes );

// a NULL client_transport, payload_data or payload_bytes is a counted no-op that returns 0
/**
 * @brief Returns parallel views of payloads from the last client update.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning zero.
 * @param payload_data Receives array of payload pointers; NULL is a counted no-op returning zero.
 * @param payload_bytes Receives parallel lengths in bytes; NULL is a counted no-op returning zero.
 * @return Payload count; arrays are borrowed and valid until next update.
 */
int rocketnet_client_transport_payloads( struct rocketnet_client_transport_t * client_transport, uint8_t * const ** payload_data, const int ** payload_bytes );

// the client's acquire/commit send family: the same shape, layout and
// threading contract as the server's, minus the client index. NOTE:
// rocketnet_client_transport_send_packet (the convenience above) flushes the ring
// inline and is therefore main-thread only, never during an open fill --
// it is the simple form, not a fill-phase participant

// a NULL client_transport or context is a counted no-op that returns NULL
/**
 * @brief Reserves a client send frame and returns its writable payload start.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning NULL.
 * @param request_bytes Requested capacity in bytes, from 1 through ROCKETNET_MAX_PACKET_PAYLOAD_BYTES.
 * @param context Receives lease metadata, with the payload's capacity in payload_capacity; NULL is a counted no-op returning NULL.
 * @return Writable payload pointer, 16-aligned, with context->payload_capacity bytes behind it, or NULL when reservation fails.
 */
uint8_t * rocketnet_client_transport_start_packet( struct rocketnet_client_transport_t * client_transport, int request_bytes, struct rocketnet_packet_context_t * context );

// validates an active packet lease and returns its payload view. NULL/zero on
// stale, consumed, modified or wrong-owner context. The view expires at finish,
// abort, update, flush or destroy; callers must join before those operations.
// a NULL transport, context or capacity is a counted no-op that returns NULL
/**
 * @brief Validates a client packet lease and returns its writable view.
 *
 * @param transport Client transport that created the lease; NULL is a counted no-op.
 * @param context Unmodified active lease from start_packet; NULL is a counted no-op.
 * @param capacity Receives capacity in bytes; NULL is a counted no-op.
 * @return Borrowed payload pointer, or NULL for invalid lease; view expires at finish, abort, update, flush, or destroy.
 */
uint8_t * rocketnet_client_transport_packet_payload( struct rocketnet_client_transport_t * transport, const struct rocketnet_packet_context_t * context, int * capacity );

// a NULL client_transport or context is a counted no-op that returns 0.
// A lease reset by update, send_packets or stop is caller misuse: finish
// returns 0 in every build, counts one api_misuse and logs, and does not
// assert. An unstarted, consumed, modified or wrong-owner context asserts in
// a debug build and, in every build, returns 0 and counts one api_misuse
/**
 * @brief Seals and stages bytes written into a client packet lease.
 *
 * @param client_transport Client transport that created the lease; NULL is a counted no-op.
 * @param context Active, unmodified lease from start_packet; this call consumes it. A lease reset by update, send_packets or stop returns zero, counts api_misuse and logs in every build. Other invalid leases assert in a debug build and return zero and count api_misuse in every build.
 * @param payload_bytes Initialized byte count, from 1 through reported capacity.
 * @return Sealed wire size, or zero when refused or dropped.
 */
int rocketnet_client_transport_finish_packet( struct rocketnet_client_transport_t * client_transport, struct rocketnet_packet_context_t * context, int payload_bytes );

// a NULL client_transport or context is a counted no-op. A lease reset by
// update, send_packets or stop is caller misuse: abort does nothing in every
// build, counts one api_misuse and logs, and does not assert. An unstarted,
// consumed, modified or wrong-owner context asserts in a debug build and, in
// every build, does nothing and counts one api_misuse
/**
 * @brief Releases an unused client packet lease.
 *
 * @param client_transport Client transport that created the lease; NULL is a counted no-op.
 * @param context Active, unmodified lease to release; NULL is a counted no-op.
 * @return No value. A lease reset by update, send_packets or stop is refused, counted and logged in every build. Other invalid leases assert in a debug build and are refused and counted in every build.
 */
void rocketnet_client_transport_abort_packet( struct rocketnet_client_transport_t * client_transport, struct rocketnet_packet_context_t * context );

// a NULL client_transport is a counted no-op
/**
 * @brief Flushes client packets staged since the previous flush.
 *
 * @param client_transport Client transport; NULL is a counted no-op.
 * @return No value. Call on the main thread after fill threads join.
 */
void rocketnet_client_transport_send_packets( struct rocketnet_client_transport_t * client_transport );

// a NULL client_transport is a counted no-op that returns 0
/** @brief Read the client's current connection state.
 * @param client_transport [in] Created client transport; NULL is a counted no-op.
 * @return A ROCKETNET_CLIENT_TRANSPORT_STATE_* value. NULL returns DISCONNECTED. Read on the main thread outside concurrent update work.
 */
int rocketnet_client_transport_state( struct rocketnet_client_transport_t * client_transport );

// the granted transport, request-vs-granted style: the name of the candidate
// that won the transport order at create ("portable", "msgx"), never the requested
// list. any performance claim attaches to what this returns

// a NULL client_transport is a counted no-op that returns NULL
/**
 * @brief Returns the client transport granted at creation.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning NULL.
 * @return Transport-owned granted transport name, valid until destroy, or NULL.
 */
const char * rocketnet_client_transport_io_name( struct rocketnet_client_transport_t * client_transport );
bool rocketnet_client_transport_network_simulator( struct rocketnet_client_transport_t * client_transport, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent );
bool rocketnet_server_transport_network_simulator( struct rocketnet_server_transport_t * server_transport, int latency_ms, int jitter_ms, int packet_loss_percent, int duplicate_percent );
/** @brief Whether a held connection's packet size can rise: the server's link MTU list gives some address family more than one packet size. False on the default list. */
bool rocketnet_server_transport_packet_bytes_can_rise( const struct rocketnet_server_transport_t * server_transport );
#if ROCKETNET_DEV
/** @brief The link MTU list a transport's protocol holds, for a unit test: its entries written to link_mtus (ROCKETNET_MAX_LINK_MTUS of room), its count returned. */
int rocketnet_client_transport_link_mtus_for_test( const struct rocketnet_client_transport_t * client_transport, int * link_mtus );
int rocketnet_server_transport_link_mtus_for_test( const struct rocketnet_server_transport_t * server_transport, int * link_mtus );
/** @brief Makes the next `sends` link sends through an active simulator take the lock-miss path, for a unit test. */
void rocketnet_server_transport_link_busy_for_test( struct rocketnet_server_transport_t * server_transport, int sends );
/** @brief Makes the next `takes` reads of the link setting meet the simulator's lock held, for a unit test. */
void rocketnet_server_transport_link_setting_busy_for_test( struct rocketnet_server_transport_t * server_transport, int takes );
/** @brief The link sends a development build dropped because the simulator's lock was busy (no public counter: a production build has no link simulator). */
uint64_t rocketnet_server_transport_link_lock_misses_for_test( struct rocketnet_server_transport_t * server_transport );
struct rocketnet_server_transport_io_operations_t;
/** @brief Exchanges the server's io operations and instance with the given pair, for a unit test with a fake staged transport. */
void rocketnet_server_transport_swap_io_for_test( struct rocketnet_server_transport_t * server_transport,
                                                  const struct rocketnet_server_transport_io_operations_t ** operations,
                                                  void ** instance );
/** @brief The budget and the protocol reserve main's last opening gave a send queue, for a unit test (RNSendReserve). */
uint64_t rocketnet_server_transport_fill_budget_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
uint64_t rocketnet_server_transport_send_reserve_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
/** @brief The largest room a send queue has shown at an opening, for the trace check (RNSendReserveCalls seen). */
uint64_t rocketnet_server_transport_send_room_seen_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
/** @brief Marks a client's keep-alive acknowledged or not, so a unit test reaches the own-frame rule of the send reserve (RNSendReserve). */
void rocketnet_server_transport_set_keep_alive_acked_for_test( struct rocketnet_server_transport_t * server_transport, int client_index, int acked );
/** @brief The own frames (RNSendReserve) not yet taken since the budget opened, for a test. */
uint64_t rocketnet_server_transport_fill_own_frames_for_test( const struct rocketnet_server_transport_t * server_transport );
/** @brief The fill's chunked claims, for a unit test (RNSendReserve, the fill lines): a queue's claims; the calling thread's fill line; a fill line's tail word [held:32][tail:32] (line -1: the calling thread's); set a line's word; refuse the next reserve chunk claims; add claims a queue's other fillers hold (wrapping: a negative delta as its two's complement); take claims back, as another filler would, between the next single claim's refusal and its retest; the payload ring's counter; the calling thread's ring chunk [end:32][next:32]; have the next payload ring chunk claims find the line refilled by another thread on it between their look and their install. */
uint64_t rocketnet_server_transport_fill_claims_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
int rocketnet_server_transport_fill_line_for_test( const struct rocketnet_server_transport_t * server_transport );
uint64_t rocketnet_server_transport_fill_tail_for_test( const struct rocketnet_server_transport_t * server_transport, int line, int queue );
void rocketnet_server_transport_set_fill_tail_for_test( struct rocketnet_server_transport_t * server_transport, int line, int queue, uint64_t word );
void rocketnet_server_transport_refuse_fill_chunks_for_test( struct rocketnet_server_transport_t * server_transport, int chunks );
void rocketnet_server_transport_add_fill_claims_for_test( struct rocketnet_server_transport_t * server_transport, int queue, uint64_t claims );
void rocketnet_server_transport_retest_take_back_for_test( struct rocketnet_server_transport_t * server_transport, uint64_t claims );
uint64_t rocketnet_server_transport_payload_ring_count_for_test( const struct rocketnet_server_transport_t * server_transport );
#if ROCKETNET_DEV
/** @brief The payload ring slots taken since the last flush that hold a sealed frame, for the trace check (tests/tla_trace_writer_finish.cpp); call it with no start, finish or abort running. */
uint64_t rocketnet_server_transport_payload_ring_sealed_for_test( const struct rocketnet_server_transport_t * server_transport );
#endif // #if ROCKETNET_DEV
uint64_t rocketnet_server_transport_fill_ring_chunk_for_test( const struct rocketnet_server_transport_t * server_transport );
void rocketnet_server_transport_steal_ring_chunk_for_test( struct rocketnet_server_transport_t * server_transport, int chunks );
/** @brief The rest of a send queue's reserve words, for the trace check (tests/tla_trace_send_reserve.cpp): the game frames staged and the own frames used since the budget opened, and whether a client still holds its own frame. */
uint64_t rocketnet_server_transport_fill_started_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
uint64_t rocketnet_server_transport_fill_own_used_for_test( const struct rocketnet_server_transport_t * server_transport, int queue );
bool rocketnet_server_transport_fill_own_frame_for_test( const struct rocketnet_server_transport_t * server_transport, int client_index );
#endif // #if ROCKETNET_DEV

// a NULL client_transport is a counted no-op that returns 0
/** @brief Read the server-assigned index of the connected client.
 * @param client_transport [in] Created client transport; NULL is a counted no-op.
 * @return The assigned index when connected, -1 before a connection is assigned, and 0 for NULL. Read on the main thread outside update work.
 */
int rocketnet_client_transport_client_index( struct rocketnet_client_transport_t * client_transport );

// a NULL client_transport is a counted no-op
/** @brief Disconnect the client now and return it to DISCONNECTED.
 * When the session keys exist (SENDING_CONNECTION_RESPONSE or CONNECTED), seals
 * a redundant burst of disconnect packets; earlier states simply reset. The
 * connection is reset and the state change is reported to the state-change
 * callback within this call. Without an I/O thread, and outside update, the
 * burst is sent within this call; otherwise it is handed to the I/O thread,
 * retried by the next update when the other send ring is busy, and handed off
 * by destroy at the latest.
 * @param client_transport [in,out] Created transport; NULL is a counted no-op.
 * @return Nothing. Call on the main thread, never during a packet-fill phase.
 */
void rocketnet_client_transport_disconnect( struct rocketnet_client_transport_t * client_transport );

// a NULL client_transport is a counted no-op that returns NULL
const struct rocketnet_counters_t * rocketnet_client_transport_counters( struct rocketnet_client_transport_t * client_transport );

#if ROCKETNET_FIXED_POINT
// the client's connection quality: rtt and jitter as rocketnet_time_t, packet
#else // #if ROCKETNET_FIXED_POINT
// the client's connection quality: rtt and jitter in milliseconds, packet
#endif // #if ROCKETNET_FIXED_POINT
// loss as a percentage, and the last second's packet rates and bandwidth
// both ways. The rates come from elapsed-time buckets (about 4 ms boundary
// resolution) over the trailing second, so the cost per update is flat.
// rtt is the minimum first-ack sample, zero before the first one (standard
// t15.5); jitter and packet loss are computed from the ACK history.
// These numbers feed time synchronization. The cumulative totals count every
// wire datagram and byte over the client's current connection, handshake
// included

struct rocketnet_client_transport_stats_t
{
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t rtt;                                    // round trip time (rocketnet_time_t, Q32.32 seconds)
    rocketnet_time_t jitter;                                 // ACK-history jitter (rocketnet_time_t)
    rocketnet_fixed_t packet_loss_q16;                        // percent, Q48.16
#else // #if ROCKETNET_FIXED_POINT
    float rtt;                                      // round trip time (milliseconds)
    float jitter;                                   // ACK-history jitter (milliseconds)
    float packet_loss;                              // percent
#endif // #if ROCKETNET_FIXED_POINT
    int packets_sent_per_second;
    int packets_received_per_second;
#if ROCKETNET_FIXED_POINT
    rocketnet_fixed_t bandwidth_sent_kbps_q16;                // Q48.16
    rocketnet_fixed_t bandwidth_received_kbps_q16;            // Q48.16
#else // #if ROCKETNET_FIXED_POINT
    float bandwidth_sent_kbps;
    float bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
    uint64_t packets_sent;                          // wire datagrams sent on this connection
    uint64_t packets_received;                      // wire datagrams received on this connection
    uint64_t bytes_sent;                            // wire bytes sent on this connection
    uint64_t bytes_received;                        // wire bytes received on this connection
};

// a NULL client_transport or stats is a counted no-op
void rocketnet_client_transport_stats( struct rocketnet_client_transport_t * client_transport, struct rocketnet_client_transport_stats_t * stats );

void rocketnet_client_transport_set_ack_of_ack( struct rocketnet_client_transport_t * client_transport, bool enabled );

void rocketnet_client_transport_ack_stats( struct rocketnet_client_transport_t * client_transport, struct rocketnet_ack_stats_t * stats );

// the client's delivery notification batch: the packet ids newly
// acknowledged by the last update, valid until the next update. The packet
// id is the one handed out in rocketnet_packet_context_t at start_packet.
// Overflow past the batch's capacity is deferred to a later update rather
// than lost -- the CLIENT_ACKED_BATCH_FULL counter counts each deferral

// a NULL client_transport or packet_ids is a counted no-op that returns 0
/**
 * @brief Returns packet ids acknowledged by the last client update.
 *
 * @param client_transport Client transport; NULL is a counted no-op returning zero.
 * @param packet_ids Receives the transport-owned array; NULL is a counted no-op returning zero.
 * @return Number of ids; array remains valid until next update.
 */
int rocketnet_client_transport_acked_packets( struct rocketnet_client_transport_t * client_transport, const uint64_t ** packet_ids );

// -----------------------------------------
//                   server transport
// -----------------------------------------

// A packet source: type is ROCKETNET_ADDRESS_IPV4
// or ROCKETNET_ADDRESS_IPV6; an IPv4 address is data.ipv4[0..3] in dotted
// order (a.b.c.d), an IPv6 address is data.ipv6[0..7], the eight groups in
// host byte order; port is in host byte order

/** @brief Internet endpoint used by the transports and address helpers.
 * @details IPv4 bytes are in network order; IPv6 groups and the port are in host order. Callers synchronize concurrent access to a shared object.
 */
struct rocketnet_address_t
{
    /** @brief Address bytes or groups selected by type. */
    union
    {
        uint32_t ip;
        uint8_t ipv4[4];
        uint16_t ipv6[8];
    } data;
    /** @brief Port from 0 through 65535; zero means no explicit port. */
    uint16_t port;
    /** @brief ROCKETNET_ADDRESS_NONE, ROCKETNET_ADDRESS_IPV4, or ROCKETNET_ADDRESS_IPV6. */
    uint8_t type;
};

// the server is configured explicitly. rocketnet_server_transport_default_config gives
// the shape with no keys -- create refuses it until keys are supplied
// (through the struct or through the env surface), because default keys are
// how every deployment of a protocol ends up sharing one identity.
// rocketnet_server_transport_dev_config fills the published
// development keys and test filter for local work, loudly. NULL config is
// the default shape. Each server transport has its own network thread count
// (num_xdp_threads, num_gso_workers, num_io_uring_workers, num_rio_lanes,
// num_iocp_completion_workers, num_iocp_send_threads,
// num_msgx_transmit_workers; sdk/rocketnet_network_threads.h): zero is that
// transport's measured default, a value outside its range is refused loudly at
// create, never clamped, and the portable transport has none. num_os_cpus
// configures the Linux transports' core layout: cpu 0 is the OS's, unless a
// gso, io_uring or portable transport's *_reserve_cpu_0 is
// ROCKETNET_CPU_0_NOT_RESERVED, which puts that transport's thread q on cpu q
// (rocketnet.h, rocketnet_server_config_t).
//
// public_address, empty by default, displaces the create call's address
// parameter when set, so the address the transport list verifies, the
// address the transport binds and the address connect tokens validate
// against are always the same one. It has no environment override.
//
// The handshake deadline is fixed at the challenge, never refreshed, and
// discharged on connect

/** @brief Settings used to create a server transport.
 * @details Members document defaults and ranges. Creation applies defaults, this struct, then nonempty environment overrides; invalid values are refused. The caller owns the config and its buffers.
 * @par Threading
 * Do not mutate the config concurrently with a create call.
 */
struct rocketnet_server_transport_config_t
{
    /** @brief Title protocol identifier carried by connect tokens. */
    uint64_t protocol_id;
    /** @brief Maximum simultaneous clients; 1 through ROCKETNET_MAX_CLIENTS, default 1000. */
    int max_clients;                                // 1 .. ROCKETNET_MAX_CLIENTS; default 1000
    /** @brief Per-title 4-byte packet filter; clients with a different value cannot connect. */
    uint8_t packet_filter[4];
    /** @brief 32-byte server key the server's connect tokens are sealed under; override logs redact it. */
    uint8_t server_key[32];                         // secret: logged redacted
    /** @brief XDP threads, one per NIC queue; zero selects ROCKETNET_XDP_DEFAULT_THREADS, otherwise 1 through 1024. */
    int num_xdp_threads;                            // 1 .. 1024; 0 is the default (sdk/rocketnet_network_threads.h)
    /** @brief Cpus left for the operating system on Linux, from cpu 0: the xdp, gso, io_uring and portable network threads start at cpu num_os_cpus; zero reads as 1, otherwise 1 through 256. */
    int num_os_cpus;                                // 1 .. 256; 0 is the transport default
    /** @brief Ordered transport candidate list; defaults to auto. */
    char transport[ROCKETNET_TRANSPORT_STRING_LENGTH];    // the candidate list; default "auto"
    /** @brief NUL-terminated advertised address; an empty string uses the create address. */
    char public_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    /** @brief Maximum client inactivity in seconds; 1 through 3600, default 60. */
    int max_timeout_seconds;                        // 1 .. 3600; default 60
    /** @brief Fixed handshake deadline in seconds; 1 through 60, default 5. */
    int handshake_deadline_seconds;                 // 1 .. 60; default 5
    uint64_t token_epoch_unix_seconds;                      // unix seconds at the game clock's zero for the token check; 0 reads the wall clock
    int simulated_loss_percent;                     // development only: simulated loss 0..100, 0 off
    int simulated_latency_ms;                       // development only: simulated latency ms, 0 off
    int simulated_jitter_ms;                        // development only: simulated jitter ms, 0 off
    int simulated_duplicate_percent;                // development only: simulated duplicate 0..100, 0 off
    int simulated_drop_every_nth;                   // development only: drop every Nth outgoing datagram (2 .. 1000000), counted from the first send; 0 off
    int simulated_reverse_window;                   // development only: reverse each window of W outgoing datagrams (2 .. 64), flushed whole at the end of each send_packets; 0 off
    /** @brief The other family's advertised address on the same port; empty serves one family. */
    char second_public_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    /** @brief Whole-server disconnect notification packets sealed per update; 1 through 1024, default 64. */
    int disconnect_packets_per_update;
    /** @brief Cookie-validated connection requests processed per update; 1 through 1024, default 16. */
    int handshakes_per_update;
    /** @brief The loopback hub the loopback transport serves through; NULL refuses the loopback transport. */
    struct rocketnet_loopback_hub_t * loopback_hub;
    /** @brief The local IPv4 address the server binds, with no port; empty binds the IPv4 wildcard. */
    char bind_ipv4_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    /** @brief The local IPv6 address the server binds, with no port; empty binds the IPv6 wildcard. */
    char bind_ipv6_address[ROCKETNET_MAX_ADDRESS_STRING_LENGTH];
    /** @brief gso queue workers; zero selects ROCKETNET_GSO_DEFAULT_WORKERS, otherwise 1 through 32. */
    int num_gso_workers;
    /** @brief io_uring workers; zero selects ROCKETNET_IO_URING_DEFAULT_WORKERS, otherwise 1 through 32. */
    int num_io_uring_workers;
    /** @brief RIO lanes; zero selects ROCKETNET_RIO_DEFAULT_LANES (one on a wildcard bind), otherwise 1 through 32. */
    int num_rio_lanes;
    /** @brief IOCP completion workers; zero selects ROCKETNET_IOCP_DEFAULT_COMPLETION_WORKERS (one on a wildcard bind), otherwise 1 through 32. */
    int num_iocp_completion_workers;
    /** @brief IOCP send threads; zero selects ROCKETNET_IOCP_DEFAULT_SEND_THREADS (at most the send lanes), otherwise 1 through 16 and at most the send lanes. */
    int num_iocp_send_threads;
    /** @brief macOS msgx transmit workers; zero selects ROCKETNET_MSGX_DEFAULT_TRANSMIT_WORKERS, otherwise 1 through 16. */
    int num_msgx_transmit_workers;
    /** @brief gso (Linux): zero or ROCKETNET_CPU_0_RESERVED keeps cpu 0 for the OS (worker q on cpu num_os_cpus + q); ROCKETNET_CPU_0_NOT_RESERVED puts worker q on cpu q. */
    int gso_reserve_cpu_0;
    /** @brief io_uring (Linux): as gso_reserve_cpu_0. */
    int io_uring_reserve_cpu_0;
    /** @brief portable on Linux: as gso_reserve_cpu_0, for its send (0) and receive (1) workers. */
    int portable_reserve_cpu_0;
    /** @brief The link MTU list, IP MTUs in bytes, largest first; default the one entry 1500 (sdk/rocketnet_link_mtu.h). */
    int link_mtus[ROCKETNET_MAX_LINK_MTUS];
    /** @brief The entries of link_mtus in use, 1 through ROCKETNET_MAX_LINK_MTUS; default 1. */
    int num_link_mtus;
#if UINTPTR_MAX == UINT32_MAX
    uint32_t revision_9_padding;    // Keep the old tail padding inside the old prefix on wasm32.
#endif
    /** @brief Minimum payload ring slots on buffered transports, 0 through 32768. Zero keeps automatic sizing. */
    int payload_ring_packets;
    uint32_t revision_10_padding;
    /** @brief Size sockets and transport queues for low-bandwidth traffic. */
    int low_bandwidth;
};

/** @brief Resolves the local address a server transport binds from its config and served address.
 * @param[in] config The resolved config: bind_ipv4_address and bind_ipv6_address are read.
 * @param[in] public_address The served address (the first family when the server serves both).
 * @param[in] serves_both Nonzero when the server serves both families on one dual-stack socket.
 * @param[out] bind_address Receives the address to bind, on the served port.
 * @param[out] status Receives ROCKETNET_STATUS_INVALID_ADDRESS on a refusal; may be NULL.
 * @return true resolved, logged as "server transport binds ..."; false refused, with one log line naming why.
 * @details Unset binds the family's wildcard (both families: the IPv6 wildcard). Refused: an address that does not parse, of the other family, with a port, multicast or the IPv4 broadcast; a bind address for a family not served; any bind address when serves_both.
 */
bool rocketnet_server_transport_resolve_bind_address( const struct rocketnet_server_transport_config_t * config, const struct rocketnet_address_t * public_address,
                                                      int serves_both, struct rocketnet_address_t * bind_address, int * status );

/**
 * @brief Drops a bind address the environment set for a family the server cannot bind specifically.
 *
 * @param[in,out] config The config after the environment pass.
 * @param[in] ipv4_before bind_ipv4_address before the environment pass.
 * @param[in] ipv6_before bind_ipv6_address before the environment pass.
 * @param[in] binds_ipv4 Nonzero when the server serves IPv4 alone, so an IPv4 bind address applies.
 * @param[in] binds_ipv6 Nonzero when the server serves IPv6 alone, so an IPv6 bind address applies.
 * @details The environment is ambient, set once for a whole host or test run, so ROCKETNET_SERVER_BIND_IPV4_ADDRESS and ROCKETNET_SERVER_BIND_IPV6_ADDRESS apply only to a server of that one family: for another family, and for either on a server of both families, the field goes back to its value before the environment pass, with one log line. The environment never makes a server fail to start that way. A config field set there is still refused by rocketnet_server_transport_resolve_bind_address.
 */
void rocketnet_server_transport_ignore_ambient_bind( struct rocketnet_server_transport_config_t * config, const char * ipv4_before, const char * ipv6_before, int binds_ipv4,
                                                     int binds_ipv6 );

// a NULL config is a counted no-op
/** @brief Fill a server transport config with its defaults.
 * @param[out] config Receives the defaults; NULL is a counted no-op.
 * @details This writes caller-owned storage and does not require initialization. Edit the result before creating a server; do not mutate it concurrently with creation.
 */
void rocketnet_server_transport_default_config( struct rocketnet_server_transport_config_t * config );

// the defaults for a caller whose struct is config_bytes long, a known size of
// the struct. 1 written; 0 refused, nothing written. a NULL config is a
// counted no-op that returns 0
/** @brief Write defaults into a known server config revision.
 * @param[out] config Receives the defaults; NULL is a counted no-op and returns 0.
 * @param[in] config_bytes Size, in bytes, of the caller's config revision.
 * @return 1 when config_bytes is a known revision and the bytes are written; 0 when it is unknown or config is NULL. An unknown size leaves config untouched.
 * @details A known prefix receives defaults for that revision only. This is allocation-free and may be called before initialization; the caller owns config.
 */
int rocketnet_server_transport_default_config_sized( struct rocketnet_server_transport_config_t * config, size_t config_bytes );

// a NULL config is a counted no-op
/** @brief Fill a server config with the development key set.
 * @param[out] config Receives the defaults and published development keys; NULL is a counted no-op.
 * @details This helper selects the built-in development posture. It does not create a transport. Use only in builds that enable development support; the caller owns the resulting config and must supply production keys for production servers.
 */
void rocketnet_server_transport_dev_config( struct rocketnet_server_transport_config_t * config );

// allocation-free constructor memory plan for one built-in transport name.
// Includes SDK allocator requests (alignment/ownership overhead and transient
// worker shims) plus XDP UMEM. Excludes OS stacks, kernel/libbpf/libxdp resources,
// loader/libc bookkeeping and application memory; this is not a host RAM limit.
// Uses the supplied numeric config exactly (NULL means defaults); no environment
// overlay, key validation, socket probe or budget refusal. Zero means invalid
// geometry, overflow, unknown/custom transport, or transport not built for this platform.
// Query each candidate separately: "auto" and transport lists are not concrete plans
/** @brief Measure SDK allocator bytes for one server transport.
 * @param[in] config Numeric server settings to measure, or NULL for defaults. Environment overrides are not applied.
 * @param[in] transport One concrete built-in transport name; `auto` and candidate lists are not plans.
 * @return The planned request bytes (SDK allocator plus XDP UMEM or RIO registered storage where applicable), or 0 for invalid geometry, overflow, an unknown/custom transport, or a transport not built for this platform.
 * @details This is allocation-free and does not validate keys, inspect environment overrides, probe sockets, or enforce a host memory budget. It excludes OS stacks, kernel/libbpf/libxdp resources, libc bookkeeping, and application memory. It measures one transport candidate; the result is not a reservation or grant.
 */
uint64_t rocketnet_server_transport_required_memory( const struct rocketnet_server_transport_config_t * config, const char * transport );

// allocation-free whole-host memory estimate for one built-in transport name: the
// required_memory plan plus the kernel-facing memory the transport requests. Each
// component is a request, never a grant: allocator_bytes is the SDK allocator
// plan (required_memory minus UMEM and RIO registered storage); umem_bytes is XDP UMEM, the frame memory,
// equal to the plan's; the socket buffer fields sum the SO_SNDBUF and SO_RCVBUF
// sizes asked of every socket the transport opens; xdp_ring_bytes is the AF_XDP
// RX and TX descriptor rings asked of every XDP socket; thread_stack_bytes is
// worker_threads x thread_stack_bytes_per_thread, the stack each transport thread
// is created with (the platform default: the transport passes no stack size), as
// reserved address space. registered_region_bytes is the RIO registered region,
// one SDK-allocator block, counted apart from allocator_bytes, that RIO locks
// once registered (on Windows every block is committed when allocated, so the
// whole plan is committed at create). total_bytes is the sum of the seven byte components
// and is at least required_memory. exclusions names, in static strings, what
// the library cannot know and does not count. Same config and transport rules as
// required_memory: NULL config means defaults; false (and a zeroed estimate)
// means no plan. A NULL estimate is a counted misuse that returns false

/** @brief Component breakdown of a requested host-memory estimate.
 * @details Each byte value is a requested amount, not a kernel grant or a host-memory cap. The exclusions array points to process-lifetime strings.
 */
struct rocketnet_host_memory_estimate_t
{
    /** @brief SDK allocator bytes excluding XDP UMEM. */
    uint64_t allocator_bytes;
    /** @brief Requested XDP UMEM bytes. */
    uint64_t umem_bytes;
    /** @brief Requested RIO registered-region bytes (one SDK-allocator block, locked by registration). */
    uint64_t registered_region_bytes;
    /** @brief Sum of requested socket send-buffer bytes. */
    uint64_t socket_send_buffer_bytes;
    /** @brief Sum of requested socket receive-buffer bytes. */
    uint64_t socket_receive_buffer_bytes;
    /** @brief Requested AF_XDP RX and TX descriptor-ring bytes. */
    uint64_t xdp_ring_bytes;
    /** @brief Total reserved address space for worker thread stacks. */
    uint64_t thread_stack_bytes;
    /** @brief Platform-default stack bytes attributed to each worker thread. */
    uint64_t thread_stack_bytes_per_thread;
    /** @brief Sum of all byte components. */
    uint64_t total_bytes;
    /** @brief Number of sockets included in the estimate. */
    int sockets;
    /** @brief Number of worker threads included in the estimate. */
    int worker_threads;
    /** @brief Number of process-lifetime strings in exclusions. */
    int num_exclusions;
    /** @brief Process-lifetime descriptions of memory excluded from the estimate. */
    const char * exclusions[ROCKETNET_HOST_MEMORY_MAX_EXCLUSIONS];
};

/** @brief Estimate memory requests made by one server transport.
 * @param[in] config Numeric server settings, or NULL for defaults; environment overrides are not applied.
 * @param[in] transport One concrete built-in transport name; NULL or an unsupported transport makes the call fail.
 * @param[out] estimate Receives the estimate; NULL is counted misuse and returns false. On failure the struct remains zeroed.
 * @return true with a populated estimate, or false when the transport/config has no valid plan, arithmetic overflows, or estimate is NULL.
 * @details This allocation-free estimate separates SDK allocator bytes, UMEM, RIO registered storage, requested socket buffers or XDP rings, and worker stack address space. They are requests, not grants. Exclusions point to static strings whose storage remains valid for the process lifetime. This is not a host RAM limit.
 */
bool rocketnet_server_transport_host_memory_estimate( const struct rocketnet_server_transport_config_t * config, const char * transport, struct rocketnet_host_memory_estimate_t * estimate );

// a NULL public_address_string is a counted no-op that returns NULL; a NULL
// config is the default shape
/** @brief Create a server transport using the standard NULL-or-pointer result.
 * @param context [in] Caller-provided allocator context passed to allocations for this transport; NULL is allowed if supported by the configured allocator.
 * @param public_address_string [in] Non-NULL numeric address; port zero requests dynamic binding when supported by the selected transport.
 * @param config [in] Optional full configuration; NULL selects defaults and does not supply production keys.
 * @return A caller-owned transport or NULL on any creation failure. Use create_internal to obtain the specific refusal status.
 * @details A create that fails after its I/O worker started stops that worker and waits for it to exit before it returns NULL, with no deadline: the transport is freed only once its worker no longer owns it. rocketnet_server_start bounds that wait at one second and keeps the transport in the server instead (rocketnet.h).
 */
struct rocketnet_server_transport_t * rocketnet_server_transport_create( void * context, const char * public_address_string, const struct rocketnet_server_transport_config_t * config );

// as rocketnet_server_transport_create, with the exact section-2.1 code
// written to *status on every return path when status is not NULL
// (ROCKETNET_STATUS_OK on success, a non-zero ROCKETNET_STATUS_* on failure).
// A failure logs one rocketnet_error line, except the link-simulator
// OUT_OF_MEMORY and MUTEX_CREATE_FAILED exits, which return without logging;
// the non-_ex form passes NULL
/** @brief Create a server transport and report the exact refusal status.
 * @param context [in] Caller-provided allocator context passed to allocations for this transport; NULL is allowed if supported by the configured allocator.
 * @param public_address_string [in] Non-NULL numeric bind/public address with optional port; port zero requests a dynamically assigned port when the selected transport supports it.
 * @param config [in] Optional full server configuration; NULL selects defaults, which require application keys.
 * @param time [in] Finite monotonic initial time in seconds.
 * @param status [out] Optional status destination; receives OK or the specific refusal code.
 * @return A caller-owned server transport on success, or NULL. Failures report INVALID_ARGUMENT, NOT_INITIALIZED, CONFIG_ENV_INVALID, CONFIG_OUT_OF_RANGE, MISSING_KEYS, INVALID_PROTOCOL_ID, DEV_KEYS_IN_PRODUCTION, TEST_PACKET_FILTER_IN_PRODUCTION, INVALID_TRANSPORT_LIST, INVALID_ADDRESS, TRANSPORT_PORT_ZERO_UNSUPPORTED, TRANSPORT_FAMILIES_UNSUPPORTED, NO_TRANSPORT_FOUND, OUT_OF_MEMORY, MUTEX_CREATE_FAILED, or THREAD_CREATE_FAILED. TRANSPORT_FAMILIES_UNSUPPORTED is the status when every candidate that opened refused because it cannot serve both named families. A transport whose open fails an allocation ends the create with OUT_OF_MEMORY and the transport order tries no later candidate; nothing the create allocated stays live. Correct the reported cause before retrying. Every failure logs an error line except two: when a simulated loss, latency, jitter, or duplicate setting is non-zero, a failed link-simulator allocation (OUT_OF_MEMORY) or a failed link-simulator mutex creation (MUTEX_CREATE_FAILED) returns without logging.
 * @code
 * // context, address, config, status, time, and dt are supplied by the game.
 * rocketnet_init( NULL, NULL, NULL );
 * struct rocketnet_server_transport_t *server = rocketnet_server_transport_create_internal(context, address, config, time, &status);
 * if (server) { rocketnet_server_transport_stop(server); while (rocketnet_server_transport_state(server) != ROCKETNET_SERVER_TRANSPORT_STOPPED) { time += dt; rocketnet_server_transport_update(server, time); } rocketnet_server_transport_destroy(server); }
 * rocketnet_term();
 * @endcode
 */
struct rocketnet_server_transport_t * rocketnet_server_transport_create_internal( void * context, const char * public_address_string, const struct rocketnet_server_transport_config_t * config, rocketnet_time_t time, int * status );

// create with a config config_bytes long: a known size is read over the
// defaults and created as above; an unknown size is refused with a log line and
// returns NULL before any other check. a NULL config is the default shape,
// whatever config_bytes says
/** @brief Create a server transport from a versioned config prefix.
 * @param[in] context Opaque pointer passed to callbacks; may be NULL.
 * @param[in] public_address_string Public bind/advertise address; NULL is counted misuse and returns NULL.
 * @param[in] config Config prefix to read over defaults; NULL selects defaults regardless of config_bytes.
 * @param[in] config_bytes Size in bytes of config; non-NULL configs require a known revision.
 * @return The transport on success, or NULL when the size is unknown or creation is refused.
 * @details The library must be initialized first. Unknown sizes are refused before other argument checks. A known-size config follows ordinary server creation, including environment overrides and validation. Stop and destroy the returned object according to the transport lifecycle; it owns its internal allocations.
 */
struct rocketnet_server_transport_t * rocketnet_server_transport_create_sized( void * context, const char * public_address_string, const struct rocketnet_server_transport_config_t * config, size_t config_bytes );

// a NULL server_transport is a counted no-op
/** @brief Release a stopped server transport and its owned resources.
 * @param server_transport [in] Transport returned by a create function; NULL is a counted no-op.
 * @return Nothing. Call stop, then poll stopped before destroying.
 */
void rocketnet_server_transport_destroy( struct rocketnet_server_transport_t * server_transport );      // stop and wait for stopped first

// a NULL server_transport is a counted no-op
/** @brief Request an orderly server stop.
 * @param server_transport [in,out] Created server transport; NULL is a counted no-op.
 * @return Nothing. Poll stopped until true, then destroy.
 * @details The transport is STOPPING on return. The disconnect bursts still
 * waiting leave first, as many each step as the transport has room for: this
 * call is the first step, and each later stopped, state or update call while
 * any is waiting is the next. The transport's I/O is told to stop once the
 * last of them is flushed and the transport reports every flushed send
 * finished (proofs/tla/ServerStopSpread.tla).
 */
void rocketnet_server_transport_stop( struct rocketnet_server_transport_t * server_transport );
/** @brief True once a stop has completed: every waiting disconnect burst
 * handed to the transport and its workers exited.
 * @details While disconnect bursts wait, each call is one bounded stop step
 * (the transport's room in seals and one flush); it never waits.
 */
bool rocketnet_server_transport_stopped( const struct rocketnet_server_transport_t * server_transport );

// a NULL server_transport is a counted no-op that returns 0
/** @brief Read the server lifecycle state.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @return RUNNING, STOPPING, or STOPPED; NULL returns RUNNING's numeric value (zero). Read on the main thread outside update work.
 */
int rocketnet_server_transport_state( struct rocketnet_server_transport_t * server_transport );

// the port the transport actually bound. A public address string carrying
// port zero asks the kernel for an ephemeral port at create; the granted
// port is adopted into the advertised address -- so connect tokens minted
// for it validate -- and this reads it back. Tests and single-box tools
// build their token address from it instead of hardcoding a port;
// production servers know their public address already.
//
// Port-zero discovery is a per-transport property: a transport whose create binds
// the port it is given and discovers nothing -- the XDP transport -- refuses a
// port-zero address at create, loudly, before it binds anything. An "auto"
// transport order falls past it to a transport that does discover, and only a pin on a
// non-discovering transport refuses the create outright. The portable, msgx and
// GSO transports discover; the XDP transport does not. So this returns either the
// port the public address carried, or the port a discovering transport was
// granted

// a NULL server_transport is a counted no-op that returns 0
/** @brief Return the port the server transport bound.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @return The bound port in host byte order; zero for NULL. A configured port of zero is supported only by transports that can discover the bound port.
 */
uint16_t rocketnet_server_transport_port( struct rocketnet_server_transport_t * server_transport );

struct rocketnet_address_t;

// the address the running transport advertises for one family
// (ROCKETNET_ADDRESS_IPV4 or ROCKETNET_ADDRESS_IPV6), the bound port filled
// in: the one connect tokens name. false, *address untouched, when the
// transport does not serve that family or is not running
bool rocketnet_server_transport_advertised_address( struct rocketnet_server_transport_t * server_transport, int family, struct rocketnet_address_t * address );

// the granted transport, request-vs-granted style: the name of the candidate
// that won the transport order at create ("xdp", "gso", "msgx", "portable"), never
// the requested list. the 1000s-of-players claims attach to the granted
// tier this returns, not the requested one -- one log line at create names
// the same grant and why every earlier candidate refused

// a NULL server_transport is a counted no-op that returns NULL
/**
 * @brief Returns the server transport granted at creation.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning NULL.
 * @return Transport-owned granted transport name, valid until destroy, or NULL.
 */
const char * rocketnet_server_transport_io_name( struct rocketnet_server_transport_t * server_transport );

// the commit barrier for host processes that must never commit an XDP data
// plane (test harnesses, smokes): installed once, the xdp transport's create
// refuses before its first act; the non-mutating pre-flight stays
// reachable. a no-op on platforms without the xdp transport

/**
 * @brief Prevents XDP transports from committing a data plane in this process.
 *
 * @return No value. Install before XDP server creation; XDP create refuses before commit while preflight remains available.
 */
void rocketnet_forbid_xdp_commit( void );

// a NULL server_transport is a counted no-op
/** @brief Advance server networking and publish this update's payload and acknowledgement batches.
 * @param server_transport [in,out] Created transport; NULL is a counted no-op.
 * @param time [in] Finite monotonic time in seconds, from the same application clock used for other timed calls.
 * @return Nothing. Call on the main thread, outside concurrent packet-fill phases.
 */
void rocketnet_server_transport_update( struct rocketnet_server_transport_t * server_transport, rocketnet_time_t time );

// update, split so the game's jobs apply the received acks: update_receive,
// then update_client_acks once per client on any threads, then
// update_finish. update is the same three calls with no client taken, and
// gives the same result. Between update_receive and update_finish nothing
// else runs on the transport.

/** @brief The first part of update: read and process received packets, queuing each client's acks.
 * @param server_transport [in,out] Created transport; NULL is a counted no-op.
 * @param time [in] As update's.
 * @return Nothing. Main thread, outside fill phases; a receive with the last one unfinished finishes it first and counts as misuse.
 */
void rocketnet_server_transport_update_receive( struct rocketnet_server_transport_t * server_transport, rocketnet_time_t time );
/** @brief Applies one client's queued acks, from any thread, between update_receive and update_finish.
 * @param server_transport [in,out] The transport update_receive opened.
 * @param client_index [in] 0 to max_clients - 1. Calls for different clients may run at once; a second call for one client finds nothing.
 * @return The ack blocks applied. Outside the open phase, or with a bad index: 0 and counted as misuse.
 */
int rocketnet_server_transport_update_client_acks( struct rocketnet_server_transport_t * server_transport, int client_index );
/** @brief The rest of update: every client not yet applied, the acked batch, timeouts, keep-alives and acks.
 * @param server_transport [in,out] Created transport; NULL is a counted no-op.
 * @return Nothing. Main thread, after the jobs that called update_client_acks have joined. Without an open receive it does nothing.
 */
void rocketnet_server_transport_update_finish( struct rocketnet_server_transport_t * server_transport );

// internal message-layer boundary: opens the shared disconnect allowance before pre-link kicks
void rocketnet_server_transport_begin_message_update( struct rocketnet_server_transport_t * server_transport );

#if ROCKETNET_DEV
// unit tests only: supplies token-validation Unix time so update reads no wall clock
void rocketnet_server_transport_set_test_timestamp( struct rocketnet_server_transport_t * server_transport, uint64_t timestamp );
#endif // #if ROCKETNET_DEV

// the payloads delivered by the last update, valid until the next update.
// Iterated by index so the storage behind them stays the library's own --
// its layout and its capacity are not part of this surface. Each payload is
// at most ROCKETNET_MAX_PACKET_PAYLOAD_BYTES.
//
/**
 * @brief Returns the number of payloads delivered by the last server update.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @return Payload count; batch remains valid until next update.
 */
//     int num_payloads = rocketnet_server_transport_num_payloads( server );
//     for ( int i = 0; i < num_payloads; i++ )
//     {
//         int client_index, payload_bytes;
/**
 * @brief Returns one payload delivered by the last server update.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning NULL.
 * @param payload_index Zero-based index in the latest batch.
 * @param client_index Receives associated slot index; NULL is a counted no-op returning NULL.
 * @param payload_bytes Receives payload length; NULL is a counted no-op returning NULL.
 * @return Borrowed view valid until next update, or NULL for invalid input or index.
 */
//         uint8_t * payload = rocketnet_server_transport_payload( server, i, &client_index, &payload_bytes );
//         ...
//     }

// a NULL server_transport is a counted no-op that returns 0
int rocketnet_server_transport_num_payloads( struct rocketnet_server_transport_t * server_transport );

// a NULL server_transport, client_index or payload_bytes is a counted no-op that returns NULL
uint8_t * rocketnet_server_transport_payload( struct rocketnet_server_transport_t * server_transport, int payload_index, int * client_index, int * payload_bytes );

// the whole receive batch as parallel arrays in one call, valid until the
// next update -- the zero-per-item form of the accessors above, for
// bindings and tight loops. Returns the number of payloads

// a NULL server_transport, client_index, payload_data or payload_bytes is a counted no-op that returns 0
/**
 * @brief Returns parallel views of payloads delivered by the last server update.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @param client_index Receives slot indices parallel to payload arrays.
 * @param payload_data Receives pointers to payload bytes.
 * @param payload_bytes Receives lengths in bytes.
 * @return Payload count; arrays are borrowed and valid until next update.
 */
int rocketnet_server_transport_payloads( struct rocketnet_server_transport_t * server_transport, const int ** client_index, uint8_t * const ** payload_data, const int ** payload_bytes );

// the connection id of each payload in the batch, parallel to the client
// index array of rocketnet_server_transport_payloads and valid until the next
// update: the connection the payload was received for, which differs from
// rocketnet_server_transport_client_connection_id when the slot was released
// and reassigned later in the same update. Returns the number of payloads

// a NULL server_transport or connection_id is a counted no-op that returns 0
/**
 * @brief Returns connection ids parallel to the last server payload batch.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @param connection_id Receives parallel id array; NULL is a counted no-op returning zero.
 * @return Number of ids; array is valid until next update.
 */
int rocketnet_server_transport_payload_connection_ids( struct rocketnet_server_transport_t * server_transport, const uint64_t ** connection_id );

// the send surface is acquire, write, commit: start_packet hands back the
// payload pointer, 16-aligned, with context->payload_capacity bytes behind
// it, a multiple of eight, so any word-based serializer roots there
// directly. The wire header in front of the payload is the transport's own
// and is never the caller's to write. finish_packet seals it in place
// on the calling thread and stages it. Nothing is copied at any step; the
// packet is encrypted where it was written. send_packets flushes
// everything staged.
//
// request_bytes declares the capacity the caller needs, from 1 through
// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES; a larger request is refused. Every
// frame is a real wire frame: written in place, sealed in place, zero
// copies. The context's packet_id surfaces in the acked batch when the
// packet is acknowledged; a lost packet is never resent by the transport.
//
// The context's payload_capacity reports the frame's real capacity, the
// wire capacity, never the request itself: a caller may write up to it.
//
// update, send_packets and stop each reset the packet-lease epoch before
// they do their own work, and none of them may run while a fill is open.
// A finish_packet or abort_packet of a lease that reset already retired is
// caller misuse: finish returns 0 and abort does nothing, in every build,
// and each counts one api_misuse and logs. Neither asserts, and finish does
// not seal the frame. The lease does not outlive the reset. A context that
// was never started, already consumed, aborted, modified, or owned by
// another transport asserts in a debug build, and in every build finish
// returns 0, abort does nothing, and each counts one api_misuse.
//
// Threading contract: update and send_packets run on the main thread, and
// so do disconnect, disconnect_client and stop -- never while a fill is
// open. start_packet, finish_packet and abort_packet may run on any number
// of game threads strictly between an update and the following
// send_packets, and the handoff between fill and flush must be a
// synchronizing operation (a join or a barrier), not a wall-clock wait.
// Call send_packets after each joined fill phase. There is no required frame,
// update, send or ACK rate. When staged packets actually leave is per
// transport, and a caller owns only the guarantee: everything staged before
// send_packets is sent by it, and nothing is guaranteed sent without it.
// Code against the guarantee, not a transport's eagerness. Calling
// send_packets again without newly staged packets is a no-op. The fields of the
// context are read-only to the caller. The transport privately owns and checks
// all metadata; a copy can be consumed once, and stale, modified or wrong-owner
// contexts are refused before dereferencing a frame. packet_id is an opaque,
// process-unique lease identifier. Active payload views expire at
// finish/abort or the next update/flush; raw pointers cannot be revoked.
//
// finish_packet returns the sealed wire size, or zero when the packet was
// dropped instead (payload out of range, the connection gone, or a wire
// frame it could not reserve). The server assigns its session sequence only
// after finish accepts the payload and reserves every wire frame, so a
// refused or dropped finish takes no sequence, preserving contiguous accepted
// server session sequencing. USAGE.md carries the worked arithmetic

/** @brief Describes a reserved packet payload lease.
 *
 * The transport fills this output structure at start_packet. Treat its fields
 * as read-only and pass the same, unmodified object to packet_payload, finish
 * or abort. Its frame and payload view are borrowed and expire when the lease
 * is consumed or the transport is updated, flushed or destroyed.
 */
struct rocketnet_packet_context_t
{
    /** @brief The transport's own: the whole wire frame of the lease. Write at the pointer start_packet returns, never here. */
    uint8_t * frame;
    /** @brief The transport's own: byte offset from frame to the payload start_packet returns. */
    int payload_index;
    /** @brief Writable payload capacity in bytes. */
    int payload_capacity;
    /** @brief Opaque id used to match this payload with an ACK. */
    uint64_t packet_id;
    /** @brief First wire sequence, populated by server finish_packet or client start_packet. */
    uint64_t sequence;
    /** @brief Server slot index for a server lease; -1 for a client lease. */
    int client_index;
};

struct rocketnet_fill_phase_t;
/**
 * @brief The transport's fill-phase check (sdk/rocketnet_fill_phase.h), which the message layer above it brackets its own main-thread operations and fill calls with.
 *
 * @param server_transport Server transport; NULL returns NULL.
 * @return The transport's fill phase, valid for the transport's life.
 */
struct rocketnet_fill_phase_t * rocketnet_server_transport_fill_phase( struct rocketnet_server_transport_t * server_transport );

// a NULL server_transport or context is a counted no-op that returns NULL
/**
 * @brief Reserves a send frame for one connected server client and returns its writable payload.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning NULL.
 * @param client_index Connected client slot index.
 * @param request_bytes Requested capacity in bytes, from 1 through ROCKETNET_MAX_PACKET_PAYLOAD_BYTES.
 * @param context Receives lease metadata, with the payload's capacity in payload_capacity; NULL is a counted no-op returning NULL.
 * @return Writable payload pointer, or NULL when the slot or the request is invalid, when the transport has no room, or, on a staged transport, when the send room is down to the reserve kept for the protocol's own frames (counted in SEND_RESERVE_REFUSED or SEND_RESERVE_REFUSED_TAILS_HELD). Starts may run concurrently between update and the following flush; between two main thread calls one thread starts packets to a client, and a second thread's start for it is refused and counted (CLIENT_SEND_TWO_THREADS).
 */
uint8_t * rocketnet_server_transport_start_packet( struct rocketnet_server_transport_t * server_transport, int client_index, int request_bytes, struct rocketnet_packet_context_t * context );

// validates an active packet lease and returns its payload view. NULL/zero on
// stale, consumed, modified or wrong-owner context. The view expires at finish,
// abort, update, flush or destroy; callers must join before those operations.
// a NULL transport, context or capacity is a counted no-op that returns NULL
/**
 * @brief Validates a server packet lease and returns its writable view.
 *
 * @param transport Server transport that created the lease; NULL is a counted no-op.
 * @param context Unmodified active lease from start_packet; NULL is a counted no-op.
 * @param capacity Receives capacity in bytes; NULL is a counted no-op.
 * @return Borrowed payload pointer, or NULL for invalid lease; view expires at finish, abort, update, flush, or destroy.
 */
uint8_t * rocketnet_server_transport_packet_payload( struct rocketnet_server_transport_t * transport, const struct rocketnet_packet_context_t * context, int * capacity );

// a NULL server_transport or context is a counted no-op that returns 0.
// A lease reset by update, send_packets or stop is caller misuse: finish
// returns 0 in every build, counts one api_misuse and logs, and does not
// assert. An unstarted, consumed, modified or wrong-owner context asserts
// in a debug build and, in every build, returns 0 and counts one api_misuse
/**
 * @brief Seals and stages bytes written into a server packet lease.
 *
 * @param server_transport Server transport that created the lease; NULL is a counted no-op.
 * @param context Active, unmodified lease from start_packet; this call consumes it. A lease reset by update, send_packets or stop returns zero, counts api_misuse and logs in every build. Other invalid leases assert in a debug build and return zero and count api_misuse in every build.
 * @param payload_bytes Initialized byte count, from 1 through reported capacity.
 * @return Sealed wire size, or zero when refused or dropped.
 */
int rocketnet_server_transport_finish_packet( struct rocketnet_server_transport_t * server_transport, struct rocketnet_packet_context_t * context, int payload_bytes );

// a NULL server_transport or context is a counted no-op. A lease reset by
// update, send_packets or stop is caller misuse: abort does nothing in every
// build, counts one api_misuse and logs, and does not assert. An unstarted,
// consumed, modified or wrong-owner context asserts in a debug build and, in
// every build, does nothing and counts one api_misuse
/**
 * @brief Releases an unused server packet lease.
 *
 * @param server_transport Server transport that created the lease; NULL is a counted no-op.
 * @param context Active, unmodified lease to release; NULL is a counted no-op.
 * @return No value. A lease reset by update, send_packets or stop is refused, counted and logged in every build. Other invalid leases assert in a debug build and are refused and counted in every build.
 */
void rocketnet_server_transport_abort_packet( struct rocketnet_server_transport_t * server_transport, struct rocketnet_packet_context_t * context );

// a NULL server_transport is a counted no-op
/**
 * @brief Flushes server packets staged since the previous flush.
 *
 * @param server_transport Server transport; NULL is a counted no-op.
 * @return No value. Call on main thread after fill threads join.
 */
void rocketnet_server_transport_send_packets( struct rocketnet_server_transport_t * server_transport );

// a NULL server_transport or payload_data is a counted no-op
/**
 * @brief Copies and stages one payload for a connected server client.
 *
 * @param server_transport Server transport; NULL is a counted no-op.
 * @param client_index Connected client slot index.
 * @param payload_data Payload bytes to copy; NULL is a counted no-op.
 * @param payload_bytes Length in bytes, from 1 through ROCKETNET_MAX_PACKET_PAYLOAD_BYTES.
 * @return No value. Flush staged packets with send_packets.
 */
void rocketnet_server_transport_send_packet( struct rocketnet_server_transport_t * server_transport, int client_index, const uint8_t * payload_data, int payload_bytes );

// disconnects one connected client deliberately: the redundant disconnect
// burst is staged and the slot frees immediately. Buffered transports may send
// full batches during this call; remaining packets leave on the next flush.
// Why is the game's decision; this is only the mechanism. Main thread only, never
// while a fill phase is open -- it tears down the connection state the
// fill relies on

// a NULL server_transport is a counted no-op
/** @brief Disconnect a connected client and release its slot.
 * The slot frees within this call. The redundant disconnect burst is queued for
 * the client's address and leaves on the next rocketnet_server_transport_send_packets
 * or rocketnet_server_transport_update, whichever comes first; a buffered transport
 * may send a full batch during this call. When send staging is full the rest of
 * the burst is dropped, and the slot is still released.
 * @param server_transport [in,out] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1. A free or out-of-range slot is ignored.
 * @return Nothing. Main thread only, never while a fill phase is open.
 */
void rocketnet_server_transport_disconnect_client( struct rocketnet_server_transport_t * server_transport, int client_index );

// a NULL server_transport is a counted no-op that returns 0
/** @brief Count connected client slots.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @return Number of connected slots, from 0 through configured max_clients. Read on the main thread outside update work.
 */
int rocketnet_server_transport_num_connected_clients( struct rocketnet_server_transport_t * server_transport );

// true when the transport is not staged: its payload frames go through the
// server transport's own ring (send_capacity slots an update), as the
// in-memory and plain socket transports' do. a NULL transport is false
bool rocketnet_server_transport_send_buffered( const struct rocketnet_server_transport_t * server_transport );

// a NULL server_transport is a counted no-op that returns 0
/** @brief Check whether a slot currently holds a connected client.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @return 1 when connected, 0 when free or out of range; NULL transport returns 0. Read on the main thread outside update work.
 */
int rocketnet_server_transport_is_client_connected( struct rocketnet_server_transport_t * server_transport, int client_index );

// a NULL server_transport is a counted no-op that returns 0
/** @brief Read the client identifier currently assigned to a slot.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @return The connected client's identifier, or zero for a free or invalid slot. Read on the main thread outside update work.
 */
uint64_t rocketnet_server_transport_client_id( struct rocketnet_server_transport_t * server_transport, int client_index );

// a NULL server_transport is a counted no-op that returns false
/** @brief Copy the connect-token user data of the client currently assigned to a slot.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @param user_data [out] ROCKETNET_USER_DATA_BYTES; zeroed for a free or invalid slot.
 * @return True if the slot is connected and its user data was copied. Read on the main thread outside update work.
 */
bool rocketnet_server_transport_client_user_data( struct rocketnet_server_transport_t * server_transport, int client_index, uint8_t * user_data );

// a NULL server_transport or address is a counted no-op that returns false
/** @brief Read the address and port the packets of the client currently assigned to a slot come from.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @param address [out] The connected address; untouched for a free slot.
 * @return True if the slot is connected and its address was copied. Read on the main thread outside update work.
 */
bool rocketnet_server_transport_client_address( struct rocketnet_server_transport_t * server_transport, int client_index, struct rocketnet_address_t * address );

// the connection that holds the slot now: nonzero and unique for each
// connection over the transport's life, 0 while the slot is free (and for an
// index out of range). A reconnect into the same slot, even inside one
// update, has a new id; compare it with the per-entry ids of the payload and
// acked batches to tell whose an entry is

// a NULL server_transport is a counted no-op that returns 0
/** @brief Read the unique identifier of the connection currently holding a slot.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @return A nonzero identifier for a live connection, or zero for a free or invalid slot. A reconnect receives a new identifier. Read on the main thread outside update work.
 */
uint64_t rocketnet_server_transport_client_connection_id( struct rocketnet_server_transport_t * server_transport, int client_index );

// the connection ids this transport has handed out: its ids are 1 .. this
// count. The public server adds the counts of its earlier runs to each id,
// so an id never repeats across a stop and a start (proofs/tla/ServerSession.tla
// Start). A NULL server_transport is a counted no-op that returns 0
uint64_t rocketnet_server_transport_connections_assigned( struct rocketnet_server_transport_t * server_transport );

// why the slot's last connection ended at the transport, a
// ROCKETNET_DISCONNECT_REASON_*: TIMED_OUT, CLIENT_DISCONNECTED,
// SERVER_DISCONNECTED, or NONE (no connection ended since the slot was last
// assigned, an index out of range, or the integrity limit). The message
// server reads it when a slot it held is found free.

// a NULL server_transport is a counted no-op that returns NONE
/** @brief Read why the connection that last held a slot ended at the transport.
 * @param server_transport [in] Created server transport; NULL is a counted no-op.
 * @param client_index [in] Slot index from 0 through max_clients - 1.
 * @return A ROCKETNET_DISCONNECT_REASON_* value; NONE while the slot's connection is up or for an invalid slot. Read on the main thread outside update work.
 */
int rocketnet_server_transport_client_end_reason( struct rocketnet_server_transport_t * server_transport, int client_index );

// the reported round-trip time of the connection in a slot (RN-1 t15.5), in
// seconds: the minimum first-ack sample, 0 while the slot's connection has
// none, for a free slot, or for an index out of range. The message server
// takes it as a connection's first RTT sample (RN-2 m9.2).
// a NULL server_transport is a counted no-op that returns 0
rocketnet_time_t rocketnet_server_transport_client_rtt( struct rocketnet_server_transport_t * server_transport, int client_index );

// a NULL server_transport is a counted no-op that returns NULL
const struct rocketnet_counters_t * rocketnet_server_transport_counters( struct rocketnet_server_transport_t * server_transport );

// the maximum payload this transport sends and receives on any connection --
// ROCKETNET_MAX_PACKET_PAYLOAD_BYTES, the ceiling -- so a caller can size the
// buffers it copies payloads into. One connection's own limit is
// rocketnet_server_transport_client_max_payload_bytes.

// a NULL server_transport is a counted no-op that returns 0
/**
 * @brief Returns the server payload limit.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @return Maximum send and receive payload size in bytes, or zero for NULL.
 */
int rocketnet_server_transport_max_payload_bytes( struct rocketnet_server_transport_t * server_transport );

// one connection's payload capacity C(P) and packet size P in wire bytes
// (sdk/rocketnet_link_mtu.h): ROCKETNET_MAX_PACKET_PAYLOAD_BYTES and
// ROCKETNET_MAX_PACKET_BYTES at the default packet size; 0 for a slot that
// holds no connection. A start above the capacity is refused.

// a NULL server_transport is a counted no-op that returns 0
int rocketnet_server_transport_client_max_payload_bytes( struct rocketnet_server_transport_t * server_transport, int client_index );
int rocketnet_server_transport_client_packet_bytes( struct rocketnet_server_transport_t * server_transport, int client_index );

// the entry of the server's link MTU list that the slot's connection at
// packet_bytes is using (rocketnet_link_mtu_entry), by the family of the
// client's address: the first, largest, entry that gives it that size; 0
// for a slot that holds no connection. A NULL server_transport is a counted
// no-op that returns 0
int rocketnet_server_transport_client_link_mtu( struct rocketnet_server_transport_t * server_transport, int client_index, int packet_bytes );

// the server's whole-socket rates: packets and bandwidth per second, both
// directions, over the trailing second, from time-based buckets (about 4 ms
// boundary resolution) at bounded cost: no per-client sweep, no extra pass
// over any buffer. At 1000 clients the update pays the same fixed bucket sum
// it pays at one. These numbers feed time synchronization. The cumulative
// totals count every wire datagram and byte over the server transport's
// lifetime

struct rocketnet_server_transport_stats_t
{
    uint64_t packets_sent_per_second;
    uint64_t packets_received_per_second;
#if ROCKETNET_FIXED_POINT
    rocketnet_fixed_t bandwidth_sent_kbps_q16;                // Q48.16
    rocketnet_fixed_t bandwidth_received_kbps_q16;            // Q48.16
#else // #if ROCKETNET_FIXED_POINT
    float bandwidth_sent_kbps;
    float bandwidth_received_kbps;
#endif // #if ROCKETNET_FIXED_POINT
    uint64_t packets_sent;                          // wire datagrams sent over the server's lifetime
    uint64_t packets_received;                      // wire datagrams received over the server's lifetime
    uint64_t bytes_sent;                            // wire bytes sent over the server's lifetime
    uint64_t bytes_received;                        // wire bytes received over the server's lifetime
};

// a NULL server_transport or stats is a counted no-op
void rocketnet_server_transport_stats( struct rocketnet_server_transport_t * server_transport, struct rocketnet_server_transport_stats_t * stats );

#if ROCKETNET_FIXED_POINT
// per-client connection quality, per slot: rtt and jitter as rocketnet_time_t,
#else // #if ROCKETNET_FIXED_POINT
// per-client connection quality, per slot: rtt and jitter in milliseconds,
#endif // #if ROCKETNET_FIXED_POINT
// packet loss as the percentage of this end's sent packets never
// acknowledged, and the trailing bandwidth sent, received and acknowledged.
// Fed by the ack blocks every session packet carries. The cumulative totals
// count every wire datagram and byte over the slot's current connection, zeroed when a new
// connection takes the slot

struct rocketnet_server_transport_client_stats_t
{
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t rtt;                                    // round trip time (rocketnet_time_t, Q32.32 seconds)
    rocketnet_time_t jitter;                                 // deviation of rtt samples above the minimum (rocketnet_time_t)
    rocketnet_fixed_t packet_loss_q16;                        // percent of sent packets never acknowledged, Q48.16
    rocketnet_fixed_t bandwidth_sent_kbps_q16;                // Q48.16
    rocketnet_fixed_t bandwidth_received_kbps_q16;            // Q48.16
    rocketnet_fixed_t bandwidth_acked_kbps_q16;               // Q48.16
#else // #if ROCKETNET_FIXED_POINT
    float rtt;                                      // round trip time (milliseconds)
    float jitter;                                   // deviation of rtt samples above the minimum (milliseconds)
    float packet_loss;                              // percent of sent packets never acknowledged
    float bandwidth_sent_kbps;
    float bandwidth_received_kbps;
    float bandwidth_acked_kbps;
#endif // #if ROCKETNET_FIXED_POINT
    uint64_t packets_sent;                          // wire datagrams sent on the slot's current connection
    uint64_t packets_received;                      // wire datagrams received on the slot's current connection
    uint64_t bytes_sent;                            // wire bytes sent on the slot's current connection
    uint64_t bytes_received;                        // wire bytes received on the slot's current connection
};

// a NULL server_transport or stats is a counted no-op
void rocketnet_server_transport_client_stats( struct rocketnet_server_transport_t * server_transport, int client_index, struct rocketnet_server_transport_client_stats_t * stats );

void rocketnet_server_transport_set_ack_of_ack( struct rocketnet_server_transport_t * server_transport, bool enabled );

// rocketnet_server_set_takeover, for a running transport

void rocketnet_server_transport_set_takeover( struct rocketnet_server_transport_t * server_transport, int silence_milliseconds );
// rocketnet_server_set_parallel_for, for a running transport
void rocketnet_server_transport_set_parallel_for( struct rocketnet_server_transport_t * server_transport, rocketnet_parallel_for_function_t parallel_for, void * context );

// The message layer's part of the pass over the clients (proofs/tla/RNClientPass.tla). Called on any thread, once an update for
// each connected client, whether he sent anything or not, after his packets are processed. ended: his connection is over, so
// only the last update's state is put away. Returns why his connection is to end, 0 for not at all.
struct rocketnet_server_open_t;
typedef int( rocketnet_server_client_pass_t )( void * context, int client_index, bool ended, const uint64_t * acked_ids, int num_acked, const struct rocketnet_server_open_t * opens, int first );
void rocketnet_server_transport_set_client_pass( struct rocketnet_server_transport_t * server_transport, rocketnet_server_client_pass_t * client_pass, void * context );
bool rocketnet_server_transport_passes_clients( const struct rocketnet_server_transport_t * server_transport );
#define ROCKETNET_SERVER_NOT_PASSED 1
int rocketnet_server_transport_pass_result( const struct rocketnet_server_transport_t * server_transport, int client_index );
void rocketnet_server_transport_accept_client_payload( struct rocketnet_server_transport_t * server_transport, int client_index, uint64_t sequence );
// rocketnet_server_set_datagram_hooks, for a running transport: false when it is not io_uring

bool rocketnet_server_transport_set_datagram_hooks( struct rocketnet_server_transport_t * server_transport, const struct rocketnet_server_datagram_hooks_t * hooks );

void rocketnet_server_transport_client_ack_stats( struct rocketnet_server_transport_t * server_transport, int client_index, struct rocketnet_ack_stats_t * stats );

// the delivery notification primitive: the batch of packet ids newly
// acknowledged by the last update, as parallel arrays with the client index
// of each, valid until the next update. The packet id is the one handed out
// in rocketnet_packet_context_t at start_packet -- the join key back to
// whatever the game sent. The transport tells; it never resends. Keep-alive,
// disconnect and standalone-ack sequences have no packet id and never
// appear here. When more packets are acknowledged in one update than the
// batch holds, the overflow is deferred to a later update rather than lost
// -- the ACKED_BATCH_FULL counter counts each deferral

// a NULL server_transport, client_index or packet_ids is a counted no-op that returns 0
/**
 * @brief Returns packet ids acknowledged by the last server update.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @param client_index Receives parallel slot indices; NULL is a counted no-op returning zero.
 * @param packet_ids Receives opaque packet ids; NULL is a counted no-op returning zero.
 * @return Number of ids; both arrays are valid until next update. Overflow is deferred and counted by ROCKETNET_COUNTER_ACKED_BATCH_FULL.
 */
int rocketnet_server_transport_acked_packets( struct rocketnet_server_transport_t * server_transport, const int ** client_index, const uint64_t ** packet_ids );

// the connection id of each acked packet id, parallel to the client index
// array of rocketnet_server_transport_acked_packets and valid until the next
// update: the connection whose ack block acknowledged it. Returns the number
// of acked packet ids

// a NULL server_transport or connection_id is a counted no-op that returns 0
/**
 * @brief Returns connection ids parallel to the last acknowledged packet batch.
 *
 * @param server_transport Server transport; NULL is a counted no-op returning zero.
 * @param connection_id Receives parallel id array; NULL is a counted no-op returning zero.
 * @return Number of ids; array is valid until next update.
 */
int rocketnet_server_transport_acked_connection_ids( struct rocketnet_server_transport_t * server_transport, const uint64_t ** connection_id );

#if ROCKETNET_DEV
// the payload send capacity: how many payload frames one update may start.
// Create sets the default, at least the configured client count; the first
// call is the unit seam that makes the next create read `packets` instead
// (0 restores the default). The available query is what the message layer's
// send pass reads before it gives a connection its turn
/** @brief Sets the send capacity the next server transport create reads, for a unit test. */
void rocketnet_server_transport_set_create_send_capacity_for_test( int packets );
/** @brief Makes the next server transport create apply each ack block inline, for a unit test that compares the two applies. */
void rocketnet_server_transport_set_create_inline_acks_for_test( bool inline_acks );
/** @brief Returns the transport's payload send capacity. */
int rocketnet_server_transport_send_capacity( const struct rocketnet_server_transport_t * server_transport );
#endif // #if ROCKETNET_DEV
/** @brief Returns the frames that may still start this update without a
 * refusal for room: the payload ring's free slots on a buffered transport, the
 * transport's reported send room on a staged one (unbounded when the
 * transport does not report it). The send staging is server-wide.
 */
int rocketnet_server_transport_send_capacity_available( const struct rocketnet_server_transport_t * server_transport );
/** @brief Returns the frames the next start to one client may still take:
 * with several send queues, its own queue's room and budget, so a full queue
 * answers 0 for its own clients only; a client_index below 0 asks whether any
 * queue may still take one (every queue's room summed). With one queue, or a
 * buffered transport, it is rocketnet_server_transport_send_capacity_available
 * for a client, and 0 below 0 (no other queue to take a frame).
 */
int rocketnet_server_transport_send_capacity_to( const struct rocketnet_server_transport_t * server_transport, int client_index );

// -----------------------------------------
//                           messages
// -----------------------------------------

// the message layer above the transports (docs/CHANNELS.md): the message
// config, the sizing of one connection's region, callable before any
// connect, and the client and server message objects

// one outcome for a send's nonzero serial. The list returned after an update
// is valid until the next update; a full receipt ring drops its oldest entry
struct rocketnet_message_receipt_t
{
    uint32_t serial;
    int32_t status;             // ROCKETNET_RECEIPT_STATUS_ACKED or ROCKETNET_RECEIPT_STATUS_LOSS
};

// the message config. Fields marked WIRE must be identical on both ends; the
// connection verifies them. Validation applies the ranges here and the cross
// rules of docs/LOAD.md Table 3, and refuses, never clamps

/** @brief Memory, wire, and timing settings for the message layer.
 * @details Member comments state defaults and accepted ranges. Fields marked WIRE must agree between client and server. The caller owns this value; validation and sizing do not allocate.
 */
struct rocketnet_message_config_t
{
    /** @brief Message channels; WIRE, 1 through ROCKETNET_MAX_CHANNELS, default 32. */
    int num_channels;                   // WIRE; 1 .. ROCKETNET_MAX_CHANNELS; default 32
    /** @brief Reliable receive window; WIRE, power of two from 64 through 1<<20, default 1024. */
    int reliable_messages_in_flight;                // WIRE, power of two; 64 .. 1 << 20; default 1024
    /** @brief Receive ring bytes; WIRE, multiple of 16 from 4096 through 1<<20, default 1048576. */
    int receive_message_buffer_bytes;             // WIRE, multiple of 16; 4096 .. 1 << 20; default 1048576
    /** @brief Maximum message bytes; WIRE, at most receive_message_buffer_bytes and from ROCKETNET_MESSAGE_SINGLE_BYTES through 1<<20, default 1048576. */
    int max_message_bytes;              // WIRE, <= receive_message_buffer_bytes; ROCKETNET_MESSAGE_SINGLE_BYTES .. ROCKETNET_MAX_MESSAGE_BYTES; default 1048576
    /** @brief Per-connection queued payload bytes; 12288 through 1<<28, default 4194304. */
    int send_message_buffer_bytes;              // 12288 .. 1 << 28; default 4194304
    /** @brief Queued message count; 16 through 1<<20, default 1024. */
    int send_queue_messages;            // 16 .. 1 << 20; default 1024
    /** @brief Tracked unacknowledged packets; 64 through 1<<20 and at least reliable_messages_in_flight, default 1024. */
    int packets_in_flight;              // 64 .. 1 << 20, >= reliable_messages_in_flight; default 1024
    /** @brief Packets sent per connection per update, in-place unreliable messages and the send pass together; 1 through 1024, default 256. */
    int packets_per_update;         // 1 .. 1024; default 256
    /** @brief Unreliable deliveries per connection per update; 1 through 1<<16, default 1024. */
    int unreliable_messages_per_update;          // per connection per update; 1 .. 1 << 16; default 1024
    /** @brief Messages held for sequenced delivery; 0 through 4096, default 16. */
    int sequenced_messages_held;                // 0 .. 4096; default 16
    /** @brief Receipt history entries; 16 through 1<<16, default 256; a full ring drops its oldest. */
    int max_message_receipts;                   // 16 .. 1 << 16; default 256
    /** @brief Initial resend delay in milliseconds; 10 through 60000, default 2000. */
    int message_resend_delay_initial_ms;                 // 10 .. 60000; default 2000
    /** @brief Optional sampled resend delay floor in milliseconds; 0 disables it. 0 through 60000, default 0. */
    int message_resend_delay_min_ms;                     // optional resend delay floor; 0 disables; 0 .. 60000; default 0
    /** @brief Maximum resend delay in milliseconds; 10 through 60000, default 2000. */
    int message_resend_delay_max_ms;                     // 10 .. 60000; default 2000
    /** @brief Reliable-message lifetime in milliseconds; 0 (the default) is off, a nonzero value is 1000 through 600000. */
    int reliable_message_timeout_ms;            // 0 off (default); else 1000 .. 600000
    /** @brief Default client send budget in kilobits per second; zero or less is uncapped, positive values may not exceed ROCKETNET_SEND_BUDGET_MAX_KBPS. */
    int client_send_kbps;                // client default budget; 0 or lower uncapped; <= ROCKETNET_SEND_BUDGET_MAX_KBPS
    /** @brief Default per-client server send budget in kilobits per second; zero or less is uncapped, positive values may not exceed ROCKETNET_SEND_BUDGET_MAX_KBPS. */
    int server_send_kbps;                // server per-client default budget; 0 or lower uncapped; <= ROCKETNET_SEND_BUDGET_MAX_KBPS
    /** @brief Normal (0), ordered events with legacy ACKs (1), or compact ACKs (2). */
    int low_bandwidth;
    /** @brief Local outstanding events per connection, 1 through 64. Default 32. */
    int low_bandwidth_outstanding_events;
};

// a NULL config is a counted no-op
/** @brief Fill a message config with its defaults.
 * @param[out] config Receives the defaults; NULL is a counted no-op.
 * @details This writes caller-owned storage and is safe before initialization. Edit the config before validating or creating message objects; do not mutate it concurrently with those calls.
 */
void rocketnet_message_default_config( struct rocketnet_message_config_t * config );

// the defaults for a caller whose struct is config_bytes long, a known size of
// the struct. 1 written; 0 refused, nothing written. a NULL config is a
// counted no-op that returns 0
/** @brief Write defaults into a known message config revision.
 * @param[out] config Receives the defaults; NULL is a counted no-op and returns 0.
 * @param[in] config_bytes Size, in bytes, of the caller's config revision.
 * @return 1 when config_bytes is a known revision and defaults are written; 0 when unknown or config is NULL. An unknown size leaves config untouched.
 * @details Known prefixes receive defaults for that revision. This operation is allocation-free and safe before initialization; the caller owns config.
 */
int rocketnet_message_default_config_sized( struct rocketnet_message_config_t * config, size_t config_bytes );

// 1 when the config is accepted, else 0 with a log line naming the rule.
// NULL means the defaults. Allocation-free; safe before init
/** @brief Check a message config without allocating memory.
 * @param[in] config Settings to check, or NULL to check the defaults.
 * @return 1 when every field and cross-field rule is accepted; 0 when a rule is refused, with an error log naming the rule.
 * @details This function may run before initialization and does not create a connection. It checks field ranges and message-layer relationships such as ring capacity, retransmission timing, and wire constraints. It never clamps values.
 */
int rocketnet_message_validate_config( const struct rocketnet_message_config_t * config );

// as rocketnet_message_validate_config, with the section-2.1 code written to
// *status on every return path when status is not NULL (CONFIG_OUT_OF_RANGE on
// refusal). A refusal logs one error line
/** @brief Validate message settings and return the refusal status.
 * @param[in] config Settings to check, or NULL to check the defaults.
 * @param[out] status Optional status output; receives ROCKETNET_STATUS_OK on success or ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE on refusal.
 * @return 1 when accepted, otherwise 0; a refusal logs one error line naming the rule.
 * @details Allocation-free and safe before initialization. The caller owns status and config; NULL status is allowed.
 */
int rocketnet_message_validate_config_internal( const struct rocketnet_message_config_t * config, int * status );

// the exact bytes of one connection's region (docs/LOAD.md Table 3): the
// formula plus the 64-byte alignment of each part. 0 for a refused config;
// NULL means the defaults. Allocation-free; callable before init or connect.
// A server holds one region per client slot, a client one
/** @brief Measure the aligned memory region for one message connection.
 * @param[in] config Message settings, or NULL for defaults.
 * @return Exact region bytes including 64-byte alignment padding, or 0 when the config is refused.
 * @details This formula-only query allocates nothing and is callable before initialization or connection creation. A server needs one region per client slot; a client needs one. The result is not memory allocated by the SDK.
 */
uint64_t rocketnet_message_connection_bytes( const struct rocketnet_message_config_t * config );

// the formula, each term at this config, the padding, the region and the
// total for num_connections regions, as text into buffer. Returns the full
// length (as snprintf: a short buffer is truncated and terminated, and NULL
// with 0 measures), or 0 for a refused config. Allocation-free
/** @brief Format the message connection memory formula and totals.
 * @param[in] config Message settings, or NULL for defaults.
 * @param[in] num_connections Number of regions to total; negative values are treated as zero.
 * @param[out] buffer Output text, or NULL to measure when buffer_size is zero. A positive capacity receives a NUL-terminated, possibly truncated string.
 * @param[in] buffer_size Buffer capacity in bytes; negative values are treated as zero.
 * @return Full formatted character count excluding the terminator, as snprintf does, or 0 when config validation refuses the layout.
 * @details Allocation-free and callable before initialization. If the buffer is short, inspect the returned length to detect truncation. The caller owns the buffer.
 */
int rocketnet_message_connection_sizing( const struct rocketnet_message_config_t * config, int num_connections, char * buffer, int buffer_size );

// the same lines, logged at info level. Returns the region bytes, or 0 refused
/** @brief Log the connection memory breakdown at info level.
 * @param[in] config Message settings, or NULL for defaults.
 * @param[in] num_connections Number of regions to display; negative values are treated as zero.
 * @return Bytes in one connection region, or 0 when config validation refuses the layout.
 * @details This emits one info log line per breakdown line and allocates no region. Call it when info logging is appropriate; use rocketnet_message_connection_sizing for caller-owned text instead.
 */
uint64_t rocketnet_message_print_connection_sizing( const struct rocketnet_message_config_t * config, int num_connections );

// the client and server message objects over the transports (proofs/tla/RNSlots.tla,
// proofs/tla/RNEndpoint.tla): a message is bytes, a pointer and a length. Each object is
// one block made at create -- the object, its connections and one region per
// connection (the client's one, one per server slot) -- and allocates nothing
// after create. memory is optional: NULL makes the one allocation, and a
// caller block of at least *_required_memory bytes, 64-aligned, makes none
// (the transport still allocates its own at its create). A create whose
// object fails after its transport was created (with memory NULL, the one
// allocation refused) stops that transport and waits for its worker to exit,
// with no deadline, before it returns NULL and OUT_OF_MEMORY: nothing it made
// stays live, and the create blocks for as long as the worker runs. A caller
// block of at least *_required_memory bytes cannot fail there
// (proofs/tla/RNCreateUnwind.tla).
//
// The update order, on the main thread: update (the transport's update, the
// transport's acked packet ids into the channels -- the only ack there is --
// then the received payloads into deliveries, then the exhaustion and
// error checks that disconnect), receive and release, start/write/finish,
// then send_packets (each connection's packets under its send budget into
// frames from the transport's start_packet, then the transport's
// send_packets).
//
// Sending mirrors the transport's start_packet and finish_packet: start
// returns a pointer into the connection's region; write the message there
// once, in place; finish(bytes_written) queues it and returns its receipt
// serial, nonzero; abort gives the room back. One start is
// pending per object at a time. The enabled types are ROCKETNET_RELIABILITY_UNRELIABLE,
// ROCKETNET_RELIABILITY_UNRELIABLE_SEQUENCED, ROCKETNET_RELIABILITY_RELIABLE, ROCKETNET_RELIABILITY_RELIABLE_ORDERED,
// ROCKETNET_RELIABILITY_RELIABLE_SEQUENCED, ROCKETNET_RELIABILITY_UNRELIABLE_WITH_ACK_RECEIPT,
// ROCKETNET_RELIABILITY_RELIABLE_WITH_ACK_RECEIPT, and ROCKETNET_RELIABILITY_RELIABLE_ORDERED_WITH_ACK_RECEIPT;
// a type a caller's own mask leaves out is refused (counted
// MESSAGE_SEND_TYPE_NOT_ENABLED). Plain
// UNRELIABLE uses records packed together in a frame, up to 1411 bytes per message. UNRELIABLE_SEQUENCED
// sends one unreliable RECORDS payload of up to one packet.
// Receipt-bearing UNRELIABLE uses the code-0 wire form at single-packet size and promotes a larger
// message to a reliable code-2 block with an ACKED-only receipt. Both are
// received on channel 0. The reliable types and promoted blocks are bounded
// by the config's max_message_bytes.
//
// A start the connection's region has no room for is refused: start returns
// NULL, the refusal is counted, and the connection goes on (m1.7). Only a
// region exhausted by the receive side ends the connection with
// ROCKETNET_DISCONNECT_REASON_MESSAGE_MEMORY_EXHAUSTED. The send budget governs the wire, never the queue: a reliable message
// waits for budget and is never dropped; an unreliable one over budget is
// dropped and counted (MESSAGE_UNRELIABLE_OVER_BUDGET).
//
// Receiving: receive hands out the next message of the update from the one
// receive queue (every channel's, and on a server every slot's; the queue is
// rn_message_object_next in sdk/rocketnet_message_server.cpp) as a const view
// and its length, valid until the next update. Every received
// message is released before the next update; update with one still held
// asserts in a debug build and returns ROCKETNET_UPDATE_MESSAGE_NOT_RELEASED in
// a release build. Copy what is kept past the update

// ---- client ----

// the bytes a caller block for a client object needs at the send budget create
// is given; 0 for a refused config or budget
/** @brief Measure caller-provided memory for one message client.
 * @param[in] message_config Message settings, or NULL for defaults.
 * @param[in] send_kbps The send budget the create is given: 0 takes client_send_kbps from the message config, a positive value overrides it, as rocketnet_message_client_create reads it.
 * @return Required bytes for one client object, or 0 for a refused config, a budget above ROCKETNET_SEND_BUDGET_MAX_KBPS or arithmetic overflow.
 * @details This query is allocation-free. A create with the same message config and send_kbps requires at least this many bytes in caller-provided memory aligned to 64 bytes, and refuses a shorter block before its transport opens; the caller retains ownership of that region.
 */
uint64_t rocketnet_message_client_required_memory( const struct rocketnet_message_config_t * message_config, uint32_t send_kbps );

// a NULL connect_token is a counted no-op that returns NULL. NULL configs are the defaults.
// create reads no clock: the connect attempt starts at the first update, at whatever time the game passes it, and every time comes in through update
struct rocketnet_message_client_t * rocketnet_message_client_create( void * context, const uint8_t * connect_token,
                                                                     const struct rocketnet_client_transport_config_t * transport_config,
                                                                     const struct rocketnet_message_config_t * message_config,
                                                                     void * memory, uint64_t memory_bytes, uint32_t send_kbps );

// as rocketnet_message_client_create, with the section-2.1 code written to
// *status on every return path when status is not NULL: the transport's own
// code (INVALID_CONNECT_TOKEN, CONNECT_TOKEN_EXPIRED, a socket or thread
// failure), CONFIG_OUT_OF_RANGE for a refused message config or budget,
// OUT_OF_MEMORY when the object's block is refused.
// reserve_unlimited is for the public zero-budget setting: keep its runtime
// ceiling while omitting a finite create-time payload reserve
struct rocketnet_message_client_t * rocketnet_message_client_create_internal( void * context, const uint8_t * connect_token,
                                                                              const struct rocketnet_client_transport_config_t * transport_config,
                                                                              const struct rocketnet_message_config_t * message_config,
                                                                              void * memory, uint64_t memory_bytes, uint32_t send_kbps, int * status, int reserve_unlimited );

// create with configs transport_config_bytes and message_config_bytes long: each
// known size is read over its defaults and created as above; an unknown size is
// refused with a log line and returns NULL before any other check. a NULL config
// is its defaults, whatever its size says
/** @brief Create a message client using versioned transport and message configs.
 * @param[in] context Opaque callback context; may be NULL.
 * @param[in] connect_token Server-issued connection token; NULL is counted misuse and returns NULL.
 * @param[in] transport_config Client transport config prefix, or NULL for defaults.
 * @param[in] transport_config_bytes Size of that prefix in bytes; ignored when its config is NULL, otherwise must be a known revision.
 * @param[in] message_config Message config prefix, or NULL for defaults.
 * @param[in] message_config_bytes Size of that prefix in bytes; ignored when its config is NULL, otherwise must be a known revision.
 * @param[in] memory Caller-owned region, at least the required size and 64-byte aligned; NULL selects SDK allocation.
 * @param[in] memory_bytes Size of memory in bytes; must cover the required region when memory is supplied.
 * @param[in] send_kbps Per-client wire budget in kilobits per second: takes message_config client_send_kbps (the built-in default applies only when message_config is NULL; 0 or lower in that field disables the budget; a positive send_kbps argument overrides it for this create; above ROCKETNET_SEND_BUDGET_MAX_KBPS refuses; the environment override applies over both).
 * @return The client on success, or NULL for unknown config sizes, invalid arguments/configuration, an invalid budget, or insufficient memory.
 * @details The library must be initialized first. Unknown non-NULL config sizes are refused before create checks. The object owns its transport; destroy the client to release it. A supplied memory region remains caller-owned and must outlive the client.
 */
struct rocketnet_message_client_t * rocketnet_message_client_create_sized( void * context, const uint8_t * connect_token,
                                                                           const struct rocketnet_client_transport_config_t * transport_config, size_t transport_config_bytes,
                                                                           const struct rocketnet_message_config_t * message_config, size_t message_config_bytes,
                                                                           void * memory, uint64_t memory_bytes, uint32_t send_kbps );

// a NULL client is a counted no-op. Stop the client's transport and poll it
// stopped first; a destroy before then logs an error, counts a misuse, and
// stops the transport itself, waiting up to about one second for its worker
// to exit. If the worker has exited it frees everything; if not, it logs an
// error and keeps the transport's memory
void rocketnet_message_client_destroy( struct rocketnet_message_client_t * client );

// the client's transport, for its stats and state; never its batches. a NULL client is a counted no-op that returns NULL
struct rocketnet_client_transport_t * rocketnet_message_client_transport( struct rocketnet_message_client_t * client );

// Internal, called once during creation before the first update.
void rocketnet_client_transport_low_bandwidth( struct rocketnet_client_transport_t * transport );

// ROCKETNET_CLIENT_TRANSPORT_STATE_*. a NULL client is a counted no-op that returns DISCONNECTED
int rocketnet_message_client_state( struct rocketnet_message_client_t * client );

// the connection's packet size P in wire bytes and the largest UNRELIABLE
// message it sends unpromoted (sdk/rocketnet_link_mtu.h; ROCKETNET_MAX_PACKET_BYTES
// and ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES at the default packet size), while
// CONNECTED; 0 otherwise. a NULL client is a counted no-op that returns 0
int rocketnet_message_client_max_packet_bytes( struct rocketnet_message_client_t * client );
int rocketnet_message_client_max_unreliable_message_bytes( struct rocketnet_message_client_t * client );

// the link MTU list entry the connection's packet size comes from, the first,
// largest, that gives it (rocketnet_link_mtu_entry), while CONNECTED; 0
// otherwise. a NULL client is a counted no-op that returns 0
int rocketnet_message_client_link_mtu( struct rocketnet_message_client_t * client );

// ROCKETNET_UPDATE_OK, or ROCKETNET_UPDATE_MESSAGE_NOT_RELEASED. a NULL client is a counted no-op that returns ROCKETNET_UPDATE_OK
int rocketnet_message_client_update( struct rocketnet_message_client_t * client, rocketnet_time_t time );

// a NULL client is a counted no-op
/**
 * @brief Flushes packets staged through a message client.
 *
 * @param client Message client whose transport is flushed.
 * @return No value; delegates to the underlying transport.
 */
void rocketnet_message_client_send_packets( struct rocketnet_message_client_t * client );

// a NULL client is a counted no-op that returns NULL
uint8_t * rocketnet_message_client_start( struct rocketnet_message_client_t * client, int channel, int reliability, int bytes );

// the receipt serial, nonzero; asserts in a debug build and returns 0 in a
// release build when no start is pending; returns 0 and aborts the pending
// start when bytes_written is outside 1 to the bytes started. a NULL client is
// a counted no-op that returns 0
uint32_t rocketnet_message_client_finish( struct rocketnet_message_client_t * client, int bytes_written );

// a NULL client is a counted no-op
void rocketnet_message_client_abort( struct rocketnet_message_client_t * client );

// the convenience over start and finish. It copies data into the region
// record: start, write in place and finish do not. a NULL client or data is a counted no-op that returns 0
uint32_t rocketnet_message_client_send( struct rocketnet_message_client_t * client, int channel, int reliability, const uint8_t * data, int bytes );

// 1 with the next message of the update from the one receive queue, every
// channel's in delivery order (sdk/rocketnet_message_server.cpp,
// rn_message_object_next), the channel it was delivered on in *channel (NULL:
// not reported); 0 when there is none. a NULL client, data or bytes is a
// counted no-op that returns 0
int rocketnet_message_client_receive( struct rocketnet_message_client_t * client, int * channel, const uint8_t ** data, int * bytes );

// the pumped batch form of the same queue: fills messages with up to
// ROCKETNET_RECEIVE_BATCH_MESSAGES next messages and returns how many; views
// valid until the next receive or update, which releases them. a NULL client
// or messages is a counted no-op that returns 0
int rocketnet_message_client_receive_messages( struct rocketnet_message_client_t * client, struct rocketnet_message_batch_t * messages );

// copies this update's receipt list into out, up to capacity entries; returns
// the available count. NULL out with zero capacity queries without copying.
// Repeated calls see the same list until the next update. Negative capacity
// or NULL out with positive capacity returns zero
int rocketnet_message_client_receipts( struct rocketnet_message_client_t * client, struct rocketnet_message_receipt_t * out, int capacity );

// a NULL client or data is a counted no-op; a pointer that is not a held view is a counted misuse
void rocketnet_message_client_release( struct rocketnet_message_client_t * client, const uint8_t * data );

// 1 when the budget took the new rate, from now on. a NULL client is a counted no-op that returns 0
int rocketnet_message_client_set_send_kbps( struct rocketnet_message_client_t * client, int32_t kbps );

// ROCKETNET_DISCONNECT_REASON_* the client ended its connection with, NONE while it has not. a NULL client is a counted no-op that returns NONE
int rocketnet_message_client_disconnect_reason( struct rocketnet_message_client_t * client );

// the message counters. a NULL client is a counted no-op that returns NULL
const struct rocketnet_counters_t * rocketnet_message_client_counters( struct rocketnet_message_client_t * client );

// ---- server ----

// the bytes a caller block for a server object needs, at the transport config's
// max_clients and the per-client send budget create is given; 0 for a refused
// config or budget
/** @brief Measure caller-provided memory for a message server and its client slots.
 * @param[in] transport_config Server transport settings, or NULL for defaults.
 * @param[in] message_config Message settings, or NULL for defaults.
 * @param[in] per_client_send_kbps The per-client send budget the create is given: 0 takes server_send_kbps from the message config, a positive value overrides it, as rocketnet_message_server_create reads it.
 * @return Required bytes for the server object and configured client slots, or 0 for refused settings, a budget above ROCKETNET_SEND_BUDGET_MAX_KBPS or arithmetic overflow.
 * @details This query is allocation-free. A create with the same configs and per_client_send_kbps requires at least this many bytes in caller-provided memory aligned to 64 bytes, and refuses a shorter block before its transport opens; the caller retains ownership of that region.
 */
uint64_t rocketnet_message_server_required_memory( const struct rocketnet_server_transport_config_t * transport_config, const struct rocketnet_message_config_t * message_config,
                                                   uint32_t per_client_send_kbps );

// a NULL address is a counted no-op that returns NULL. NULL configs are the defaults
struct rocketnet_message_server_t * rocketnet_message_server_create( void * context, const char * address,
                                                                     const struct rocketnet_server_transport_config_t * transport_config,
                                                                     const struct rocketnet_message_config_t * message_config,
                                                                     void * memory, uint64_t memory_bytes, uint32_t per_client_send_kbps );

// as rocketnet_message_server_create, with the section-2.1 code written to
// *status on every return path when status is not NULL: the transport's own
// code for a transport that does not start (rocketnet_server_transport_create_internal),
// CONFIG_OUT_OF_RANGE for a refused message config or budget, OUT_OF_MEMORY
// when the object's block is refused.
// reserve_unlimited preserves the public unlimited-budget runtime ceiling
// without sizing a finite payload reserve for that sentinel
struct rocketnet_message_server_t * rocketnet_message_server_create_internal( void * context, const char * address,
                                                                              const struct rocketnet_server_transport_config_t * transport_config,
                                                                              const struct rocketnet_message_config_t * message_config,
                                                                              void * memory, uint64_t memory_bytes, uint32_t per_client_send_kbps, int * status, int reserve_unlimited );

// create with configs transport_config_bytes and message_config_bytes long: each
// known size is read over its defaults and created as above; an unknown size is
// refused with a log line and returns NULL before any other check. a NULL config
// is its defaults, whatever its size says
/** @brief Create a message server using versioned transport and message configs.
 * @param[in] context Opaque callback context; may be NULL.
 * @param[in] address Public bind/advertise address; NULL is counted misuse and returns NULL.
 * @param[in] transport_config Server transport config prefix, or NULL for defaults.
 * @param[in] transport_config_bytes Size of that prefix in bytes; ignored when its config is NULL, otherwise must be a known revision.
 * @param[in] message_config Message config prefix, or NULL for defaults.
 * @param[in] message_config_bytes Size of that prefix in bytes; ignored when its config is NULL, otherwise must be a known revision.
 * @param[in] memory Caller-owned region, at least the required size and 64-byte aligned; NULL selects SDK allocation.
 * @param[in] memory_bytes Size of memory in bytes; must cover the required region when memory is supplied.
 * @param[in] per_client_send_kbps Per-client wire budget in kilobits per second: takes message_config server_send_kbps (the built-in default applies only when message_config is NULL; 0 or lower in that field disables the budget; a positive per_client_send_kbps argument overrides it for this create; above ROCKETNET_SEND_BUDGET_MAX_KBPS refuses; the environment override applies over both).
 * @return The server on success, or NULL for unknown config sizes, invalid arguments/configuration, an invalid budget, or insufficient memory.
 * @details The library must be initialized first. Unknown non-NULL config sizes are refused before create checks. Destroy the server to release its owned transport. Supplied memory remains caller-owned and must outlive the server.
 */
struct rocketnet_message_server_t * rocketnet_message_server_create_sized( void * context, const char * address,
                                                                           const struct rocketnet_server_transport_config_t * transport_config, size_t transport_config_bytes,
                                                                           const struct rocketnet_message_config_t * message_config, size_t message_config_bytes,
                                                                           void * memory, uint64_t memory_bytes, uint32_t per_client_send_kbps );

// a NULL server is a counted no-op. Stop the server's transport and poll it
// stopped first; a destroy before then logs an error, counts a misuse, and
// stops the transport itself, waiting up to about one second for its worker
// to exit. If the worker has exited it frees everything; if not, it logs an
// error and keeps the transport's memory
void rocketnet_message_server_destroy( struct rocketnet_message_server_t * server );

// the server's transport, for its port, stats and stop; never its batches. a NULL server is a counted no-op that returns NULL
struct rocketnet_server_transport_t * rocketnet_message_server_transport( struct rocketnet_message_server_t * server );

// Internal, called once during creation before the first update.
void rocketnet_server_transport_low_bandwidth( struct rocketnet_server_transport_t * transport );

// ROCKETNET_UPDATE_OK, or ROCKETNET_UPDATE_MESSAGE_NOT_RELEASED. a NULL server is a counted no-op that returns ROCKETNET_UPDATE_OK
int rocketnet_message_server_update( struct rocketnet_message_server_t * server, rocketnet_time_t time );

// update in three parts, as the server transport's (update_receive,
// update_client_acks per client from any thread, update_finish, which
// returns update's result); update is the three with no client taken
void rocketnet_message_server_update_receive( struct rocketnet_message_server_t * server, rocketnet_time_t time );
int rocketnet_message_server_update_client_acks( struct rocketnet_message_server_t * server, int client_index );
int rocketnet_message_server_update_finish( struct rocketnet_message_server_t * server );

// a NULL server is a counted no-op
/**
 * @brief Flushes packets staged through a message server.
 *
 * @param server Message server whose transport is flushed.
 * @return No value; delegates to the underlying transport.
 */
void rocketnet_message_server_send_packets( struct rocketnet_message_server_t * server );

// a NULL server is a counted no-op that returns NULL
uint8_t * rocketnet_message_server_start( struct rocketnet_message_server_t * server, int client_index, int channel, int reliability, int bytes );

// the receipt serial, nonzero; asserts in a debug build and returns 0 in a
// release build when no start is pending on client_index; returns 0 and aborts
// the pending start when bytes_written is outside 1 to the bytes started. a
// NULL server is a counted no-op that returns 0
uint32_t rocketnet_message_server_finish( struct rocketnet_message_server_t * server, int client_index, int bytes_written );

// the writer's finish, behind rocketnet_server_finish_client_message: as
// rocketnet_message_server_finish, but the packet of an unreliable message
// written in place is finished in this call on this thread (sealed with its
// ack block and packet id, encrypted, handed to the network threads), and an
// unreliable start that found no capacity returns 0 and counts
// MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY instead of queueing for send_packets.
// a NULL server is a counted no-op that returns 0
uint32_t rocketnet_message_server_finish_client( struct rocketnet_message_server_t * server, int client_index, int bytes_written );

// a NULL server is a counted no-op
void rocketnet_message_server_abort( struct rocketnet_message_server_t * server, int client_index );

// the convenience over start and finish; it copies data into the region record. a NULL server or data is a counted no-op that returns 0
uint32_t rocketnet_message_server_send( struct rocketnet_message_server_t * server, int client_index, int channel, int reliability, const uint8_t * data, int bytes );

// 1 with the next message of the update from the one receive queue across
// every client slot, its sender's slot in *client_index and the channel it
// was delivered on in *channel (either NULL: not reported); 0 when there is
// none. a NULL server, data or bytes is a counted no-op that returns 0
int rocketnet_message_server_receive( struct rocketnet_message_server_t * server, int * client_index, int * channel, const uint8_t ** data, int * bytes );

// the pumped batch form of the same queue, each entry naming its sender's
// slot. a NULL server or messages is a counted no-op that returns 0
int rocketnet_message_server_receive_messages( struct rocketnet_message_server_t * server, struct rocketnet_message_batch_t * messages );

// as rocketnet_message_client_receipts for one connected client slot. Invalid inputs return zero
int rocketnet_message_server_receipts( struct rocketnet_message_server_t * server, int client_index, struct rocketnet_message_receipt_t * out, int capacity );

// a NULL server or data is a counted no-op; a pointer that is not a held view is a counted misuse
void rocketnet_message_server_release( struct rocketnet_message_server_t * server, const uint8_t * data );

// a NULL server is a counted no-op that returns 0
int rocketnet_message_server_set_send_kbps( struct rocketnet_message_server_t * server, int client_index, int32_t kbps );

// ROCKETNET_DISCONNECT_REASON_* the slot's last connection ended with, until the slot's next connection. a NULL server is a counted no-op that returns NONE
int rocketnet_message_server_disconnect_reason( struct rocketnet_message_server_t * server, int client_index );

// a NULL server is a counted no-op that returns 0
int rocketnet_message_server_client_connected( struct rocketnet_message_server_t * server, int client_index );

// the slot's connection's packet size P in wire bytes and the largest
// UNRELIABLE message it sends unpromoted (sdk/rocketnet_link_mtu.h;
// ROCKETNET_MAX_PACKET_BYTES and ROCKETNET_MAX_UNRELIABLE_MESSAGE_BYTES at the
// default packet size); 0 for a slot not connected. a NULL server is a counted
// no-op that returns 0
int rocketnet_message_server_client_max_packet_bytes( struct rocketnet_message_server_t * server, int client_index );
int rocketnet_message_server_client_max_unreliable_message_bytes( struct rocketnet_message_server_t * server, int client_index );

// the link MTU list entry the slot's packet size comes from, the first,
// largest, that gives the client's family that size (rocketnet_link_mtu_entry);
// 0 for a slot not connected. a NULL server is a counted no-op that returns 0
int rocketnet_message_server_client_link_mtu( struct rocketnet_message_server_t * server, int client_index );

// a NULL server is a counted no-op that returns NULL
const struct rocketnet_counters_t * rocketnet_message_server_counters( struct rocketnet_message_server_t * server );

// -----------------------------------------
//                           counters
// -----------------------------------------

// every transport and message object keeps a block of monotonic counters,
// one per distinct reason a packet is refused, arrival counted separately
// from outcome. Read them by index through these calls: the count, the
// names and the classes are the library's, so a caller never assumes the
// block's length. Read on the main thread outside update/fill

int rocketnet_num_counters( void );

// a NULL counters is a counted no-op that returns 0
uint64_t rocketnet_counter_value( const struct rocketnet_counters_t * counters, int counter );

const char * rocketnet_counter_name( int counter );

// the class of a counter, one of the ROCKETNET_COUNTER_CLASS_ values, or -1 for
// an index outside the counter list. Allocation-free; callable before init
int rocketnet_counter_class( int counter );

// "refusal", "expected", "path_loss" or "arrival"; NULL for a value that is not a class
const char * rocketnet_counter_class_name( int counter_class );

// 1 when every counter family balances: for each RECEIVED counter, its value
// equals the sum of the outcomes that name it as their family. Otherwise 0,
// with the first unbalanced family (in counter order) written to report as
// "<RECEIVED name> received=<n> outcomes=<m>"; report may be NULL. Read the
// block at a quiescent point, on the thread that owns it: after an update
// returns, when every packet counted as arrived has taken its outcome. A NULL
// counters is a counted no-op that returns 0
int rocketnet_counters_conserved( const struct rocketnet_counters_t * counters, char * report, int report_bytes );

// the SDK's own tests and tools read one stat in an expression: each returns
// the public stats call's struct by value
static inline struct rocketnet_client_stats_t rn_client_stats_of( const struct rocketnet_client_t * client )
{
    struct rocketnet_client_stats_t stats;
    rocketnet_client_stats( client, &stats );
    return stats;
}

static inline struct rocketnet_server_stats_t rn_server_stats_of( const struct rocketnet_server_t * server )
{
    struct rocketnet_server_stats_t stats;
    rocketnet_server_stats( server, &stats );
    return stats;
}

static inline struct rocketnet_server_client_stats_t rn_server_client_stats_of( const struct rocketnet_server_t * server, int client_index )
{
    struct rocketnet_server_client_stats_t stats;
    rocketnet_server_client_stats( server, client_index, &stats );
    return stats;
}

#if ROCKETNET_FIXED_POINT
// the time (rocketnet_time_t) since the last accepted session packet from the remote endpoint; -1 second when none,
#else // #if ROCKETNET_FIXED_POINT
// seconds since the last accepted session packet from the remote endpoint; -1 when none,
#endif // #if ROCKETNET_FIXED_POINT
// not connected or no transport (rocketnet_conditions_t)
rocketnet_time_t rocketnet_server_transport_heard_age( const struct rocketnet_server_transport_t * server_transport, int client_index );
rocketnet_time_t rocketnet_client_transport_heard_age( const struct rocketnet_client_transport_t * client_transport );
uint64_t rocketnet_client_transport_newest_received( const struct rocketnet_client_transport_t * client_transport );

// the message layer's half of rocketnet_conditions_t; false when not connected
bool rocketnet_message_server_conditions( const struct rocketnet_message_server_t * server, int client_index, struct rocketnet_conditions_t * conditions );
bool rocketnet_message_client_conditions( const struct rocketnet_message_client_t * client, struct rocketnet_conditions_t * conditions );

#if ROCKETNET_DEV

// -----------------------------------------
//                  delivery capture (dev only)
// -----------------------------------------

// one connection's delivery state, read for diagnosis by the load tools
// (load_split.c, tools/load_split_capture.h). Development builds only: the
// production library has neither the structs' readers nor their symbols, and
// nothing here is public API. Read on the main thread outside update/fill;
// every value is a plain copy of state the SDK already keeps, and a read
// changes nothing. An empty slot, a disconnected client or a NULL argument
// reads as all zeros with connected 0.
//
// Sequences are transport session sequences: received is the highest the
// replay window has opened from the other end, sent is the highest this end
// has sealed, acked is the highest of this end's sends the other end has
// acknowledged. Ages are seconds at each layer's last update, on that layer's
// own clock (a client transport's clock starts at its first update; the
// message layer reads game time); -1 means never or none. The reliable fields
// are the ordered path's window (standard/MESSAGES.md m5.1, m9): unacked =
// next - U, and the oldest unacknowledged age is that of U's first send

struct rocketnet_delivery_capture_t
{
    int connected;
    int server_mapping_known;              // server slot and remote endpoint are populated
    int server_slot;
    char remote_endpoint[ROCKETNET_MAX_ADDRESS_STRING_LENGTH]; // numeric address and UDP port
    int keep_alive_acked;                   // the other end has acknowledged one of this end's keep-alives
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t last_receive_age;               // since the last accepted session packet; -1 second never
#else // #if ROCKETNET_FIXED_POINT
    double last_receive_age_seconds;        // since the last accepted session packet; -1 never
#endif // #if ROCKETNET_FIXED_POINT
    uint64_t highest_received_sequence;
    uint64_t highest_sent_sequence;
    uint64_t largest_acked_sequence;
    uint64_t reliable_unacked;              // message numbers sent and not yet acknowledged
    uint64_t reliable_resend_queued;        // numbers linked in the resend FIFOs
#if ROCKETNET_FIXED_POINT
    rocketnet_time_t reliable_oldest_unacked_age;    // since U's first send; -1 second when nothing is outstanding
    rocketnet_time_t srtt;
    rocketnet_time_t resend_delay;
#else // #if ROCKETNET_FIXED_POINT
    double reliable_oldest_unacked_age_seconds;    // since U's first send; -1 when nothing is outstanding
    double srtt_seconds;
    double resend_delay_seconds;
#endif // #if ROCKETNET_FIXED_POINT
    int window_stalled;                     // the sender's window is full
    int budget_reliable_waiting;            // this update a reliable item did not fit the send budget
#if ROCKETNET_FIXED_POINT
    rocketnet_fixed_t budget_tokens_q16;              // bytes the send budget allows now, Q48.16; 0 when uncapped
#else // #if ROCKETNET_FIXED_POINT
    double budget_tokens;                   // bytes the send budget allows now; 0 when uncapped
#endif // #if ROCKETNET_FIXED_POINT
};

// one server slot. client_index is the public slot index
void rocketnet_server_delivery_capture( struct rocketnet_server_t * server, int client_index, struct rocketnet_delivery_capture_t * capture );

// the client's current connection
void rocketnet_client_delivery_capture( struct rocketnet_client_t * client, struct rocketnet_delivery_capture_t * capture );

// the layers' halves of the reads above: the transports fill the connection,
// sequence and receive fields, the message objects the reliable and budget
// fields. Each writes only its own fields
void rocketnet_server_transport_delivery_capture( struct rocketnet_server_transport_t * server_transport, int client_index, struct rocketnet_delivery_capture_t * capture );
void rocketnet_client_transport_delivery_capture( struct rocketnet_client_transport_t * client_transport, struct rocketnet_delivery_capture_t * capture );
void rocketnet_message_server_delivery_capture( struct rocketnet_message_server_t * server, int client_index, struct rocketnet_delivery_capture_t * capture );
void rocketnet_message_client_delivery_capture( struct rocketnet_message_client_t * client, struct rocketnet_delivery_capture_t * capture );

#endif // #if ROCKETNET_DEV

// the transport and message counter blocks behind a public server or client,
// NULL when it holds none. Read through rocketnet_counter_value. In every
// build: counters are ABI, and so are their readers
const struct rocketnet_counters_t * rocketnet_server_transport_counter_block( struct rocketnet_server_t * server );
const struct rocketnet_counters_t * rocketnet_server_message_counter_block( struct rocketnet_server_t * server );
const struct rocketnet_counters_t * rocketnet_client_transport_counter_block( struct rocketnet_client_t * client );
const struct rocketnet_counters_t * rocketnet_client_message_counter_block( struct rocketnet_client_t * client );

// the reported round-trip time of the client's connection (RN-1 t15.5), in
// seconds: the minimum first-ack sample, 0 while it has none. The message
// client takes it as its first RTT sample (RN-2 m9.2).
// a NULL client_transport is a counted no-op that returns 0
rocketnet_time_t rocketnet_client_transport_rtt( struct rocketnet_client_transport_t * client_transport );

void rocketnet_client_transport_defer_payload_acks( struct rocketnet_client_transport_t * transport );
void rocketnet_client_transport_accept_payload( struct rocketnet_client_transport_t * transport, int k );

void rocketnet_server_transport_defer_payload_acks( struct rocketnet_server_transport_t * transport );
void rocketnet_server_transport_accept_payload( struct rocketnet_server_transport_t * transport, int k );

#ifdef __cplusplus
}
#endif // #ifdef __cplusplus

#endif // ROCKETNET_SDK_ROCKETNET_LAYERS_H
