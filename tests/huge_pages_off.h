/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The unit and functional suites keep their own processes off transparent
// huge pages on Linux. A 1000-slot server plans its memory up front and
// touches little of it; where malloc asks for huge pages (Ubuntu 26.04's
// glibc on arm64 does), each sparse touch is resident as a 2 MiB page, and
// one Debug unit case (test_server_stats_current_every_update) peaked at
// 18,108 MiB against 584 MiB on base pages: the 16-job unit run was killed by
// the OOM killer on a 30 GiB host (docs/MEMORY.md). The library itself is left
// as it is: in a game server huge pages are the deployer's choice.
//
// PR_SET_THP_DISABLE with no flags is the full disable (never "except
// advised": glibc advises). It is inherited by every case process the suite
// forks or spawns and kept across execve, so it is set once at the top of
// main, before any case starts. A refusal with any errno but EINVAL is printed
// and fails the run: the suite never runs on huge pages unnoticed. EINVAL is
// the one answer that means there is nothing to turn off here: a kernel built
// without transparent huge pages, or qemu user-mode emulation (the big endian
// s390x job runs the suite binary under it), which does not implement the
// call. That is printed as one loud line, the suite runs with the system's
// huge page setting, and rocketnet_test_thp_disable_unsupported() records it
// (every case process runs main, so each has its own record). The unit case
// test_suite_process_has_huge_pages_off (tests/test_unit_huge_pages_off.cpp)
// holds both paths: where the set took, the flag reads 1; where it did not,
// PR_GET_THP_DISABLE must fail with EINVAL too, so a kernel that has the call
// cannot slip through the second path.

#pragma once

#ifndef ROCKETNET_TESTS_HUGE_PAGES_OFF_H
#define ROCKETNET_TESTS_HUGE_PAGES_OFF_H

#include <stdio.h>

#if defined( __linux__ )
#include <errno.h>
#include <string.h>
#include <sys/prctl.h>
#endif // #if defined( __linux__ )

// 1 once rocketnet_test_huge_pages_off saw EINVAL from PR_SET_THP_DISABLE in
// this process; 0 otherwise
inline int & rocketnet_test_thp_disable_unsupported()
{
    static int unsupported = 0;
    return unsupported;
}

// 0 when this process (and every process it starts) is off transparent huge
// pages, or on an OS without them, or where the call is not supported (EINVAL,
// with a line on stderr); 1, with a line on stderr, when Linux refused it for
// any other reason
inline int rocketnet_test_huge_pages_off( const char * suite )
{
#if defined( __linux__ )
    if ( prctl( PR_SET_THP_DISABLE, 1, 0, 0, 0 ) != 0 )
    {
        const int error = errno;
        if ( error == EINVAL )
        {
            rocketnet_test_thp_disable_unsupported() = 1;
            fprintf( stderr, "note: %s: this kernel or emulator has no PR_SET_THP_DISABLE (errno %d, %s); the suite runs with the system's huge page setting (tests/huge_pages_off.h)\n",
                     suite, error, strerror( error ) );
            fflush( stderr );
            return 0;
        }
        fprintf( stderr, "error: %s: prctl( PR_SET_THP_DISABLE, 1 ) refused: errno %d (%s); the suite will not run on transparent huge pages (tests/huge_pages_off.h)\n",
                 suite, error, strerror( error ) );
        fflush( stderr );
        return 1;
    }
#else // #if defined( __linux__ )
    (void) suite;
#endif // #if defined( __linux__ )
    return 0;
}

#endif // ROCKETNET_TESTS_HUGE_PAGES_OFF_H
