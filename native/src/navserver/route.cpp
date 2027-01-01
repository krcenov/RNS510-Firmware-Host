// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "route.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <set>

#include "rns510core.h"

namespace nav {

namespace {
const char* kLayerFiles[kLayers] = {"db/eeuz.mp0", "db/eeuz.mg1", "db/eeuz.mg2", "db/eeuz.mg3", "db/eeuz.mg4"};
// How far (km) from the start or the destination each layer's roads are searched.
const double kLayerRadiusKm[kLayers] = {2.5, 10.0, 30.0, 90.0, std::numeric_limits<double>::infinity()};
// Travel speed by eeu.si road class (km/h) where a segment has no stored speed
// limit (the viewer's figures: the disc stores no speed table).
const int kClassSpeed[12] = {120, 100, 70, 40, 40, 60, 50, 30, 20, 15, 0, 30};
constexpr int kRamp = 5, kWalkway = 10;
constexpr double kSnapMaxM = 400.0, kMergeM = 40.0, kBlockPenalty = 25.0;
constexpr size_t kMaxTiles = 1500;
constexpr double kPi = 3.14159265358979323846;

bool motorway(int c) { return c == 0 || c == 1; }
bool ferry(int c) { return c == 9 || c == 11; }

uint32_t u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
uint16_t u16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | (p[1] << 8)); }

Key key_of(Pt p) { return {std::llround(p.lon * 1e5), std::llround(p.lat * 1e5)}; }

double norm180(double a) { return std::fmod(std::fmod(a + 180.0, 360.0) + 360.0, 360.0) - 180.0; }

double polyline_m(const std::vector<Pt>& pts) {
    double s = 0;
    for (size_t k = 1; k < pts.size(); ++k) s += dist_m(pts[k - 1], pts[k]);
    return s;
}

// The part of a polyline between d0 and d1 metres from its start.
std::vector<Pt> cut(const std::vector<Pt>& pts, double d0, double d1) {
    std::vector<Pt> out;
    double acc = 0;
    for (size_t k = 1; k < pts.size(); ++k) {
        const Pt &a = pts[k - 1], &b = pts[k];
        double L = dist_m(a, b), lo = acc, hi = acc + L;
        if (hi >= d0 && lo <= d1 && L > 0) {
            double f0 = std::max(0.0, (d0 - lo) / L), f1 = std::min(1.0, (d1 - lo) / L);
            if (out.empty()) out.push_back({a.lon + (b.lon - a.lon) * f0, a.lat + (b.lat - a.lat) * f0});
            out.push_back({a.lon + (b.lon - a.lon) * f1, a.lat + (b.lat - a.lat) * f1});
        }
        acc = hi;
    }
    if (out.empty() && !pts.empty()) out = {pts[0], pts[0]};
    return out;
}

std::string roundabout_pictogram(double angle) {
    double a = std::fabs(angle);
    std::string side = angle > 0 ? "r" : "l";
    if (a < 25) return "Roundabout-RHD-000";
    if (a < 70) return "Roundabout-RHD-045_" + side;
    if (a < 120) return "Roundabout-RHD-090_" + side;
    if (a < 160) return "Roundabout-RHD-135_" + side;
    return "Roundabout-RHD-180";
}

// The firmware pictogram for a turn of `angle` degrees (+ right) at a junction
// with `deg` roads; empty for no instruction.
std::string turn_pictogram(double angle, int deg, int klass_in, int klass_out) {
    double a = std::fabs(angle);
    std::string side = angle > 0 ? "r" : "l";
    if (klass_out == kRamp && motorway(klass_in)) return angle >= 0 ? "Exit_R" : "Exit_L";
    if (a < 25) return "";
    if (deg <= 2 && a < 70) return "";   // the road just bends
    if (a < 65) return "Turn-045_" + side;
    if (a < 120) return "Turn-090_" + side;
    if (a < 165) return "Turn-135_" + side;
    return angle > 0 ? "U-Turn-Right" : "U-Turn-Left";
}

