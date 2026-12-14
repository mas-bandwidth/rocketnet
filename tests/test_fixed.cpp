#include "rocketnet.h"
#include "loopback_hub.h"
#include <stdio.h>

extern void rocketnet_unit_prepare();
extern int rocketnet_unit_test_count();
extern const char * rocketnet_unit_test_name( int index );
extern int rocketnet_unit_run_named( const char * name );

int main()
{
    if ( rocketnet_init( NULL, NULL, NULL ) != ROCKETNET_STATUS_OK )
    {
        return 1;
    }
    rocketnet_unit_prepare();
    const int count = rocketnet_unit_test_count();
    for ( int i = 0; i < count; ++i )
    {
        if ( rocketnet_unit_run_named( rocketnet_unit_test_name( i ) ) != 0 )
        {
            return 1;
        }
    }
    if ( !rocketnet_test_loopback_hub_release() || rocketnet_term() != ROCKETNET_STATUS_OK )
    {
        return 1;
    }
    printf( "%d fixed point tests passed\n", count );
    return 0;
}
