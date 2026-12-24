/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The public light-client profile, pinned. A 1000-slot server and a client
// report lifecycle peaks within the bounds pinned below, this test's own
// readings for each platform, and both endpoints create and destroy on the
// profile without opening a socket.

#include "test_unit_registry.h"
#include "msan_scale_allocator.h"
#include "rocketnet.h"
#include "rocketnet_allocator.h"
#include "rocketnet_connect_token.h"
#include "rocketnet_history.h"
#include "rocketnet_memory.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#define check rocketnet_unit_check

// the test's own protocol id, server key and packet filter (never the
// published development values, which a production library refuses), set
// over the profile before a size or a create, so the cases run against the
// development and the production library alike

static const uint8_t light_packet_filter[ROCKETNET_PACKET_FILTER_BYTES] = { 0x4C, 0x49, 0x47, 0x48 };

static void light_server_keys( struct rocketnet_server_config_t * config )
{
    config->protocol_id = 0x4C49474854ULL;

    uint8_t seed[32];
    for ( int i = 0; i < 32; i++ )
    {
        seed[i] = (uint8_t) ( 0x4C ^ i );
    }
    memcpy( config->server_key, seed, sizeof( config->server_key ) );
    memcpy( config->packet_filter, light_packet_filter, sizeof( config->packet_filter ) );
}

static void light_client_filter( struct rocketnet_client_config_t * config )
{
    memcpy( config->packet_filter, light_packet_filter, sizeof( config->packet_filter ) );
}