// Roundabouts: runs of short one-way steps turning left by at least 150 degrees in
// all (or 100 over three or more ring steps); right-hand traffic.
std::vector<std::pair<size_t, size_t>> find_roundabouts(const std::vector<Step>& steps) {
    auto ring = [](const Step& s) { return s.oneway && s.length <= 120.0 && s.klass != kRamp; };
    std::vector<std::pair<size_t, size_t>> out;
    size_t i = 0, n = steps.size();
    while (i < n) {
        if (!ring(steps[i])) { ++i; continue; }
        size_t j = i, best = SIZE_MAX;
        double total = 0, length = 0;
        while (j < n && ring(steps[j]) && length <= 500.0) {
            total += steps[j].turn;
            if (j > i) {
                const auto &a = steps[j - 1].points, &b = steps[j].points;
                if (a.size() >= 2 && b.size() >= 2)
                    total += norm180(bearing(b[0], b[1]) - bearing(a[a.size() - 2], a.back()));
            }
            length += steps[j].length;
            if (total <= -150.0 || (total <= -100.0 && j - i >= 2)) best = j;
            ++j;
        }
        if (best != SIZE_MAX && best > i) {
            out.push_back({i, best});
            i = best + 1;
        } else {
            ++i;
        }
    }
    return out;
}
}  // namespace

double dist_m(Pt a, Pt b) {
    double k = std::cos((a.lat + b.lat) / 2.0 * kPi / 180.0);
    return std::hypot((b.lon - a.lon) * k, b.lat - a.lat) * 111320.0;
}

double bearing(Pt a, Pt b) {
    double k = std::cos((a.lat + b.lat) / 2.0 * kPi / 180.0);
    double d = std::atan2((b.lon - a.lon) * k, b.lat - a.lat) * 180.0 / kPi;
    return std::fmod(d + 360.0, 360.0);
}

std::vector<Pt> Tile::points(int64_t i, bool forward) const {
    std::vector<Pt> p;
    if (i + 1 < static_cast<int64_t>(starts.size()))
        p.assign(xy.begin() + starts[static_cast<size_t>(i)], xy.begin() + starts[static_cast<size_t>(i) + 1]);
    if (p.size() < 2) p = {{a[static_cast<size_t>(i)].first / 1e5, a[static_cast<size_t>(i)].second / 1e5},
                           {b[static_cast<size_t>(i)].first / 1e5, b[static_cast<size_t>(i)].second / 1e5}};
    if (!forward) std::reverse(p.begin(), p.end());
    return p;
}

// --- the network -------------------------------------------------------------------------------

RoadNet::~RoadNet() {
    if (router_) rc_router_free(router_);
    if (rt_) rc_rtiles_free(rt_);
}

bool RoadNet::open(Disc& disc, AddressData& addr, std::string& error) {
    addr_ = &addr;
    Bytes si = disc.file("db/eeu.si");
    if (!si) { error = "the disc lacks db/eeu.si"; return false; }
    const int64_t n = (static_cast<int64_t>(si.size) - 94) / 8;
    std::vector<uint8_t> l2r(static_cast<size_t>(n)), r2l(static_cast<size_t>(n)), toll(static_cast<size_t>(n));
    std::vector<int32_t> klass(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) {
        const uint8_t* r = si.data + 94 + i * 8;
        klass[static_cast<size_t>(i)] = rank_as_class ? r[0] & 7 : (r[0] >> 3) & 15;
        l2r[static_cast<size_t>(i)] = r[1] & 1;          // driveable_lower: left node -> right node
        r2l[static_cast<size_t>(i)] = (r[1] >> 1) & 1;   // drivable_upper: right node -> left node
        // "toll roads" (the unit's only toll option): a toll to pay on them, not vignette roads
        toll[static_cast<size_t>(i)] = (r[1] >> 3) & 1;
    }
    rt_ = rc_rtiles_new(n, l2r.data(), r2l.data(), klass.data(), toll.data());
    for (int k = 0; k < kLayers; ++k) {
        layers_[k].file = disc.file(kLayerFiles[k]);
        if (!layers_[k].file || !disc.locate(kLayerFiles[k], layers_[k].path, layers_[k].base)) {
            error = std::string("the disc lacks ") + kLayerFiles[k];
            return false;
        }
        if (!open_layer(k, kLayerFiles[k], error)) return false;
    }
    router_ = rc_router_new();
    rc_router_set_rtiles(router_, rt_);
    return true;
}

