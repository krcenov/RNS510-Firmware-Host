// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The map disc for the engine stand-in: an extracted disc folder or the
// disc's ISO image (ISO 9660 side; every file on this disc family is one
// contiguous extent). Files are memory-mapped, never copied.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>

namespace nav {

struct Bytes {
    const uint8_t* data = nullptr;
    size_t size = 0;
    explicit operator bool() const { return data != nullptr; }
};

class Mapping;   // one memory-mapped file

class Disc {
public:
    Disc();
    ~Disc();
    // `path`: the disc folder (holding files.cfg) or the .ISO image.
    bool open(const std::string& path, std::string& error);
    // A file by its disc path, e.g. "db/eeu.ctr" (case-insensitive); empty if absent.
    Bytes file(const std::string& disc_path);
    const std::string& path() const { return path_; }
    // Where a file's bytes are on this computer: the file holding them and their offset in it
    // (the ISO image and the file's extent, or the folder's file and 0).
    bool locate(const std::string& disc_path, std::string& file, uint64_t& offset);

private:
    bool iso_lookup(const std::string& disc_path, uint64_t& offset, uint64_t& size) const;

    std::string path_;
    bool iso_ = false;
    std::unique_ptr<Mapping> image_;                         // the whole ISO
    std::map<std::string, std::unique_ptr<Mapping>> files_;  // folder: per file
    std::mutex mutex_;
};

}  // namespace nav
