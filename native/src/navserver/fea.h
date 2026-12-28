// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// eeuz.fea (FEATURE_COMPRESSED): the background map -- seas, lakes, rivers, forests,
// parks, built-up areas, islands, airports, borders, railways. Per detail layer a grid
// of parcels (zlib unless stored plain); a parcel holds features as int16 delta chains
// relative to its centre. All numbers big-endian.
#pragma once
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "disc.h"
#include "route.h"

namespace nav {

struct FeaLayer {
    int32_t min_lon, min_lat, max_lon, max_lat, parcel_w, parcel_h, cnt_x, cnt_y, norm_x, norm_y;
    std::vector<int32_t> scales;   // the map scales it is drawn at (x100 = 1:n)
    uint32_t dir_offset;
};

struct Feature {
    uint8_t category = 0, type = 0, style = 0, scale_flags = 0;
    std::vector<Pt> pts;                         // degrees
    std::vector<std::pair<size_t, size_t>> parts;   // [begin, end) of each ring / polyline
    std::vector<uint8_t> attr;                   // the raw attribute bytes
    std::string name;                            // the first name (road numbers: the number)
};

enum { kFeaLine = 1, kFeaPoly = 2, kFeaPoint = 4, kFeaRoad = 8, kFeaLabel = 16 };

class FeaFile {
public:
    bool open(Disc& disc);
    const std::vector<FeaLayer>& layers() const { return layers_; }
    // The layer drawn at scale 1:denominator and the bit of that scale in features'
    // scale flags; false if no layer lists it.
    bool layer_for_scale(int64_t denominator, int& layer, int& bit) const;
    // Inclusive cell range of a degree box in a layer; false if it misses the grid.
    bool cells(int layer, double lon0, double lat0, double lon1, double lat1, int& ix0, int& iy0, int& ix1, int& iy1) const;
    std::vector<Feature> parcel(int layer, int ix, int iy) const;

private:
    Bytes file_;
    std::vector<FeaLayer> layers_;
};

}  // namespace nav
