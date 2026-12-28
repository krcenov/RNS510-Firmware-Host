// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The file system of the unit's HMI image (APPS/SILVER_1/RNSMIDEC/PROG/A_HDD.FRG on a
// firmware update disc): what goes onto the unit's flash (tffs0/...).
//
// Layout (the same in firmware 900 to 6276): a header ("ZZZZ" ...), then from offset 395 one
// directory entry per file --
//   0x1N (N = width of the size field), 2 bytes, N-byte big-endian size,
//   folder id count, the folder ids (the path), name length, name
// -- an empty name marks a folder. After the last entry a table of NUL-terminated folder
// names (folder id = index, as many as the highest id + 1), and right after it the files'
// contents, back to back in directory order. A few bytes of padding may follow.
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace frg {

struct Entry {
    std::string path;        // e.g. "tffs0/data/vdo.mmx.mix.xml"; a folder: "tffs0/data/map/"
    uint64_t offset = 0;     // of its contents in the image
    uint64_t size = 0;
};

// The image's entries; false (and `error`) if it isn't an HMI image.
bool read(const uint8_t* image, size_t size, std::vector<Entry>& out, std::string& error);

}  // namespace frg
