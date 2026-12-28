# RNS510 Firmware Host

Runs the VW RNS-510 head unit's real firmware HMI on a PC. The unit's own Java
application (its menus, address entry, route and guidance screens) boots on a
desktop JVM in a sandbox. A C++ stand-in for the unit's navigation engine (navcore)
answers it with data read from the map disc: the disc's version, the car's address,
countries, cities, streets and house numbers, and calculated routes with turn-by-turn
guidance.

The firmware, the map disc and anything made from them are **not** part of this
repository: you need your own copies (see below).

Research notes, the navcore protocol and the firmware's start-up chain are in the
[project wiki](https://github.com/krcenov/RNS510-Firmware-Host/wiki).

---

## Status

Working now:

- The firmware boots to its navigation main menu, and touches and hard keys work.
- Destination input: the HMI's own keyboard and lists for country, city/postcode,
  street and house number, from the disc (the next-letter keys light up as on the unit).
- Route calculation and guidance: routes over the disc's road network, the next
  manoeuvre and the remaining distance, and a simulated drive along the route (a PC has
  no GPS).
- The map: the engine's own layer under the HMI's colour key, with roads, the background
  map (water, woods, built-up areas, railways, borders), the route and the car, flat or
  in 2.5D, at the unit's 13 zoom steps.
- The unit's front: the screen in a photo of the bezel, whose buttons and knobs work.

Not yet:

- Street names and points of interest on the map, intersections, alternative routes,
  traffic messages.

---

## What you need

- **A firmware update disc** (ISO, Nero `.nrg` or its folder), e.g. firmware 6276
  (tested: 900, 1100, 2680, 4120, 5238, 6276), or just
  its HMI image `APPS/SILVER_1/RNSMIDEC/PROG/A_HDD.FRG`. Optionally an older firmware
  disc (900 to 2680) for the sound mixer files, which later firmware doesn't carry.
- **A map disc** (ISO or folder), e.g. `CD_8555.ISO`, "EU East V17".
- Windows 10 or later. `rns510host.exe` carries everything else (a trimmed Java runtime
  included).

Nothing from the firmware or the map disc is ever committed; `firmware_re/` is git-ignored.

---

## Running

Start `rns510host.exe` and choose the firmware disc and the map disc (it remembers them;
`--choose` asks again), or name them:

    rns510host --firmware 6276_original_update.iso --maps CD_8555.ISO [--mixer 268x.nrg]

On the first start it unpacks its own files to `%LOCALAPPDATA%\RNS510FirmwareHost\app`
and writes the unit's flash for that firmware from the disc's `A_HDD.FRG` to
`%LOCALAPPDATA%\RNS510FirmwareHost\firmware\<id>`; the firmware keeps its settings
there. Each start maps that folder to a free drive letter (the unit's root), writes the
protocol table from the firmware's own jars, starts navserver on the map disc and then
the firmware. Closing the firmware's window ends it all. Other options: `--sandbox
<folder>`, `--log <file>`, `--no-dialogs`, `--java <java.exe>`.

---

## Building

Needs Java 21 (JDK, with `jlink`), Visual Studio 2022 C++ build tools, CMake (Ninja
optional), Python 3 and Git Bash, and the firmware's classes extracted to
`firmware_re/classes/` (the agent is compiled against them).

    sh fwstub/build.sh              # the Java agent
    python native/package.py        # native/bin/rns510host.exe (core, navserver, launcher, runtime, agent)

For development, set the discs in `tools/local.sh` (git-ignored):

    export RNS510_DISC=/c/path/to/CD_8555.ISO
    RNS510_FIRMWARE=/c/path/to/6276_original_update.iso
    RNS510_MIXER=/c/path/to/268x.nrg

One run (stops the previous one, builds, boots with `rns510host.exe` into
`firmware_re/sandbox`, takes a screenshot to `firmware_re/sandbox/screen.png`):

    sh tools/cycle.sh boot1 15

Click the firmware's window to touch the screen, or script taps:

    sh tools/tap.sh "80 435"        # one tap at (80, 435) of the 800x480 screen
    sh tools/dest.sh                # an example destination entry and guidance start

---

## How it runs

- `fwstub/` is a Java agent loaded with the firmware's JVM. It stands in for the unit's
  native code (power, IPC, lifecycle, keys, touch), draws through Java 2D instead of
  WindML, and confines the firmware to the sandbox: no file writes outside it, no
  network but localhost, no program execution.
- `native/src/navserver/` is the navigation engine stand-in. The firmware's client
  talks to it over TCP on 127.0.0.1, one port per service, in the firmware's own binary
  message format.
- `fwstub.Setup` writes the protocol table from the firmware's class files: every
  request and its response, and every type's and message's field layout. navserver
  encodes and decodes with it. It also writes the AHA control list the screens need.
- `native/src/launcher/` is `rns510host.exe`: it reads the firmware disc's HMI image
  (`A_HDD.FRG`, its file system) and boots the rest.
- `native/src/` also holds the C++ map core (tiles, router, name search, SQLite read
  in place), which comes from RNS510 Map Viewer.

---

## Repo layout

- `native/` — the C++ map core, `navserver/` and `launcher/`, with CMake, `build.py` and
  `package.py` (the single exe).
- `fwstub/` — the Java agent: native stand-ins, the sandbox policy, Java 2D drawing,
  and replacement bodies for classes that drew through WindML.
- `sandbox/` — this project's files for the sandbox (the security policy, the native stub
  rules, the engine log settings); the launcher copies them in at each start.
- `tools/` — the run, tap and screenshot scripts, and `batch_decompile.py` (decompiles
  the extracted classes with Vineflower, package by package).

---

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE). The third-party code in `native/third_party/`
(SQLite, zlib) keeps its own licence.
