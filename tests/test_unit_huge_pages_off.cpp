/*
    RocketNet. Copyright 2026 Más Bandwidth LLC.
    Licensed under the GNU Affero General Public License v3.0 or later, or the Más Bandwidth Source License 1.0 (MBSL-1.0). See LICENSE and MBSL.md.
*/

// The unit suite runs off transparent huge pages on Linux (tests/huge_pages_off.h):
// test.cpp's main sets PR_SET_THP_DISABLE before any case process starts, and
// each case process inherits it. This case reads the flag back in its own case
// process, so a main that stops setting it fails here on every Linux row, x86
// included, not only on a host whose malloc asks for huge pages.

#include "test_unit_registry.h"

#if defined( __linux__ )

#include <errno.h>
#include <sys/prctl.h>

#include "huge_pages_off.h"

#define check rocketnet_unit_check

static void test_suite_process_has_huge_pages_off()
{
    errno = 0;
    const int thp_disable = prctl( PR_GET_THP_DISABLE, 0, 0, 0, 0 );
    const int get_errno = errno;

    if ( rocketnet_test_thp_disable_unsupported() )
    {
        // main saw EINVAL from PR_SET_THP_DISABLE (qemu user-mode, or a kernel
        // without transparent huge pages). The read must be refused the same
        // way, or a kernel that has the call would pass here without being off
        printf( "PR_SET_THP_DISABLE is not supported here (main saw EINVAL); PR_GET_THP_DISABLE returned %d, errno %d: the suite runs with the system's huge page setting\n", thp_disable, get_errno );
        check( thp_disable == -1 );
        check( get_errno == EINVAL );
        return;
    }

    // 1 is the full disable; the "except advised" form reads 3 on a kernel
    // that has it, and glibc advises, so only 1 keeps the plan on base pages
    if ( thp_disable != 1 )
    {
        printf( "PR_GET_THP_DISABLE read %d in this case process: the suite's main did not take it off transparent huge pages (tests/huge_pages_off.h)\n", thp_disable );
    }
    check( thp_disable == 1 );
}

REGISTER_UNIT_TEST( test_suite_process_has_huge_pages_off );

#endif // #if defined( __linux__ )