// The bounds below are the source for these figures. docs/MEMORY.md "Server
// memory footprint" (where USAGE.md points) quotes one v1.1.0 query of a Linux
// development build, not these pins, and docs/LOAD.md says how sizing figures
// are regenerated. required_memory is the lifecycle peak the caller's allocator sees (create,
// connect or start, stop or disconnect, again, destroy) for the largest
// transport the default transport order can grant, so it differs by platform and by
// ROCKETNET_DEV (a development endpoint also owns its link simulator). Each
// bound is the figure this test read, Release, for
// rocketnet_server_required_memory at max_clients 1000 and
// rocketnet_client_required_memory under the profile: on Linux x86-64 with
// io_uring and XDP built, on macOS arm64, and on Windows x64 with MSVC.
// The transport order is the build's (sdk/rocketnet_driver.cpp: the transports
// compiled for the platform), not the host's, so a development build in one
// of those three configurations reads exactly the pin and the check is
// equality: a figure that falls leaves the pin stale-high, and growth back up
// to it would pass unseen, so a fall fails too until the pin is moved to the
// new figure. A build outside them (another architecture, XDP or io_uring not
// built) grants fewer transports and reports less; a production build
// (ROCKETNET_DEV 0) has no link simulator and reports less too; there the
// check is at most, and the case says so (LIGHT_PINNED_CONFIGURATION).
// The case prints its actual= line only with ROCKETNET_TEST_VERBOSE=1 or when
// it fails; the suite captures a passing case's output.
// The server figures include the disconnect ring of 2 * ROCKETNET_MAX_CLIENTS
// bursts (proofs/tla/ServerStopSpread.tla RingSize, 1088 bytes an entry) and,
// in the plan of a transport that takes replay marks (xdp on Linux, msgx on
// macOS), the per-slot replay records
// (rocketnet_server_replay_marks_allocation_bytes); they reach a pin only
// where that transport's plan is the peak (msgx on macOS; the Linux x86-64
// figure did not move when the record grew, 2026-11-13, amd-2, gcc, Release,
// DEV ON).
// The figures are the planned peak; required_memory adds a fixed 1 MiB of
// slack on top for the caller's heap (sdk/rocketnet_api.cpp
// rn_required_memory_slack_bytes), so each check adds it back.
// On every platform the encryption map index has 2 * capacity uint32_t cells
// (sdk/rocketnet_encryption_map.cpp, index_cells), and the development
// endpoint's link simulator carries the receive_any delivery bound and hint
// and two receive_any scan counters (sdk/rocketnet_network_simulator.h,
// 40 bytes).
// The counter union (53 more rows in every counter block) moved every pin:
// on Linux x86_64 the client by 832 bytes and the server by 896 (bench, gcc,
// Debug: actual=15186002 and 3111677747); on macOS the client by 768 and the
// server by 960 (the studio, Debug); on Windows the client by 832 and the
// server by 960 (the unit job: actual=15389868 and 1469501759).
// The payload ring revision adds 48 server bytes on macOS and Linux x64.
// Apply that same delta to the other 64-bit server pins.
// Separating ACK storage and adding the new config fields adds 86,032
// server bytes at 1000 slots and 64 client bytes on Linux x86-64.
// The other 64-bit targets use the same deltas pending their CI readings.
#define LIGHT_REQUIRED_MEMORY_SLACK_BYTES ( (size_t) 1024 * 1024 )
// An AddressSanitizer build plans its red zones too (sdk/rocketnet_memory.h):
// each connection a red zone after each region part and one after its views,
// and a red zone plus 8 header bytes for each other carved array and each
// allocation. The fixed term is a bound of mine, 512 such arrays and
// allocations; Linux read 7720 bytes of it at 1000 clients (2026-11-12, gcc
// Debug ASan: actual= 3112964443), the macOS client 3184 bytes over its
// figure (Apple clang Debug ASan: actual= 15039610), and Windows 19656 bytes,
// 273 of them, with the iocp plan at 16 lanes a server (2026-11-14, MSVC
// Release ASan: actual=1579591079, the non-ASan figure 1578291423 plus
// 1280000 for the connections and 19656), past the 256 this bound was before.
// 0 in every other build.
#define LIGHT_RED_ZONE_BYTES( connections ) ( (size_t) ( connections ) * ( RN_NUM_PARTS + 1 ) * ROCKETNET_RED_ZONE_BYTES + ( ROCKETNET_RED_ZONE_BYTES > 0 ? (size_t) 512 * ( ROCKETNET_RED_ZONE_BYTES + 8 ) : 0 ) )
// ACK confirmation and per-connection counts add 56000 bytes at 1000
// clients after alignment. The client plan grows by one 64-byte step on
// Linux and stays the same on macOS and Windows. Measured on macOS arm64,
// Linux x86-64 and Windows x64, derived for Linux arm64.
#if defined( _WIN32 )
// Windows x64, MSVC, Release.
// The server protocol's cookie reply limit (a 262144-bit bitmap carved with
// the transport, its pointer, word count and key) adds 32832 bytes on macOS
// and 32768 on Linux, measured; this figure adds the larger, computed and
// not measured on Windows.
// Each connection's rn_window_ack_t holds the two resend sent marks
// (resend_sent, chunk_sent), adding 8 bytes a connection, 8000 at 1000
// clients, computed and not measured on Windows.
// Each channel's send state widens its per-priority queued counts to
// uint64_t (rn_channel_send_t, 40 to 64 bytes), adding 24 bytes a channel,
// 192 a light connection (8 channels), 192000 at 1000 clients, computed and
// not measured on Windows.
// The development resend gap record counts its resends in uint64_t
// (rn_resend_gaps_t count), adding 8 bytes a connection, 8000 at 1000
// clients, and at most 8 to the client (macOS and Linux measured 0),
// computed and not measured on Windows.
// Each connection's rn_window_ack_t holds the probe and RTT filter clocks
// (last_progress, last_ack, silence_end, has_last_ack: 32 bytes) and its
// rn_endpoint_t counts send_refused (8 bytes), adding 40 bytes a connection,
// 40000 at 1000 clients, and at most 64 to the client (one 64-byte
// rounding): computed, not measured on Windows, by adding the 40000 and the
// 64 that macOS and Linux both measured to the figures pinned before.
// The server's send pass keeps a writer list, two int32_t a connection
// (sdk/rocketnet_message_server.cpp, send_writers), adding 8000 bytes at 1000
// clients and nothing to the client (one connection keeps its two entries on
// the stack).
// The pins are the figures read with ROCKETNET_TEST_VERBOSE=1 on captain
// (Visual Studio 18 2026, MSVC 19.51, x64, DEV=ON, Release and Debug): the
// actual= lines 1469500735 and 15258748, less the slack. The pins before them,
// 1608857790 and 22972215, stood 140405631 and 8762043 bytes above what the
// build reads; the at-most check passed them and the suite hid the actual=
// lines, so the figures above, computed from them, were never seen to hold.
// v1.2/dead-code removed a client field (session_nonce): the client object is
// one 64-byte rounding smaller, and the client's actual= line is 15258684
// (read on aws-win-1, MSVC 19.52.37029, x64, DEV=ON, Release: 15258748 at the
// tree before that merge, 15258684 after it, same toolset). The server's
// reading did not move.
// v1.1.9 (read-round-1 and the branches with it) grew both: the client's
// actual= line is 15389036 (test.exe Debug, plain and under Application
// Verifier) and the server's 1469500799 (under Application Verifier), read on
// aws-win-5 at integrate/v1.1.9-candidate a303a5458.
// The server config's two bind addresses add 512 bytes to the server and nothing to the
// client (measured on the Windows unit job: actual=1469501311).
// The protocol send reserve and its counter SEND_RESERVE_REFUSED (the Linux
// block below has the account): the client reads actual=15389932 in the
// Windows unit jobs, 64 above the counter union, and the server reads
// actual=1469512895, 11136 above it (MSVC, Release, DEV ON).
// Sending from the game threads (the per-client open message, the thread rule
// check's lines, the message object's per-thread open lines, each region's
// room_refusals, the per-thread send lines, the per-client wire totals on a
// line each) reads 1469750271 and 15394028 (aws-win-5, MSVC, Release, DEV=ON).
// The appended counter MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY adds 64 to each
// (8 bytes a counter block across a 64-byte rounding): computed from the
// macOS reading, not measured on Windows.
// The update in three calls adds 34160412 to the server (the macOS and
// Linux readings agree): computed, not measured on Windows. The client gains
// one 64-byte rounding, as on macOS: actual=15394156 (the Windows unit job,
// MSVC, Release, DEV=ON).
// The appended counters RECEIVE_DROPPED_STOPPED and RIO_PIN_REFUSALS add 64
// to the server and nothing to the client: actual=1503911323 (aws-win-rio-1,
// MSVC, Release, DEV=ON), measured.
// The IOCP rebuild (IOCP_PIN_REFUSALS and the lanes of 4096 operations, the
// receive banks sized by the rate) adds 24703364 to the server, and its
// counter one 64-byte rounding to the client: actual=1528614687 and 15394220
// (aws-win-iocp-1, MSVC, Release, DEV=ON), measured.
// The appended counter XDP_PIN_REFUSALS adds one 64-byte rounding to the
// client: actual=15394284 (the Windows unit job, MSVC, Release, DEV=ON).
// The appended counter RECEIVE_DROPPED_RETIRED adds 64 to the server:
// actual=1528614751 (the Windows unit job, run 43448217775).
// The per-transport thread counts grow the transport config, one 64-byte
// rounding: actual=1528614815 (the Windows unit job, run 43463295653).
// The server protocol's per-update table of refused tokens adds 17416 bytes
// inside the transport, before its 64-byte-aligned fill phase. MSVC's
// 16-byte mutex leaves that offset at 0 mod 64 before the table (Linux 32,
// macOS 56) and at 8 after it, so the fill phase moves by 17472: computed
// from the Linux layout, not measured on Windows.
// The send store's free stack (one u32 a chunk: finding W2-86) adds 4632
// bytes a light connection, 4632000 at 1000 clients, and 4608 to the client:
// computed from the Linux reading, not measured on Windows.
// The receive handoff (sdk/rocketnet_receive_handoff.h) gives the IOCP
// completion workers three receive banks where they had four, one bank of
// the server's receive queue size a worker fewer: actual=1504678759, 23936056
// below (aws-win-ci-2, MSVC, Release, DEV=ON), measured.
// Together (integration/v1.1.55: the refused-token table and the send
// store's free stack): actual=1533264287 and 15398892 (aws-win-ci-2, MSVC,
// Debug, DEV=ON), measured.
// With the receive handoff's three IOCP banks as well
// (integration/v1.1.55-hot): actual=1509328231 and 15398892 (aws-win-ci-2,
// MSVC, Debug, DEV=ON), measured.
// The held index's per-connection home key (rn_region_t held_key_a and
// held_key_b, 16 bytes; the struct is fixed-width fields and pointers, so the
// same 16 on every 64-bit target) adds 16000 to the server (the regions are
// one array, rounded once) and nothing to the client (its one region's 64-byte
// rounding holds it, as on Linux): 1533280287 and 15398892 on
// integration/v1.1.56 (MSVC, Debug, DEV=ON), measured. Both together
// (integration/v1.1.55-hot with v1.1.56 merged): actual=1509344231, derived
// from the two measured figures, until a Windows build reads the merged tree.
// With counter 291 (XDP_KERNEL_DROPPED_NO_SESSION) as well
// (integration/v1.1.58, 902e10754): 64 more to each, actual=1509344295 and
// 15398956 (aws-win-ci-2, MSVC, Debug, DEV=ON), measured.
// IOCP at 64 send operations a client (16 lanes of 4096 at 1000 clients, 8
// before) adds 68947128 to the server, the iocp memory plan's growth, and
// nothing to the client: actual=1578291423 (AWS m7i.16xlarge, MSVC, Release
// and Debug, DEV=ON, 2026-11-14), measured.
// Connect-token user data from 256 to 64 bytes: 192 fewer a client in the
// slots' user data and 192 in each of the encryption map's two entries a
// client, 576000 fewer at 1000 clients; 384 fewer to the client (its token
// and its connection request, 192 each). Derived from the macOS reading, not
// measured on Windows.
// The link MTU list and the path probe: 21 appended counters, the link MTU
// list and probe state in each client protocol and encryption mapping, and
// each connection's packet size and block stride in the message layer: 40384
// more to the server at 1000 clients and 512 more to the client:
// actual=1664773371 and 15046602 (studio, Apple clang, Debug, DEV=ON),
// measured; the other platforms derived from the macOS reading.
// The path probe after connect: two more appended counters
// (CLIENT_PROBE_RULED_OUT, CONNECTION_PROBE_CONFIRMED) and the walk's pair,
// strike and confirm state in the client protocol: 128 more to the client;
// the large probe's own allowance in each of the encryption map's two
// entries a client (8 bytes each) and the counters: 16064 more to the server
// at 1000 clients: actual=15195346 and 2146872178 (space, gcc, Debug, DEV
// ON), measured; the other platforms derived from the Linux reading.
// The path probe's re-try: the ruled-out flag, the wait flag, the re-try
// count and the next re-try's time in the client protocol: 64 more to the
// client: actual=15195410 (hetzner1, gcc, Debug, DEV ON), measured; the
// other platforms derived from the Linux reading. On Windows the client
// measured no change, not 64 more, as on macOS: the growth is taken by the
// client transport's padding to its 64-byte alignment: actual=15399212 (CI,
// windows Release unit, MSVC). The server measured 64 more than the
// Linux-derived pin, as on macOS (16128 more for the path probe, not 16064):
// actual=1577771935 (CI, windows Release unit, MSVC).
// Connect token v3 (the symmetric token, wire format version 3): 128 fewer
// to the server at 1000 clients, derived from the Linux reading
// (actual=2146872050, hetzner2, gcc, Debug, DEV ON) and passing on the
// Windows matrix; 256 fewer to the client, measured, the 64-byte rounding
// of the client's token storage landing one line higher than on Linux, as on
// macOS: actual=15398956 (test matrix, windows Release unit, MSVC).
#define LIGHT_SERVER_1000_MAX_BYTES ( (size_t) 1577963167 )
// Low-bandwidth configuration and ACK state add 128 bytes to the normal
// client on MSVC, as on macOS. Measured 15399084 including the caller's
// 1 MiB slack (Windows x64 Release, DEV=ON, CI job 154452222339).
#define LIGHT_CLIENT_MAX_BYTES ( (size_t) 14350508 )
#elif defined( __APPLE__ )
// macOS arm64 (studio), clang, Release.
// The figures are the planned peak: the probe's actual= lines (server
// 1469212319, client 15036170, Release and Debug) less the 1 MiB caller
// slack, which the check adds back. The server figure pinned before this one,
// 1469129231, still held most of that slack: 965488 bytes over the peak.
// The server protocol's cookie reply limit (its bitmap pointer, word count
// and 16-byte key, and the 262144-bit source bitmap carved with the
// transport) adds 32832 bytes; the probe's actual= line is 1469245151.
// Each connection's rn_window_ack_t holds the two resend sent marks
// (resend_sent, chunk_sent: the first number on the wire of each resend
// sequence, where the ordered walk starts its retransmits), adding 8 bytes a
// connection, 8000 at 1000 clients (measured); the probe's actual= line is
// 1469253151.
// Each channel's send state widens its per-priority queued counts to
// uint64_t (sdk/rocketnet_allocator.h, rn_channel_send_t, 40 to 64 bytes),
// adding 24 bytes a channel, 192 a light connection (8 channels), 192000 at
// 1000 clients (measured); the probe's actual= lines are 1469445151 and
// 15036362.
// The development resend gap record counts its resends in uint64_t
// (sdk/rocketnet_window_ack.h, rn_resend_gaps_t count), adding 8 bytes a
// connection, 8000 at 1000 clients; the client's figure is unchanged (its
// object's 64-byte rounding holds the 8 bytes) (measured); the probe's
// actual= line is 1469453151.
// Each connection's rn_window_ack_t holds the probe and RTT filter clocks
// (last_progress, last_ack, silence_end, has_last_ack: 32 bytes) and its
// rn_endpoint_t counts send_refused (8 bytes), adding 40 bytes a connection,
// 40000 at 1000 clients, and 64 to the client (its object's 64-byte
// rounding) (measured); the probe's actual= lines are 1469493151 and
// 15036426.
// The server's send pass keeps a writer list, two int32_t a connection
// (sdk/rocketnet_message_server.cpp, send_writers), adding 8000 bytes at 1000
// clients and nothing to the client (one connection keeps its two entries on
// the stack) (measured); the probe's actual= line is 1469501151.
// The client I/O core counts the datagrams its worker discards at its exit
// (sdk/rocketnet_client_io.h, receive_discarded_at_stop, 8 bytes), adding 64
// to the client (its object's 64-byte rounding) and nothing to the server
// (measured); the probe's actual= line is 15036490.
// The appended counter CONNECTION_REQUEST_COOKIE_REPLY_WITHHELD grows every
// counter block by 8 bytes, adding 64 to the server and 64 to the client
// (their objects' 64-byte rounding) (measured); the probe's actual= lines
// are 1469501215 and 15036554.
// The server config's two bind addresses (bind_ipv4_address,
// bind_ipv6_address) add 512 bytes to the server (the object holding the
// config crosses its rounding) and nothing to the client (measured); the
// probe's actual= line is 1469501727.
// The protocol send reserve and its counter SEND_RESERVE_REFUSED (the Linux
// block below has the account): measured on the studio (Apple clang, Release,
// DEV ON, ROCKETNET_TEST_VERBOSE=1), actual=1469513311 and 15037450, 11136
// and 128 above the counter union.
// Sending from the game threads (the per-client open message, the thread rule
// check's lines, the message object's per-thread open lines, each region's
// room_refusals, the per-thread send lines, the per-client wire totals on a
// line each) reads 1469750687 and 15041546 (studio, AppleClang, Debug, DEV=ON).
// The appended counter MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY adds 64 to each
// (8 bytes a counter block across a 64-byte rounding): the probe's actual=
// lines are 1469751263 and 15041610 (studio, AppleClang, Debug, DEV=ON).
// The update in three calls: every server keeps the per-client store its
// received ack blocks wait in (sdk/rocketnet_ack.h, the deferred apply: a
// segment of acked ids a client, the pending entries and their ranges) and
// each ack endpoint the last block it applied in full; the client gains one
// 64-byte rounding: 34160412 and 64 above (studio, AppleClang, Debug, DEV=ON).
// The appended counter IOCP_PIN_REFUSALS adds 128 to the server (two of its
// counter blocks cross a 64-byte rounding) and 64 to the client: actual=
// 1503911803 and 15041738 (the macOS unit job, Debug, DEV ON).
// The io_uring transport's rows URING_PIN_REFUSALS and
// URING_RECEIVE_DROPPED_SOCKET add 64 to the client: actual=15041802 (the
// macOS unit job, Debug, DEV ON).
// The staged msgx server is a candidate of the planned peak: ROCKETNET_MSGX_DEFAULT_WORKERS (3)
// send workers, each with ROCKETNET_MSGX_TX_BANKS banks of ROCKETNET_MSGX_SEND_QUEUE_SIZE (16384)
// frames, plus the receive banks; with the counters through RECEIVE_DROPPED_RETIRED (289) the
// probe's actual= lines are 1625576931 and 15041802 (studio, Apple clang, Release, DEV=ON).
// Each server transport's own network thread count, six int fields appended
// to the transport config, crosses one 64-byte rounding: actual=1625576995
// (studio, Apple clang, Debug, DEV=ON).
// The msgx receive bank holds one update's whole receive budget
// (ROCKETNET_MSGX_RECV_QUEUE_SIZE, 16000 at 1000 clients, was 8192; review
// E3): three banks of 7808 more entries add 35042248 to the server: actual=
// 1660619243 (mini-m5, Apple clang, Debug, DEV=ON).
// The msgx server counts its refused send finishes (finish_refused, a
// std::atomic<uint64_t> after the int shared_receive_buffer): 4 bytes of
// padding and the 8-byte counter where the DEV atomics began, 8 bytes more:
// actual=1660619251 (PR #1126, macos Debug unit, DEV=ON).
// The server protocol's per-update table of refused tokens (1024 token
// identifiers, their reasons and a count) adds 17408 to the server across its
// 64-byte rounding (derived from the Linux reading): not yet in the figure
// below, which stays the measured one until a macOS build reads the merged tree.
// The send store's free stack (one u32 a chunk: finding W2-86) adds 4632
// bytes a light connection, 4632000 at 1000 clients, and 4608 to the client:
// computed from the Linux reading, not measured on macOS.
// Together (integration/v1.1.55: the refused-token table and the send
// store's free stack): actual=1665268659 and 15046410 (studio, Apple clang,
// Debug, DEV=ON), measured.
// With the placement branch's three *_reserve_cpu_0 config fields, the
// send_capacity_to pointer and counter 291 (integration/v1.1.55-hot): 64
// more to the server, the client unchanged: actual=1665268723 and 15046410
// (studio, Apple clang, Debug, DEV=ON), measured.
// The held index's per-connection home key (rn_region_t held_key_a and
// held_key_b, 16 bytes, the same on every 64-bit target) adds 16000 to the
// server and nothing to the client (the Windows note has the account). Both
// together (integration/v1.1.55-hot with v1.1.56 merged): actual=1665284723,
// derived from the measured figure above and the 16000 that Linux and
// Windows both measured; a macOS build of that tree read exactly that.
// The replay walk's per-slot record gains a skip mark (an int and a 20-byte
// address: 36 to 60 bytes, sdk/rocketnet_server_replay_marks.cpp), planned
// for msgx, which takes replay marks: 24 bytes a client, 24000 at 1000
// clients, on the msgx plan this pin is the peak of: actual=1665308723,
// derived, not measured.
// With counter 291 (XDP_KERNEL_DROPPED_NO_SESSION) as well
// (integration/v1.1.58, 902e10754): 64 more to each, actual=1665308787 and
// 15046474 (studio, Apple clang, Debug, DEV=ON), measured.
// The msgx receive banks, socket table and worker sort buckets sized at
// create from the configured max_clients (the banks, the table's arrays and
// each worker's buckets carved after their owners, reached by pointers): at
// 1000 clients the same arrays, 136 more bytes of pointers, sizes and carve
// alignment; the client unchanged: actual=1665308923 and 15046474 (studio,
// Apple clang, Debug, DEV=ON), measured.
// The msgx receive on the shared receive handoff (committed counts and main's
// cursors in place of the ready-slot banks): 64 more to the server, the
// client unchanged: actual=1665308987 and 15046474 (studio, Apple clang,
// Debug, DEV=ON), measured.
// Connect-token user data from 256 to 64 bytes: 192 fewer a client in the
// slots' user data and 192 in each of the encryption map's two entries a
// client, 576000 fewer at 1000 clients; 384 fewer to the client (its token
// and its connection request, 192 each). actual=1664732987 and 15046090
// (studio, Apple clang, Release, DEV=ON), measured.
// The link MTU list and the path probe: 21 appended counters, the link MTU
// list and probe state in each client protocol and encryption mapping, and
// each connection's packet size and block stride in the message layer: 40384
// more to the server at 1000 clients and 512 more to the client:
// actual=1664773371 and 15046602 (studio, Apple clang, Debug, DEV=ON),
// measured; the other platforms derived from the macOS reading.
// The path probe after connect: two more appended counters
// (CLIENT_PROBE_RULED_OUT, CONNECTION_PROBE_CONFIRMED) and the walk's pair,
// strike and confirm state in the client protocol: 128 more to the client;
// the large probe's own allowance in each of the encryption map's two
// entries a client (8 bytes each) and the counters: 16064 more to the server
// at 1000 clients: actual=15195346 and 2146872178 (space, gcc, Debug, DEV
// ON), measured; the other platforms derived from the Linux reading. On
// macOS the server measured 16128 more, not 16064: actual=1664789499 (CI,
// macos Debug unit, Apple clang, DEV=ON).
// The path probe's re-try: the ruled-out flag, the wait flag, the re-try
// count and the next re-try's time in the client protocol: 64 more to the
// client: actual=15195410 (hetzner1, gcc, Debug, DEV ON), measured; the
// other platforms derived from the Linux reading. On macOS the client
// measured no change, not 64 more: the four fields grow the client protocol
// by 24 bytes (234000 to 234024, Apple clang), and the client transport that
// holds it stays 10131520 bytes, the growth taken by the padding to its
// 64-byte alignment: actual=15046730 (CI, macos Debug unit, Apple clang,
// DEV=ON).
// Connect token v3 (the symmetric token, wire format version 3): 128 fewer
// to the server at 1000 clients, derived from the Linux reading
// (actual=2146872050, hetzner2, gcc, Debug, DEV ON); 256 fewer to the client,
// measured here, the 64-byte rounding of the client's token storage landing
// one line higher than on Linux: actual=15046474 (studio, Apple clang, Debug,
// DEV ON).
// Separate acknowledgement history storage and configurable event windows.
// Apple clang arm64 Debug, DEV ON, measured with the 1 MiB slack included:
// 1664931451 on the server and 15046602 on the client.
#define LIGHT_SERVER_1000_MAX_BYTES ( (size_t) 1664980731 )
#define LIGHT_CLIENT_MAX_BYTES ( (size_t) 13998026 )
#else
// Linux x86-64 with io_uring and XDP built (vision), gcc, Release (a Debug build reports the same figure).
// The RTT reader added to the message link crosses the message object's
// 64-byte head-block alignment, as measured on main, adding 64 bytes.
// The xdp worker's two receive frame arrays moved from its thread stack into
// each queue's rocketnet_server_xdp_socket_t, adding 262152 bytes a queue,
// 1835064 for the 7 default queues; the pin then moved by only 872136
// because the pin before it stood 963320 bytes above the planned peak.
// Each xdp queue counts the TX wakeups that failed hard
// (send_wakeup_failures).
// The replay walk's object holds supersede_owed and, in a development build,
// the count of records its scans read, adding 8 bytes
// (sdk/rocketnet_server_replay_marks.cpp, struct rocketnet_server_replay_marks_t).
// The figure is the planned peak, as on the other platforms: the probe's
// actual= line (3111387923, Release and Debug) less the 1 MiB caller slack,
// which the check adds back. The figure pinned before this one, 3111432971,
// was the probe's line with the slack still in it: 1048576 over the peak it
// stood for, which was 45056 bytes of replay tables that are gone again
// (a 2 * 1024 * 20-byte kernel key table and a 2 * 1024 * 2-byte
// pending-forget index).
// The used-token history's two token tables (bindings and claims) each carry
// expire_floor, the bindings' lower bound on a live expiry, adding 16 bytes
// (sdk/rocketnet_token_tables.cpp, struct rocketnet_token_table_t); the probe's
// actual= line is 3111387939.
// The server protocol's cookie reply limit (its bitmap pointer, word count
// and key, and the 262144-bit source bitmap carved with the transport) adds
// 32768 bytes; the probe's actual= line is 3111420707.
// Each xdp queue publishes the frames the kernel dropped on its socket
// (kernel_dropped, sdk/rocketnet_server_socket_linux.cpp), adding 8 bytes;
// computed with the cookie reply limit, the probe's actual= line is
// 3111420715.
// Each connection's rn_window_ack_t holds the two resend sent marks
// (resend_sent, chunk_sent), adding 8 bytes a connection, 8000 at 1000
// clients; the probe's actual= line is 3111428715.
// Each channel's send state widens its per-priority queued counts to
// uint64_t (sdk/rocketnet_allocator.h, rn_channel_send_t, 40 to 64 bytes),
// adding 24 bytes a channel, 192 a light connection (8 channels), 192000 at
// 1000 clients (measured); the probe's actual= lines are 3111620715 and
// 15195762.
// The development resend gap record counts its resends in uint64_t
// (sdk/rocketnet_window_ack.h, rn_resend_gaps_t count), adding 8 bytes a
// connection, 8000 at 1000 clients; the client's figure is unchanged (its
// object's 64-byte rounding holds the 8 bytes) (measured); the probe's
// actual= line is 3111628715.
// Each connection's rn_window_ack_t holds the probe and RTT filter clocks
// (last_progress, last_ack, silence_end, has_last_ack: 32 bytes) and its
// rn_endpoint_t counts send_refused (8 bytes), adding 40 bytes a connection,
// 40000 at 1000 clients, and 64 to the client (its object's 64-byte
// rounding) (measured on a second Linux bench, gcc, Release: the probe's
// actual= lines are 3111668715 and 15186082, the client 64 above that
// bench's own v1.0.1 reading of 15186018).
// The client pin is that reading less the slack, 14137506 (hetzner2, gcc,
// Release and Debug, ROCKETNET_TEST_VERBOSE=1: actual=15186082). The pin
// before it, 14147250, stood 9744 bytes above every build that read it; an
// upper-bound check never said so.
// The server's send pass keeps a writer list, two int32_t a connection
// (sdk/rocketnet_message_server.cpp, send_writers), adding 8000 bytes at 1000
// clients and nothing to the client (one connection keeps its two entries on
// the stack) (measured, gcc Release: the check read exactly this figure plus
// the slack, 3111676715).
// The xdp replay marks count the pending forgets a forget's repeat search
// reads (sdk/rocketnet_xdp_replay_marks.h, comparisons, a uint64_t; the
// kept forget count beside it fills existing padding), adding 8 bytes
// (measured with the writer list: the probe's actual= line is 3111676723).
// v1.1.9 (read-round-1 on the v1.1.8 release): the development server
// transport counts its link-simulator lock misses (link_lock_misses, a
// uint64_t) and the counter block gains CONNECTION_REQUEST_COOKIE_REPLY_WITHHELD,
// together 128 bytes on the server through its 64-byte rounding. The client
// reads 912 bytes lower on the merged tree (stats_counted is gone among
// read-round-1's client changes; the 912 is not split per change). Measured on the merged tree (bench-nyc-6, gcc, Debug and
// Release, DEV ON, ROCKETNET_TEST_VERBOSE=1): actual=3111676851 and 15185170.
// The XDP send queue back at 16384 per queue (two queues at 60 Hz start twice
// 10 GbE line rate) with XDP's own receive sizing: each queue's receive
// staging and fill frames 32768, the UMEM 98304 frames (384 MiB), and the XDP
// process batch at least twice the send queue. The shared per-update receive
// budget is unchanged (16 a client), so no other transport grew. The server's
// planned peak is the xdp candidate's and grew by 2498771200 bytes, nothing to
// the client (measured on bench-nyc-4, gcc, Release, ROCKETNET_DEV=ON, before
// and after: actual=3111676851 to 5610448051). A Linux build without XDP plans
// a smaller peak and the check is at most there.
// The server config's two bind addresses (bind_ipv4_address,
// bind_ipv6_address) add 512 bytes to the server and nothing to the client
// (measured on bench-nyc-4, gcc, Debug, DEV ON, as 3111676851 to 3111677363
// before the send queue change above; the pin below holds both).
// The protocol send reserve keeps, per send queue, a budget, its claims, the
// grants staged, the own frames used, the reserve and the largest room seen
// (six uint64_t by ROCKETNET_SERVER_MAX_SEND_QUEUES, 3072 bytes), one
// own-frame word a client slot with their count (8008 bytes) and its queue
// count and test seam, and appends the counter SEND_RESERVE_REFUSED (8 bytes
// in every counter block). Measured on bench-nyc-4 (gcc, Debug, DEV ON) on
// the counter union, which reads actual=5610448947 and 15186002:
// actual=5610460147, 11200 above it with the object's alignment, and
// actual=15186066, 64 above it (the counter crosses the client object's
// 64-byte rounding).
// Sending from the game threads (the per-client open message, the thread rule
// check's lines, the message object's per-thread open lines, each region's
// room_refusals, the per-thread send lines, the per-client wire totals on a
// line each) reads actual=5610697459 and 15190226 (vision, gcc, Debug and
// Release, DEV ON).
// The appended counter MESSAGE_UNRELIABLE_WRITER_NO_CAPACITY adds 128 to the
// server (8 bytes in each of its counter blocks, across two 64-byte
// roundings) and 64 to the client (hulk, gcc, Debug and Release, DEV ON).
// The update in three calls (the deferred ack apply's per-client store and
// each endpoint's last applied block, as the macOS note says) adds 34160412
// to the server and nothing to the client (hulk, gcc, Debug and Release,
// DEV ON).
// The xdp transport's server-wide packet id counter and two put-off counts left
// the queue sockets (per-queue packet ids): the pin below is main's less 8 (actual=5610449451, bench, gcc Debug, DEV ON).
// The lines' shares of the lease table's count (4160) and of each io_uring send
// queue's slots (4128 each, two queues): 12416 more to the server and nothing
// to the client: actual=2147026546 with the slack (gcc, Release, DEV ON),
// measured; arm64 the same, computed. Windows and macOS have no io_uring and
// 4160 more, computed.
// The next release's other rows, more to the server at 1000 clients and nothing
// to the client: 33472 for places kept (rocketnet_server_set_takeover), 1052288
// for the pass over the clients (rocketnet_server_set_parallel_for), 8000 for the
// send budget's drops, and with io_uring 168 for the datagram hooks:
// actual=2148120474 on Linux x86-64 and 1666029307 on macOS arm64 (DEV ON, with the
// slack) and 1579011743 on Windows x64, measured; the other platforms computed.
#if defined( __aarch64__ )
// Linux arm64 adds 56 bytes to the server: glibc's pthread_mutex_t is 48
// bytes on aarch64 and 40 on x86-64, so the thread record each worker
// allocates (sdk/rocketnet_platform.cpp thread_record_t) is 144 bytes, not
// 136, and the xdp transport order candidate starts one thread for each of its 7
// default queues (7 * 8 = 56). Computed from the x86-64 figure, not read on
// a Graviton; not the pinned configuration, so the check is at most.
// The appended counter IOCP_PIN_REFUSALS adds 64 to the server (one 64-byte
// rounding): actual=5644858567 (hetzner1, gcc, Debug, DEV ON); arm64 the same
// 64, computed.
// The io_uring transport's rows URING_PIN_REFUSALS and
// URING_RECEIVE_DROPPED_SOCKET add 64 more to the server: actual=5644858631
// (amd-3, gcc, Debug, DEV ON); arm64 the same 64, computed.
// Each transport's own network thread count, at its default then (xdp 1
// thread, gso 1 worker, io_uring 2), lowers the server: actual=2142726194 (the
// Linux Debug and Release DEV=ON unit jobs, run 43463295653). arm64 adds 8 for
// the one xdp thread record in place of 56, computed. gso's default is now 2
// workers (ROCKETNET_GSO_DEFAULT_WORKERS); the server's figure is planned for
// its largest candidate, which gso is not, so the pin below is unchanged: the
// unit suite held it equal with gso at 2 (aws-mut-4, gcc, Debug, DEV ON,
// fix/v1.1.x/gso-default-two-workers).
// The server protocol's per-update table of refused tokens (t12 rule 9 item
// 6: 1024 token identifiers, their reasons and a count) adds 17408 to the
// server across its 64-byte rounding: actual=2142743602 (amd-2, gcc,
// Release, DEV ON). arm64 the same, computed.
// The send store's free stack (one u32 a chunk: finding W2-86) adds 4632
// bytes a light connection, 4632000 at 1000 clients, and 4608 to the client:
// actual=2147358194 and 15195026 (bench-xdp-9, gcc, Debug, DEV ON); arm64
// the same, computed.
// Together (integration/v1.1.55: the refused-token table and the send
// store's free stack on v1.1.54): actual=2147375602 and 15195026
// (aws-mut-3, gcc, Debug and Release, DEV ON); arm64 8 more, computed.
// The held index's per-connection home key (rn_region_t held_key_a and
// held_key_b, 16 bytes) adds 16000 to the server (the regions are one array,
// rounded once) and nothing to the client (its one region's 64-byte rounding
// holds it): actual=2147391602 and 15195026 (integration/v1.1.56, aws-mut-3,
// gcc, Debug and Release, DEV ON), measured; arm64 the same 16000, computed.
// The appended counter XDP_KERNEL_DROPPED_NO_SESSION adds 64 to the server
// (one more 64-byte rounding of its counter blocks): actual=2147391666
// (integration/v1.1.58, aws-mut-3, gcc, Debug and Release, DEV ON), measured;
// arm64 the same 64, computed.
// Connect-token user data from 256 to 64 bytes: 192 fewer a client in the
// slots' user data and 192 in each of the encryption map's two entries a
// client, 576000 fewer at 1000 clients; 384 fewer to the client (its token
// and its connection request, 192 each). Derived from the macOS reading, not
// measured on Linux.
// The link MTU list and the path probe: 40384 more to the server at 1000
// clients, derived from the macOS reading (actual=1664773371, studio).
// Measured on Linux with the probe under the session keys: 64 more than
// the macOS derivation, actual=2146856114 (space, gcc, Debug, DEV ON);
// arm64 the same 64, computed.
// Read on Linux arm64 at last: the "8 more, computed" above was 8 low. The
// server is 16 over the x86-64 figure, not 8 (read, not traced to the
// allocation that holds the second 8): actual=2146872194 against x86-64's
// 2146872178 (AWS c7g.4xlarge, Ubuntu 26.04, gcc 15, Debug, DEV ON, main
// 856cd8b1c, 2026-12-02), measured.
// Connect token v3 (the symmetric token, wire format version 3): the token
// 312 bytes and the connection request 318, where they were 576 and 518, and
// one 32-byte server key with its 8-byte key id where the server held three
// keys: 320 fewer to the client and 128 fewer to the server at 1000 clients:
// actual=15195090 and 2146872050 (hetzner2, gcc, Debug, DEV ON), measured;
// arm64 the same 128 fewer than its c7g reading (2146872194 - 128 =
// 2146872066), computed, then read: actual=2146872066 (AWS c7g.8xlarge and
// c7g.4xlarge, Ubuntu 26.04, gcc 15, Debug, DEV ON, 2026-12-04), measured.
#define LIGHT_SERVER_1000_MAX_BYTES ( (size_t) 2147071914ULL )
#else // #if defined( __aarch64__ )
#define LIGHT_SERVER_1000_MAX_BYTES ( (size_t) 2147071898ULL )
#endif // #if defined( __aarch64__ )
// The appended counters RECEIVE_DROPPED_STOPPED and RIO_PIN_REFUSALS add 64
// to the client (16 bytes a counter block across a 64-byte rounding) and
// nothing to the server: actual=15190354 (hetzner1, gcc, Debug, DEV ON).
// The appended counter IOCP_PIN_REFUSALS adds 64 more to the client (one more
// 64-byte rounding): actual=15190418 (hetzner1, gcc, Debug, DEV ON).
// The appended counter PORTABLE_PIN_REFUSALS adds 64 more to the client (one
// more 64-byte rounding) and nothing to the server, with the three
// *_reserve_cpu_0 fields appended to the transport config: actual=15190482
// (amd-3, gcc, Debug, DEV ON).
// Together (integration/v1.1.55-hot: the send store's free stack, the
// refused-token table and PORTABLE_PIN_REFUSALS): actual=15195090 (aws-mut-3,
// gcc, Debug and Release, DEV ON); the server reads its pin unchanged.
// The appended counter XDP_KERNEL_DROPPED_NO_SESSION adds 64 more to the
// client: actual=15195154 (integration/v1.1.58, aws-mut-3, gcc, Debug and
// Release, DEV ON), measured.
// User data from 256 to 64 bytes: 384 fewer to the client (above), derived
// from the macOS reading, not measured on Linux.
// The link MTU list and the path probe: 21 appended counters, the link MTU
// list and probe state in each client protocol and encryption mapping, and
// each connection's packet size and block stride in the message layer: 40384
// more to the server at 1000 clients and 512 more to the client:
// actual=1664773371 and 15046602 (studio, Apple clang, Debug, DEV=ON),
// measured; the other platforms derived from the macOS reading.
// Measured on Linux with the probe under the session keys: 64 fewer
// than the macOS derivation, actual=15195218 (space, gcc, Debug, DEV ON).
// The path probe after connect: two more appended counters
// (CLIENT_PROBE_RULED_OUT, CONNECTION_PROBE_CONFIRMED) and the walk's pair,
// strike and confirm state in the client protocol: 128 more to the client;
// the large probe's own allowance in each of the encryption map's two
// entries a client (8 bytes each) and the counters: 16064 more to the server
// at 1000 clients: actual=15195346 and 2146872178 (space, gcc, Debug, DEV
// ON), measured; the other platforms derived from the Linux reading.
// The path probe's re-try: the ruled-out flag, the wait flag, the re-try
// count and the next re-try's time in the client protocol: 64 more to the
// client: actual=15195410 (hetzner1, gcc, Debug, DEV ON), measured; the
// other platforms derived from the Linux reading.
// Connect token v3: 320 fewer to the client (with the server, above),
// measured.
#if defined( __aarch64__ )
// Linux arm64 adds 8 to the client: its one network thread's record holds the
// 48-byte aarch64 glibc pthread_mutex_t, not x86-64's 40 (the server's note
// above): actual=15195418 (AWS c7g.4xlarge, Ubuntu 26.04, gcc 15, Debug, DEV
// ON, main 856cd8b1c, 2026-12-02), measured, before connect token v3; 320
// fewer since (15195098), computed, then read: actual=15195098 (AWS c7g.8xlarge
// and c7g.4xlarge, the same, 2026-12-04), measured. Before that reading the client shared
// the x86-64 pin and failed there by 8.
#define LIGHT_CLIENT_MAX_BYTES ( (size_t) 14146650 )
#else // #if defined( __aarch64__ )
#define LIGHT_CLIENT_MAX_BYTES ( (size_t) 14146642 )
#endif // #if defined( __aarch64__ )
#endif // #if defined( _WIN32 )

