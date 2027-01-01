// navserver --conform <reference disc> <our disc> lon0 lat0 lon1 lat1
//
// Measures, in a map box, the structural rules the unit's navigation relies on, on a reference
// disc (VW's) and on ours side by side, so a rule a map builder breaks shows on the PC before a
// disc is burned. Each rule is one the unit failed on when it was broken:
//
//   tile positions sorted        findnode binary-searches a tile's node positions
//   every segment named          reduceRoute: db_names needs a name record on every mp0 segment
//   road's town and country      db_city (ERR_PARAMETER) reads eeu.rd bytes 0-2 and byte 3
//   coarse segments same way     db_turn ARR_FAILURE on a generalised segment running reversed
//   rank networks whole          RouteCalculation::suppress (see unit_search below)
//   coarse junctions on mp0      RCPath::convertBestRCPathToRCResult finds each on mp0 (rank 0)
//   slot numbers same            RoutePath::convertNodeArmSegMP0 maps a route found on a coarse
//                                layer to mp0 by junction and slot number; ManeuverGenerator
//                                (mv_construct_mv_vnode) then needs the next route junction at
//                                the far end of one of the junction's mp0 roads
//   segment rank = lower junction rank, junction rank = coarsest layer: the original discs' way
//   town points on a road        DestinationEvaluation attaches a town destination to a road,
//                                first within a few metres (find_on_rd_pos2)
//   routes the unit's search finds: an emulation of the unit's route search, with its rank cut-off
//                                and its climb onto the coarse layers, for every route option
//   tile limits                  junction ids (tile << 12 | node id), 12-bit slot indexes, 8 slots
//
// The unit's search (RouteCalculation::suppress, engine 6276): in each direction it counts the
// junctions it expands per rank r once it has expanded one of a higher rank; when rank r's count
// reaches the route option's limit (rc.cfg *_SEG_SUPPRESS_LIMITS, 8 ranks; defaults such as
// 400:400:900:4700 and 400:400:800:3000, 0 = no limit) it drops rank r and every lower rank in
// that direction for good. A direction whose open list runs dry ends the search ("open heap
// DIR_FWD empty! -> terminate expansion"), with no route.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <memory>
#include <queue>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "address.h"
#include "disc.h"
#include "rns510core.h"
#include "route.h"

using namespace nav;

namespace {

// the parcel header's sections (offset word, count word), as rns510tiles.cpp
const int kSections[][2] = {
    {0, 1}, {2, 3}, {4, 5}, {6, 7}, {8, 9}, {10, 11}, {12, 13}, {14, 15}, {16, 17}, {18, 19}, {20, 21},
    {22, 23}, {24, 25}, {26, 27}, {28, 29}, {30, 31}, {32, 33}, {35, 36}, {37, 38}, {39, 40}, {41, 42},
    {43, 44}, {47, 48}, {49, 50}, {52, 53}, {54, 55}, {56, 57}, {58, 59}, {60, 61}, {62, 63}, {64, 65},
    {66, 67}, {68, 69}, {70, 71}, {72, 73}, {74, 75}, {76, 77}, {78, 79}, {80, 81}, {82, 83}, {84, 85},
    {87, 88}};
// the route option limits used for the emulated search (the strictest default table)
const int64_t kLimits[8] = {400, 400, 800, 3000, 0, 0, 0, 0};

inline int64_t rd16(const uint8_t* b, int64_t p) { return int64_t(b[p]) | (int64_t(b[p + 1]) << 8); }
inline uint32_t rd32(const uint8_t* b, int64_t p) { return b[p] | b[p + 1] << 8 | b[p + 2] << 16 | uint32_t(b[p + 3]) << 24; }
using XY = std::pair<int64_t, int64_t>;   // 1e-5 degrees

struct Seg {
    int si = 0;
    int marker = 0;                            // bit 0: left end in another tile, bit 1: right end
    std::vector<XY> pts;
};
struct Node {
    XY at;
    int rank = 0;
    std::vector<std::pair<int, int>> slots;   // (segment, side: 0 left end, 1 right end)
};
struct Tile {
    int64_t id = 0;
    std::vector<Seg> segs;
    std::map<int64_t, Node> nodes;             // by node id
    std::vector<int> named;                    // per segment: has a name record
    std::vector<uint32_t> roads;               // the eeu.rd records named
    int64_t node_ids = 0, bytes = 0, most_slots = 0;   // node ids used (positions), parcel size
};

struct DiscData {
    std::string path;
    Disc disc;
    AddressData addr;
    RoadNet net;
    std::vector<int> rank, l2r, r2l;           // per eeu.si row
    std::vector<Tile> layer[kLayers];
    double box[4] = {};

