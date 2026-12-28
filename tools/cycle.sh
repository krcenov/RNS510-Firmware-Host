#!/bin/sh
# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
# One firmware run: stop the previous run's navserver and JVM (PID files in the sandbox),
# build the native core, navserver and the agent, write the protocol table, refresh the sandbox's own
# files (sandbox/), start navserver and the firmware, wait, summarise, screenshot.
#   cycle.sh <boot name> [extra seconds after nav start-up] [FWTRACE prefixes]
# The extra wait defaults to 0: pass it when a check needs what loads after start-up
# (the map view, POIs, house numbers).
# The map disc (folder or ISO): RNS510_DISC, e.g. set in tools/local.sh (not in git); an
# older firmware's HMI image for the mixer files: RNS510_MMX_FRG (see tools/mmx_config.py).
H=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$H/tools/local.sh" ] && . "$H/tools/local.sh"
: "${RNS510_DISC:?set RNS510_DISC to the map disc folder or ISO (e.g. in tools/local.sh)}"
S=$H/firmware_re/sandbox
cd "$S" || exit 1
for f in navserver.pid jvm.pid; do
  if [ -f $f ]; then
    pid=$(cat $f)
    taskkill //F //PID "$pid" >/dev/null 2>&1
    # until it has gone (navserver's ports free again)
    for i in $(seq 1 50); do tasklist //FI "PID eq $pid" //NH | grep -q " $pid " || break; sleep 0.1; done
  fi
  rm -f $f
done
cp -r "$H/sandbox/." "$S/"
python "$H/native/build.py" 2>&1 | grep -i " error\|error C"
(cd "$H/fwstub" && sh build.sh 2>&1 | grep -i "error") 
python "$H/native/tools/navproto_gen.py" "$H/firmware_re/decompiled" navproto.txt >/dev/null
python "$H/tools/aha_controls.py" "$H/firmware_re/decompiled" tffs0/data/AHA_controls.csv >/dev/null
# the multimedia layer's mixer and scheduler files, from an older firmware's HMI image
# (RNS510_MMX_FRG, e.g. in tools/local.sh), once
if [ ! -f tffs0/data/vdo.mmx.mix.xml ] && [ -n "$RNS510_MMX_FRG" ]; then
  python "$H/tools/mmx_config.py" "$RNS510_MMX_FRG" tffs0/data
fi
rm -f navserver.log
"$H/native/bin/navserver.exe" "$(cygpath -w $S/navserver.log)" "$(cygpath -w $S/navproto.txt)" \
  "$(cygpath -w "$RNS510_DISC")" --map-config "$(cygpath -w $S/tffs0/data/map/mapconfig_day.xml)" </dev/null >/dev/null 2>&1 &
for i in $(seq 1 30); do grep -q "listening on 127.0.0.1:4710" navserver.log 2>/dev/null && break; sleep 1; done
tasklist //FI "IMAGENAME eq navserver.exe" //FO CSV //NH | head -1 | cut -d'"' -f4 > navserver.pid
before=$(jps -l | grep vdo.rio.impl.fwk.Main | cut -d' ' -f1)
(cmd //c "set FWTRACE=$3&& R:\\run.cmd" </dev/null > "$1.log" 2>&1 &)
for i in $(seq 1 30); do
  p=$(jps -l | grep vdo.rio.impl.fwk.Main | cut -d' ' -f1 | grep -v "^${before:-none}$" | head -1)
  [ -n "$p" ] && echo $p > jvm.pid && break; sleep 1
done
for i in $(seq 1 200); do grep -q "Finished NavigationController" "$1.log" && break; sleep 1; done
# until the HMI has shown its first screen (the current menu set)
for i in $(seq 1 60); do grep -q "key = CurrentMenuMK2" "$1.log" && break; sleep 1; done
[ -n "$2" ] && sleep "$2"
echo "engine exchanges: $(grep -c -- '->' navserver.log)"
grep "UNKNOWN" navserver.log | head -5 | cut -c1-200
grep -n "OSGi Fwk ERROR\|Exception in thread" "$1.log" | tail -4 | cut -c1-220
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w $H/tools/winshot.ps1)" -ProcId "$(cat jvm.pid)" -OutDir "$(cygpath -w $S)" >/dev/null 2>&1
echo "screen: $S/screen.png"
