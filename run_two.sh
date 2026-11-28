#!/bin/sh
# Two-copy network test (libs/net_udp): both hidden and muted, each with its own UDP port,
# ini and log, joined to each other over 127.0.0.1.  ./run_two.sh [seconds] [keys1] [keys2]
#   keys1 / keys2: AT_KEYS scripts that take each copy into the game (host / join)
# Logs: trilogy.p1.log, trilogy.p2.log; shots with AT_SHOT + AT_SHOTOUT go to shot.p1/p2 folders.
cd "$(dirname "$0")"
T=${1:-60}
mkdir -p testcfg/p1 testcfg/p2 shot.p1 shot.p2
for n in 1 2; do [ -f testcfg/p$n/test.ini ] || cp testcfg/test.ini testcfg/p$n/test.ini 2>/dev/null || : > testcfg/p$n/test.ini; done
start() {   # n port other-port keys
  env SDL_AUDIODRIVER=dummy AT_HIDDEN=1 AT_NETPORT=$2 AT_NETCONNECT=127.0.0.1:$3 AT_NETLOG=1 \
      AT_INI="$(cygpath -w "$PWD/testcfg/p$1/test.ini")" AT_LOG="$(cygpath -w "$PWD/trilogy.p$1.log")" \
      AT_SHOTOUT="$(cygpath -w "$PWD/shot.p$1")" AT_KEYS="$4" ./trilogy.exe &
}
start 1 17801 17802 "$2"; P1=$!
sleep 2
start 2 17802 17801 "$3"; P2=$!
i=0
while { kill -0 $P1 || kill -0 $P2; } 2>/dev/null && [ $i -lt $T ]; do sleep 1; i=$((i+1)); done
kill $P1 $P2 2>/dev/null
for n in 1 2; do echo "== copy $n"; grep -E "net:|FATAL" trilogy.p$n.log | tail -15; done
