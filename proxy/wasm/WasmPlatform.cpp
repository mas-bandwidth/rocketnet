#include "rocketnet_driver.h"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <pthread.h>
#include <sched.h>

extern "C" int sched_get_priority_min( int )
{
    errno = ENOTSUP;
    return -1;
}

extern "C" int pthread_setschedparam( pthread_t, int, const struct sched_param * )
{
    return ENOTSUP;
}

// The development memory-plan fixture refers to this helper even on
// platforms where the native portable transport has no wake integration.
uint64_t rocketnet_portable_io_client_allocation_bytes()
{
    std::fputs( "RocketNet Wasm has no native socket worker memory plan\n", stderr );
    std::abort();
}
