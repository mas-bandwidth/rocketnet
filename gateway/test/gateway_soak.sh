#!/bin/bash
# gateway_soak.sh <directory of programs, with gateway_soak.py and burst_sizes.txt> [players] [core cpus] [game cpus] [client cpus] [seconds]: the whole gateway with real QUIC between
# a stand-in game that sends bursts of such sizes and real clients that all send in step, on this machine, by hand.
# KEEP=100 is the worst crowd, 6.2 Gbit/s for 1,000; 76, the usual, is 4.7. PAD=<bytes> is the most a packet is padded. BUNDLES=<port> has game and gateway speak in bundles (server_bundle.h). NICE="sudo -n nice -n -15 ..." may go before each program
cd "$1" || exit 2; N=${2:-1000} C=${3:-2} G=${4:-3,4} L=${5:-5-12} S=${6:-15}; IP=127.0.0.1; O=$(mktemp -d); cores=$(( $(tr -cd , <<< "$C" | wc -c) + 1 ))
ulimit -n 65535; T=$(( S + N / 250 + 8 ))
$NICE taskset -c "$G" ./gateway_load game --port 47610 --seconds $((T+4)) --threads 2 --cpus "$G" --sizes burst_sizes.txt --keep ${KEEP:-76} ${BUNDLES:+--bundle $BUNDLES} > "$O/game" & sleep 0.5
( ./quic_load grants x x --sessions "$N"; sleep $((N/250+6)); echo stats; sleep "$S"; echo stats; sleep 1; echo "drain 0"; sleep 2 ) |
    $NICE taskset -c "$C" ./rocketnet_gateway_core_lab --spread ${SPREAD:-16:4000} --pad ${PAD:-64} --bundle-port ${BUNDLES:-0} --port 47611 --public $IP --game $IP:47610 --origins https://play.test --players "$N" --cores $cores --cpus "$C" > "$O/core" 2>&1 &
until grep -q ^pin "$O/core" 2> /dev/null || [ $((++tries)) -gt 200 ]; do sleep 0.1; done
$NICE taskset -c "$L" ./quic_load client $IP 47611 --seconds $((T-3)) --sessions "$N" --threads 8 --grants 1 --step 1 ${LINKS:+--links 1} > "$O/client"
wait; grep -v granted "$O/core" | grep -v '^stats\|^pin'; tail -n 2 "$O/game"; tail -n ${LINKS:+10} "$O/client" 2> /dev/null || tail -n 3 "$O/client"
python3 -I gateway_soak.py "$O/core"
rm -rf "$O"
