/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.  
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#include "rocketnet_internal.h"
#include "rocketnet_packet_lease.h"
#include "rocketnet_platform.h"
#include "rocketnet_config.h"
#include "rocketnet_hash.h"
#include "rocketnet_memory.h"
#include "rocketnet_test_seams.h"

#include <sodium.h>

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <inttypes.h>
#include <atomic>
#include <mutex>
#include <condition_variable>

#if defined( __linux__ )
#include <sys/mman.h>
#if defined( __has_feature )
#if __has_feature( memory_sanitizer )
#include <sanitizer/msan_interface.h>
#define ROCKETNET_DEFAULT_MAP_MSAN 1
#endif // #if __has_feature( memory_sanitizer )
#endif // #if defined( __has_feature )
#endif // #if defined( __linux__ )

// -------------------------------------------------

static void default_assert_function( const char * condition, const char * function, const char * file, int line )
{
    rocketnet_error( "assert failed: ( %s ), function %s, file %s, line %d", condition, function, file, line );

    fflush( stdout );
#if defined( _MSC_VER )
    __debugbreak();
#elif defined( __clang__ )
    __builtin_debugtrap();
#elif defined( __GNUC__ )
    __builtin_trap();
#else
#error "asserts not supported on this platform!"
#endif // #if defined( _MSC_VER )
}

rocketnet_assert_function_t rn_assert_function = default_assert_function;

void rocketnet_assert_function( rocketnet_assert_function_t function )
{
    if ( function )
    {
        rn_assert_function = function;
    }
    else
    {
        rn_assert_function = default_assert_function;
    }
}

// -------------------------------------------------------------

static std::atomic<bool> log_quiet{ false };

void rocketnet_quiet( bool flag )
{
    log_quiet.store( flag, std::memory_order_relaxed );
}

static std::atomic<int> log_level{ ROCKETNET_LOG_LEVEL_INFO };

void rocketnet_log_level( enum rocketnet_log_level_t level )
{
    // A value outside NONE .. SPAM is ignored. Read the int-sized C ABI
    // representation without relying on the C caller's enum signedness.

    int value;
    memcpy( &value, &level, sizeof( value ) );

    if ( value < ROCKETNET_LOG_LEVEL_NONE || value > ROCKETNET_LOG_LEVEL_SPAM )
    {
        return;
    }

    log_level.store( value, std::memory_order_relaxed );
}

// applies a ROCKETNET_LOG_LEVEL value: a whole integer in NONE .. SPAM sets
// the level, anything else keeps it and warns

void rocketnet_log_level_override_apply( const char * value )
{
    int parsed;
    if ( rocketnet_config_parse_int_value( value, &parsed ) &&
         parsed >= ROCKETNET_LOG_LEVEL_NONE && parsed <= ROCKETNET_LOG_LEVEL_SPAM )
    {
        log_level.store( parsed, std::memory_order_relaxed );

        rocketnet_info( "log level overridden to %d", log_level.load( std::memory_order_relaxed ) );
        return;
    }

    rocketnet_warn( "ignoring ROCKETNET_LOG_LEVEL=\"%s\": not a level %d to %d, keeping %d",
                    value ? value : "", ROCKETNET_LOG_LEVEL_NONE, ROCKETNET_LOG_LEVEL_SPAM, log_level.load( std::memory_order_relaxed ) );
}

void rocketnet_thread_priority( bool enabled )
{
    rocketnet_platform_set_thread_priority_enabled( enabled );
}

#if ROCKETNET_DEV
bool rocketnet_get_thread_priority( void )
{
    return rocketnet_platform_thread_priority_enabled();
}
#endif // #if ROCKETNET_DEV

uint64_t rocketnet_get_thread_priority_refusals( void )
{
    return rocketnet_platform_thread_priority_refusals();
}

enum rocketnet_log_level_t rocketnet_log_level_current( void )
{
    return (enum rocketnet_log_level_t) log_level.load( std::memory_order_relaxed );
}

const char * rocketnet_log_level_name( enum rocketnet_log_level_t level )
{
    int value;
    memcpy( &value, &level, sizeof( value ) );

    switch ( value )
    {
        case ROCKETNET_LOG_LEVEL_NONE:  return "NONE";
        case ROCKETNET_LOG_LEVEL_ERROR: return "ERROR";
        case ROCKETNET_LOG_LEVEL_WARN:  return "WARN";
        case ROCKETNET_LOG_LEVEL_INFO:  return "INFO";
        case ROCKETNET_LOG_LEVEL_DEBUG: return "DEBUG";
        case ROCKETNET_LOG_LEVEL_SPAM:  return "SPAM";
        default:                        return "UNKNOWN";
    }
}

static const char * rocketnet_log_level_word( enum rocketnet_log_level_t level )
{
    switch ( (int) level )
    {
        case ROCKETNET_LOG_LEVEL_ERROR: return "error";
        case ROCKETNET_LOG_LEVEL_WARN:  return "warn";
        case ROCKETNET_LOG_LEVEL_INFO:  return "info";
        case ROCKETNET_LOG_LEVEL_DEBUG: return "debug";
        case ROCKETNET_LOG_LEVEL_SPAM:  return "spam";
        default:                        return "???";
    }
}

#if ROCKETNET_DEV
const char * rocketnet_log_level_word_for_test( int level )
{
    return rocketnet_log_level_word( (enum rocketnet_log_level_t) level );
}
#endif // #if ROCKETNET_DEV