    bool inside(const XY& p) const {
        return p.first >= box[0] * 1e5 && p.first <= box[2] * 1e5 && p.second >= box[1] * 1e5 && p.second <= box[3] * 1e5;
    }

    bool open(const std::string& p, const double* b, std::string& error) {
        path = p;
        std::copy(b, b + 4, box);
        if (!disc.open(p, error) || !addr.load(disc, error) || !net.open(disc, addr, error)) return false;
        Bytes si = disc.file("db/eeu.si");
        for (size_t i = 94; i + 8 <= si.size; i += 8) {
            rank.push_back(si.data[i] & 7);
            l2r.push_back(si.data[i + 1] & 1);
            r2l.push_back((si.data[i + 1] >> 1) & 1);
        }
        for (int k = 0; k < kLayers; ++k)
            for (int64_t t : net.tiles_in_box(k, box[0], box[2], box[1], box[3])) {
                std::vector<uint8_t> raw = net.parcel(k, t);
                Tile tile;
                if (decode(raw, tile)) { tile.id = t; layer[k].push_back(std::move(tile)); }
            }
        return true;
    }

    static bool decode(const std::vector<uint8_t>& raw, Tile& t) {
        const uint8_t* b = raw.data();
        const int64_t blen = static_cast<int64_t>(raw.size());
        if (blen < 200) return false;
        int64_t v[89];
        for (int k = 0; k < 89; ++k) v[k] = rd16(b, 2 * k);
        std::vector<int64_t> offs;
        for (const auto& s : kSections)
            if (v[s[1]]) offs.push_back(v[s[0]]);
        std::sort(offs.begin(), offs.end());
        auto size = [&](int64_t off) {
            auto it = std::upper_bound(offs.begin(), offs.end(), off);
            return (it == offs.end() ? blen : *it) - off;
        };
        rc_parcel* p = rc_parcel_decode(b, blen, v[0], size(v[0]), v[1], v[4], size(v[4]), v[5], v[10], size(v[10]),
                                        v[11], v[8], size(v[8]), v[32], v[33]);
        if (!p) return false;
        auto arr = [&](int w) {
            int64_t n = 0;
            const int64_t* a = rc_parcel_array(p, w, &n);
            return std::vector<int64_t>(a, a + n);
        };
        auto si = arr(0), st = arr(3), lon = arr(4), lat = arr(5), marker = arr(6), ns_start = arr(10), ns_count = arr(11),
             slot_seg = arr(12), slot_side = arr(13), node_rank = arr(14);
        t.node_ids = v[1];
        t.bytes = blen;
        rc_parcel_free(p);
        const size_t m = si.size();
        t.segs.resize(m);
        for (size_t i = 0; i < m; ++i) {
            t.segs[i].si = static_cast<int>(si[i]);
            t.segs[i].marker = i < marker.size() ? static_cast<int>(marker[i]) : 0;
            for (int64_t q = st[i]; q < st[i + 1]; ++q) t.segs[i].pts.push_back({lon[q], lat[q]});
        }
        for (size_t k = 0; k < ns_start.size(); ++k) {
            if (ns_start[k] < 0 || ns_count[k] <= 0) continue;
            Node n;
            n.rank = static_cast<int>(node_rank[k]);
            t.most_slots = std::max<int64_t>(t.most_slots, ns_count[k]);
            for (int64_t j = 0; j < ns_count[k]; ++j) {
                int s = static_cast<int>(slot_seg[ns_start[k] + j]), side = static_cast<int>(slot_side[ns_start[k] + j]);
                n.slots.push_back({s, side});
            }
            const Seg& s0 = t.segs[n.slots[0].first];
            if (s0.pts.empty()) continue;
            n.at = n.slots[0].second ? s0.pts.back() : s0.pts.front();
            t.nodes[static_cast<int64_t>(k)] = std::move(n);
        }
        // name records: abs_addr (7 B), short_addr (11 B), long_addr (13 B); u16 segment, u8, u32 eeu.rd
        t.named.assign(m, 0);
        const int64_t lists[3][3] = {{v[14], v[15], 7}, {v[16], v[17], 11}, {v[18], v[19], 13}};
        for (const auto& l : lists)
            for (int64_t r = 0; r < l[1]; ++r) {
                int64_t at = l[0] + r * l[2];
                if (at + 7 > blen) break;
                int64_t s = rd16(b, at);
                if (s >= 0 && static_cast<size_t>(s) < m) t.named[static_cast<size_t>(s)] = 1;
                t.roads.push_back(rd32(b, at + 3));
            }
        return true;
    }
};

double pct(double a, double b) { return b > 0 ? 100.0 * a / b : NAN; }

struct Result {
    double value;
    std::string detail;
};

double bearing(const XY& a, const XY& b) {
    double k = std::cos(a.second / 1e5 * 3.14159265358979 / 180.0);
    return std::atan2(static_cast<double>(b.second - a.second), static_cast<double>(b.first - a.first) * k) * 180.0 / 3.14159265358979;
}

Result r_sorted(const DiscData& d) {
    int ok = 0, n = 0;
    for (const Tile& t : d.layer[0]) {
        ++n;
        bool s = true;
        const XY* prev = nullptr;
        for (const auto& [id, node] : t.nodes) {
            if (prev && node.at < *prev) { s = false; break; }
            prev = &node.at;
        }
        ok += s;
    }
    return {pct(ok, n), std::to_string(ok) + "/" + std::to_string(n) + " mp0 tiles"};
}

Result r_named(const DiscData& d) {
    int64_t ok = 0, n = 0;
    for (const Tile& t : d.layer[0])
        for (int v : t.named) { ++n; ok += v; }
    return {pct(static_cast<double>(ok), static_cast<double>(n)), std::to_string(ok) + "/" + std::to_string(n) + " mp0 segments"};
}

Result r_towns(const DiscData& d) {
    std::set<uint32_t> roads;
    for (const Tile& t : d.layer[0]) roads.insert(t.roads.begin(), t.roads.end());
    int64_t ok = 0;
    for (uint32_t r : roads) ok += d.addr.road_city(r).record >= 0 && d.addr.road_country(r) != nullptr;
    return {pct(static_cast<double>(ok), static_cast<double>(roads.size())),
            std::to_string(ok) + "/" + std::to_string(roads.size()) + " eeu.rd records named by mp0 segments"};
}

Result r_direction(const DiscData& d) {
    std::map<std::pair<XY, XY>, int> fine;
    for (const Tile& t : d.layer[0])
        for (const Seg& s : t.segs) {
            if (s.pts.size() < 2) continue;
            fine[{s.pts.front(), s.pts.back()}] |= 1;
            fine[{s.pts.back(), s.pts.front()}] |= 2;
        }
    int64_t same = 0, rev = 0;
    for (int k = 1; k < kLayers; ++k)
        for (const Tile& t : d.layer[k])
            for (const Seg& s : t.segs) {
                if (s.pts.size() < 2) continue;
                auto it = fine.find({s.pts.front(), s.pts.back()});
                if (it == fine.end()) continue;
                if (it->second == 1) ++same;
                else if (it->second == 2) ++rev;
            }
    return {pct(static_cast<double>(same), static_cast<double>(same + rev)),
            std::to_string(same) + " same, " + std::to_string(rev) + " reversed (mg1-mg4 segments matching one mp0 segment)"};
}

// the mp0 graph in the box: junctions by position, segments with rank, directions, length
struct Graph {
    std::vector<XY> pos;
    struct E { int a, b, rank; bool fwd, back; double len; };
    std::vector<E> e;
    std::vector<std::vector<int>> adj;
};

Graph mp0_graph(const DiscData& d) {
    Graph g;
    std::map<XY, int> at;
    auto id = [&](const XY& p) {
        auto it = at.emplace(p, static_cast<int>(g.pos.size()));
        if (it.second) g.pos.push_back(p);
        return it.first->second;
    };
    std::set<std::pair<XY, XY>> seen;
    for (const Tile& t : d.layer[0])
        for (const Seg& s : t.segs) {
            if (s.pts.size() < 2 || !d.inside(s.pts.front()) || !d.inside(s.pts.back())) continue;
            if (!seen.insert({s.pts.front(), s.pts.back()}).second) continue;   // a segment in two tiles
            double len = 0;
            for (size_t q = 1; q < s.pts.size(); ++q) {
                double k = std::cos(s.pts[q].second / 1e5 * 3.14159265358979 / 180.0);
                len += std::hypot((s.pts[q].first - s.pts[q - 1].first) * k, static_cast<double>(s.pts[q].second - s.pts[q - 1].second)) * 1.1132;
            }
            bool ok = s.si >= 0 && static_cast<size_t>(s.si) < d.rank.size();
            g.e.push_back({id(s.pts.front()), id(s.pts.back()), ok ? d.rank[s.si] : 0, ok && d.l2r[s.si], ok && d.r2l[s.si], len});
        }
    g.adj.resize(g.pos.size());
    for (size_t i = 0; i < g.e.size(); ++i) {
        g.adj[g.e[i].a].push_back(static_cast<int>(i));
        g.adj[g.e[i].b].push_back(static_cast<int>(i));
    }
    return g;
}

Result r_ranks(const DiscData& d, const Graph& g) {
    std::string txt;
    double worst = 100;
    int64_t rank0 = 0;
    for (const auto& e : g.e) rank0 += e.rank == 0;
    for (int r = 1; r <= 4; ++r) {
        std::vector<int> up(g.pos.size());
        for (size_t v = 0; v < up.size(); ++v) up[v] = static_cast<int>(v);
        auto find = [&](int x) { while (up[x] != x) { up[x] = up[up[x]]; x = up[x]; } return x; };
        int64_t n = 0;
        for (const auto& e : g.e)
            if (e.rank >= r) { ++n; int a = find(e.a), b = find(e.b); if (a != b) up[a] = b; }
        std::map<int, int64_t> size;
        for (const auto& e : g.e) if (e.rank >= r) ++size[find(e.a)];
        int64_t big = 0;
        for (auto& [k, c] : size) big = std::max(big, c);
        double share = pct(static_cast<double>(big), static_cast<double>(n));
        if (n) worst = std::min(worst, share);
        char buf[96];
        snprintf(buf, sizeof buf, "%s%d+: %zu nets %.1f%%", r > 1 ? "; " : "", r, size.size(), share);
        txt += buf;
    }
    char buf[64];
    snprintf(buf, sizeof buf, "; rank 0 %.0f%% of segments", pct(static_cast<double>(rank0), static_cast<double>(g.e.size())));
    return {worst, txt + buf};
}

// junctions of a layer in the box: position -> node (with its tile for the slots' segments)
struct Junction { const Tile* t; const Node* n; };
std::map<XY, Junction> junctions(const DiscData& d, int k) {
    std::map<XY, Junction> out;
    for (const Tile& t : d.layer[k])
        for (const auto& [id, n] : t.nodes)
            if (d.inside(n.at)) out[n.at] = {&t, &n};
    return out;
}

// a slot's road leaving the junction: bearing of its first leg and its far end
bool arm(const Junction& j, size_t i, double& b, XY& far) {
    if (i >= j.n->slots.size()) return false;
    const Seg& s = j.t->segs[j.n->slots[i].first];
    if (s.pts.size() < 2) return false;
    bool right = j.n->slots[i].second != 0;
    const XY& a = right ? s.pts.back() : s.pts.front();
    const XY& q = right ? s.pts[s.pts.size() - 2] : s.pts[1];
    if (a != j.n->at) return false;
    b = bearing(a, q);
    far = right ? s.pts.front() : s.pts.back();
    return true;
}

Result r_slots(const std::vector<std::map<XY, Junction>>& J) {
    int64_t ok = 0, bad = 0;
    for (int k = 1; k < kLayers; ++k)
        for (const auto& [at, j] : J[k]) {
            auto f = J[0].find(at);
            if (f == J[0].end()) continue;
            bool good = true;
            for (size_t i = 0; i < j.n->slots.size(); ++i) {
                double b1, b0;
                XY f1, f0;
                if (!arm(j, i, b1, f1)) continue;
                if (!arm(f->second, i, b0, f0) || !(f0 == f1 || std::fabs(std::remainder(b1 - b0, 360.0)) < 35)) good = false;
            }
            ok += good;
            bad += !good;
        }
    return {pct(static_cast<double>(ok), static_cast<double>(ok + bad)),
            std::to_string(ok) + "/" + std::to_string(ok + bad) + " junctions on mg1-mg4"};
}

// RCPath::convertBestRCPathToRCResult / RouteCalculation::expand: a route found on a coarse layer
// is turned into mp0 junction by junction ("find_node failed for node ... on rank0")
Result r_coarse_on_mp0(const std::vector<std::map<XY, Junction>>& J) {
    int64_t ok = 0, n = 0;
    for (int k = 1; k < kLayers; ++k)
        for (const auto& [at, j] : J[k]) { ++n; ok += J[0].count(at) != 0; }
    return {pct(static_cast<double>(ok), static_cast<double>(n)), std::to_string(ok) + "/" + std::to_string(n) + " mg1-mg4 junctions"};
}

Result r_rank_min(const DiscData& d, const std::vector<std::map<XY, Junction>>& J) {
    int64_t ok = 0, n = 0;
    for (const Tile& t : d.layer[0])
        for (const Seg& s : t.segs) {
            if (s.pts.size() < 2 || s.si < 0 || static_cast<size_t>(s.si) >= d.rank.size()) continue;
            auto a = J[0].find(s.pts.front()), b = J[0].find(s.pts.back());
            if (a == J[0].end() || b == J[0].end()) continue;
            ++n;
            ok += d.rank[s.si] == std::min(a->second.n->rank, b->second.n->rank);
        }
    return {pct(static_cast<double>(ok), static_cast<double>(n)), std::to_string(ok) + "/" + std::to_string(n) + " mp0 segments"};
}

Result r_node_rank(const std::vector<std::map<XY, Junction>>& J) {
    int64_t ok = 0, n = 0;
    for (const auto& [at, j] : J[0]) {
        int top = 0;
        for (int k = kLayers - 1; k > 0; --k) if (J[k].count(at)) { top = k; break; }
        ++n;
        ok += j.n->rank == top;
    }
    return {pct(static_cast<double>(ok), static_cast<double>(n)), std::to_string(ok) + "/" + std::to_string(n) + " mp0 junctions"};
}

// Every layer's roads in the box, on one set of junctions (by position), for the emulated search.
struct Layered {
    std::vector<XY> pos;
    struct E { int a, b, rank; bool fwd, back, exc_a, exc_b; double len; };
    std::vector<E> e[kLayers];
    std::vector<std::vector<int>> adj[kLayers];
};

Layered layered_graph(const DiscData& d) {
    Layered g;
    std::map<XY, int> at;
    auto id = [&](const XY& p) {
        auto it = at.emplace(p, static_cast<int>(g.pos.size()));
        if (it.second) g.pos.push_back(p);
        return it.first->second;
    };
    for (int k = 0; k < kLayers; ++k) {
        std::set<std::pair<XY, XY>> seen;
        for (const Tile& t : d.layer[k])
            for (const Seg& s : t.segs) {
                if (s.pts.size() < 2 || !d.inside(s.pts.front()) || !d.inside(s.pts.back())) continue;
                if (!seen.insert({s.pts.front(), s.pts.back()}).second) continue;
                double len = 0;
                for (size_t q = 1; q < s.pts.size(); ++q) {
                    double c = std::cos(s.pts[q].second / 1e5 * 3.14159265358979 / 180.0);
                    len += std::hypot((s.pts[q].first - s.pts[q - 1].first) * c, static_cast<double>(s.pts[q].second - s.pts[q - 1].second)) * 1.1132;
                }
                bool ok = s.si >= 0 && static_cast<size_t>(s.si) < d.rank.size();
                g.e[k].push_back({id(s.pts.front()), id(s.pts.back()), ok ? d.rank[s.si] : 0, ok && d.l2r[s.si],
                                  ok && d.r2l[s.si], (s.marker & 1) != 0, (s.marker & 2) != 0, len});
            }
    }
    for (int k = 0; k < kLayers; ++k) {
        g.adj[k].resize(g.pos.size());
        for (size_t i = 0; i < g.e[k].size(); ++i) {
            g.adj[k][g.e[k][i].a].push_back(static_cast<int>(i));
            g.adj[k][g.e[k][i].b].push_back(static_cast<int>(i));
        }
    }
    return g;
}

// The route option limit tables the unit has built in (RCConfig defaults, SEG_SUPPRESS_LIMITS
// for ranks 0-3): fastest; avoid motorways and shortest; prefer motorways. Economic has none.
const int64_t kOptionLimits[3][8] = {{400, 400, 900, 4700, 0, 0, 0, 0},
                                     {400, 400, 1000, 50000, 0, 0, 0, 0},
                                     {400, 400, 800, 3000, 0, 0, 0, 0}};
const char* kOptionNames[3] = {"fastest", "shortest / avoid motorways", "prefer motorways"};

// One search from a to b, as the unit's (RouteCalculation::expand / suppress): from both ends at
// once, by length. With `limits`, the rank cut-off in each direction, and the layers: a junction
// reached across a tile's edge has no id yet, and the unit finds it on the layer of the lowest
// rank it still expands (falling back to mp0 when it is not there), then follows that layer's
// roads. Without `limits`, plain, on mp0. True when the two searches meet; false when either
// direction runs dry, where the unit gives up.
bool search(const Layered& g, int a, int b, const int64_t* limits) {
    const size_t n = g.pos.size();
    struct Item { double d; int v, layer, rank; bool operator>(const Item& o) const { return d > o.d; } };
    struct Dir {
        std::vector<double> dist;
        std::vector<int8_t> done;
        std::priority_queue<Item, std::vector<Item>, std::greater<>> open;
        int64_t count[8] = {};
        unsigned counting = 0, dropped = 0;
    } dir[2];
    int start[2] = {a, b};
    for (int k = 0; k < 2; ++k) {
        dir[k].dist.assign(n, 1e18);
        dir[k].done.assign(n, 0);
        int r0 = 0;
        for (int e : g.adj[0][start[k]]) r0 = std::max(r0, g.e[0][e].rank);
        dir[k].dist[start[k]] = 0;
        dir[k].open.push({0.0, start[k], 0, r0});
        if (limits) std::copy(limits, limits + 8, dir[k].count);
    }
    for (;;) {
        if (dir[0].open.empty() || dir[1].open.empty()) return false;   // a direction ran dry: the unit ends
        int k = dir[0].open.top().d <= dir[1].open.top().d ? 0 : 1;
        Dir& D = dir[k];
        Item it = D.open.top();
        D.open.pop();
        if (D.done[it.v] || it.d > D.dist[it.v]) continue;
        if (dir[1 - k].done[it.v]) return true;
        int layer = it.layer;
        if (limits) {
            int r = it.rank;
            if (D.dropped >> r & 1) continue;                          // a dropped rank
            if ((D.counting >> r & 1) && limits[r] > 0 && --D.count[r] <= 0) {
                D.dropped = (2u << r) - 1;                              // this rank and every lower one
                continue;
            }
            for (int q = 0; q < r; ++q) if (limits[q] > 0) D.counting |= 1u << q;   // lower ranks start counting
            if (layer < 0) {                                            // found by position
                layer = 0;
                while (layer < kLayers - 1 && (D.dropped >> layer & 1)) ++layer;
                if (g.adj[layer][it.v].empty()) layer = 0;              // not on that layer: mp0
            }
        } else {
            layer = 0;
        }
        D.done[it.v] = 1;
        for (int ei : g.adj[layer][it.v]) {
            const auto& e = g.e[layer][ei];
            bool from_a = e.a == it.v;
            int w = from_a ? e.b : e.a;
            // forward search drives along the segment; the reverse one against it
            bool can = k == 0 ? (from_a ? e.fwd : e.back) : (from_a ? e.back : e.fwd);
            if (!can || D.done[w]) continue;
            double nd = it.d + e.len;
            bool across = from_a ? e.exc_b : e.exc_a;                   // the far end is in another tile
            if (nd < D.dist[w]) { D.dist[w] = nd; D.open.push({nd, w, across ? -1 : layer, e.rank}); }
        }
    }
}

Result r_unit_routes(const Layered& g) {
    if (g.pos.empty()) return {NAN, "no roads"};
    // pairs of mp0 junctions at least 15 km apart, fixed seed; each route searched with every
    // built-in limit table, and counted found only when all of them find it
    std::mt19937 rng(5);
    std::uniform_int_distribution<size_t> pick(0, g.pos.size() - 1);
    int tried = 0, plain = 0, all = 0, attempts = 0, per[3] = {};
    while (tried < 30 && attempts < 5000) {
        ++attempts;
        int a = static_cast<int>(pick(rng)), b = static_cast<int>(pick(rng));
        if (g.adj[0][a].empty() || g.adj[0][b].empty()) continue;
        double k = std::cos(g.pos[a].second / 1e5 * 3.14159265358979 / 180.0);
        double km = std::hypot((g.pos[a].first - g.pos[b].first) * k, static_cast<double>(g.pos[a].second - g.pos[b].second)) * 1.1132e-3;
        if (km < 15) continue;
        ++tried;
        if (!search(g, a, b, nullptr)) continue;
        ++plain;
        bool every = true;
        for (int o = 0; o < 3; ++o) { bool f = search(g, a, b, kOptionLimits[o]); per[o] += f; every = every && f; }
        all += every;
    }
    std::string txt = std::to_string(all) + " of " + std::to_string(plain) + " routes over 15 km found with every option's rank cut-off, on the layers (";
    for (int o = 0; o < 3; ++o) txt += std::string(o ? "; " : "") + kOptionNames[o] + " " + std::to_string(per[o]);
    return {pct(all, plain), txt + ")"};
}

// The tile limits: a junction is addressed as (tile << 12 | node id) in the unit's virtual ids
// and in eeu.il, so only node ids below 4096 are reachable; a slot holds a 12-bit segment index;
// a junction has at most 8 slots.
Result r_tile_limits(const DiscData& d) {
    int64_t n = 0, ok = 0, ids = 0, segs = 0, slots = 0, bytes = 0;
    for (int k = 0; k < kLayers; ++k)
        for (const Tile& t : d.layer[k]) {
            ++n;
            ok += t.node_ids <= 4096 && t.segs.size() <= 4096 && t.most_slots <= 8;
            ids = std::max(ids, t.node_ids);
            segs = std::max<int64_t>(segs, static_cast<int64_t>(t.segs.size()));
            slots = std::max(slots, t.most_slots);
            bytes = std::max(bytes, t.bytes);
        }
    char buf[200];
    snprintf(buf, sizeof buf, "%lld/%lld tiles; largest: %lld node ids, %lld segments, %lld slots, %lld bytes", static_cast<long long>(ok),
             static_cast<long long>(n), static_cast<long long>(ids), static_cast<long long>(segs), static_cast<long long>(slots), static_cast<long long>(bytes));
    return {pct(static_cast<double>(ok), static_cast<double>(n)), buf};
}

// DestinationEvaluation::evaluateCoordinateDestination attaches a point destination (a whole
// town: its eeu.cty point) to a road with find_on_rd_pos2, first in a box of a few metres
// ("on_road_cnt: 0 ... init_delta: 1" when that finds none), then in larger ones. The share of
// the box's towns whose point lies on a junction (within 1 m) and within 8 m of a road.
Result r_town_points(const DiscData& d) {
    std::vector<std::pair<XY, XY>> legs;   // mp0 road legs
    std::set<XY> ends;
    for (const Tile& t : d.layer[0])
        for (const Seg& s : t.segs) {
            if (s.pts.size() < 2) continue;
            ends.insert(s.pts.front());
            ends.insert(s.pts.back());
            for (size_t q = 1; q < s.pts.size(); ++q) legs.push_back({s.pts[q - 1], s.pts[q]});
        }
    int64_t n = 0, at_junction = 0, near = 0;
    std::vector<double> dist;
    for (int64_t i = 0; i < d.addr.city_count(); ++i) {
        City c = d.addr.city_record(i);
        XY p{std::llround(c.lon * 1e5), std::llround(c.lat * 1e5)};
        // well inside the box, so its roads are loaded
        double m = 0.02;
        if (c.lon < d.box[0] + m || c.lon > d.box[2] - m || c.lat < d.box[1] + m || c.lat > d.box[3] - m) continue;
        double k = std::cos(c.lat * 3.14159265358979 / 180.0), best = 1e18;
        for (const auto& [a, b] : legs) {
            if (std::abs(a.first - p.first) > 3000 && std::abs(b.first - p.first) > 3000) continue;
            if (std::abs(a.second - p.second) > 3000 && std::abs(b.second - p.second) > 3000) continue;
            double ax = (a.first - p.first) * k, ay = static_cast<double>(a.second - p.second);
            double bx = (b.first - p.first) * k, by = static_cast<double>(b.second - p.second);
            double vx = bx - ax, vy = by - ay, l2 = vx * vx + vy * vy;
            double t = l2 > 0 ? std::clamp(-(ax * vx + ay * vy) / l2, 0.0, 1.0) : 0.0;
            best = std::min(best, std::hypot(ax + t * vx, ay + t * vy) * 1.1132);   // metres
        }
        bool junction = false;
        for (int64_t dx = -1; dx <= 1 && !junction; ++dx)
            for (int64_t dy = -1; dy <= 1 && !junction; ++dy) junction = ends.count({p.first + dx, p.second + dy}) != 0;
        ++n;
        at_junction += junction;
        near += best <= 8.0;
        dist.push_back(best);
    }
    std::sort(dist.begin(), dist.end());
    char buf[200];
    snprintf(buf, sizeof buf, "%lld towns: %lld on a junction, %lld within 8 m of a road; median distance to a road %.0f m",
             static_cast<long long>(n), static_cast<long long>(at_junction), static_cast<long long>(near),
             dist.empty() ? 0.0 : dist[dist.size() / 2]);
    return {pct(static_cast<double>(near), static_cast<double>(n)), buf};
}

std::vector<std::pair<std::string, Result>> measure(const DiscData& d) {
    std::vector<std::pair<std::string, Result>> out;
    out.push_back({"tile positions sorted", r_sorted(d)});
    out.push_back({"every segment named", r_named(d)});
    out.push_back({"road's town and country valid", r_towns(d)});
    out.push_back({"coarse segments same direction", r_direction(d)});
    Graph g = mp0_graph(d);
    out.push_back({"rank networks whole (worst rank)", r_ranks(d, g)});
    std::vector<std::map<XY, Junction>> J;
    for (int k = 0; k < kLayers; ++k) J.push_back(junctions(d, k));
    out.push_back({"coarse junctions exist on mp0", r_coarse_on_mp0(J)});
    out.push_back({"slot numbers same on every layer", r_slots(J)});
    out.push_back({"segment rank = lower junction rank", r_rank_min(d, J)});
    out.push_back({"junction rank = coarsest layer", r_node_rank(J)});
    out.push_back({"routes the unit's search finds", r_unit_routes(layered_graph(d))});
    out.push_back({"tile limits (4096 ids, 8 slots)", r_tile_limits(d)});
    out.push_back({"town points on a road (8 m)", r_town_points(d)});
    return out;
}

}  // namespace

