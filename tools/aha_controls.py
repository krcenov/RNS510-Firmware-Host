# Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
# Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
"""The AHA bundle's control list (AHA_controls.csv) from the user's decompiled firmware.

vdo.rns.app.aha.std.AHAControls.createControls() reads ./AHA_controls.csv from the JVM's
working directory (on the unit: its flash, not the firmware image) -- one control per line,
"<type>,AHA_<Group>_<Name>,<value>" with type StringControl, BooleanControl, IntegerControl
or ActionControl. Without it every AHA_* control the screens use is missing and their rules
stop at the first one (for example the POI search never shows its result list:
MenuNet_GENERAL's POI_Search_Finished rule sets AHA_Navigation_POIPersonalPOIImportState).

This lists every AHA_* control the screen rules (vdo/rns/ui/*Rules.java) name, typed by the
handler they cast it to (or boolean when they react to its _True / _False), leaving out the
ones the bundle builds itself (vdo/rns/app/aha/std/AHA_<Group>_<Name>.java).

    aha_controls.py <decompiled folder> <output csv>
"""
import os
import re
import sys

KINDS = {
    "BooleanControlHandler": ("BooleanControl", "false"),
    "IntegerControlHandler": ("IntegerControl", "0"),
    "StringControlHandler": ("StringControl", ""),
    "ActionControlHandler": ("ActionControl", ""),
}


def main(decompiled, out):
    ui = os.path.join(decompiled, "vdo", "rns", "ui")
    built = {f[:-5] for f in os.listdir(os.path.join(decompiled, "vdo", "rns", "app", "aha", "std"))
             if f.startswith("AHA_") and f.endswith(".java")}
    kind, named = {}, set()
    for f in os.listdir(ui):
        if not f.endswith("Rules.java"):
            continue
        text = open(os.path.join(ui, f), encoding="utf-8", errors="replace").read()
        for handler, name in re.findall(r'\((\w+Handler)\)this\.getCommand\("(AHA_\w+)"\)', text):
            if handler in KINDS:
                kind[name] = KINDS[handler]
        for name in re.findall(r'"(AHA_\w+)"', text):
            m = re.fullmatch(r"(AHA_\w+)_(True|False)", name)
            if m:
                kind.setdefault(m.group(1), KINDS["BooleanControlHandler"])
                named.add(m.group(1))
            else:
                named.add(name)
    lines = []
    for name in sorted(named):
        if name in built or name.count("_") < 2:
            continue
        t, v = kind.get(name, KINDS["StringControlHandler"])
        lines.append(f"{t},{name},{v}")
    with open(out, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"{len(lines)} AHA controls -> {out}")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