// 1 when this build is the configuration the pins were read in, so the
// figure must equal the pin; 0 elsewhere, where it may only be at most.
// An AddressSanitizer build plans red zones (LIGHT_RED_ZONE_BYTES is a bound,
// not a reading), so it is never the pinned configuration.
#if !ROCKETNET_DEV || ROCKETNET_RED_ZONES
#define LIGHT_PINNED_CONFIGURATION 0
#elif defined( _WIN32 ) && defined( _M_X64 ) && defined( _MSC_VER ) && !defined( __clang__ )
#define LIGHT_PINNED_CONFIGURATION 1
#elif defined( __APPLE__ ) && defined( __aarch64__ )
#define LIGHT_PINNED_CONFIGURATION 1
#elif defined( __linux__ ) && defined( __x86_64__ ) && defined( ROCKETNET_XDP ) && defined( ROCKETNET_IO_URING )
#if ROCKETNET_XDP && ROCKETNET_IO_URING
#define LIGHT_PINNED_CONFIGURATION 1
#else
#define LIGHT_PINNED_CONFIGURATION 0
#endif
#else
#define LIGHT_PINNED_CONFIGURATION 0
#endif

// Equality in the pinned configuration, at most elsewhere (the header comment).
static void light_check_pin( const char * name, size_t bytes, size_t pin )
{
#if LIGHT_PINNED_CONFIGURATION
    if ( bytes != pin )
    {
        printf( "%s lifecycle bytes: actual=%zu expected=%zu\n", name, bytes, pin );
    }
    check( bytes == pin );
#else
    if ( bytes != pin )
    {
        printf( "%s lifecycle bytes: actual=%zu expected=%zu (not the pinned configuration: at most)\n", name, bytes, pin );
    }
    check( bytes <= pin );
#endif // #if LIGHT_PINNED_CONFIGURATION
}