int conform_check(int argc, char** argv) {
    if (argc < 8) {
        fprintf(stderr, "usage: navserver --conform <reference disc> <our disc> lon0 lat0 lon1 lat1\n");
        return 2;
    }
    double box[4] = {std::atof(argv[4]), std::atof(argv[5]), std::atof(argv[6]), std::atof(argv[7])};
    // one disc at a time (each disc's tiles and search graph take a lot of memory)
    std::string error;
    std::vector<std::pair<std::string, Result>> a, b;
    for (int k = 0; k < 2; ++k) {
        auto d = std::make_unique<DiscData>();
        if (!d->open(argv[2 + k], box, error)) { fprintf(stderr, "conform: %s: %s\n", argv[2 + k], error.c_str()); return 2; }
        (k ? b : a) = measure(*d);
    }
    printf("%-36s %10s %10s\n", "rule", "reference", "ours");
    int bad = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        double rv = a[i].second.value, ov = b[i].second.value;
        bool differs = !std::isnan(rv) && (std::isnan(ov) || ov < rv - 5);   // within 5 points, or better
        bad += differs;
        printf("%-36s %9.1f%% %9.1f%%  %s\n", a[i].first.c_str(), rv, ov, differs ? "DIFFERS" : "");
        printf("    reference: %s\n    ours:      %s\n", a[i].second.detail.c_str(), b[i].second.detail.c_str());
    }
    printf(bad ? "%d rule(s) differ from the reference\n" : "all rules as on the reference\n", bad);
    return bad ? 1 : 0;
}