// A layer's tile directory (offset u32, decompressed / compressed length u16 per tile,
// the tiles stored back to back right after it) and its tiles' boxes from the k-d tree.
bool RoadNet::open_layer(int k, const std::string& name, std::string& error) {
    Layer& L = layers_[k];
    const uint8_t* d = L.file.data;
    const size_t size = L.file.size;
    int64_t table = -1;
    for (size_t p = 80; p + 48 < size && p < (64u << 20); ++p) {
        uint32_t off = u32(d + p);
        if (off <= p || (off - p) % 8 || off >= size || d[off] != 0x78) continue;
        bool chained = true;   // the first tiles follow each other
        for (int e = 0; e < 4 && chained; ++e)
            chained = u32(d + p + 8 * (e + 1)) == u32(d + p + 8 * e) + u16(d + p + 8 * e + 6);
        if (chained) { table = static_cast<int64_t>(p); break; }
    }
    if (table < 0) { error = name + ": no tile directory"; return false; }
    const int64_t n = (static_cast<int64_t>(u32(d + table)) - table) / 8;
    L.off.resize(static_cast<size_t>(n));
    L.declen.resize(static_cast<size_t>(n));
    L.complen.resize(static_cast<size_t>(n));
    for (int64_t i = 0; i < n; ++i) {
        const uint8_t* e = d + table + 8 * i;
        L.off[static_cast<size_t>(i)] = u32(e);
        L.declen[static_cast<size_t>(i)] = u16(e + 4);
        L.complen[static_cast<size_t>(i)] = u16(e + 6);
    }
    // the map header (box, tile count, k-d node count) near the start, then the nodes
    // at 94 on every disc seen (after the 94-byte file header); else the first place whose tile
    // count matches (a chance match can come earlier: a Croatia build's mg2 matched at 91)
    int64_t head = -1;
    if (size > 94 + 28 && u32(d + 94 + 18) == static_cast<uint32_t>(n)) head = 94;
    for (int64_t i = 0; head < 0 && i < 400 - 28; ++i)
        if (u32(d + 80 + i + 18) == static_cast<uint32_t>(n)) { head = 80 + i; break; }
    if (head < 0) { error = name + ": no k-d tree"; return false; }
    int32_t x0 = static_cast<int32_t>(u32(d + head)), y0 = static_cast<int32_t>(u32(d + head + 4));
    int32_t x1 = static_cast<int32_t>(u32(d + head + 8)), y1 = static_cast<int32_t>(u32(d + head + 12));
    int64_t kd = u32(d + head + 22);
    std::vector<double> lo_x(static_cast<size_t>(n)), hi_x(static_cast<size_t>(n)), lo_y(static_cast<size_t>(n)), hi_y(static_cast<size_t>(n));
    rc_kd_tile_boxes(d + head + 32, kd, x0, y0, x1, y1, n, lo_x.data(), hi_x.data(), lo_y.data(), hi_y.data());
    for (int64_t i = 0; i < n; ++i) {
        if (std::isnan(lo_x[static_cast<size_t>(i)])) continue;
        L.ids.push_back(i);
        L.lon_min.push_back(lo_x[static_cast<size_t>(i)]);
        L.lon_max.push_back(hi_x[static_cast<size_t>(i)]);
        L.lat_min.push_back(lo_y[static_cast<size_t>(i)]);
        L.lat_max.push_back(hi_y[static_cast<size_t>(i)]);
    }
    rc_rtiles_set_boxes(rt_, k, static_cast<int64_t>(L.ids.size()), L.ids.data(), L.lon_min.data(), L.lon_max.data(),
                        L.lat_min.data(), L.lat_max.data());
    rc_rtiles_set_source(rt_, k, L.path.c_str(), static_cast<int64_t>(L.base), n, L.off.data(), L.declen.data(), L.complen.data());
    return true;
}

TileP RoadNet::tile(int layer, int64_t id) {
    auto c = cache_.find({layer, id});
    if (c != cache_.end()) {
        lru_.splice(lru_.begin(), lru_, c->second);
        return *c->second;
    }
    TileP t = decode(layer, id);
    lru_.push_front(t);
    cache_[{layer, id}] = lru_.begin();
    if (lru_.size() > kMaxTiles) {
        cache_.erase({lru_.back()->layer, lru_.back()->id});
        lru_.pop_back();
    }
    return t;
}

TileP RoadNet::draw_tile(int layer, int64_t id) {
    std::lock_guard<std::mutex> lock(draw_mutex_);
    auto c = draw_cache_.find({layer, id});
    if (c != draw_cache_.end()) {
        draw_lru_.splice(draw_lru_.begin(), draw_lru_, c->second);
        return *c->second;
    }
    TileP t = decode(layer, id);
    draw_lru_.push_front(t);
    draw_cache_[{layer, id}] = draw_lru_.begin();
    if (draw_lru_.size() > kMaxTiles) {
        draw_cache_.erase({draw_lru_.back()->layer, draw_lru_.back()->id});
        draw_lru_.pop_back();
    }
    return t;
}

// One tile read from the disc and decoded: the route graph and the drawing geometry.
std::vector<uint8_t> RoadNet::parcel(int layer, int64_t id) {
    uint8_t* raw = nullptr;
    int64_t len = rc_rtiles_parcel(rt_, layer, id, &raw);
    std::vector<uint8_t> out;
    if (len > 0 && raw) out.assign(raw, raw + len);
    if (raw) rc_rtiles_free_parcel(raw);
    return out;
}

