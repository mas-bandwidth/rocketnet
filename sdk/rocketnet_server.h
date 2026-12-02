/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

#pragma once

#ifndef ROCKETNET_SDK_ROCKETNET_SERVER_H
#define ROCKETNET_SDK_ROCKETNET_SERVER_H

#include <stdint.h>
#include "rocketnet_address.h"

// The failed-verification budget. The cookie gate proves a source can
// receive at the address it claims, but one valid cookie would otherwise buy
// unlimited token opens from that address: nothing between the gate and the
// open bounds failed opens. This budget, checked before the open runs,
// closes that. A failed verification is a seal that did not open (t6.4 check
// 4) or a small-order ephemeral key past it.
//
// It is a windowed global cap on failed verifies plus a per-source table that
// remembers which host addresses have already failed this window (ports
// are excluded, so changing ports cannot reset a host's failure history). Once the global cap
// is spent, a request is refused before the verify only if its source is in
// the table with a recorded failure this window. A source with no recorded
// failure is always verified, even when the table is full, so forging sources
// that fill the table never refuse a validly sealed request from another
// source: there is no global lockout. A source's count is durable for the
// window: when the table is full no counted source is displaced to make room,
// so a counted source cannot be reset by churning fresh addresses. A failing
// source the full table cannot record is verified again on its next request;
// the verifies of all such sources are bounded by the per-update handshake
// work budget (the server config's handshakes_per_update), which runs before
// this budget, and each source needs a valid cookie for its own address. The
// whole budget decays when the window rolls over, so a source that exhausted
// it is not refused forever, and because the table is a fixed part of the
// server struct (not file-scope), two servers in one process each have their
// own budget.
//
// The budget, window and table size below are chosen design values, not
// measurements from a recorded run in docs/runs/.

#define ROCKETNET_TOKEN_VERIFY_FAILURE_BUDGET        90
#define ROCKETNET_TOKEN_VERIFY_FAILURE_WINDOW_SECONDS 10
#define ROCKETNET_TOKEN_VERIFY_TABLE_SLOTS          64
#define ROCKETNET_TOKEN_CREATION_SKEW_SECONDS            30

struct rocketnet_token_verify_source_t
{
    struct rocketnet_address_t address;
    uint32_t fail_count;        // failed verifies from this source this window; 0 means the slot is empty
};

struct rocketnet_token_verify_budget_t
{
    uint64_t window_start;      // unix seconds the current window began
    uint32_t failure_count;     // failures recorded this window, across all sources
    struct rocketnet_token_verify_source_t sources[ROCKETNET_TOKEN_VERIFY_TABLE_SLOTS];
};

// Returns nonzero when this source may run one more token open. Zero
// means the global budget is spent and the table holds a failure from this
// source this window: refuse before the verify. A source with no recorded
// failure is never refused.
int rocketnet_token_verify_budget_allow( struct rocketnet_token_verify_budget_t * budget,
                                         const struct rocketnet_address_t * source,
                                         uint64_t current_timestamp );

// Records a failed verify from this source: the source's own count and the
// global count both rise. Call only after an open actually failed, or after
// a request whose seal opened was refused for its ephemeral key
// (rocketnet_server_protocol.cpp, the refusals past the open).
void rocketnet_token_verify_budget_record_failure( struct rocketnet_token_verify_budget_t * budget,
                                                   const struct rocketnet_address_t * source,
                                                   uint64_t current_timestamp );

// Finishing or aborting a server packet after its lease was reset is caller
// misuse.
//
// update, send_packets and stop each reset the server transport's packet
// leases, and none of them may run while a fill is still open
// (sdk/rocketnet_layers.h). start_packet's context is valid only until
// finish, abort, or that reset. rocketnet_server_transport_finish_packet
// on a context whose lease the reset already retired returns 0 in every
// build, adds 1 to the process-wide api_misuses count, and logs
// "server finish packet refused: the lease was reset by update, send_packets
// or stop". It does not assert, and it does not seal the frame.
// rocketnet_server_transport_abort_packet on such a context does nothing,
// adds 1 to api_misuses and logs "server abort packet refused: ...", and does
// not assert. The lease does not outlive the reset: the packet is not
// finished later and not released a second time. A finish or abort with no
// start, a second finish or abort, either after the other, or a modified or
// wrong-owner context is a different refusal: it asserts in a debug build,
// and in every build adds 1 to api_misuses and returns 0 (abort does
// nothing). The client transport's finish and abort follow the same two
// rules.

#endif // ROCKETNET_SDK_ROCKETNET_SERVER_H
