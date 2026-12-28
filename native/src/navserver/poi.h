// Points of interest from the disc's EDB/POI/POI.DB3 (SQLite, read in place in the
// ISO): every POI's position (Coordinate: a 64-bit Morton code) and partition (its
// category), each partition's zoom limit (MapZoomLevel, metres) and icon (the PNG of
// image set 1, "2D.34.39.PNG.Day", with its hotspot).
#pragma once
#include <atomic>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "disc.h"

namespace nav {

struct PoiIcon {
    std::vector<uint8_t> png;
    int w = 0, h = 0, hotspot_x = 0, hotspot_y = 0;
};

class PoiData {
public:
    // Reads it all (seconds: run on a worker thread); false without POI.DB3.
    bool load(Disc& disc, std::string& error);
    bool ready() const { return ready_; }
    // POIs of the given partitions inside a degree box whose zoom limit is at least
    // span_m: indices into lon / lat / partition.
    std::vector<int64_t> in_box(double lon0, double lon1, double lat0, double lat1, double span_m,
                                const std::vector<int64_t>& partitions) const;
    const std::vector<double>& lon() const { return lon_; }
    const std::vector<double>& lat() const { return lat_; }
    const std::vector<int64_t>& partition() const { return partition_; }
    const PoiIcon* icon(int64_t partition) const;

private:
    std::atomic<bool> ready_{false};
    std::vector<double> lon_, lat_;
    std::vector<int64_t> partition_;
    std::map<int64_t, int64_t> zoom_m_;          // partition -> MapZoomLevel
    std::map<int64_t, PoiIcon> icons_;
    // grid index: cell (kCell degrees) -> POI indices
    std::map<std::pair<int, int>, std::vector<int64_t>> grid_;
};

}  // namespace nav
