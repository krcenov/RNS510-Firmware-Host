// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "poi.h"

#include <algorithm>
#include <cmath>

#include "rns510core.h"

namespace nav {

namespace {
constexpr double kCell = 0.05;   // grid cell, degrees

std::pair<int, int> cell(double lon, double lat) {
    return {static_cast<int>(std::floor(lon / kCell)), static_cast<int>(std::floor(lat / kCell))};
}
}  // namespace

bool PoiData::load(Disc& disc, std::string& error) {
    std::string path;
    uint64_t offset = 0;
    Bytes f = disc.file("EDB/POI/POI.DB3");
    if (!f || !disc.locate("EDB/POI/POI.DB3", path, offset)) {
        error = "no EDB/POI/POI.DB3 on the disc";
        return false;
    }
    rc_db* db = rc_db_open(path.c_str(), static_cast<int64_t>(offset), static_cast<int64_t>(f.size));
    if (!db || !rc_db_ok(db)) {
        error = std::string("POI.DB3: ") + (db ? rc_db_error(db) : "cannot open");
        if (db) rc_db_close(db);
        return false;
    }
    // every POI: id, position and partition (in Poi_ID order)
    rc_cols* c = rc_db_columns(db,
                               "SELECT Poi_ID, ifnull(Coordinate, 0), ifnull(PoiPartition_ID, -1) FROM Poi_BaseAttributes ORDER BY Poi_ID",
                               "iii");
    if (c) {
        int64_t n = rc_cols_nrows(c);
        const int64_t* ids = rc_cols_ints(c, 0);
        const int64_t* coord = rc_cols_ints(c, 1);
        const int64_t* part = rc_cols_ints(c, 2);
        id_.assign(ids, ids + n);
        lon_.resize(static_cast<size_t>(n));
        lat_.resize(static_cast<size_t>(n));
        rc_morton_decode(coord, n, lon_.data(), lat_.data());
        partition_.assign(part, part + n);
        rc_cols_free(c);
    }
    // partitions: zoom limit
    if (rc_rows* r = rc_db_query(db, "SELECT PoiPartition_ID, ifnull(MapZoomLevel, 0) FROM PoiPartition_BaseAttributes", nullptr, 0)) {
        int64_t rows, cols;
        rc_rows_shape(r, &rows, &cols);
        const int64_t* ints = rc_rows_ints(r);
        for (int64_t i = 0; i < rows; ++i) zoom_m_[ints[i * cols]] = ints[i * cols + 1];
        rc_rows_free(r);
    }
    // icons: image set 1 (2D, day)
    if (rc_rows* r = rc_db_query(db,
                                 "SELECT p.PoiPartition_ID, b.W, b.H, b.HotSpotX, b.HotSpotY, b.ImageData "
                                 "FROM PoiPartition_BaseAttributes p "
                                 "JOIN Image_ImageBlob_Relation rel ON rel.Image_ID = p.Icon_ID AND rel.ImageSet_ID = 1 "
                                 "JOIN ImageBlob_BaseAttributes b ON b.ImageBlob_ID = rel.ImageBlob_ID",
                                 nullptr, 0)) {
        int64_t rows, cols;
        rc_rows_shape(r, &rows, &cols);
        const int64_t* ints = rc_rows_ints(r);
        const int64_t* off = rc_rows_offsets(r);
        const char* data = rc_rows_data(r);
        for (int64_t i = 0; i < rows; ++i) {
            PoiIcon ic;
            ic.w = static_cast<int>(ints[i * cols + 1]);
            ic.h = static_cast<int>(ints[i * cols + 2]);
            ic.hotspot_x = static_cast<int>(ints[i * cols + 3]);
            ic.hotspot_y = static_cast<int>(ints[i * cols + 4]);
            int64_t k = i * cols + 5;
            ic.png.assign(data + off[k], data + off[k + 1]);
            icons_[ints[i * cols]] = std::move(ic);
        }
        rc_rows_free(r);
    }
    rc_db_close(db);
    for (size_t i = 0; i < lon_.size(); ++i)
        if (lon_[i] != 0 || lat_[i] != 0) grid_[cell(lon_[i], lat_[i])].push_back(static_cast<int64_t>(i));
    ready_ = true;
    return true;
}

std::vector<int64_t> PoiData::in_box(double lon0, double lon1, double lat0, double lat1, double span_m,
                                     const std::vector<int64_t>& partitions) const {
    std::vector<int64_t> out;
    if (!ready_ || partitions.empty()) return out;
    auto a = cell(lon0, lat0), b = cell(lon1, lat1);
    if (static_cast<int64_t>(b.first - a.first + 1) * (b.second - a.second + 1) > 40000) return out;
    for (int cx = a.first; cx <= b.first; ++cx)
        for (int cy = a.second; cy <= b.second; ++cy) {
            auto it = grid_.find({cx, cy});
            if (it == grid_.end()) continue;
            for (int64_t i : it->second) {
                size_t s = static_cast<size_t>(i);
                if (lon_[s] < lon0 || lon_[s] > lon1 || lat_[s] < lat0 || lat_[s] > lat1) continue;
                if (!std::binary_search(partitions.begin(), partitions.end(), partition_[s])) continue;
                auto z = zoom_m_.find(partition_[s]);
                if (z != zoom_m_.end() && z->second > 0 && z->second < span_m) continue;
                out.push_back(i);
            }
        }
    return out;
}

int64_t PoiData::index_of(int64_t poi_id) const {
    if (!ready_) return -1;
    auto it = std::lower_bound(id_.begin(), id_.end(), poi_id);
    return it != id_.end() && *it == poi_id ? static_cast<int64_t>(it - id_.begin()) : -1;
}

std::vector<std::pair<double, int64_t>> PoiData::around(double lat, double lon, double radius_m,
                                                        const std::vector<int64_t>& partitions) const {
    std::vector<std::pair<double, int64_t>> out;
    if (!ready_ || partitions.empty()) return out;
    constexpr double kMetresPerDegree = 111320.0;
    double coslat = std::max(0.01, std::cos(lat * 3.14159265358979 / 180));
    double dlat = radius_m / kMetresPerDegree, dlon = dlat / coslat;
    auto a = cell(lon - dlon, lat - dlat), b = cell(lon + dlon, lat + dlat);
    for (auto it = grid_.lower_bound({a.first, a.second}); it != grid_.end() && it->first.first <= b.first; ++it) {
        if (it->first.second < a.second || it->first.second > b.second) continue;
        for (int64_t i : it->second) {
            size_t s = static_cast<size_t>(i);
            if (!std::binary_search(partitions.begin(), partitions.end(), partition_[s])) continue;
            double x = (lon_[s] - lon) * coslat, y = lat_[s] - lat;
            double d = std::sqrt(x * x + y * y) * kMetresPerDegree;
            if (d <= radius_m) out.push_back({d, i});
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

const PoiIcon* PoiData::icon(int64_t partition) const {
    auto it = icons_.find(partition);
    return it == icons_.end() ? nullptr : &it->second;
}

}  // namespace nav