// navserver --unitroute <disc> lat lon lat lon: whether the unit's route search (with its rank
// cut-off, see search()) finds a route between two points, on the mp0 roads of a box around them
int unitroute_check(int argc, char** argv) {
    if (argc < 7) {
        fprintf(stderr, "usage: navserver --unitroute <disc> lat lon lat lon\n");
        return 2;
    }
    double la0 = std::atof(argv[3]), lo0 = std::atof(argv[4]), la1 = std::atof(argv[5]), lo1 = std::atof(argv[6]);
    double pad = 0.15 + 0.25 * std::max(std::fabs(la1 - la0), std::fabs(lo1 - lo0));
    double box[4] = {std::min(lo0, lo1) - pad, std::min(la0, la1) - pad, std::max(lo0, lo1) + pad, std::max(la0, la1) + pad};
    auto d = std::make_unique<DiscData>();
    std::string error;
    if (!d->open(argv[2], box, error)) { fprintf(stderr, "unitroute: %s\n", error.c_str()); return 2; }
    Layered g = layered_graph(*d);
    auto nearest = [&](double lat, double lon) {
        int best = -1;
        double bd = 1e18;
        for (size_t v = 0; v < g.pos.size(); ++v) {
            if (g.adj[0][v].empty()) continue;
            double dx = (g.pos[v].first - lon * 1e5) * std::cos(lat * 3.14159265358979 / 180.0), dy = g.pos[v].second - lat * 1e5;
            double dd = dx * dx + dy * dy;
            if (dd < bd) { bd = dd; best = static_cast<int>(v); }
        }
        return best;
    };
    int a = nearest(la0, lo0), b = nearest(la1, lo1);
    if (a < 0 || b < 0) { printf("no roads near the points\n"); return 1; }
    bool plain = search(g, a, b, nullptr), every = true;
    printf("without the rank cut-off: %s\n", plain ? "route found" : "no route");
    for (int o = 0; o < 3; ++o) {
        bool f = search(g, a, b, kOptionLimits[o]);
        every = every && f;
        printf("%s (limits %lld:%lld:%lld:%lld): %s\n", kOptionNames[o], static_cast<long long>(kOptionLimits[o][0]),
               static_cast<long long>(kOptionLimits[o][1]), static_cast<long long>(kOptionLimits[o][2]),
               static_cast<long long>(kOptionLimits[o][3]), f ? "route found" : "NO ROUTE (the unit's search runs dry)");
    }
    return every ? 0 : 1;
}
