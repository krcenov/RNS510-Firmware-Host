// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// A disc for the engine stand-in and the launcher: an extracted disc folder or
// the disc's image (ISO 9660 side, as .iso or Nero .nrg; every file on these
// discs is one contiguous extent). Files are memory-mapped, never copied.
#pragma once
#include <cstdint>
#include <map>
#include <vector>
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
    // `path`: the disc folder or image; `marker`: a file the disc must hold
    // (files.cfg on a map disc), or null.
    bool open(const std::string& path, std::string& error, const char* marker = "files.cfg");
    // A file by its disc path, e.g. "db/eeu.ctr" (case-insensitive); empty if absent.
    Bytes file(const std::string& disc_path);
    // Every file on the disc: its '/'-separated path (as on the disc) and its size. For copying
    // the whole map to the hard disk (the unit's DVD->HDD install).
    struct Entry { std::string path; uint64_t size; };
    std::vector<Entry> list();
    const std::string& path() const { return path_; }
    // Where a file's bytes are on this computer: the file holding them and their offset in it
    // (the ISO image and the file's extent, or the folder's file and 0).
    bool locate(const std::string& disc_path, std::string& file, uint64_t& offset);

private:
    bool iso_lookup(const std::string& disc_path, uint64_t& offset, uint64_t& size) const;

    std::string path_;
    bool iso_ = false;
    uint64_t base_ = 0;                                      // the ISO data's offset in the image
    std::unique_ptr<Mapping> image_;                         // the whole ISO
    std::map<std::string, std::unique_ptr<Mapping>> files_;  // folder: per file
    std::mutex mutex_;
};

}  // namespace nav
