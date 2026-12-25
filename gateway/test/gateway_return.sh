#!/bin/bash
# gateway_return.sh <directory of programs, with gateway_return.py and burst_sizes.txt> [core cpus] [game cpus] [client cpus] [quic_return options]: everybody drops and comes
# back at once, twice within a minute, through the whole gateway with real QUIC, on this machine, by hand (quic_return.cpp).
# BUNDLES=<port> has game and gateway speak in bundles. RESTART="37 3" has the game server go at second 37 of the run for 3 seconds.
# FORGET=<ms>: how long the game server still sends to a player it no longer hears, 10000 as the real one
cd "$1" || exit 2; C=${2:-2} G=${3:-3,4} L=${4:-5-12}; shift 4; S=60; [[ " $* " =~ \ --seconds\ ([0-9]+) ]] && S=${BASH_REMATCH[1]}; O=$(mktemp -d); IP=127.0.0.1; cores=$(( $(tr -cd , <<< "$C" | wc -c) + 1 ))
ulimit -n 65535; read -r gone away <<< "${RESTART:-0 0}"
game() { taskset -c "$G" ./gateway_load game --port 47610 --threads 2 --cpus "$G" --sizes burst_sizes.txt ${BUNDLES:+--bundle $BUNDLES} ${FORGET:+--forget $FORGET} --seconds "$1" >> "$O/game"; }
{ sleep 2; if [ "$gone" -gt 0 ]; then game $(( gone + 1 )); sleep "$away"; fi; game $(( S - gone - away + 6 )); } &
# each second how long the threads of the programs that hold the players' time have waited for a cpu in all: a busy machine spoils the numbers
( for (( i = 0; i < S; i++ )); do sleep 1; for t in $(pgrep -f "rocketnet_gateway_core_lab --port 47611|gateway_load game --port 47610" -u "$(id -u)"); do cat /proc/"$t"/task/*/schedstat 2>/dev/null | awk -v i=$i -v t="$(cat /proc/"$t"/comm 2>/dev/null)" '{ w += $2 } END { print i, t, w }'; done; done > "$O/waits" ) &
{ sleep 3; taskset -c "$L" ./quic_return $IP 47611 "$@" 2> "$O/report"; } | taskset -c "$C" ./rocketnet_gateway_core_lab --spread ${SPREAD:-16:4000} --pad ${PAD:-64} --bundle-port ${BUNDLES:-0} --port 47611 --public $IP --game $IP:47610 --origins https://play.test --players 1000 \
    --cores $cores --cpus "$C" > "$O/core" 2>&1
wait
cat "$O/report" "$O/game"; python3 -I gateway_return.py "$O/core"; grep -v '^stats\|^pin\|^granted\|^long\|^drained' "$O/core"
awk '{ d = $3 - last[$2]; if ( last[$2] && d > most[$2] ) { most[$2] = d; at[$2] = $1 } last[$2] = $3 } END { for ( n in last ) printf "%s: its threads waited %.0f ms for a cpu in all, at most %.0f ms in one second (%d)\n", n, last[n] / 1e6, most[n] / 1e6, at[n] }' "$O/waits"
rm -rf "$O"