static void light_message_fields_server( const struct rocketnet_server_config_t * config )
{
    check( config->per_client_send_kbps == 256 );
    check( config->num_channels == ( ROCKETNET_MAX_CHANNELS < 8 ? ROCKETNET_MAX_CHANNELS : 8 ) );
    check( config->reliable_messages_in_flight == 256 );
    check( config->receive_message_buffer_bytes == 142400 );
    check( config->max_message_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 );
    check( config->send_message_buffer_bytes == 141500 );
    check( config->send_queue_messages == 128 );
    check( config->packets_in_flight == 256 );
    check( config->packets_per_update == 4 );
    check( config->unreliable_messages_per_update == 4 );
    check( config->sequenced_messages_held == 100 );
    check( config->max_message_receipts == 128 );
    check( config->reliable_message_timeout_ms == 0 );             // the default: no reliable timeout (m9.3)
}

static void light_message_fields_client( const struct rocketnet_client_config_t * config )
{
    check( config->send_kbps == 256 );
    check( config->num_channels == ( ROCKETNET_MAX_CHANNELS < 8 ? ROCKETNET_MAX_CHANNELS : 8 ) );
    check( config->reliable_messages_in_flight == 256 );
    check( config->receive_message_buffer_bytes == 142400 );
    check( config->max_message_bytes == ROCKETNET_MAX_PACKET_PAYLOAD_BYTES - 1 );
    check( config->send_message_buffer_bytes == 141500 );
    check( config->send_queue_messages == 128 );
    check( config->packets_in_flight == 256 );
    check( config->packets_per_update == 4 );
    check( config->unreliable_messages_per_update == 4 );
    check( config->sequenced_messages_held == 100 );
    check( config->max_message_receipts == 128 );
    check( config->reliable_message_timeout_ms == 0 );             // the default: no reliable timeout (m9.3)
}

