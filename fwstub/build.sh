#!/bin/sh
# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
# Build fwstub.jar (the agent, the Java 2D image manager, the replacement bodies) into the sandbox.
set -e
cd "$(dirname "$0")"
rm -rf out out_replace && mkdir -p out out_replace
X="--add-exports java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED --add-exports java.base/jdk.internal.org.objectweb.asm.commons=ALL-UNNAMED --add-exports java.base/jdk.internal.org.objectweb.asm.tree=ALL-UNNAMED"
javac $X -nowarn -cp ../firmware_re/classes -d out src/fwstub/*.java src/vdo/awt/*.java
javac -nowarn -d out_replace $(find src/replace -name '*.java')
(cd out_replace && find . -name '*.class') | while read c; do
  c=${c#./}; mkdir -p "out/fwstub/replace/$(dirname "$c")"; cp "out_replace/$c" "out/fwstub/replace/${c%.class}.bin"
done
mkdir -p out/fwstub && cp res/bezel_photo.png res/bezel_photo_rns810.jpg out/fwstub/   # the unit's front (Bezel): RNS 510, RNS 810
jar cfm fwstub.jar MANIFEST.MF -C out .
cp fwstub.jar ../firmware_re/sandbox/fwstub.jar
echo built fwstub.jar
