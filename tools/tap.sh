#!/bin/sh
# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
# Taps on the running firmware's screen (the touch file the host stand-in reads), then
# its screenshot (firmware_re/sandbox/screen.png):
#   tap.sh "x y" ["x y" ...]    (each tap after the previous one has settled)
H=$(cd "$(dirname "$0")/.." && pwd)
S=$H/firmware_re/sandbox
for t in "$@"; do
  echo "$t" > "$S/touch.txt"
  sleep 3
done
powershell -NoProfile -ExecutionPolicy Bypass -File "$(cygpath -w $H/tools/winshot.ps1)" -ProcId "$(cat $S/jvm.pid)" -OutDir "$(cygpath -w $S)" >/dev/null 2>&1
