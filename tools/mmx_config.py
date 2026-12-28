# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
"""The multimedia layer's mixer and scheduler configuration from an older firmware's HMI image.

The multimedia layer's renderers name their mixer and scheduler files in the configuration
admin: /tffs0/data/vdo.mmx.mix.xml, vdo.mmx.mix.rear.xml, vdo.mmx.mixVideo.xml,
vdo.mmx.mixVideoRear.xml (ReferenceMixer: mixing groups, combinations, rules) and
vdo.mmx.sclEnt.xml, vdo.mmx.sclVideo.xml (ReferenceScheduler: scheduling groups,
transitions). Firmware 6276's HMI image (A_HDD.FRG) doesn't carry them; the HMI images up
to firmware 2680 do, as plain files. Without them the mixer has no mixing groups and the
sound application fails at start-up.

This reads the six from such an image (the user's own): the image's file directory gives
each file's size, in directory order, and the files are stored back to back in that order.

    mmx_config.py <older A_HDD.FRG> <output folder (the sandbox's tffs0/data)>
"""
import os
import re
import sys

NAMES = ["vdo.mmx.mix.rear.xml", "vdo.mmx.mix.xml", "vdo.mmx.mixVideo.xml",
         "vdo.mmx.mixVideoRear.xml", "vdo.mmx.sclEnt.xml", "vdo.mmx.sclVideo.xml"]


def directory_sizes(image):
    """Each name's size from its directory entry: 0x1N, 2 bytes, N-byte big-endian size,
    path ids (count, ids), name length, name."""
    sizes = {}
    head = image[:4_000_000]
    for name in NAMES:
        for m in re.finditer(re.escape(name.encode()), head):
            s = m.start()
            if head[s - 1] != len(name):
                continue
            # back over the path: 1 + n bytes ("00 02" and folder ids), n = count byte
            for n in range(1, 16):
                p = s - 1 - n - 1
                if head[p] == n:
                    for width in range(1, 5):
                        e = p - width - 2 - 1
                        if e >= 0 and head[e] == 0x10 + width:
                            sizes[name] = int.from_bytes(head[p - width:p], "big")
                            break
                    if name in sizes:
                        break
            if name in sizes:
                break
    return sizes


def main(frg, out):
    image = open(frg, "rb").read()
    sizes = directory_sizes(image)
    missing = [n for n in NAMES if n not in sizes]
    if missing:
        sys.exit(f"{frg}: no directory entry for {', '.join(missing)}")
    # the first file's contents: an XML document of exactly its size, followed by the others
    first = sizes[NAMES[0]]
    for m in re.finditer(rb"<\?xml", image):
        pos, files = m.start(), []
        for name in NAMES:
            body = image[pos:pos + sizes[name]]
            if not (body.startswith(b"<?xml") and body.rstrip().endswith(b"</constraints>")):
                break
            files.append((name, body))
            pos += sizes[name]
        if len(files) == len(NAMES):
            os.makedirs(out, exist_ok=True)
            for name, body in files:
                with open(os.path.join(out, name), "wb") as f:
                    f.write(body)
            print(f"{len(files)} files ({sum(len(b) for _, b in files)} bytes) from {frg} -> {out}")
            return
    sys.exit(f"{frg}: the mixer files ({first} bytes first) not found back to back")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