static void test_light_profile_server_1000_required_memory()
{
    struct rocketnet_server_config_t config;
    check( rocketnet_server_light_config( &config ) == ROCKETNET_STATUS_OK );
    check( config.config_bytes == sizeof( config ) );
    check( config.max_clients == ( ROCKETNET_MAX_CLIENTS < 1000 ? ROCKETNET_MAX_CLIENTS : 1000 ) );
    light_message_fields_server( &config );

    config.max_clients = 1000;
    light_server_keys( &config );

    const size_t bytes = rocketnet_server_required_memory( &config );
    check( bytes > 0 );
    light_check_pin( "light server", bytes, LIGHT_SERVER_1000_MAX_BYTES + LIGHT_REQUIRED_MEMORY_SLACK_BYTES + LIGHT_RED_ZONE_BYTES( 1000 ) );
}

REGISTER_UNIT_TEST( test_light_profile_server_1000_required_memory );

// the pins are read at the default history (ROCKETNET_HISTORY_PACKETS 4096): a
// longer history sizes every connection's records above them, and no figure
// is read there to check against, so that build skips and reports the case.
// The pin is for 1000 slots, so a build whose ROCKETNET_MAX_CLIENTS is below
// 1000 skips and reports it the same way, never passing it unchecked.
UNIT_TEST_SKIPPED_UNLESS( test_light_profile_server_1000_required_memory, ROCKETNET_HISTORY_PACKETS == 4096 && ROCKETNET_MAX_CLIENTS >= 1000 );