const char * rocketnet_status_name( enum rocketnet_status_t status )
{
    int value;
    memcpy( &value, &status, sizeof( value ) );

    switch ( value )
    {
        case ROCKETNET_STATUS_OK:                               return "OK";
        case ROCKETNET_STATUS_ALREADY_INITIALIZED:              return "ALREADY_INITIALIZED";
        case ROCKETNET_STATUS_NOT_INITIALIZED:                  return "NOT_INITIALIZED";
        case ROCKETNET_STATUS_LIVE_ALLOCATIONS:                 return "LIVE_ALLOCATIONS";
        case ROCKETNET_STATUS_PLATFORM_INIT_FAILED:             return "PLATFORM_INIT_FAILED";
        case ROCKETNET_STATUS_CRYPTO_INIT_FAILED:               return "CRYPTO_INIT_FAILED";
        case ROCKETNET_STATUS_INVALID_ARGUMENT:                 return "INVALID_ARGUMENT";
        case ROCKETNET_STATUS_CONFIG_ENV_INVALID:               return "CONFIG_ENV_INVALID";
        case ROCKETNET_STATUS_CONFIG_OUT_OF_RANGE:              return "CONFIG_OUT_OF_RANGE";
        case ROCKETNET_STATUS_MISSING_KEYS:                     return "MISSING_KEYS";
        case ROCKETNET_STATUS_INVALID_PROTOCOL_ID:              return "INVALID_PROTOCOL_ID";
        case ROCKETNET_STATUS_DEV_KEYS_IN_PRODUCTION:           return "DEV_KEYS_IN_PRODUCTION";
        case ROCKETNET_STATUS_INVALID_ADDRESS:                  return "INVALID_ADDRESS";
        case ROCKETNET_STATUS_INVALID_TRANSPORT_LIST:           return "INVALID_TRANSPORT_LIST";
        case ROCKETNET_STATUS_INVALID_CONNECT_TOKEN:            return "INVALID_CONNECT_TOKEN";
        case ROCKETNET_STATUS_CONNECT_TOKEN_EXPIRED:            return "CONNECT_TOKEN_EXPIRED";
        case ROCKETNET_STATUS_TRANSPORT_PORT_ZERO_UNSUPPORTED:  return "TRANSPORT_PORT_ZERO_UNSUPPORTED";
        case ROCKETNET_STATUS_NO_TRANSPORT_FOUND:               return "NO_TRANSPORT_FOUND";
        case ROCKETNET_STATUS_TRANSPORT_BIND_REFUSED:           return "TRANSPORT_BIND_REFUSED";
        case ROCKETNET_STATUS_LINK_MTUS_EMPTY:                  return "LINK_MTUS_EMPTY";
        case ROCKETNET_STATUS_LINK_MTUS_NOT_DESCENDING:         return "LINK_MTUS_NOT_DESCENDING";
        case ROCKETNET_STATUS_LINK_MTUS_TOO_LARGE:              return "LINK_MTUS_TOO_LARGE";
        case ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL:              return "LINK_MTUS_TOO_SMALL";
        case ROCKETNET_STATUS_LINK_MTUS_TOO_SMALL_FOR_MESSAGES: return "LINK_MTUS_TOO_SMALL_FOR_MESSAGES";
        case ROCKETNET_STATUS_OUT_OF_MEMORY:                    return "OUT_OF_MEMORY";
        case ROCKETNET_STATUS_MUTEX_CREATE_FAILED:              return "MUTEX_CREATE_FAILED";
        case ROCKETNET_STATUS_THREAD_CREATE_FAILED:             return "THREAD_CREATE_FAILED";
        case ROCKETNET_STATUS_CLIENT_NOT_DISCONNECTED:          return "CLIENT_NOT_DISCONNECTED";
        case ROCKETNET_STATUS_SERVER_NOT_STOPPED:               return "SERVER_NOT_STOPPED";
        case ROCKETNET_STATUS_FLOW_ID_RESERVED:                 return "FLOW_ID_RESERVED";
        case ROCKETNET_STATUS_TRANSPORT_FAMILIES_UNSUPPORTED:   return "TRANSPORT_FAMILIES_UNSUPPORTED";
        case ROCKETNET_STATUS_CONFIG_NOT_INITIALIZED:           return "CONFIG_NOT_INITIALIZED";
        case ROCKETNET_STATUS_TRANSPORT_NOT_BUILT:              return "TRANSPORT_NOT_BUILT";
        case ROCKETNET_STATUS_TEST_PACKET_FILTER_IN_PRODUCTION: return "TEST_PACKET_FILTER_IN_PRODUCTION";
        case ROCKETNET_STATUS_DEV_CONNECT_TOKEN_IN_PRODUCTION:  return "DEV_CONNECT_TOKEN_IN_PRODUCTION";
        case ROCKETNET_STATUS_CONNECT_TOKEN_PORT_ZERO:          return "CONNECT_TOKEN_PORT_ZERO";
        case ROCKETNET_STATUS_LOOPBACK_HUB_MISSING:             return "LOOPBACK_HUB_MISSING";
        case ROCKETNET_STATUS_LOOPBACK_HUB_MISMATCH:            return "LOOPBACK_HUB_MISMATCH";
        case ROCKETNET_STATUS_LOOPBACK_HUB_IN_USE:              return "LOOPBACK_HUB_IN_USE";
        default:
            break;
    }

    return "UNKNOWN";
}

static void default_log_callback( void * context, enum rocketnet_log_level_t level, const char * message, size_t length )
{
#if !ROCKETNET_UNREAL_ENGINE     // IMPORTANT: Unreal doesn't like printf
    (void) context;

    if ( level != ROCKETNET_LOG_LEVEL_NONE )
    {
        const char * level_string = rocketnet_log_level_word( level );
        printf( "%.6f: %s: %.*s\n", rocketnet_platform_time(), level_string, (int) length, message );
    }
    else
    {
        printf( "%.*s\n", (int) length, message );
    }

    fflush( stdout );
#endif // #if !ROCKETNET_UNREAL_ENGINE
}

