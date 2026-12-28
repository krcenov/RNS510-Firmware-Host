// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The unit's DVD player (MOST function block DVDVideoPlayer, 0x34) on libVLC, and the video
// layer under the firmware's screen. Runs on mediaserver's player thread.
#pragma once

#include <functional>
#include <string>

namespace dvd {

// mediaserver's output to the host and its log
void init(std::function<void(const std::string&)> send, std::function<void(const char*)> log);

// a host line for the DVD: "dvd <path>" | "dvd -", "most <fkt> <op> <hex>", "video ...", "dvdvolume <0..100>"
bool command(const std::string& line);

// twice a second: the player's state, title, chapter and time to the firmware
void tick();

void shutdown();

}  // namespace dvd