static void test_light_profile_client_required_memory()
{
    struct rocketnet_client_config_t config;
    check( rocketnet_client_light_config( &config ) == ROCKETNET_STATUS_OK );
    check( config.config_bytes == sizeof( config ) );
    light_message_fields_client( &config );
    light_client_filter( &config );

    const size_t bytes = rocketnet_client_required_memory( &config );
    check( bytes > 0 );
    light_check_pin( "light client", bytes, LIGHT_CLIENT_MAX_BYTES + LIGHT_REQUIRED_MEMORY_SLACK_BYTES + LIGHT_RED_ZONE_BYTES( 1 ) );
}

REGISTER_UNIT_TEST( test_light_profile_client_required_memory );
UNIT_TEST_SKIPPED_UNLESS( test_light_profile_client_required_memory, ROCKETNET_HISTORY_PACKETS == 4096 );     // the history pin, as above

static void test_light_profile_configs_create()
{
    // create does not bind, and it takes no clock. update at 1000.0 on a
    // stopped server and a disconnected client opens no socket.

    debug_crt_scale_allocator_scope_t scale_allocator; // tests/msan_scale_allocator.h: a 1000-slot plan
    const double now = 1000.0;

    struct rocketnet_server_config_t server_config;
    check( rocketnet_server_light_config( &server_config ) == ROCKETNET_STATUS_OK );
    light_server_keys( &server_config );

    enum rocketnet_status_t status = ROCKETNET_TEST_STATUS_UNSET;
    struct rocketnet_server_t * server = rocketnet_server_create( NULL, "127.0.0.1:0", NULL, &server_config, &status );
    check( server != NULL );
    check( status == ROCKETNET_STATUS_OK );
    check( rocketnet_server_stopped( server ) );
    rocketnet_server_update( server, now );
    check( rocketnet_server_stopped( server ) );
    rocketnet_server_destroy( server );

    struct rocketnet_client_config_t client_config;
    check( rocketnet_client_light_config( &client_config ) == ROCKETNET_STATUS_OK );
    light_client_filter( &client_config );

    status = ROCKETNET_TEST_STATUS_UNSET;

    struct rocketnet_client_t * client = rocketnet_client_create( NULL, &client_config, &status );
    check( client != NULL );
    check( status == ROCKETNET_STATUS_OK );
    check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );
    rocketnet_client_update( client, now );
    check( rocketnet_client_state( client ) == ROCKETNET_CLIENT_STATE_DISCONNECTED );
    rocketnet_client_destroy( client );
}

REGISTER_UNIT_TEST( test_light_profile_configs_create );
