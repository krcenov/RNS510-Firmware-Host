// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The unit's beeps (the amplifier's beep generator, MOST BeepGeneration): sine tones and chimes,
// synthesised and played on the PC's sound output.
#pragma once
#include <string>

namespace beep {

// "beep sine <Hz> <ms>", "beep chime <curve> <ms>", "beepstop", "beepvolume <0..100>": handled
// (true) or not a beep command
bool command(const std::string& line);

}  // namespace beep
