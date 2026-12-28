#!/bin/sh
# From the navigation main menu: New destination > Address > city SOF... > SOFIA >
# street VITOS... > VITOSHA > start guidance (taps on the firmware's screen).
T=$(cd "$(dirname "$0")" && pwd)/tap.sh
sh "$T" "80 435" "205 112" "110 192" "430 272" "42 272" "540 112" "350 112" \
        "400 112" "42 352" "140 192" "525 272" "42 272" "430 272" "742 192" "350 112" "400 432"