TileP RoadNet::decode(int layer, int64_t id) {
    TileP t = std::make_shared<Tile>();
    t->layer = layer;
    t->id = id;
    uint8_t* raw = nullptr;
    int64_t len = rc_rtiles_parcel(rt_, layer, id, &raw);
    if (len > 0) {
        rc_rgraph* g = rc_rgraph_decode(rt_, layer, raw, len);
        if (g && rc_rgraph_status(g) == 0) {
            int64_t m = 0;
            const double* length = rc_rgraph_length(g, &m);
            t->m = m;
            t->length.assign(length, length + m);
            auto ints = [&](int w) {
                int64_t k = 0;
                const int64_t* p = rc_rgraph_ints(g, w, &k);
                return std::vector<int64_t>(p, p + k);
            };
            auto ax = ints(0), ay = ints(1), bx = ints(2), by = ints(3), l2r = ints(4), r2l = ints(5), kl = ints(6),
                 tl = ints(7);
            t->speed_lr = ints(8);
            t->speed_rl = ints(9);
            for (int64_t i = 0; i < m; ++i) {
                size_t s = static_cast<size_t>(i);
                t->a.push_back({ax[s], ay[s]});
                t->b.push_back({bx[s], by[s]});
                t->l2r.push_back(static_cast<uint8_t>(l2r[s]));
                t->r2l.push_back(static_cast<uint8_t>(r2l[s]));
                t->klass.push_back(static_cast<int32_t>(kl[s]));
                t->toll.push_back(static_cast<uint8_t>(tl[s]));
                t->adj.emplace(t->a.back(), i);
                t->adj.emplace(t->b.back(), i);
            }
        }
        if (g) rc_rgraph_free(g);
        rc_dtile* dt = rc_dtile_decode(raw, len);
        if (dt && rc_dtile_status(dt) == 0) {
            int64_t sizes[23];
            int64_t total = rc_dtile_pack(dt, sizes, nullptr);
            std::vector<int64_t> flat(static_cast<size_t>(std::max<int64_t>(total, 1)));
            rc_dtile_pack(dt, nullptr, flat.data());
            t->starts.assign(flat.begin(), flat.begin() + sizes[0]);   // array 0: starts, 4: road_id
            int64_t at = sizes[0] + sizes[1] + sizes[2] + sizes[3];
            t->road_id.assign(flat.begin() + at, flat.begin() + at + sizes[4]);
            int64_t np = 0;
            const double* xy = rc_dtile_xy(dt, &np);
            for (int64_t k = 0; k + 1 < np; k += 2) t->xy.push_back({xy[k], xy[k + 1]});   // np doubles: lon, lat pairs
            if (static_cast<int64_t>(t->starts.size()) != t->m + 1) {   // not the route graph's segments
                t->starts.clear();
                t->road_id.clear();
            }
        }
        if (dt) rc_dtile_free(dt);
        rc_rtiles_free_parcel(raw);
    }
    return t;
}

std::string RoadNet::road_name(int64_t record) const {
    std::string n = addr_ ? addr_->road_name(record) : std::string();
    return !n.empty() && n[0] == '[' ? std::string() : n;   // "[road id]": no name
}

bool RoadNet::on_road(Pt p, Pt& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    const Options o;
    if (nearest(p, o, kSnapMaxM).tile) { out = p; return true; }
    // Not the road nearest to p: a disc's edge can hold scraps of a neighbour's roads that join
    // nothing. The tiles hold about equal numbers of roads, so the mean of their centres lies in
    // the thick of the network; the road nearest that is on it.
    const Layer& L = layers_[0];
    if (L.ids.empty()) return false;
    Pt m{0, 0};
    for (size_t t = 0; t < L.ids.size(); ++t) {
        m.lon += (L.lon_min[t] + L.lon_max[t]) / 2;
        m.lat += (L.lat_min[t] + L.lat_max[t]) / 2;
    }
    m.lon /= static_cast<double>(L.ids.size());
    m.lat /= static_cast<double>(L.ids.size());
    const double k = std::cos(m.lat * kPi / 180.0);
    size_t best = 0;
    double bd = 1e300;
    Pt c{};
    for (size_t t = 0; t < L.ids.size(); ++t) {   // the tile box nearest that point, and its point nearest it
        Pt q{std::clamp(m.lon, L.lon_min[t], L.lon_max[t]), std::clamp(m.lat, L.lat_min[t], L.lat_max[t])};
        double d = std::hypot((q.lon - m.lon) * k, q.lat - m.lat);
        if (d < bd) { bd = d; best = t; c = q; }
    }
    double diag = dist_m({L.lon_min[best], L.lat_min[best]}, {L.lon_max[best], L.lat_max[best]});
    Snap s = nearest(c, o, diag + kSnapMaxM);
    if (!s.tile) return false;
    out = s.p;
    return true;
}

