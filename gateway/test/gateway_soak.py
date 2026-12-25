# what a gateway did between the last two stats in its output: gateway_soak.py <file>
import json, sys
a, b = [ json.loads( l[6:] ) for l in open( sys.argv[1] ) if l.startswith( "stats " ) ][-2:]
t = ( b["uptime_ms"] - a["uptime_ms"] ) / 1e3
d = { k: v - a.get( k, 0 ) for k, v in b.items() }
print( "%d players on %d cores: %.2f cores busy, down %.0f datagrams/s in %.0f packets in %.0f trains, %.2f Gbit/s of UDP payload, %.2f with IP and UDP headers, up %.0f/s, %.0f ns a datagram down" % ( b.get( "playing_now", 0 ), b["cores"],
    d["cpu_ms"] / 1e3 / t, d["down_datagrams"] / t, d["public_sent_datagrams"] / t, d["public_sent_trains"] / t, d["public_sent_bytes"] * 8e-9 / t, ( d["public_sent_bytes"] + 28 * d["public_sent_datagrams"] ) * 8e-9 / t, d["up_datagrams"] / t, d["cpu_ms"] * 1e6 / d["down_datagrams"] ) )
print( "runs in %.0f/s, updates %.0f/s" % ( d["game_received_runs"] / t, d["public_updates"] / t ) )
print( "lost or refused:", { k: v for k, v in d.items() if v and any( w in k for w in ( "drop", "refused", "ended", "closed", "no_buffers", "lost" ) ) } )
print( "longest turn: joining %.1f ms (%.1f of cpu), then %.1f ms (%.1f)" % tuple( x[k] / 1e3 for x in ( a, b ) for k in ( "longest_turn_us", "longest_turn_cpu_us" ) ) )
print( "before:", { k: v for k, v in a.items() if v and any( w in k for w in ( "drop", "refused", "ended", "closed", "no_buffers", "lost" ) ) } )
