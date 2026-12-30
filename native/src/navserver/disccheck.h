// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The unit's checks of a map disc, as its navigation engine (FHDD6.FLI, firmware 5238 and
// 6276 alike) and the disc's own database library (dbal/Vxxx_yyy/dbal.out) make them before
// navigation may use the disc. A disc that fails one of the blocking checks is what the unit
// answers with "Please insert navigation DVD."
#pragma once
#include <string>
#include <vector>

#include "navserver/disc.h"

namespace nav {

struct DiscCheck {
    enum Level { kPass, kFail, kWarn, kInfo };
    struct Item {
        Level level;
        std::string name, detail;
    };
    std::vector<Item> items;
    bool accepted = false;   // no blocking check failed
    int volume = -1;         // cdrom.toc "Volume: CD_<n>", the disc number (-1: not valid)
    std::string supplier, area, phoneme = "Unknown", customer_version, dbal;

    // One line per check: "PASS|FAIL|WARN|INFO  <name>: <detail>", then the verdict.
    std::string report() const;
};

// `firmware_lib`: the firmware's lib/Arriba folder, which holds its built-in database library
// (dbal_Vxxx_yyy.out); empty when not known (then firmware 6270/6276's V010_005 is assumed).
DiscCheck check_disc(Disc& disc, const std::string& firmware_lib);

}  // namespace nav