std::vector<int64_t> RoadNet::tiles_in_box(int layer, double x0, double x1, double y0, double y1) const {
    const Layer& L = layers_[layer];
    std::vector<int64_t> out;
    for (size_t k = 0; k < L.ids.size(); ++k)
        if (L.lon_max[k] >= x0 && L.lon_min[k] <= x1 && L.lat_max[k] >= y0 && L.lat_min[k] <= y1) out.push_back(L.ids[k]);
    return out;
}

bool RoadNet::usable(const Tile& t, int64_t i, const Options& o) const {
    size_t s = static_cast<size_t>(i);
    int c = t.klass[s];
    if (c == kWalkway || !(t.l2r[s] || t.r2l[s])) return false;
    if (o.avoid_motorways && motorway(c)) return false;
    if (o.avoid_ferries && ferry(c)) return false;
    if (o.avoid_tolls && t.toll[s]) return false;
    return true;
}

double RoadNet::speed_kmh(const Tile& t, int64_t i, bool forward) const {
    size_t s = static_cast<size_t>(i);
    int64_t v = forward ? t.speed_lr[s] : t.speed_rl[s];
    if (!v || v >= 250) v = t.klass[s] >= 0 && t.klass[s] < 12 ? kClassSpeed[t.klass[s]] : 30;
    return std::max(5.0, static_cast<double>(v));
}

double RoadNet::cost(double length, double speed, int mode) const {
    if (mode == 1) return length;
    double t = length / (speed / 3.6);
    return mode == 2 ? 0.5 * t + 0.5 * length / (60 / 3.6) : t;
}

// The road nearest p: tile, segment, metres along it to the closest point, that point, distance.
RoadNet::Snap RoadNet::nearest(Pt p, const Options& o, double max_m) {
    Snap best;
    double pad = max_m / 111320.0 * 1.5, k = std::cos(p.lat * kPi / 180.0);
    for (int64_t id : tiles_in_box(0, p.lon - pad / k, p.lon + pad / k, p.lat - pad, p.lat + pad)) {
        TileP t = tile(0, id);
        for (int64_t i = 0; i < t->m; ++i) {
            if (!usable(*t, i, o)) continue;
            std::vector<Pt> pts = t->points(i);
            bool close = false;
            for (const Pt& q : pts)
                if (std::hypot((q.lon - p.lon) * k, q.lat - p.lat) * 111320.0 <= max_m + 200) { close = true; break; }
            if (!close) continue;
            double acc = 0;
            for (size_t s = 1; s < pts.size(); ++s) {
                const Pt &a = pts[s - 1], &b = pts[s];
                double ax = (a.lon - p.lon) * k, ay = a.lat - p.lat, vx = (b.lon - a.lon) * k, vy = b.lat - a.lat;
                double L2 = vx * vx + vy * vy;
                double f = L2 == 0 ? 0.0 : std::max(0.0, std::min(1.0, -(ax * vx + ay * vy) / L2));
                double dd = std::hypot(ax + vx * f, ay + vy * f) * 111320.0, seg = dist_m(a, b);
                if (dd < best.dist) {
                    best.tile = t;
                    best.i = i;
                    best.along = acc + seg * f;
                    best.p = {a.lon + (b.lon - a.lon) * f, a.lat + (b.lat - a.lat) * f};
                    best.dist = dd;
                }
                acc += seg;
            }
        }
    }
    if (best.dist > max_m) best.tile.reset();
    return best;
}

Step RoadNet::make_step(const TileP& t, int64_t i, bool forward, std::vector<Pt> pts, double length) {
    Step s;
    s.tile = t;
    s.i = i;
    s.forward = forward;
    s.points = std::move(pts);
    s.length = length;
    s.time = length / (speed_kmh(*t, i, forward) / 3.6);
    size_t si = static_cast<size_t>(i);
    if (si < t->road_id.size()) {
        s.name = addr_->road_name(t->road_id[si]);
        if (!s.name.empty() && s.name[0] == '[') s.name.clear();   // "[road id]": no name
    }
    s.klass = t->klass[si];
    s.oneway = (t->l2r[si] != 0) != (t->r2l[si] != 0);
    for (size_t k = 2; k < s.points.size(); ++k)
        s.turn += norm180(bearing(s.points[k - 1], s.points[k]) - bearing(s.points[k - 2], s.points[k - 1]));
    return s;
}

