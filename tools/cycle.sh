#!/bin/sh
# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
# One firmware run for development: stop the previous run, build the agent and
# native/bin/rns510host.exe (native/package.py), boot with it into firmware_re/sandbox,
# wait, summarise, screenshot.
#   cycle.sh <boot name> [extra seconds after nav start-up] [FWTRACE prefixes]
# The extra wait defaults to 0: pass it when a check needs what loads after start-up
# (the map view, POIs, house numbers).
# The discs (image or folder), e.g. set in tools/local.sh (not in git): RNS510_FIRMWARE (the
# firmware update disc or its A_HDD.FRG), RNS510_DISC (the map disc), RNS510_MIXER (optional:
# an older firmware for the mixer files). MAPS=- starts with the drive empty (MAPS=<disc>: that one).
H=$(cd "$(dirname "$0")/.." && pwd)
[ -f "$H/tools/local.sh" ] && . "$H/tools/local.sh"
[ -n "$MAPS" ] && RNS510_DISC=$MAPS
: "${RNS510_FIRMWARE:?set RNS510_FIRMWARE to the firmware update disc (e.g. in tools/local.sh)}"
: "${RNS510_DISC:?set RNS510_DISC to the map disc folder or ISO (e.g. in tools/local.sh)}"
S=$H/firmware_re/sandbox
mkdir -p "$S" && cd "$S" || exit 1
# the previous run: the launcher (its job ends navserver and the JVM)
for f in launcher.pid navserver.pid jvm.pid; do
  if [ -f $f ]; then
    pid=$(cat $f)
    taskkill //F //PID "$pid" >/dev/null 2>&1
    # until it has gone (navserver's ports free again)
    for i in $(seq 1 50); do tasklist //FI "PID eq $pid" //NH | grep -q " $pid " || break; sleep 0.1; done
  fi
  rm -f $f
done
(cd "$H/fwstub" && sh build.sh 2>&1 | grep -i "error")
python "$H/native/package.py" 2>&1 | grep -i " error\|error C\|missing\|not found"
rm -f navserver.log jvm.pid
set -- "$1" "${2:-}" "${3:-}"
(FWTRACE="$3" "$H/native/bin/rns510host.exe" --no-dialogs --firmware "$(cygpath -w "$RNS510_FIRMWARE")" \
  --maps "$([ "$RNS510_DISC" = - ] && echo - || cygpath -w "$RNS510_DISC")" ${RNS510_MIXER:+--mixer "$(cygpath -w "$RNS510_MIXER")"} \
  --sandbox "$(cygpath -w "$S")" --log "$(cygpath -w "$S/$1.log")" </dev/null > launcher.out 2>&1 &)
for i in $(seq 1 120); do [ -s jvm.pid ] && break; grep -q "^error" launcher.out && break; sleep 1; done
grep "^error" -A5 launcher.out && exit 1
for i in $(seq 1 200); do grep -q "Finished NavigationController" "$1.log" && break; sleep 1; done
# until the HMI has shown its first screen (the current menu set)
for i in $(seq 1 60); do grep -q "key = CurrentMenuMK2" "$1.log" && break; sleep 1; done
[ -n "$2" ] && sleep "$2"
echo "engine exchanges: $(grep -c -- '->' navserver.log)"
grep "UNKNOWN" navserver.log | head -5 | cut -c1-200
grep -n "OSGi Fwk ERROR\|Exception in thread" "$1.log" | tail -4 | cut -c1-220
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w $H/tools/winshot.ps1)" -ProcId "$(cat jvm.pid)" -OutDir "$(cygpath -w $S)" >/dev/null 2>&1
echo "screen: $S/screen.png"
