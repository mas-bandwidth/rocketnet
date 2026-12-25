#!/bin/bash
# gateway_life.sh <directory of programs, with burst_sizes.txt>: the core's life with players on it, over the loopback.
# A stranger's hostile packets and a new certificate while they play, nobody new during a drain, and an end when the last has left or the time is up.
cd "$1" || exit 2
O=$(mktemp -d); trap 'kill $(jobs -p) 2> /dev/null; rm -rf "$O"' EXIT
fail() { echo "FAIL: $1"; tail -n 5 "$O"/core "$O"/client* | cut -c1-400; exit 1; }
stat_of() { grep '^stats' "$O/core" | tail -n 1 | grep -oE "\"$1\":[0-9]+" | cut -d: -f2; }
core() { mkfifo "$O/in"; ./rocketnet_gateway_core_lab --port 47711 --public 127.0.0.1 --game 127.0.0.1:47710 --origins https://play.test --players 40 < "$O/in" > "$O/core" 2>&1 & core=$!; exec 3> "$O/in"
    for _ in $( seq 100 ); do grep -q ^pin "$O/core" && return; sleep 0.1; done; fail "no certificate"; }
./gateway_load game --port 47710 --seconds 60 --threads 1 --sizes burst_sizes.txt > "$O/game" &
core
./quic_load grants x x --sessions 20 >&3
./quic_load client 127.0.0.1 47711 --seconds 12 --sessions 20 --threads 1 --grants 1 > "$O/client" &
sleep 3; echo stats >&3; sleep 0.3
[ "$( stat_of playing_now )" = 20 ] || fail "20 players joined"

# a stranger's packets, a long header without a version and with ids too long: nobody notices
before=$( stat_of down_datagrams )
for id in '\x08' '\x14' '\x15' '\x40' '\xff'; do printf "\\x80\\0\\0\\0\\0$id%0600d" 0 > /dev/udp/127.0.0.1/47711; done
sleep 1; kill -0 "$core" 2> /dev/null || fail "a stranger's packet ended it"
echo stats >&3; sleep 0.3
[ "$( stat_of quic_receive_drop_invalid )" = 5 ] || fail "the stranger's packets came and were dropped"
[ "$( stat_of playing_now )" = 20 ] && [ "$( stat_of down_datagrams )" -gt "$before" ] || fail "they play on beside a stranger"

echo renew >&3; sleep 1; before=$( stat_of down_datagrams ); echo stats >&3; sleep 0.3
[ "$( grep ^pin "$O/core" | sort -u | wc -l )" = 2 ] || fail "a second certificate"
[ "$( stat_of playing_now )" = 20 ] && [ "$( stat_of down_datagrams )" -gt "$before" ] || fail "they play on through it"
./quic_load client 127.0.0.1 47711 --seconds 2 --sessions 5 --threads 1 > "$O/client2"; echo stats >&3; sleep 0.3
[ "$( stat_of join_refused )" -ge 1 ] || fail "somebody new reaches it with the new certificate"

echo "drain 3" >&3; sleep 1; echo stats >&3; sleep 0.3
[ "$( stat_of playing_now )" = 20 ] || fail "they play on during the drain"
started=$( date +%s ); wait "$core"; code=$?
[ "$code" = 0 ] && grep -q ^drained "$O/core" || fail "the end of the drain, code $code"
[ $(( $( date +%s ) - started )) -le 4 ] || fail "the drain takes its time and no more"
exec 3>&-
echo "gateway_life.sh: passed"