static volatile uint64_t rocketnet_log_sink_lock = 0;
static rocketnet_log_function_t rocketnet_log_callback = NULL;
static void * rocketnet_log_callback_context = NULL;

// NULL restores the default sink. the spin lock keeps callback and context together

void rocketnet_log_function( rocketnet_log_function_t callback, void * context )
{
    rocketnet_platform_spin_lock_u64( &rocketnet_log_sink_lock );

    rocketnet_log_callback = callback;
    rocketnet_log_callback_context = callback ? context : NULL;

    rocketnet_platform_spin_unlock_u64( &rocketnet_log_sink_lock );
}

// filters before formatting, then formats once into a 1024-byte buffer

ROCKETNET_PRINTF_FORMAT( 2, 0 )
static void rocketnet_log_v( int level, const char * format, va_list args )
{
    if ( log_quiet.load( std::memory_order_relaxed ) )
    {
        return;
    }
    if ( level != ROCKETNET_LOG_LEVEL_NONE &&
         level > log_level.load( std::memory_order_relaxed ) )
    {
        return;
    }

    char buffer[1024];
    int n = vsnprintf( buffer, sizeof( buffer ), format, args );
    size_t length = ( n < 0 ) ? 0 : ( (size_t) n < sizeof( buffer ) ? (size_t) n : sizeof( buffer ) - 1 );

    rocketnet_platform_spin_lock_u64( &rocketnet_log_sink_lock );

    rocketnet_log_function_t cb = rocketnet_log_callback;
    void * ctx = rocketnet_log_callback_context;

    rocketnet_platform_spin_unlock_u64( &rocketnet_log_sink_lock );

    if ( cb )
    {
        cb( ctx, (enum rocketnet_log_level_t) level, buffer, length );
    }
    else
    {
        default_log_callback( NULL, (enum rocketnet_log_level_t) level, buffer, length );
    }
}

void rocketnet_printf( int level, const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( level, format, args );

    va_end( args );
}

void rocketnet_info( const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( ROCKETNET_LOG_LEVEL_INFO, format, args );

    va_end( args );
}

void rocketnet_warn( const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( ROCKETNET_LOG_LEVEL_WARN, format, args );

    va_end( args );
}

void rocketnet_error( const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( ROCKETNET_LOG_LEVEL_ERROR, format, args );

    va_end( args );
}

void rocketnet_debug( const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( ROCKETNET_LOG_LEVEL_DEBUG, format, args );

    va_end( args );
}

void rocketnet_spam( const char * format, ... )
{
    if ( !rocketnet_api_null_guard( format ) )
    {
        return;
    }

    va_list args;
    va_start( args, format );

    rocketnet_log_v( ROCKETNET_LOG_LEVEL_SPAM, format, args );

    va_end( args );
}

// ------------------------------------------------------------

// The default allocator keeps the library's blocks on base pages on Linux.
// The library plans a server up front and touches little of the plan (a
// 1000-slot server and its clients in one process allocate about 36 GiB and
// touch about 600 MiB), so a block's resident set is one page per sparse
// touch. A transparent huge page makes that touch resident 2 MiB instead.
// Ubuntu 26.04's glibc on arm64 marks the heap and every block malloc maps
// with MADV_HUGEPAGE, and a host whose transparent_hugepage/enabled is
// "always" does the same to every mapping: test_server_stats_current_every_update
// peaked at 18,108 MiB there against 584 MiB with the mark refused
// (GLIBC_TUNABLES=glibc.malloc.hugetlb=0), on an AWS c7g.4xlarge (Graviton3,
// 30 GiB, kernel 7.0, glibc 2.43, 2026-12-02), and the whole Debug unit suite
// was killed by the OOM killer at 16 jobs.
//
// Marking a block MADV_NOHUGEPAGE after malloc returns it is too late: malloc
// has written the block's header, and the first touch of a marked region is a
// whole huge page, which the later mark splits but leaves resident. So a block
// of ROCKETNET_DEFAULT_MAP_BYTES or more is a mapping of its own, marked
// MADV_NOHUGEPAGE before any byte of it is touched; smaller blocks come from
// malloc. 128 KiB is glibc's own default mmap threshold; measured on the
// c7g, the case above then peaks at 598 MiB (64 KiB: 597; 1 MiB: 694, the
// blocks under it sparse in a marked heap; marking after malloc: about 702). Each
// block carries a ROCKETNET_DEFAULT_PREFIX_BYTES prefix ahead of
// the pointer returned: the mapping's length, or 0 for a malloc block, which
// is how the free tells the two apart. The mark is a hint about page size
// only and changes no byte; it is refused (EINVAL) only by a kernel without
// transparent huge pages, where there is nothing to keep off. An allocator
// the application installs is its own and is left as it is (docs/MEMORY.md).
#if defined( __linux__ )
#define ROCKETNET_DEFAULT_MAP_BYTES ( (size_t) 128 * 1024 )
#define ROCKETNET_DEFAULT_PREFIX_BYTES 16u