void RoadNet::begin(int variant, const Options& o, Key src, Key dst, const double* radii, double limit_m, int64_t max_expanded) {
    double inf[kLayers];
    for (int k = 0; k < kLayers; ++k) inf[k] = std::numeric_limits<double>::infinity();
    rc_router_begin(router_, variant, o.mode, o.avoid_motorways, o.avoid_ferries, o.avoid_tolls, radii ? radii : inf, src.first,
                    src.second, dst.first, dst.second, limit_m, max_expanded, kBlockPenalty,
                    blocked_xy_.empty() ? nullptr : blocked_xy_.data(), static_cast<int64_t>(blocked_xy_.size() / 2), nullptr, 0);
}

bool RoadNet::path_steps(std::vector<Step>& steps) {
    int64_t end[2], expanded = 0;
    int64_t n = rc_router_path(router_, nullptr, 0, end, &expanded);
    std::vector<int64_t> p(static_cast<size_t>(std::max<int64_t>(n, 4)));
    rc_router_path(router_, p.data(), n, end, &expanded);
    for (int64_t k = 0; k + 3 < n; k += 4) {
        TileP t = tile(static_cast<int>(p[static_cast<size_t>(k)]), p[static_cast<size_t>(k) + 1]);
        int64_t i = p[static_cast<size_t>(k) + 2];
        bool fwd = p[static_cast<size_t>(k) + 3] != 0;
        if (i < 0 || i >= t->m) return false;
        steps.push_back(make_step(t, i, fwd, t->points(i, fwd), t->length[static_cast<size_t>(i)]));
    }
    return true;
}

// One leg: snap both ends to roads, then the A* search over the layers within their radii.
bool RoadNet::leg(Pt src, Pt dst, const Options& o, double radius_scale, std::vector<Step>& steps) {
    Snap s = nearest(src, o, kSnapMaxM), g = nearest(dst, o, kSnapMaxM);
    if (!s.tile || !g.tile) return false;
    const Tile &st = *s.tile, &gt = *g.tile;
    size_t si = static_cast<size_t>(s.i), gi = static_cast<size_t>(g.i);
    double L = st.length[si];
    // same segment, the right way along it: no search
    if (s.tile == g.tile && s.i == g.i) {
        bool fwd = g.along >= s.along;
        if ((fwd && st.l2r[si]) || (!fwd && st.r2l[si])) {
            std::vector<Pt> part = cut(st.points(s.i), std::min(s.along, g.along), std::max(s.along, g.along));
            if (!fwd) std::reverse(part.begin(), part.end());
            steps.push_back(make_step(s.tile, s.i, fwd, part, std::fabs(g.along - s.along)));
            return true;
        }
    }
    double radii[kLayers];
    for (int k = 0; k < kLayers; ++k) radii[k] = kLayerRadiusKm[k] * 1000.0 * radius_scale;
    begin(0, o, key_of(s.p), key_of(g.p), radii, std::numeric_limits<double>::infinity(), 400000);
    rc_rtiles_load(rt_, router_, st.layer, st.id, 0);
    if (st.l2r[si]) rc_router_add_start(router_, st.b[si].first, st.b[si].second, cost(L - s.along, speed_kmh(st, s.i, true), o.mode), st.layer, st.id, static_cast<int32_t>(s.i), 1);
    if (st.r2l[si]) rc_router_add_start(router_, st.a[si].first, st.a[si].second, cost(s.along, speed_kmh(st, s.i, false), o.mode), st.layer, st.id, static_cast<int32_t>(s.i), 0);
    // the goal: reached from either end of the destination segment
    double GL = gt.length[gi];
    std::map<Key, std::pair<double, bool>> goal;
    if (gt.l2r[gi]) goal[gt.a[gi]] = {cost(g.along, speed_kmh(gt, g.i, true), o.mode), true};
    if (gt.r2l[gi]) {
        double c = cost(GL - g.along, speed_kmh(gt, g.i, false), o.mode);
        auto it = goal.find(gt.b[gi]);
        if (it == goal.end() || c < it->second.first) goal[gt.b[gi]] = {c, false};
    }
    for (auto& kv : goal) rc_router_add_goal(router_, kv.first.first, kv.first.second, kv.second.first, kv.second.second);
    if (rc_router_run(router_) != 0) return false;
    int64_t end[2], expanded = 0;
    rc_router_path(router_, nullptr, 0, end, &expanded);
    size_t first = steps.size();
    if (!path_steps(steps) || steps.size() == first) return false;
    // the start segment, from the start point
    Step& s0 = steps[first];
    std::vector<Pt> pts = s.tile->points(s.i);
    std::vector<Pt> part = s0.forward ? cut(pts, s.along, L) : cut(pts, 0.0, s.along);
    if (!s0.forward) std::reverse(part.begin(), part.end());
    s0 = make_step(s.tile, s.i, s0.forward, part, polyline_m(part));
    // the destination segment, to the destination point
    auto ge = goal.find({end[0], end[1]});
    bool gfwd = ge != goal.end() ? ge->second.second : true;
    std::vector<Pt> gpts = g.tile->points(g.i);
    std::vector<Pt> gpart = gfwd ? cut(gpts, 0.0, g.along) : cut(gpts, g.along, GL);
    if (!gfwd) std::reverse(gpart.begin(), gpart.end());
    steps.push_back(make_step(g.tile, g.i, gfwd, gpart, polyline_m(gpart)));
    return true;
}

