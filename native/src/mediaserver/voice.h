// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The navigation's voice output (UVOPlayer's native side) on Windows' speech synthesiser.
#pragma once

#include <functional>
#include <string>

namespace voice {

void init(std::function<void(const std::string&)> send, std::function<void(const char*)> log);
// "uvo <id> <token> <items, \x1f-separated>", "uvostop", "uvovolume <0..100>"
bool command(const std::string& line);
void tick();   // the end of each spoken list -> "uvoend <id> <token>"
void shutdown();

}  // namespace voice