void * rocketnet_default_malloc_function( void * context, size_t bytes )
{
    (void) context;
    if ( bytes > SIZE_MAX - ROCKETNET_DEFAULT_PREFIX_BYTES )
    {
        return NULL;
    }
    const size_t total = bytes + ROCKETNET_DEFAULT_PREFIX_BYTES;
    uint8_t * start = NULL;
    uint64_t mapped = 0;
    if ( bytes >= ROCKETNET_DEFAULT_MAP_BYTES )
    {
        void * map = mmap( NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
        if ( map == MAP_FAILED )
        {
            return NULL;
        }
        (void) madvise( map, total, MADV_NOHUGEPAGE ); // a hint; see above
#if defined( ROCKETNET_DEFAULT_MAP_MSAN )
        // MemorySanitizer takes a fresh mapping as initialized (the kernel
        // zero-fills it); malloc's blocks it takes as uninitialized. Poison
        // the mapping so an uninitialized read of a large block is reported
        // as it was when every block came from malloc.
        __msan_allocated_memory( map, total );
#endif // #if defined( ROCKETNET_DEFAULT_MAP_MSAN )
        start = (uint8_t *) map;
        mapped = (uint64_t) total;
    }
    else
    {
        start = (uint8_t *) malloc( total );
        if ( !start )
        {
            return NULL;
        }
    }
    memcpy( start, &mapped, sizeof( mapped ) );
    return start + ROCKETNET_DEFAULT_PREFIX_BYTES;
}

void rocketnet_default_free_function( void * context, void * p )
{
    (void) context;
    if ( !p )
    {
        return;
    }
    uint8_t * start = (uint8_t *) p - ROCKETNET_DEFAULT_PREFIX_BYTES;
    uint64_t mapped = 0;
    memcpy( &mapped, start, sizeof( mapped ) );
    if ( mapped != 0 )
    {
        munmap( start, (size_t) mapped );
    }
    else
    {
        free( start );
    }
}
#else // #if defined( __linux__ )
void * rocketnet_default_malloc_function( void * context, size_t bytes )
{
    (void) context;
    return malloc( bytes );
}

void rocketnet_default_free_function( void * context, void * p )
{
    (void) context;

    free( p );
}
#endif // #if defined( __linux__ )

// The installed allocator pair, fixed while any allocation of it is live,
// read by rocketnet_malloc with no lock. Install closes the door first: it
// publishes the installing sentinel, then reads the live count, all
// sequentially consistent with rocketnet_malloc's count and load. Either
// install sees the call counted and refuses with LIVE_ALLOCATIONS, putting
// the pair back, or the call sees the sentinel, uncounts itself and tries
// again once the new pair is published, whole, in the slot the old pair is
// not in. A call copies the pair it read, so its allocate and the release its
// header keeps are one pair's (proofs/tla/RNAllocatorInstall.tla:
// ReleasedThroughItsPair, CountCoversCalls, InstallOnlyWhenIdle).

struct rocketnet_allocator_pair_t
{
    void * ( *allocate )( void * context, size_t bytes );
    void ( *release )( void * context, void * p );
};

static rocketnet_allocator_pair_t rocketnet_allocator_pairs[2] = {
    { rocketnet_default_malloc_function, rocketnet_default_free_function },
    { rocketnet_default_malloc_function, rocketnet_default_free_function },
};

static const rocketnet_allocator_pair_t rocketnet_allocator_installing = { NULL, NULL };

static std::atomic<const rocketnet_allocator_pair_t *> rocketnet_allocator_pair{ &rocketnet_allocator_pairs[0] };

static std::mutex rocketnet_lifecycle_mutex;

#if ROCKETNET_DEV
// the lifecycle lock's takes, ever, on this thread: the unit seam that shows
// which calls take it
static thread_local uint64_t rocketnet_lifecycle_locks_on_this_thread = 0;

uint64_t rocketnet_lifecycle_locks_for_test()
{
    return rocketnet_lifecycle_locks_on_this_thread;
}
#endif // #if ROCKETNET_DEV

// the lifecycle lock, held for a scope
struct rn_lifecycle_lock_t
{
    rn_lifecycle_lock_t()
    {
        rocketnet_lifecycle_mutex.lock();
#if ROCKETNET_DEV
        ++rocketnet_lifecycle_locks_on_this_thread;
#endif // #if ROCKETNET_DEV
    }

    ~rn_lifecycle_lock_t() { rocketnet_lifecycle_mutex.unlock(); }

    rn_lifecycle_lock_t( const rn_lifecycle_lock_t & ) = delete;
    rn_lifecycle_lock_t & operator=( const rn_lifecycle_lock_t & ) = delete;
};

// the installed allocator's live allocations, allocator callbacks in flight
// included: rocketnet_malloc counts before it calls the allocator, and
// rocketnet_free after the release returns. Install and term read it.

static std::atomic<size_t> rocketnet_allocations{ 0 };

static bool rocketnet_initialized = false;
static bool rocketnet_transitioning = false;

static std::atomic<uint64_t> rocketnet_api_misuses{ 0 };

uint64_t rocketnet_api_misuse_count()
{
    return rocketnet_api_misuses.load( std::memory_order_relaxed );
}

void rocketnet_api_misuse_record()
{
    rocketnet_api_misuses.fetch_add( 1, std::memory_order_relaxed );
}

bool rocketnet_library_initialized()
{
    rn_lifecycle_lock_t lock;
    return rocketnet_initialized;
}

struct rocketnet_allocation_header_t
{
    void * base;
    void * context;
    void ( *free_function )( void *, void * );
#if ROCKETNET_RED_ZONES
    size_t bytes;                       // the allocator's block, so free can unpoison all of it
#endif // #if ROCKETNET_RED_ZONES
};

uint64_t rocketnet_allocation_overhead()
{
    // ASan builds: a red zone after the caller's bytes (sdk/rocketnet_memory.h)
    return sizeof( rocketnet_allocation_header_t ) + ROCKETNET_ALLOCATION_ALIGNMENT - 1 + ROCKETNET_RED_ZONE_BYTES;
}

#if ROCKETNET_DEV
// called by install between its count read and its publish, on the
// installing thread: the seam that widens that window for the install race
// harness (tests/test_lifecycle.cpp)
static void ( *rocketnet_allocator_install_hook )( void ) = nullptr;

void rocketnet_allocator_set_install_hook_for_test( void ( *hook )( void ) )
{
    rocketnet_allocator_install_hook = hook;
}

// called by rocketnet_malloc on the calling thread at its steps: once
// counted, before the pair read (ROCKETNET_ALLOCATOR_STEP_COUNTED), and
// after it met the installing sentinel and uncounted itself
// (ROCKETNET_ALLOCATOR_STEP_WAITED). The seam that drives one call's
// interleaving with install step by step (tests/test_unit_allocator_install_steps.cpp,
// tests/test_lifecycle.cpp)
static std::atomic<void ( * )( int step )> rocketnet_allocator_call_hook{ nullptr };

void rocketnet_allocator_set_call_hook_for_test( void ( *hook )( int step ) )
{
    rocketnet_allocator_call_hook.store( hook, std::memory_order_relaxed );
}

static void rn_allocator_call_step( int step )
{
    void ( *hook )( int step ) = rocketnet_allocator_call_hook.load( std::memory_order_relaxed );
    if ( hook )
    {
        hook( step );
    }
}
#endif // #if ROCKETNET_DEV

// call with the lifecycle lock held. NULL for both is the system allocator

static int rn_allocator_install_locked( void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) )
{
    if ( ( malloc_function == NULL ) != ( free_function == NULL ) )
    {
        return ROCKETNET_STATUS_INVALID_ARGUMENT;
    }

    if ( !malloc_function )
    {
        malloc_function = rocketnet_default_malloc_function;
        free_function = rocketnet_default_free_function;
    }

    if ( rocketnet_initialized || rocketnet_transitioning )
    {
        return ROCKETNET_STATUS_ALREADY_INITIALIZED;
    }
    const rocketnet_allocator_pair_t * installed = rocketnet_allocator_pair.load( std::memory_order_seq_cst );
    if ( malloc_function == installed->allocate && free_function == installed->release )
    {
        return ROCKETNET_STATUS_OK;
    }

    // proofs/tla/RNAllocatorInstall.tla InstallBegin, InstallCheck and
    // InstallPublish: the door closes, the count is read, then the pair goes
    // back or the new one is published. A call spinning on the sentinel holds
    // a count from its add to its uncount, so it can make install refuse with
    // LIVE_ALLOCATIONS; that happens only when something allocates while init
    // or rocketnet_allocator_internal runs.

    rocketnet_allocator_pair.store( &rocketnet_allocator_installing, std::memory_order_seq_cst );
    if ( rocketnet_allocations.load( std::memory_order_seq_cst ) != 0 )
    {
        rocketnet_allocator_pair.store( installed, std::memory_order_seq_cst );
        return ROCKETNET_STATUS_LIVE_ALLOCATIONS;
    }

#if ROCKETNET_DEV
    if ( rocketnet_allocator_install_hook )
    {
        rocketnet_allocator_install_hook();
    }
#endif // #if ROCKETNET_DEV

    rocketnet_allocator_pair_t * next = &rocketnet_allocator_pairs[installed == &rocketnet_allocator_pairs[0] ? 1 : 0];
    next->allocate = malloc_function;
    next->release = free_function;
    rocketnet_allocator_pair.store( next, std::memory_order_seq_cst );

    return ROCKETNET_STATUS_OK;
}

