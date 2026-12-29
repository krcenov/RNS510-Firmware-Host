# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
"""Build the single program, native/bin/rns510host.exe.

    python native/package.py

Builds the native core, navserver, mediaserver and the launcher (native/build.py), then appends to the
launcher everything it unpacks on first start:
  runtime/        a Java runtime trimmed to the modules the firmware and the agent use (jlink)
  fwstub.jar      the agent (build it first: sh fwstub/build.sh)
  navserver.exe, mediaserver.exe, phoneserver.exe, rns510core.dll
  sandbox/        the host's sandbox files (sandbox/ in the repository)

Appended format: per file, u16 path length, path (UTF-8, "/"), u64 size, u64 deflated size,
the zlib stream; then u64 offset of the first file, u64 id (of the contents), "RNS510PK".
"""

import hashlib
import os
import shutil
import struct
import subprocess
import sys
import time
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
BUILD = os.path.join(HERE, "build")
BIN = os.path.join(HERE, "bin")
MODULES = "java.base,java.desktop,java.instrument"   # jdeps --print-module-deps over the firmware's jars and fwstub.jar


def jdk_tool(name):
    """A JDK tool: JAVA_HOME's, else beside the java on PATH."""
    exe = name + (".exe" if os.name == "nt" else "")
    if os.environ.get("JAVA_HOME"):
        cand = os.path.join(os.environ["JAVA_HOME"], "bin", exe)
        if os.path.exists(cand):
            return cand
    java = shutil.which("java")
    if java:
        cand = os.path.join(os.path.dirname(os.path.realpath(java)), exe)
        if os.path.exists(cand):
            return cand
    sys.exit("%s not found (a JDK 21 is needed: JAVA_HOME or java on PATH)" % name)


def runtime():
    """The trimmed Java runtime, made once per module list."""
    out = os.path.join(BUILD, "runtime")
    stamp = os.path.join(out, "modules.txt")
    if os.path.exists(stamp) and open(stamp).read() == MODULES:
        return out
    shutil.rmtree(out, ignore_errors=True)
    subprocess.run([jdk_tool("jlink"), "--add-modules", MODULES, "--strip-debug", "--no-man-pages",
                    "--no-header-files", "--compress=zip-6", "--output", out], check=True)
    with open(stamp, "w") as f:
        f.write(MODULES)
    return out


def files():
    """(path in the package, file on disk)."""
    out = []
    rt = runtime()
    for root, _dirs, names in os.walk(rt):
        for n in sorted(names):
            if n == "modules.txt" and root == rt:
                continue
            p = os.path.join(root, n)
            out.append(("runtime/" + os.path.relpath(p, rt).replace(os.sep, "/"), p))
    jar = os.path.join(REPO, "fwstub", "fwstub.jar")
    if not os.path.exists(jar):
        sys.exit("fwstub/fwstub.jar missing: build it first (sh fwstub/build.sh)")
    out.append(("fwstub.jar", jar))
    for n in ("navserver.exe", "mediaserver.exe", "phoneserver.exe", "rns510core.dll"):
        p = os.path.join(BUILD, n)
        if not os.path.exists(p):
            sys.exit("%s missing in native/build" % n)
        out.append((n, p))
    sb = os.path.join(REPO, "sandbox")
    for root, _dirs, names in os.walk(sb):
        for n in sorted(names):
            p = os.path.join(root, n)
            out.append(("sandbox/" + os.path.relpath(p, sb).replace(os.sep, "/"), p))
    return out


def main():
    sys.path.insert(0, HERE)
    import build
    build.build(quiet=True)
    launcher = os.path.join(BUILD, "rns510host.exe")
    payload, digest = bytearray(), hashlib.sha256()
    for name, path in files():
        data = open(path, "rb").read()
        packed = zlib.compress(data, 6)
        rec = struct.pack("<H", len(name.encode())) + name.encode() + struct.pack("<QQ", len(data), len(packed))
        payload += rec + packed
        digest.update(rec)
        digest.update(data)
    exe = open(launcher, "rb").read()
    digest.update(exe)
    ident = struct.unpack("<Q", digest.digest()[:8])[0]
    target = os.path.join(BIN, "rns510host.exe")
    os.makedirs(BIN, exist_ok=True)
    tmp = target + ".part"
    with open(tmp, "wb") as f:
        f.write(exe)
        f.write(payload)
        f.write(struct.pack("<QQ", len(exe), ident) + b"RNS510PK")
    for old in os.listdir(BIN):                  # earlier copies that were running, now free
        if old.startswith("rns510host.exe.old"):
            try:
                os.remove(os.path.join(BIN, old))
            except OSError:
                pass
    try:
        os.replace(tmp, target)
    except PermissionError:
        # running: Windows lets a running program's file be renamed, not replaced
        os.replace(target, "%s.old%d" % (target, int(time.time())))
        os.replace(tmp, target)
    print("built %s (%.1f MB, id %016x)" % (target, os.path.getsize(target) / 1e6, ident))


if __name__ == "__main__":
    main()
