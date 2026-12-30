// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "disc.h"

#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>

#include <filesystem>
#include <tuple>
#include <system_error>
namespace nav {

class Mapping {
public:
    bool open(const std::string& path) {
        path_ = path;
        int n = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &w[0], n);
        file_ = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(file_, &sz) || sz.QuadPart == 0) return false;
        size_ = static_cast<size_t>(sz.QuadPart);
        map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map_) return false;
        data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
        return data_ != nullptr;
    }
    ~Mapping() {
        if (data_) UnmapViewOfFile(data_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    const std::string& path() const { return path_; }

private:
    std::string path_;
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE map_ = nullptr;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

namespace {
constexpr uint64_t kSector = 2048;

std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

uint32_t le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
}  // namespace

Disc::Disc() = default;
Disc::~Disc() = default;

bool Disc::open(const std::string& path, std::string& error, const char* marker) {
    path_ = path;
    int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    std::wstring wpath(static_cast<size_t>(wn), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wn);
    DWORD attr = GetFileAttributesW(wpath.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        error = "no disc at " + path;
        return false;
    }
    iso_ = !(attr & FILE_ATTRIBUTE_DIRECTORY);
    if (iso_) {
        image_.reset(new Mapping);
        bool ok = image_->open(path);
        // a plain ISO, or a Nero image (.nrg) with the ISO data at 0 or after a 300 KB lead-in
        base_ = UINT64_MAX;
        for (uint64_t b : {uint64_t(0), uint64_t(307200)})
            if (ok && base_ == UINT64_MAX && image_->size() >= b + 17 * kSector &&
                std::memcmp(image_->data() + b + 16 * kSector + 1, "CD001", 5) == 0)
                base_ = b;
        if (base_ == UINT64_MAX) {
            error = "not an ISO 9660 image: " + path;
            return false;
        }
    }
    if (marker && !file(marker)) {
        error = std::string("no ") + marker + " on the disc at " + path;
        return false;
    }
    return true;
}

// The extent of `disc_path` in the ISO: walk the directory records from the
// primary volume descriptor's root (names compared upper-case, ";1" dropped).
bool Disc::iso_lookup(const std::string& disc_path, uint64_t& offset, uint64_t& size) const {
    const uint8_t* img = image_->data() + base_;
    const uint64_t img_size = image_->size() - base_;
    const uint8_t* root = img + 16 * kSector + 156;
    uint64_t dir = le32(root + 2) * kSector, dir_size = le32(root + 10);
    std::string rest = disc_path;
    while (!rest.empty()) {
        size_t slash = rest.find('/');
        std::string part = upper(rest.substr(0, slash));
        rest = slash == std::string::npos ? std::string() : rest.substr(slash + 1);
        bool found = false;
        for (uint64_t k = 0; k < dir_size && dir + k < img_size;) {
            const uint8_t* rec = img + dir + k;
            uint8_t len = rec[0];
            if (len == 0) {   // records do not cross sectors: next sector
                k = (k / kSector + 1) * kSector;
                continue;
            }
            std::string name(reinterpret_cast<const char*>(rec + 33), rec[32]);
            size_t semi = name.find(';');
            if (semi != std::string::npos) name.resize(semi);
            if (!name.empty() && name.back() == '.') name.pop_back();
            if (upper(name) == part) {
                dir = le32(rec + 2) * kSector;
                dir_size = le32(rec + 10);
                found = true;
                break;
            }
            k += len;
        }
        if (!found) return false;
    }
    offset = dir;
    size = dir_size;
    return offset + size <= img_size;
}

bool Disc::locate(const std::string& disc_path, std::string& file_path, uint64_t& offset) {
    Bytes b = file(disc_path);
    if (!b) return false;
    if (iso_) {
        file_path = path_;
        offset = static_cast<uint64_t>(b.data - image_->data());
        return true;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    std::string key = upper(disc_path);
    auto it = files_.find(key);
    if (it == files_.end() || !it->second) return false;
    file_path = it->second->path();
    offset = 0;
    return true;
}

// Every file on the disc. ISO: walk the directory tree from the root. Folder: recurse it.
std::vector<Disc::Entry> Disc::list() {
    std::vector<Entry> out;
    if (iso_) {
        const uint8_t* img = image_->data() + base_;
        const uint64_t img_size = image_->size() - base_;
        const uint8_t* root = img + 16 * kSector + 156;
        // a stack of (dir offset, dir size, path prefix)
        std::vector<std::tuple<uint64_t, uint64_t, std::string>> stack;
        stack.push_back({le32(root + 2) * kSector, le32(root + 10), std::string()});
        while (!stack.empty()) {
            auto [dir, dir_size, prefix] = stack.back();
            stack.pop_back();
            for (uint64_t k = 0; k < dir_size && dir + k < img_size;) {
                const uint8_t* rec = img + dir + k;
                uint8_t len = rec[0];
                if (len == 0) {
                    k = (k / kSector + 1) * kSector;
                    continue;
                }
                uint8_t flags = rec[25];
                std::string name(reinterpret_cast<const char*>(rec + 33), rec[32]);
                k += len;
                if (name.size() == 1 && (name[0] == 0 || name[0] == 1)) continue;   // . and ..
                size_t semi = name.find(';');
                if (semi != std::string::npos) name.resize(semi);
                if (!name.empty() && name.back() == '.') name.pop_back();
                std::string full = prefix.empty() ? name : prefix + "/" + name;
                uint64_t ext = le32(rec + 2) * kSector, sz = le32(rec + 10);
                if (flags & 0x02) stack.push_back({ext, sz, full});   // a directory
                else out.push_back({full, sz});
            }
        }
        return out;
    }
    std::error_code ec;
    std::filesystem::path base = std::filesystem::u8path(path_);
    for (auto& e : std::filesystem::recursive_directory_iterator(base, ec)) {
        if (ec || !e.is_regular_file()) continue;
        std::string rel = std::filesystem::relative(e.path(), base, ec).generic_u8string();
        if (!rel.empty()) out.push_back({rel, static_cast<uint64_t>(e.file_size(ec))});
    }
    return out;
}

Bytes Disc::file(const std::string& disc_path) {
    std::lock_guard<std::mutex> lock(mutex_);
    Bytes b;
    if (iso_) {
        uint64_t off, size;
        if (iso_lookup(disc_path, off, size)) {
            b.data = image_->data() + base_ + off;
            b.size = static_cast<size_t>(size);
        }
        return b;
    }
    std::string key = upper(disc_path);
    auto it = files_.find(key);
    if (it == files_.end()) {
        std::unique_ptr<Mapping> m(new Mapping);
        // the folder's names may be lower- or upper-case: try both spellings
        std::string lower = disc_path;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
        if (!m->open(path_ + "/" + disc_path) && !(m.reset(new Mapping), m->open(path_ + "/" + lower)) &&
            !(m.reset(new Mapping), m->open(path_ + "/" + key)))
            m.reset();
        it = files_.emplace(key, std::move(m)).first;
    }
    if (it->second) {
        b.data = it->second->data();
        b.size = it->second->size();
    }
    return b;
}

}  // namespace nav
