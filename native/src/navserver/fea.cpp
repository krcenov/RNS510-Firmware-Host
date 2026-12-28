// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "fea.h"

#include <cmath>
#include <algorithm>
#include <cstring>

#include "rns510core.h"

namespace nav {

namespace {
constexpr double kUnit = 1e-5;   // map units: 1/100000 degree

uint32_t be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
int16_t be16(const uint8_t* p) { return static_cast<int16_t>((p[0] << 8) | p[1]); }
}  // namespace

bool FeaFile::open(Disc& disc) {
    file_ = disc.file("db/eeuz.fea");
    if (!file_ || file_.size < 0x400 || std::memcmp(file_.data, "(*$SIEMENS&^)", 13) != 0) return false;
    const uint8_t* h = file_.data;
    uint32_t count = be32(h + 0x58);
    for (uint32_t i = 0; i < count && i < 16; ++i) {
        const uint8_t* r = h + 0x64 + 84 * i;
        int32_t v[21];
        for (int k = 0; k < 21; ++k) v[k] = static_cast<int32_t>(be32(r + 4 * k));
        FeaLayer L{v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9], {}, static_cast<uint32_t>(v[20])};
        for (int k = 0; k < v[11] && k < 8; ++k) L.scales.push_back(v[12 + k]);
        layers_.push_back(L);
    }
    return !layers_.empty();
}

bool FeaFile::layer_for_scale(int64_t denominator, int& layer, int& bit) const {
    for (size_t li = 0; li < layers_.size(); ++li)
        for (size_t k = 0; k < layers_[li].scales.size(); ++k)
            if (static_cast<int64_t>(layers_[li].scales[k]) * 100 == denominator) {
                layer = static_cast<int>(li);
                bit = static_cast<int>(k);
                return true;
            }
    return false;
}

bool FeaFile::cells(int li, double lon0, double lat0, double lon1, double lat1, int& ix0, int& iy0, int& ix1, int& iy1) const {
    const FeaLayer& L = layers_[static_cast<size_t>(li)];
    ix0 = static_cast<int>(std::floor((lon0 / kUnit - L.min_lon) / L.parcel_w));
    ix1 = static_cast<int>(std::floor((lon1 / kUnit - L.min_lon) / L.parcel_w));
    iy0 = static_cast<int>(std::floor((lat0 / kUnit - L.min_lat) / L.parcel_h));
    iy1 = static_cast<int>(std::floor((lat1 / kUnit - L.min_lat) / L.parcel_h));
    ix0 = std::max(ix0, 0);
    iy0 = std::max(iy0, 0);
    ix1 = std::min(ix1, L.cnt_x - 1);
    iy1 = std::min(iy1, L.cnt_y - 1);
    return ix0 <= ix1 && iy0 <= iy1;
}

std::vector<Feature> FeaFile::parcel(int li, int ix, int iy) const {
    std::vector<Feature> out;
    const FeaLayer& L = layers_[static_cast<size_t>(li)];
    const uint8_t* d = file_.data + L.dir_offset + 12ull * (static_cast<uint64_t>(iy) * L.cnt_x + ix);
    uint32_t off = be32(d), cnt = be32(d + 4), zip = be32(d + 8);
    if (!zip || static_cast<uint64_t>(off) + zip > file_.size) return out;
    std::vector<uint8_t> plain;
    const uint8_t* b = file_.data + off;
    size_t n = zip;
    if (zip != cnt) {   // zlib; stored plain when both sizes match
        plain.resize(cnt);
        if (rc_inflate(b, zip, plain.data(), cnt) != static_cast<int64_t>(cnt)) return out;
        b = plain.data();
        n = cnt;
    }
    const double cx = L.min_lon + ix * static_cast<double>(L.parcel_w) + L.parcel_w / 2.0;
    const double cy = L.min_lat + iy * static_cast<double>(L.parcel_h) + L.parcel_h / 2.0;
    const double sx = static_cast<double>(L.parcel_w) / L.norm_x, sy = static_cast<double>(L.parcel_h) / L.norm_y;
    if (n < 4) return out;
    uint32_t count = be32(b);
    size_t p = 4;
    for (uint32_t k = 0; k < count && p + 12 <= n; ++k) {
        Feature f;
        f.category = b[p];
        f.type = b[p + 1];
        f.style = b[p + 2];
        f.scale_flags = b[p + 3];
        uint8_t len_att = b[p + 4];
        uint16_t len_names = static_cast<uint16_t>((b[p + 6] << 8) | b[p + 7]);
        uint32_t n_pts = be32(b + p + 8);
        f.attr.assign(b + p + 12, b + p + 12 + std::min<size_t>(len_att, n - (p + 12)));
        // names: [u8 language][u8 length][UTF-8 text] ...; the first one
        if (len_names >= 2 && p + 12 + len_att + len_names <= n) {
            const uint8_t* nm = b + p + 12 + len_att;
            size_t len = std::min<size_t>(nm[1], len_names - 2);
            f.name.assign(reinterpret_cast<const char*>(nm + 2), len);
        }
        p += 12 + len_att + len_names;
        if (p + 4ull * n_pts > n) return {};
        // the delta chain: the first point absolute; wrapping int16 sums (as the unit's
        // accumulators); a (0, 0) delta after the first ends a piece
        int16_t ax = 0, ay = 0;
        size_t start = 0;
        for (uint32_t i = 0; i < n_pts; ++i) {
            int16_t dx = be16(b + p + 4 * i), dy = be16(b + p + 4 * i + 2);
            if (i > 0 && dx == 0 && dy == 0) {
                if (f.pts.size() > start) f.parts.push_back({start, f.pts.size()});
                start = f.pts.size();
                continue;
            }
            ax = static_cast<int16_t>(ax + dx);
            ay = static_cast<int16_t>(ay + dy);
            f.pts.push_back({(cx + ax * sx) * kUnit, (cy + ay * sy) * kUnit});
        }
        if (f.pts.size() > start) f.parts.push_back({start, f.pts.size()});
        p += 4ull * n_pts;
        out.push_back(std::move(f));
    }
    return out;
}

}  // namespace nav