// call with the lifecycle lock held: whether these functions (NULL for both
// is the system allocator) are the allocator already installed

static bool rn_allocator_installed_locked( void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) )
{
    const rocketnet_allocator_pair_t * installed = rocketnet_allocator_pair.load( std::memory_order_seq_cst );
    if ( !malloc_function && !free_function )
    {
        return installed->allocate == rocketnet_default_malloc_function && installed->release == rocketnet_default_free_function;
    }

    return malloc_function == installed->allocate && free_function == installed->release;
}

// whether these functions are the installed allocator, read with no lock
// and no allocation; false while an install is publishing

bool rocketnet_allocator_installed( void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) )
{
    const rocketnet_allocator_pair_t * installed = rocketnet_allocator_pair.load( std::memory_order_seq_cst );
    return installed != &rocketnet_allocator_installing && installed->allocate == malloc_function && installed->release == free_function;
}

int rocketnet_allocator_internal( void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) )
{
    int status = ROCKETNET_STATUS_INVALID_ARGUMENT;

    if ( malloc_function && free_function )
    {
        rn_lifecycle_lock_t lock;

        status = rn_allocator_install_locked( malloc_function, free_function );
    }

    if ( status != ROCKETNET_STATUS_OK )
    {
        rocketnet_error( "allocator replacement requires an uninitialized library with no live allocations" );

        rocketnet_api_misuse_record();
    }

    return status;
}

