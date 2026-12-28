@echo off
rem Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
rem Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
rem Boot the firmware's Java application from the sandbox drive R: (R:\ = the unit's root).
R:
cd \tffs0\data
set CP=R:\tffs0\lib\RIO\vdo.rio.impl.fwk.jar;R:\tffs0\lib\vm\lib\wrscomm.jar;R:\tffs0\lib\vm\lib\util.jar;R:\tffs0\lib\vm\lib\ic.jar;R:\tffs0\lib\vm\lib\awt.jar;R:\tffs0\lib\vm\lib\i18n.jar;R:\tffs0\lib\vm\lib\core.jar;R:\tffs0\lib\THIRDPARTY\pjaddon.jar
java -Xmx1g -Djava.security.manager=default -Djava.security.policy==R:\sandbox.policy --add-exports java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED --add-exports java.base/jdk.internal.org.objectweb.asm.commons=ALL-UNNAMED -javaagent:R:\fwstub.jar=R:\stubs.txt -Dfwstub.logfile=R:\fwstub.log -Dfwstub.sandbox=R:\ -Dfwstub.os.name=VxWorks "-Dfwstub.trace=%FWTRACE%" "-Dfwstub.context=%FWCTX%" -Djava.io.tmpdir=R:\tmp -Djava.awt.headless=false -Dsun.java2d.d3d=false -cp %CP% vdo.rio.impl.fwk.Main %*
