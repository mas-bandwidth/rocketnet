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
// main, before any case starts. A refusal is printed with errno and fails the
// run: the suite never runs on huge pages unnoticed. The unit case
// test_suite_process_has_huge_pages_off (tests/test_unit_huge_pages_off.cpp)
// holds it.

#pragma once

#ifndef ROCKETNET_TESTS_HUGE_PAGES_OFF_H
#define ROCKETNET_TESTS_HUGE_PAGES_OFF_H

#include <stdio.h>

#if defined( __linux__ )
#include <errno.h>
#include <string.h>
#include <sys/prctl.h>
#endif // #if defined( __linux__ )

// 0 when this process (and every process it starts) is off transparent huge
// pages, or on an OS without them; 1, with a line on stderr, when Linux refused
inline int rocketnet_test_huge_pages_off( const char * suite )
{
#if defined( __linux__ )
    if ( prctl( PR_SET_THP_DISABLE, 1, 0, 0, 0 ) != 0 )
    {
        const int error = errno;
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