// mp0 steps from junction a to b, searched inside the ellipse with foci a, b and major axis limit_m.
bool RoadNet::mp0_path(Key a, Key b, const Options& o, double limit_m, std::vector<Step>& steps) {
    if (a == b) return true;
    begin(1, o, a, b, nullptr, limit_m, 40000);
    if (rc_router_run(router_) != 0) return false;
    return path_steps(steps);
}

int RoadNet::degree(Key k, int layer) {
    std::set<Key> others;
    int64_t n = rc_rtiles_cell(rt_, layer, k.first / 1000, k.second / 1000, nullptr, 0);
    std::vector<int64_t> ids(static_cast<size_t>(std::max<int64_t>(n, 1)));
    rc_rtiles_cell(rt_, layer, k.first / 1000, k.second / 1000, ids.data(), n);
    for (int64_t j = 0; j < n; ++j) {
        TileP t = tile(layer, ids[static_cast<size_t>(j)]);
        auto range = t->adj.equal_range(k);
        for (auto it = range.first; it != range.second; ++it) {
            size_t i = static_cast<size_t>(it->second);
            others.insert(t->b[i] == k ? t->a[i] : t->b[i]);
        }
    }
    return static_cast<int>(others.size());
}

bool RoadNet::route(Pt from, Pt to, const Options& opts, Route& out, std::string& why) {
    std::lock_guard<std::mutex> lock(mutex_);
    // blocked stretches: their junctions for the detailed layer (a road between two of them), and
    // their points for the generalized layers (a road running along them)
    struct Unblock {
        RoadNet* n;
        ~Unblock() {
            if (n->blocked_xy_.empty()) return;
            n->blocked_xy_.clear();
            rc_rtiles_set_blocked(n->rt_, nullptr, 0);
        }
    } unblock{this};
    if (!opts.blocked.empty()) {
        std::vector<double> lonlat;
        for (const Pt& p : opts.blocked) {
            Key k = key_of(p);
            blocked_xy_.push_back(k.first);
            blocked_xy_.push_back(k.second);
            lonlat.push_back(p.lon);
            lonlat.push_back(p.lat);
        }
        rc_rtiles_set_blocked(rt_, lonlat.data(), static_cast<int64_t>(opts.blocked.size()));
    }
    std::vector<Step> steps;
    if (!leg(from, to, opts, 1.0, steps)) {
        steps.clear();
        if (!leg(from, to, opts, 4.0, steps)) {
            why = nearest(from, opts, kSnapMaxM).tile ? (nearest(to, opts, kSnapMaxM).tile ? "no route" : "no road at the destination")
                                                      : "no road at the start";
            return false;
        }
    }
    // the detailed roads: generalized steps replaced by the mp0 path between their ends
    std::vector<Step> fine;
    for (Step& s : steps) {
        if (s.tile->layer == 0 || s.points.size() < 2) { fine.push_back(std::move(s)); continue; }
        std::vector<Step> sub;
        if (mp0_path(key_of(s.points.front()), key_of(s.points.back()), opts, s.length * 1.6 + 400.0, sub) && !sub.empty())
            for (Step& x : sub) fine.push_back(std::move(x));
        else
            fine.push_back(std::move(s));
    }
    out = Route();
    out.steps = std::move(fine);
    out.src = from;
    out.dst = to;
    out.cum.push_back(0);
    out.tim.push_back(0);
    for (const Step& s : out.steps) {
        double v = s.time > 0 ? s.length / s.time : 1.0;
        for (const Pt& p : s.points) {
            if (!out.points.empty()) {
                double d = dist_m(out.points.back(), p);
                if (d == 0) continue;
                out.cum.push_back(out.cum.back() + d);
                out.tim.push_back(out.tim.back() + d / v);
            }
            out.points.push_back(p);
        }
    }
    if (out.points.empty()) out.points.push_back(from);
    out.length = out.cum.back();
    out.time = out.tim.back();
    maneuvers(out);
    return true;
}