void * rocketnet_malloc( void * context, size_t bytes )
{
    const size_t alignment = ROCKETNET_ALLOCATION_ALIGNMENT;
    const size_t overhead = (size_t) rocketnet_allocation_overhead();
    if ( bytes > SIZE_MAX - overhead )
    {
        return NULL;
    }

    // counted first, so install and term see the call in flight, then the
    // pair read and copied whole, with no lock; an install in progress is
    // waited out uncounted (proofs/tla/RNAllocatorInstall.tla CallCount,
    // CallRead, then CallAllocate)

    rocketnet_allocator_pair_t installed;
    for ( ;; )
    {
        rocketnet_allocations.fetch_add( 1, std::memory_order_seq_cst );
#if ROCKETNET_DEV
        rn_allocator_call_step( ROCKETNET_ALLOCATOR_STEP_COUNTED );
#endif // #if ROCKETNET_DEV

        const rocketnet_allocator_pair_t * pair = rocketnet_allocator_pair.load( std::memory_order_seq_cst );
        if ( pair != &rocketnet_allocator_installing )
        {
            installed = *pair;
            break;
        }

        rocketnet_allocations.fetch_sub( 1, std::memory_order_seq_cst );
#if ROCKETNET_DEV
        rn_allocator_call_step( ROCKETNET_ALLOCATOR_STEP_WAITED );
#endif // #if ROCKETNET_DEV
    }

    void * base = installed.allocate( context, bytes + overhead );
    if ( !base )
    {
        rocketnet_allocations.fetch_sub( 1, std::memory_order_release );
        return NULL;
    }

    const uintptr_t aligned = ( (uintptr_t) base + overhead - ROCKETNET_RED_ZONE_BYTES ) & ~(uintptr_t) ( alignment - 1 );
    rocketnet_allocation_header_t * header = (rocketnet_allocation_header_t *) ( aligned - sizeof( rocketnet_allocation_header_t ) );
    header->base = base;
    header->context = context;
    header->free_function = installed.release;

#if ROCKETNET_RED_ZONES
    // everything of the allocator's block but the header and the caller's
    // bytes is poisoned: the slack before the header and, at least
    // ROCKETNET_RED_ZONE_BYTES of it, after the caller's bytes
    header->bytes = bytes + overhead;
    rocketnet_red_zone_poison( base, (uint64_t) ( (uintptr_t) header - (uintptr_t) base ) );
    rocketnet_red_zone_poison( (uint8_t *) aligned + bytes, (uint64_t) ( (uintptr_t) base + bytes + overhead - ( aligned + bytes ) ) );
#endif // #if ROCKETNET_RED_ZONES

    return (void *) aligned;
}

void rocketnet_free( void * context, void * p )
{
    (void) context;

    if ( !p )
    {
        return;
    }

    const rocketnet_allocation_header_t allocation = *(rocketnet_allocation_header_t *) ( (uint8_t *) p - sizeof( rocketnet_allocation_header_t ) );

#if ROCKETNET_RED_ZONES
    // the block goes back to its allocator whole and addressable, red zones
    // included (an allocator that reuses it without ASan's own free sees no poison)
    rocketnet_red_zone_unpoison( allocation.base, allocation.bytes );
#endif // #if ROCKETNET_RED_ZONES

    // proofs/tla/RNAllocatorInstall.tla CallFree: through the header's
    // release, then uncounted

    allocation.free_function( allocation.context, allocation.base );

    rocketnet_allocations.fetch_sub( 1, std::memory_order_release );
}

double rocketnet_time()
{
    return rocketnet_platform_time();
}

double rocketnet_sleep_clamp( double seconds )
{
    if ( !( seconds > 0.0 ) )
    {
        return 0.0;
    }
    if ( seconds > ROCKETNET_SLEEP_MAX_SECONDS )
    {
        return ROCKETNET_SLEEP_MAX_SECONDS;
    }

    return seconds;
}

#if ROCKETNET_DEV
static thread_local uint64_t rocketnet_sleep_platform_dispatch_count = 0;
static thread_local void ( *rocketnet_sleep_platform_dispatch_override_for_test )( double seconds ) = nullptr;

uint64_t rocketnet_sleep_platform_dispatch_count_for_test()
{
    return rocketnet_sleep_platform_dispatch_count;
}

void rocketnet_sleep_set_platform_dispatch_for_test( void ( *dispatch )( double seconds ) )
{
    rocketnet_sleep_platform_dispatch_override_for_test = dispatch;
}
#endif // #if ROCKETNET_DEV

void rocketnet_sleep( double seconds )
{
    const double clamped = rocketnet_sleep_clamp( seconds );
    if ( clamped > 0.0 )
    {
#if ROCKETNET_DEV
        ++rocketnet_sleep_platform_dispatch_count;

        if ( rocketnet_sleep_platform_dispatch_override_for_test )
        {
            rocketnet_sleep_platform_dispatch_override_for_test( clamped );
            return;
        }
#endif // #if ROCKETNET_DEV
        rocketnet_platform_sleep( clamped );
    }
}

// -------------------------------------------------------------

uint64_t rocketnet_protocol_version_hash( int major, int minor )
{
    char text[64];
    snprintf( text, sizeof( text ), "%d.%d", major, minor );
    return rocketnet_hash_string( text );
}

// a draw holds the source like the key and token generators (below), since
// these run before rocketnet_init and beside rocketnet_term on any thread
// (proofs/tla/RNCryptoSource.tla: a call). A source that cannot open is drawn
// from anyway: sodium's own draw then aborts with the misuse line, as before.
static void rocketnet_random_draw( void * data, size_t bytes )
{
    const bool held = rocketnet_crypto_acquire();
    randombytes_buf( data, bytes );
    if ( held )
    {
        rocketnet_crypto_release();
    }
}

uint64_t rocketnet_random_uint64()
{
    uint64_t value;
    rocketnet_random_draw( &value, sizeof( value ) );
    return value;
}

void rocketnet_random_bytes( uint8_t * data, size_t bytes )
{
    if ( !rocketnet_api_null_guard( data ) )
    {
        return;
    }

    rocketnet_random_draw( data, bytes );
}

