# what the gateway did in each wave, from the stats around it: gateway_return.py <file>
import json, sys
lines = open( sys.argv[1] ).read().splitlines()
stats = [ json.loads( l[6:] ) for l in lines if l.startswith( "stats " ) ]
grants = [ l.split()[1] for l in lines if l.startswith( "granted " ) ]
print( "grants:", { s: grants.count( s ) for s in sorted( set( grants ) ) } )
for i in range( 0, len( stats ) - 1, 2 ):
    a, b = stats[i], stats[i + 1]
    d = { k: v - a.get( k, 0 ) for k, v in b.items() }
    t = d["uptime_ms"] / 1e3
    shown = { k: v for k, v in d.items() if v and any( w in k for w in ( "drop", "refused", "ended", "closed", "no_buffers", "lost", "accepted", "retries", "joins" ) ) }
    print( "gateway, wave %d, %.1f s: %.2f of %d cores busy, down %.0f datagrams/s, longest turn %.1f ms (%.1f of cpu; before it %.1f)" % ( i // 2 + 1, t, d["cpu_ms"] / 1e3 / t, b["cores"], d.get( "down_datagrams", 0 ) / t,
        b["longest_turn_us"] / 1e3, b["longest_turn_cpu_us"] / 1e3, a["longest_turn_us"] / 1e3 ) )
    print( "  ", shown )
long = [ l for l in lines if l.startswith( "long " ) ]
print( "turns over 25 ms:", len( long ) )
for l in long[:12]:
    print( "  ", l )
