// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "frg.h"

#include <cstring>

namespace frg {

namespace {
constexpr size_t kDirectory = 395;

struct Raw {
    uint64_t size;
    std::vector<uint8_t> folders;
    std::string name;
};
}  // namespace

bool read(const uint8_t* d, size_t n, std::vector<Entry>& out, std::string& error) {
    out.clear();
    if (n < kDirectory + 16 || std::memcmp(d, "ZZZZ", 4) != 0) {
        error = "not an HMI image (A_HDD.FRG)";
        return false;
    }
    std::vector<Raw> raw;
    size_t k = kDirectory;
    unsigned folders = 0;
    for (;;) {
        if (k >= n) break;
        unsigned t = d[k], w = t & 0x0F;
        if ((t & 0xF0) != 0x10 || w < 1 || w > 4 || k + 3 + w + 1 > n) break;
        Raw r{0, {}, {}};
        for (unsigned i = 0; i < w; i++) r.size = (r.size << 8) | d[k + 3 + i];
        size_t p = k + 3 + w;
        unsigned count = d[p];
        if (p + 1 + count + 1 > n) break;
        r.folders.assign(d + p + 1, d + p + 1 + count);
        size_t q = p + 1 + count;
        unsigned len = d[q];
        if (q + 1 + len > n) break;
        bool printable = true;
        for (unsigned i = 0; i < len; i++) printable = printable && d[q + 1 + i] >= 32 && d[q + 1 + i] < 127;
        if (!printable) break;
        r.name.assign(reinterpret_cast<const char*>(d + q + 1), len);
        for (uint8_t f : r.folders) folders = f + 1u > folders ? f + 1u : folders;
        raw.push_back(std::move(r));
        k = q + 1 + len;
    }
    if (raw.size() < 10) {
        error = "no file directory in the HMI image";
        return false;
    }
    std::vector<std::string> names;
    while (names.size() < folders) {
        const void* z = k < n ? std::memchr(d + k, 0, n - k) : nullptr;
        if (!z) {
            error = "the HMI image's folder names are cut short";
            return false;
        }
        size_t e = static_cast<const uint8_t*>(z) - d;
        names.emplace_back(reinterpret_cast<const char*>(d + k), e - k);
        k = e + 1;
    }
    uint64_t pos = k;
    for (const Raw& r : raw) {
        Entry e;
        for (uint8_t f : r.folders) {
            if (names[f].find("..") != std::string::npos || names[f].find_first_of("/\\:") != std::string::npos) {
                error = "the HMI image names a folder outside its tree";
                return false;
            }
            e.path += names[f] + "/";
        }
        if (r.name.find("..") != std::string::npos || r.name.find_first_of("/\\:") != std::string::npos) {
            error = "the HMI image names a file outside its tree";
            return false;
        }
        e.path += r.name;
        e.offset = pos;
        e.size = r.size;
        pos += r.size;
        if (pos > n) {
            error = "the HMI image is cut short";
            return false;
        }
        out.push_back(std::move(e));
    }
    return true;
}

}  // namespace frg