// The bundled sodium opens its random source on a draw, without a lock,
// whenever its flag is clear: before sodium_init, and on macOS after
// rocketnet_term closed the source (proofs/tla/RNCryptoSource.tla DrawCheck,
// DrawOpen). The key and token generators and rocketnet_random_uint64 and
// rocketnet_random_bytes run before rocketnet_init and beside rocketnet_term
// on any thread, so each holds the source across its draws
// (rocketnet_crypto_acquire, rocketnet_crypto_release). The first
// holder opens it under the mutex, and term closes it under the mutex once
// no holder is left. open, holders and closing change only under the mutex,
// and open is clear only while holders is zero.

static std::mutex rocketnet_crypto_mutex;
static std::condition_variable rocketnet_crypto_changed;
static bool rocketnet_crypto_open = false;
static bool rocketnet_crypto_closing = false;
static int rocketnet_crypto_holders = 0;

#if ROCKETNET_DEV
static std::atomic<bool> rocketnet_crypto_source_failure( false );

void rocketnet_dev_set_crypto_source_failure( bool fail )
{
    rocketnet_crypto_source_failure.store( fail, std::memory_order_seq_cst );
}
#endif // #if ROCKETNET_DEV

// proofs/tla/RNCryptoSource.tla StirCheck, StirOpen: sodium_init opens the
// source only the first time it runs, so the stir reopens it after a term
// closed it. Called with the mutex held. In a development build the crypto
// source failure seam (sdk/rocketnet_test_seams.h) makes the open fail.
static bool rocketnet_crypto_open_locked()
{
#if ROCKETNET_DEV
    if ( rocketnet_crypto_source_failure.load( std::memory_order_seq_cst ) )
    {
        return false;
    }
#endif // #if ROCKETNET_DEV

    if ( rocketnet_crypto_open )
    {
        return true;
    }
    if ( sodium_init() < 0 )
    {
        return false;
    }
    randombytes_stir();
    rocketnet_crypto_open = true;
    return true;
}

static bool rocketnet_crypto_open_source()
{
    std::lock_guard<std::mutex> lock( rocketnet_crypto_mutex );
    return rocketnet_crypto_open_locked();
}

// proofs/tla/RNCryptoSource.tla Acquire, Recheck and Publish: the source a
// holder holds stays open until the matching release
bool rocketnet_crypto_acquire()
{
    std::unique_lock<std::mutex> lock( rocketnet_crypto_mutex );
    rocketnet_crypto_changed.wait( lock, []()
                                   { return !rocketnet_crypto_closing; } );
    if ( !rocketnet_crypto_open_locked() )
    {
        return false;
    }
    rocketnet_crypto_holders++;
    return true;
}

// proofs/tla/RNCryptoSource.tla Release
void rocketnet_crypto_release()
{
    std::lock_guard<std::mutex> lock( rocketnet_crypto_mutex );
    rocketnet_crypto_holders--;
    if ( rocketnet_crypto_holders == 0 )
    {
        rocketnet_crypto_changed.notify_all();
    }
}

// proofs/tla/RNCryptoSource.tla Term: the bundled sodium keeps /dev/urandom
// open on macOS, so term closes it once no draw is in flight; holders that
// arrive meanwhile wait for the close. A system libsodium may be shared with
// the application, so only the bundled one is closed.
static void rocketnet_crypto_close()
{
#if defined( ROCKETNET_BUNDLED_SODIUM ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
    std::unique_lock<std::mutex> lock( rocketnet_crypto_mutex );
    rocketnet_crypto_closing = true;
    rocketnet_crypto_changed.wait( lock, []()
                                   { return rocketnet_crypto_holders == 0; } );
    (void) randombytes_close();
    rocketnet_crypto_open = false;
    rocketnet_crypto_closing = false;
    rocketnet_crypto_changed.notify_all();
#endif // #if defined( ROCKETNET_BUNDLED_SODIUM ) && ROCKETNET_PLATFORM == ROCKETNET_PLATFORM_MAC
}

// -------------------------------------------------------------

size_t rocketnet_copy_string( char * dest, const char * source, size_t dest_size )
{
    if ( !rocketnet_api_null_guard( dest ) )
    {
        return 0;
    }
    if ( !rocketnet_api_null_guard( source ) )
    {
        return 0;
    }
    if ( dest_size == 0 )
    {
        return 0;
    }

    memset( dest, 0, dest_size );

    size_t i = 0;
    for ( ; i < dest_size - 1; i++ )
    {
        if ( source[i] == '\0' )
        {
            break;
        }

        dest[i] = source[i];
    }

    return i;
}

// -------------------------------------------------------------

const char * rocketnet_platform_name( int platform_id )
{
    switch ( platform_id )
    {
        case ROCKETNET_PLATFORM_WINDOWS: return "windows";
        case ROCKETNET_PLATFORM_MAC:     return "mac";
        case ROCKETNET_PLATFORM_LINUX:   return "linux";
        case ROCKETNET_PLATFORM_IOS:     return "ios";
        case ROCKETNET_PLATFORM_BSD:     return "bsd";
        default:
            break;
    }

    return "unknown";
}

// sodium aborts the process on a misuse it cannot return from, an
// unavailable OS random source above all (randombytes_stir, randombytes_buf).
// The handler runs before that abort: the process ends with one error line
// that names the cause. Installed only on the bundled sodium, whose handler
// slot is this library's own; a system libsodium's belongs to the application.

#if defined( ROCKETNET_BUNDLED_SODIUM )
static void rocketnet_sodium_misuse()
{
    rocketnet_error( "sodium refused an operation it cannot complete (the OS random source is unavailable, or a sodium misuse). the process aborts" );
    (void) fflush( stdout );
}
#endif // #if defined( ROCKETNET_BUNDLED_SODIUM )

#if ROCKETNET_DEV
void rocketnet_sodium_misuse_for_test()
{
    sodium_misuse();
}
#endif // #if ROCKETNET_DEV

