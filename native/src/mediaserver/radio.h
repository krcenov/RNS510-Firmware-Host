// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The simulated radio stations' sound (fwstub.Tuner): each station a repeating tone pattern,
// played on its own wave-out stream (beeps and the file players play beside it).
#pragma once
#include <string>

namespace radio {

// "radio <pattern>", "radio off", "radiovolume <0..100>": handled (true) or not a radio command
bool command(const std::string& line);

}  // namespace radio
