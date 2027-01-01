// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// Routes for the engine stand-in: the map viewer's route search (rns510_route.py)
// in C++ over the native core's router (rns510core rc_router_* / rc_rtiles_*).
// Segment ends are junction coordinates in 1/100000 degree; a junction of a
// generalized layer (mg1-mg4) lies exactly on the mp0 junction at the same
// coordinate, so one graph keyed by coordinate spans all five layers. Near the
// start and the destination the detailed layers are searched, further away only
// the coarser ones; the result is then refined onto mp0 (the real roads).
#pragma once
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "address.h"
#include "disc.h"

struct rc_rtiles;
struct rc_router;

namespace nav {

constexpr int kLayers = 5;   // mp0, mg1, mg2, mg3, mg4

struct Pt {
    double lon, lat;
};
using Key = std::pair<int64_t, int64_t>;   // junction: coordinate in 1e-5 degrees

// One decoded tile: segment geometry (points, starts), names (eeu.rd road ids)
// and the route graph (ends, length, directions, class, toll, speeds).
struct Tile {
    int layer = 0;
    int64_t id = 0;
    int64_t m = 0;                       // segments
    std::vector<Pt> xy;
    std::vector<int64_t> starts, road_id;
    std::vector<Key> a, b;
    std::vector<double> length;
    std::vector<uint8_t> l2r, r2l, toll;
    std::vector<int32_t> klass;
    std::vector<int64_t> speed_lr, speed_rl;
    std::multimap<Key, int64_t> adj;     // end key -> segments

    std::vector<Pt> points(int64_t i, bool forward = true) const;
};
using TileP = std::shared_ptr<Tile>;

struct Options {
    int mode = 0;   // 0 fastest, 1 shortest, 2 economic
    bool avoid_motorways = false, avoid_ferries = false, avoid_tolls = false;
    // roads to keep off where there is a way round (traffic jams): the stretches' points, a few
    // metres apart; their roads cost kBlockPenalty times as much
    std::vector<Pt> blocked;
};

struct Step {
    TileP tile;
    int64_t i = 0;
    bool forward = true;
    std::vector<Pt> points;
    double length = 0, time = 0, turn = 0;
    std::string name;
    int klass = 0;
    bool oneway = false;
};

struct Maneuver {
    std::string pictogram;   // the firmware's pictogram names: Turn-090_r, Exit_R, Roundabout-RHD-090_l, Arrived ...
    double at = 0;           // metres along the route
    std::string name;        // the road after it
    double angle = 0;        // degrees, + right
    int exit = 0;            // roundabouts: the exit number
    bool stop = false;
};

struct Route {
    std::vector<Step> steps;
    std::vector<Pt> points;
    std::vector<double> cum, tim;   // metres / seconds at each point
    double length = 0, time = 0;
    std::vector<Maneuver> maneuvers;
    Pt src{}, dst{};

    // (lon, lat, heading) `along` metres along the route
    Pt point_at(double along, double* heading = nullptr) const;
    double time_at(double along) const;
    std::string street_at(double along) const;
    const Maneuver* next_maneuver(double along) const;
};

class RoadNet {
public:
    ~RoadNet();
    bool open(Disc& disc, AddressData& addr, std::string& error);
    // for the --ranks check: segments carry their eeu.si rank (bits 0-2) in place of their class
    static inline bool rank_as_class = false;
    // A route from `from` to `to`; false if either end has no road nearby or no route is found.
    bool route(Pt from, Pt to, const Options& opts, Route& out, std::string& why);
    // A point on a routable road for `p`: `p` itself when a road is within the snapping distance,
    // else a road in the middle of the map's network. False on a map without roads.
    bool on_road(Pt p, Pt& out);

    double speed_kmh(const Tile& t, int64_t i, bool forward) const;
    // For drawing (any thread): the tiles of a layer meeting a box (degrees), and one tile,
    // from a cache of its own.
    std::vector<int64_t> tiles_in_box(int layer, double x0, double x1, double y0, double y1) const;
    TileP draw_tile(int layer, int64_t id);
    // A tile's decompressed parcel, as stored (empty when it can't be read).
    std::vector<uint8_t> parcel(int layer, int64_t id);
    // A road's name (eeu.rd record; "" when it has none).
    std::string road_name(int64_t record) const;

private:
    struct Layer {
        Bytes file;
        std::string path;   // where its bytes are (ISO or file) and their offset there
        uint64_t base = 0;
        std::vector<int64_t> off, declen, complen;
        std::vector<int64_t> ids;
        std::vector<double> lon_min, lon_max, lat_min, lat_max;
    };
    struct Snap {
        TileP tile;
        int64_t i = -1;
        double along = 0, dist = 1e300;
        Pt p{};
    };

    bool open_layer(int k, const std::string& disc_path, std::string& error);
    TileP tile(int layer, int64_t id);
    TileP decode(int layer, int64_t id);
    bool usable(const Tile& t, int64_t i, const Options& o) const;
    double cost(double length, double speed, int mode) const;
    Snap nearest(Pt p, const Options& o, double max_m);
    bool leg(Pt src, Pt dst, const Options& o, double radius_scale, std::vector<Step>& steps);
    bool mp0_path(Key a, Key b, const Options& o, double limit_m, std::vector<Step>& steps);
    void begin(int variant, const Options& o, Key src, Key dst, const double* radii, double limit_m, int64_t max_expanded);
    bool path_steps(std::vector<Step>& steps);
    Step make_step(const TileP& t, int64_t i, bool forward, std::vector<Pt> pts, double length);
    int degree(Key k, int layer);
    void maneuvers(Route& r);

    AddressData* addr_ = nullptr;
    Layer layers_[kLayers];
    rc_rtiles* rt_ = nullptr;
    rc_router* router_ = nullptr;
    std::mutex mutex_;   // one search at a time
    std::vector<int64_t> blocked_xy_;   // the search's blocked junctions (x, y pairs)
    std::map<std::pair<int, int64_t>, std::list<TileP>::iterator> cache_;
    std::list<TileP> lru_;
    std::mutex draw_mutex_;
    std::map<std::pair<int, int64_t>, std::list<TileP>::iterator> draw_cache_;
    std::list<TileP> draw_lru_;
};

double dist_m(Pt a, Pt b);
double bearing(Pt a, Pt b);

}  // namespace nav