enum rocketnet_status_t rocketnet_init( void * context, void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ) )
{
    int status = ROCKETNET_STATUS_OK;
    (void) rocketnet_init_internal( context, malloc_function, free_function, &status );
    return (enum rocketnet_status_t) status;
}

bool rocketnet_init_internal( void * context, void * ( *malloc_function )( void * context, size_t bytes ), void ( *free_function )( void * context, void * p ), int * status )
{
    int refused = ROCKETNET_STATUS_OK;
    bool other_allocator = false;

    {
        rn_lifecycle_lock_t lock;

        refused = rn_allocator_install_locked( malloc_function, free_function );
        if ( refused == ROCKETNET_STATUS_OK )
        {
            rocketnet_transitioning = true;
        }
        else if ( refused == ROCKETNET_STATUS_ALREADY_INITIALIZED )
        {
            other_allocator = !rn_allocator_installed_locked( malloc_function, free_function );
        }
    }

    if ( refused != ROCKETNET_STATUS_OK )
    {
        if ( status )
        {
            *status = refused;
        }

        if ( refused == ROCKETNET_STATUS_ALREADY_INITIALIZED && other_allocator )
        {
            // init refuses its allocator: the library runs on another one

            rocketnet_error( "rocketnet_init: rocketnet is already initialized with another allocator" );

            rocketnet_api_misuse_record();
        }
        else if ( refused == ROCKETNET_STATUS_ALREADY_INITIALIZED )
        {
            rocketnet_error( "rocketnet_init: rocketnet is already initialized" );
        }
        else if ( refused == ROCKETNET_STATUS_INVALID_ARGUMENT )
        {
            rocketnet_error( "rocketnet_init: pass both allocator functions, or NULL for both" );

            rocketnet_api_misuse_record();
        }
        else
        {
            rocketnet_error( "rocketnet_init: the allocator cannot change while allocations are live" );

            rocketnet_api_misuse_record();
        }

        return false;
    }

    (void) context;

    // the level first, so init's own lines obey it, a failure line included

    char log_level_override[ROCKETNET_PLATFORM_GETENV_MAX_BYTES];
    if ( rocketnet_platform_getenv( "ROCKETNET_LOG_LEVEL", log_level_override, sizeof( log_level_override ) ) != 0 )
    {
        rocketnet_log_level_override_apply( log_level_override );
    }

    const bool platform_ready = rocketnet_platform_init();

    // before rocketnet_crypto_open_source, whose sodium_init and stir are the
    // first read of the OS random source; it stays installed after term, for
    // the key generators that need no init. sodium sets and reads the
    // handler under its own lock (sodium/README.md, "POSIX lock"), so a
    // generator's draw on another thread meanwhile reads it whole
#if defined( ROCKETNET_BUNDLED_SODIUM )
    if ( platform_ready )
    {
        (void) sodium_set_misuse_handler( rocketnet_sodium_misuse );
    }
#endif // #if defined( ROCKETNET_BUNDLED_SODIUM )

    const bool sodium_ready = platform_ready && rocketnet_crypto_open_source();
    if ( !sodium_ready )
    {
        if ( platform_ready )
        {
            rocketnet_platform_term();
        }

        {
            rn_lifecycle_lock_t lock;

            rocketnet_transitioning = false;
        }

        if ( status )
        {
            *status = platform_ready ? ROCKETNET_STATUS_CRYPTO_INIT_FAILED : ROCKETNET_STATUS_PLATFORM_INIT_FAILED;
        }

        rocketnet_error( platform_ready ? "failed to initialize sodium" : "failed to initialize platform" );
        return false;
    }

    rocketnet_info( "rocketnet version is %s", ROCKETNET_VERSION_FULL );
    rocketnet_info( "platform is %s", rocketnet_platform_name( rocketnet_platform_id() ) );

    {
        rn_lifecycle_lock_t lock;

        rocketnet_initialized = true;
        rocketnet_transitioning = false;
    }

    if ( status )
    {
        *status = ROCKETNET_STATUS_OK;
    }

    return true;
}

enum rocketnet_status_t rocketnet_term()
{
    return (enum rocketnet_status_t) rocketnet_term_internal();
}

int rocketnet_term_internal()
{
    bool not_initialized = false;
    bool live_allocations = false;

    {
        rn_lifecycle_lock_t lock;

        if ( !rocketnet_initialized || rocketnet_transitioning )
        {
            not_initialized = true;
        }
        else
        {
            live_allocations = rocketnet_allocations.load( std::memory_order_acquire ) != 0;
            if ( !live_allocations )
            {
                rocketnet_transitioning = true;
            }
        }
    }

    if ( not_initialized )
    {
        rocketnet_error( "rocketnet_term: rocketnet is not initialized" );
        return ROCKETNET_STATUS_NOT_INITIALIZED;
    }

    if ( live_allocations )
    {
        rocketnet_error( "destroy all objects and allocations before terminating rocketnet" );
        return ROCKETNET_STATUS_LIVE_ALLOCATIONS;
    }

    rocketnet_crypto_close();
    rocketnet_platform_term();

    rn_lifecycle_lock_t lock;

    rocketnet_initialized = false;
    rocketnet_transitioning = false;

    return ROCKETNET_STATUS_OK;
}

// ---------------------------------------------------------------

uint64_t rocketnet_next_packet_lease_id()
{
    static std::atomic<uint64_t> next{ 1 };
    uint64_t ticket = next.load( std::memory_order_relaxed );
    while ( ticket != UINT64_MAX )
    {
        if ( next.compare_exchange_weak( ticket, ticket + 1, std::memory_order_relaxed ) )
        {
            return ticket;
        }
    }

    return 0;
}
