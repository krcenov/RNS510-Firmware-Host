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
- A setup tool that builds the sandbox from `A_HDD.FRG`. It was set up by hand so far.

---

## What you need

- **The head unit's firmware**: its HMI archive `A_HDD.FRG` (firmware 6276) and the
  unit's file system it unpacks into, extracted into `firmware_re/sandbox/` (the unit's
  root: `tffs0/`). The firmware's classes, extracted to `firmware_re/classes/`, are
  needed to build the agent.
- **A map disc** (folder or ISO), e.g. `CD_8555.ISO`, "EU East V17".
- Windows with Java 21, Visual Studio 2022 C++ build tools, CMake (Ninja optional),
  Python 3 and Git Bash.

`firmware_re/` is git-ignored; nothing from the firmware is ever committed.

---

## Building and running

    python native/build.py          # rns510core.dll and navserver.exe into native/bin
    sh fwstub/build.sh              # the Java agent, into the sandbox

The sandbox is reached as drive `R:` (the unit's root):

    subst R: <this folder>\firmware_re\sandbox

Set the map disc in `tools/local.sh` (git-ignored):

    export RNS510_DISC=/c/path/to/CD_8555.ISO

One run (stops the previous one, builds, starts the engine and the firmware, takes a
screenshot to `firmware_re/sandbox/screen.png`):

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
- `native/tools/navproto_gen.py` writes the protocol table from your decompiled
  firmware: every request and its response, and every type's and message's field
  layout. navserver encodes and decodes with it.
- `native/src/` also holds the C++ map core (tiles, router, name search, SQLite read
  in place), which comes from RNS510 Map Viewer.

---

## Repo layout

- `native/` — the C++ map core and `navserver/`, with CMake and `build.py`.
- `native/tools/navproto_gen.py` — the protocol table generator.
- `fwstub/` — the Java agent: native stand-ins, the sandbox policy, Java 2D drawing,
  and replacement bodies for classes that drew through WindML.
- `sandbox/` — this project's files for the sandbox (`run.cmd`, the security policy,
  the native stub rules, the engine log settings); `tools/cycle.sh` copies them in.
- `tools/` — the run, tap and screenshot scripts, and `batch_decompile.py` (decompiles
  the extracted classes with Vineflower, package by package).

---

## Licence

[PolyForm Noncommercial 1.0.0](LICENSE). The third-party code in `native/third_party/`
(SQLite, zlib) keeps its own licence.