// Turns along the route ([pictogram, metres along, road after]), ending with "Arrived".
void RoadNet::maneuvers(Route& r) {
    const std::vector<Step>& steps = r.steps;
    std::map<size_t, size_t> rings;
    for (auto& p : find_roundabouts(steps)) rings[p.first] = p.second;
    double at = 0;
    size_t skip_to = 0;
    struct Raw { Maneuver m; double raw; int deg; };
    std::vector<Raw> out;
    for (size_t si = 0; si + 1 < steps.size(); ++si) {
        const Step &a = steps[si], &b = steps[si + 1];
        at += a.length;
        if (si < skip_to) continue;
        auto ring = rings.find(si + 1);
        if (ring != rings.end()) {   // entering a roundabout: one manoeuvre, by the exit's angle
            size_t last = ring->second;
            if (last + 1 < steps.size() && a.points.size() >= 2 && steps[last + 1].points.size() >= 2) {
                const auto& x = steps[last + 1].points;
                double ang = norm180(bearing(x[0], x[1]) - bearing(a.points[a.points.size() - 2], a.points.back()));
                Raw m{{roundabout_pictogram(ang), at, steps[last + 1].name, ang, 0, false}, 1e9, 0};
                // the exit number: roads leaving the ring before the one taken, plus one
                int exits = 1;
                for (size_t k = si + 1; k < last; ++k)
                    if (degree(key_of(steps[k].points.back()), steps[k].tile->layer) > 2) ++exits;
                m.m.exit = exits;
                out.push_back(m);
                skip_to = last + 1;
                continue;
            }
        }
        if (a.points.size() < 2 || b.points.size() < 2) continue;
        double bi = bearing(a.points[a.points.size() - 2], a.points.back()), bo = bearing(b.points[0], b.points[1]);
        double ang = norm180(bo - bi);
        int deg = degree(key_of(a.points.back()), a.tile->layer);
        if (!out.empty() && !out.back().m.stop && at - out.back().m.at < kMergeM && out.back().raw < 1e8) {
            // turns a few metres apart (divided roads, slip lanes) are one manoeuvre
            Raw prev = out.back();
            out.pop_back();
            ang = norm180(prev.raw + ang);
            deg = std::max(deg, prev.deg);
        }
        std::string pic = turn_pictogram(ang, deg, a.klass, b.klass);
        if (pic.empty() && std::fabs(ang) < 25) continue;
        out.push_back({{pic, at, b.name, ang, 0, false}, ang, deg});
    }
    r.maneuvers.clear();
    for (const Raw& m : out)
        if (!m.m.pictogram.empty()) r.maneuvers.push_back(m.m);
    r.maneuvers.push_back({"Arrived", r.length, "", 0, 0, true});
}

// --- along the route -------------------------------------------------------------------------

Pt Route::point_at(double along, double* heading) const {
    if (points.size() < 2) {
        if (heading) *heading = 0;
        return points.empty() ? Pt{0, 0} : points[0];
    }
    along = std::max(0.0, std::min(length, along));
    size_t k = static_cast<size_t>(std::upper_bound(cum.begin(), cum.end(), along) - cum.begin());
    k = k == 0 ? 0 : std::min(k - 1, points.size() - 2);
    const Pt &a = points[k], &b = points[k + 1];
    double seg = cum[k + 1] - cum[k], f = seg <= 0 ? 0 : (along - cum[k]) / seg;
    if (heading) *heading = bearing(a, b);
    return {a.lon + (b.lon - a.lon) * f, a.lat + (b.lat - a.lat) * f};
}

double Route::time_at(double along) const {
    if (cum.size() < 2) return 0;
    size_t k = static_cast<size_t>(std::upper_bound(cum.begin(), cum.end(), along) - cum.begin());
    k = k == 0 ? 0 : std::min(k - 1, cum.size() - 2);
    double seg = cum[k + 1] - cum[k], f = seg <= 0 ? 0 : std::max(0.0, std::min(1.0, (along - cum[k]) / seg));
    return tim[k] + (tim[k + 1] - tim[k]) * f;
}

std::string Route::street_at(double along) const {
    double acc = 0;
    for (const Step& s : steps) {
        acc += s.length;
        if (acc >= along) return s.name;
    }
    return steps.empty() ? std::string() : steps.back().name;
}

const Maneuver* Route::next_maneuver(double along) const {
    for (const Maneuver& m : maneuvers)
        if (m.at > along + 1.0) return &m;
    return maneuvers.empty() ? nullptr : &maneuvers.back();
}

}  // namespace nav
