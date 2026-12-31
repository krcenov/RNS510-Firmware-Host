// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "address.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

#include "rns510core.h"

namespace nav {

namespace {
constexpr int64_t kHeader = 94;   // the SIEMENS header of every eeu.* file
constexpr int64_t kCtrRec = 43, kCtyRec = 79, kRdRec = 67;
constexpr int64_t kCtyNameOff = 22, kCtyNameSize = 35, kRdNameOff = 24, kRdNameSize = 35;
constexpr double kStreetPad = 0.15;   // degrees around a city's box (the viewer's CITY_STREET_PAD_DEG)

int32_t le32(const uint8_t* p) {
    return static_cast<int32_t>(static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                                (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24));
}

std::string blob_item(const rc_blob* b, int64_t i) {
    const int64_t* off = rc_blob_offsets(b);
    return std::string(rc_blob_data(b) + off[i], static_cast<size_t>(off[i + 1] - off[i] - 1));
}

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t"), b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// The "<place>" part of an eeu.cty name ("<place>, <parent place>").
std::string place_part(const std::string& name) { return trim(name.substr(0, name.find(','))); }

rc_blob* join(const std::vector<std::string>& items) {
    std::string data;
    for (const auto& s : items) {
        data += s;
        data.push_back('\0');
    }
    if (!data.empty()) data.pop_back();
    return rc_blob_from_joined(data.data(), static_cast<int64_t>(data.size()), '\0');
}

// The viewer's reference point per eeu.ctr country name (roughly its capital;
// ordinary public geography), for matching the eeu.cty country tags.
const std::map<std::string, std::pair<double, double>> kRefCentroid = {
    {"SCHWEIZ", {8.2, 46.8}}, {"STATO DELLA CITT\xC3\x80 DEL VATICANO", {12.45, 41.90}}, {"ITALIA", {12.5, 43.5}},
    {"SAN MARINO", {12.45, 43.94}}, {"SLOVENIJA", {14.8, 46.1}}, {"HRVATSKA", {16.0, 45.1}},
    {"BOSNA I HERCEGOVINA", {17.8, 44.0}}, {"LIECHTENSTEIN", {9.55, 47.14}}, {"DEUTSCHLAND", {10.45, 51.16}},
    {"\xC3\x96STERREICH", {14.55, 47.52}}, {"DANMARK", {9.5, 56.26}}, {"\xC4\x8C" "ESKO", {15.47, 49.82}},
    {"POLSKA", {19.15, 51.92}}, {"ELLADA", {22.0, 39.5}}, {"SHQIP\xC3\x8BRIA", {20.17, 41.15}},
    {"CRNA GORA", {19.37, 42.71}}, {"P.JUGOSLOVENSKA REPUB.MAKEDONIJA", {21.75, 41.61}},
    {"KOSOV\xC3\x8B", {20.9, 42.6}}, {"SRBIJA", {21.0, 44.0}}, {"BALGARIA", {25.5, 42.73}},
    {"ROM\xC3\x82NIA", {25.0, 45.94}}, {"MAGYARORSZ\xC3\x81G", {19.5, 47.16}}, {"SLOVENSKO", {19.7, 48.67}},
    {"LIETUVA", {23.88, 55.17}}, {"MOLDOVA", {28.37, 47.41}}, {"BYELARUS'", {27.95, 53.71}},
    {"SVERIGE", {18.64, 60.13}}, {"NORGE", {8.47, 60.47}}, {"LATVIJA", {24.6, 56.88}}, {"EESTI", {25.01, 58.6}},
    {"SUOMI", {25.75, 61.92}}, {"T\xC3\x9CRKIYE", {35.0, 39.0}}, {"UKRAINA", {31.0, 48.38}},
    {"ROSSIYA", {37.6, 55.75}},
};

// Letters and Cyrillic letters of a UTF-8 string.
void count_script(const std::string& s, int& letters, int& cyrillic) {
    for (size_t k = 0; k < s.size();) {
        unsigned char c = static_cast<unsigned char>(s[k]);
        uint32_t cp;
        int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6 && k + 1 < s.size()) { cp = ((c & 0x1F) << 6) | (s[k + 1] & 0x3F); n = 2; }
        else if ((c >> 4) == 14 && k + 2 < s.size()) { cp = ((c & 0x0F) << 12) | ((s[k + 1] & 0x3F) << 6) | (s[k + 2] & 0x3F); n = 3; }
        else { cp = 0x10000; n = (c >> 3) == 30 ? 4 : 1; }
        k += static_cast<size_t>(n);
        bool letter = (cp < 0x80 && std::isalpha(static_cast<int>(cp))) || cp >= 0xC0;
        if (!letter) continue;
        ++letters;
        if (cp >= 0x400 && cp <= 0x4FF) ++cyrillic;
    }
}

bool is_cyrillic(const std::string& s) {
    int l = 0, c = 0;
    count_script(s, l, c);
    return c > 0;
}
}  // namespace

// --- NameList ------------------------------------------------------------------------------

NameList::NameList(rc_blob* sorted) : blob_(sorted) {}
NameList::~NameList() {
    if (blob_) rc_blob_free(blob_);
}
int64_t NameList::size() const { return blob_ ? rc_blob_count(blob_) : 0; }
std::string NameList::at(int64_t i) const { return i >= 0 && i < size() ? blob_item(blob_, i) : std::string(); }

std::string NameList::upper(const std::string& s) {
    rc_blob* b = rc_blob_from_joined(s.data(), static_cast<int64_t>(s.size()), '\0');
    rc_blob* u = rc_fold(b, 1);
    std::string out = rc_blob_count(u) ? blob_item(u, 0) : std::string();
    rc_blob_free(u);
    rc_blob_free(b);
    return out;
}

void NameList::range(const std::string& prefix, int64_t& lo, int64_t& hi) const {
    const int64_t n = size();
    const int64_t* off = blob_ ? rc_blob_offsets(blob_) : nullptr;
    const char* data = blob_ ? rc_blob_data(blob_) : nullptr;
    auto cmp = [&](int64_t i) {   // item i against the prefix: <0, 0 (starts with it), >0
        size_t len = static_cast<size_t>(off[i + 1] - off[i] - 1);
        int c = std::memcmp(data + off[i], prefix.data(), std::min(len, prefix.size()));
        if (c != 0) return c;
        return len < prefix.size() ? -1 : 0;
    };
    int64_t a = 0, b = n;
    while (a < b) {
        int64_t m = (a + b) / 2;
        if (cmp(m) < 0) a = m + 1; else b = m;
    }
    lo = a;
    b = n;
    while (a < b) {
        int64_t m = (a + b) / 2;
        if (cmp(m) <= 0) a = m + 1; else b = m;
    }
    hi = a;
}

std::string NameList::next_chars(int64_t lo, int64_t hi, const std::string& prefix) const {
    if (!blob_ || lo >= hi) return std::string();
    int64_t chars = 0;   // the prefix's length in characters
    for (unsigned char c : prefix)
        if ((c & 0xC0) != 0x80) ++chars;
    std::vector<int32_t> cps(4096);
    int64_t n = rc_next_chars(blob_, lo, hi, chars, cps.data(), static_cast<int64_t>(cps.size()));
    std::string out;
    for (int64_t k = 0; k < n && k < static_cast<int64_t>(cps.size()); ++k) {
        uint32_t cp = static_cast<uint32_t>(cps[k]);
        if (cp < 0x80) out.push_back(static_cast<char>(cp));
        else if (cp < 0x800) { out.push_back(static_cast<char>(0xC0 | (cp >> 6))); out.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
        else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

int64_t NameList::find(const std::string& upper_name) const {
    int64_t lo, hi;
    range(upper_name, lo, hi);
    for (int64_t i = lo; i < hi; ++i)
        if (at(i) == upper_name) return i;
    return -1;
}

// A FLAT_COMPRESSED ("zip") file inflated, without its 94-byte header; empty when it isn't one.
std::vector<uint8_t> inflate_flat(Bytes z) {
    std::vector<uint8_t> out;
    if (!z || z.size < 20 || std::memcmp(z.data, "zip", 3) != 0) return out;
    uint32_t block = static_cast<uint32_t>(le32(z.data + 4)), total = static_cast<uint32_t>(le32(z.data + 8));
    if (!block || total < kHeader) return out;
    int64_t n = (static_cast<int64_t>(total) + block - 1) / block;
    if (16 + 4 * (n + 1) > static_cast<int64_t>(z.size)) return out;
    std::vector<uint32_t> offs(static_cast<size_t>(n + 1));
    std::memcpy(offs.data(), z.data + 16, offs.size() * 4);
    std::vector<uint8_t> plain(total);
    unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    if (rc_inflate_blocks(z.data, offs.data(), 0, n, block, total, plain.data(), static_cast<int32_t>(threads)) != total) return out;
    out.assign(plain.begin() + kHeader, plain.end());
    return out;
}

// --- loading -----------------------------------------------------------------------------------

bool AddressData::load(Disc& disc, std::string& error) {
    disc_ = &disc;
    Bytes ctr = disc.file("db/eeu.ctr");
    cty_ = disc.file("db/eeu.cty");
    rd_ = disc.file("db/eeu.rd");
    if (!ctr || !cty_ || !rd_) {
        error = "the disc lacks db/eeu.ctr, eeu.cty or eeu.rd";
        return false;
    }
    // countries
    std::vector<std::string> names;
    for (int64_t i = 0; kHeader + (i + 1) * kCtrRec <= static_cast<int64_t>(ctr.size); ++i) {
        const uint8_t* r = ctr.data + kHeader + i * kCtrRec;
        Country c;
        c.index = r[0];
        c.name = std::string(reinterpret_cast<const char*>(r + 1), strnlen(reinterpret_cast<const char*>(r + 1), 35));
        c.iso3 = std::string(reinterpret_cast<const char*>(r + 36), 3);
        c.iso2 = std::string(reinterpret_cast<const char*>(r + 39), 2);
        countries_.push_back(c);
        names.push_back(c.name);
    }
    rc_blob* joined = join(names);
    country_names_.reset(new NameList(rc_upper_sorted_unique(joined)));
    rc_blob_free(joined);

    // cities: country tags and representative points
    n_cty_ = (static_cast<int64_t>(cty_.size) - kHeader) / kCtyRec;
    const uint8_t* body = cty_.data + kHeader;
    cty_tag_.resize(static_cast<size_t>(n_cty_));
    cty_x_.resize(static_cast<size_t>(n_cty_));
    cty_y_.resize(static_cast<size_t>(n_cty_));
    for (int64_t i = 0; i < n_cty_; ++i) {
        const uint8_t* r = body + i * kCtyRec;
        cty_tag_[static_cast<size_t>(i)] = static_cast<uint16_t>(r[57] | (r[58] << 8));
        cty_x_[static_cast<size_t>(i)] = le32(r + 63);
        cty_y_[static_cast<size_t>(i)] = le32(r + 67);
    }
    cty_names_ = rc_fixed_names(body, n_cty_, kCtyRec, kCtyNameOff, kCtyNameSize, 1);

    // the search trees: then a city's country is its eeu.cal record's catalog id, and a country's
    // catalog id its rank among the disc's ISO alpha-3 codes (0 is Europe)
    Bytes cal = disc.file("db/eeu.cal");
    if (cal && cal.size > static_cast<size_t>(kHeader)) {
        cl_ = inflate_flat(disc.file("db/eeuz.cl"));
        ct_ = inflate_flat(disc.file("db/eeuz.ct"));
        rt_ = inflate_flat(disc.file("db/eeuz.rt"));
        rl_ = inflate_flat(disc.file("db/eeuz.rl"));
        prl_ = inflate_flat(disc.file("db/eeuz.prl"));
        trees_ = !cl_.empty() && !ct_.empty() && !rt_.empty() && !rl_.empty() && !prl_.empty();
    }
    if (trees_) {
        int64_t n_cal = (static_cast<int64_t>(cal.size) - kHeader) / 48;
        std::vector<uint16_t> cal_id(static_cast<size_t>(n_cal));
        for (int64_t i = 0; i < n_cal; ++i) {
            const uint8_t* r = cal.data + kHeader + i * 48;
            uint16_t id = static_cast<uint16_t>(r[0] | (r[1] << 8));
            cal_id[static_cast<size_t>(i)] = id;
            if (cal_tree_.size() <= id) cal_tree_.resize(id + 1u, UINT32_MAX);
            if (cal_tree_[id] == UINT32_MAX) cal_tree_[id] = static_cast<uint32_t>(le32(r + 40));
        }
        cty_cl_.resize(static_cast<size_t>(n_cty_));
        for (int64_t i = 0; i < n_cty_; ++i) {
            uint16_t c = cty_tag_[static_cast<size_t>(i)];
            cty_tag_[static_cast<size_t>(i)] = c < cal_id.size() ? cal_id[c] : 0xFFFF;
            cty_cl_[static_cast<size_t>(i)] = static_cast<uint32_t>(le32(body + i * kCtyRec + 59));
        }
        std::vector<std::string> iso3;
        for (const auto& c : countries_) iso3.push_back(c.iso3);
        std::sort(iso3.begin(), iso3.end());
        iso3.erase(std::unique(iso3.begin(), iso3.end()), iso3.end());
        for (auto& c : countries_) c.tag = static_cast<int>(std::lower_bound(iso3.begin(), iso3.end(), c.iso3) - iso3.begin()) + 1;
    }

    // tag -> country (the viewer's build_country_tag_map, for discs without the search
    // trees): each tag's median
    // representative point and script against the countries' reference points
    std::map<int, std::vector<int64_t>> by_tag;
    if (!trees_)
        for (int64_t i = 0; i < n_cty_; ++i) by_tag[cty_tag_[static_cast<size_t>(i)]].push_back(i);
    struct Stat { double x, y, cyr; };
    std::map<int, Stat> stats;
    for (auto& kv : by_tag) {
        std::vector<int32_t> xs, ys;
        for (int64_t i : kv.second) {
            xs.push_back(cty_x_[static_cast<size_t>(i)]);
            ys.push_back(cty_y_[static_cast<size_t>(i)]);
        }
        auto median = [](std::vector<int32_t>& v) {
            size_t m = v.size() / 2;
            std::nth_element(v.begin(), v.begin() + static_cast<long>(m), v.end());
            double hi = v[m];
            if (v.size() % 2) return hi / 1e5;
            double lo = *std::max_element(v.begin(), v.begin() + static_cast<long>(m));
            return (lo + hi) / 2e5;
        };
        int letters = 0, cyr = 0;
        for (size_t k = 0; k < kv.second.size() && k < 50; ++k) count_script(blob_item(cty_names_, kv.second[k]), letters, cyr);
        stats[kv.first] = {median(xs), median(ys), letters ? static_cast<double>(cyr) / letters : 0.0};
    }
    auto d2 = [](const Stat& s, std::pair<double, double> p) {
        return (s.x - p.first) * (s.x - p.first) + (s.y - p.second) * (s.y - p.second);
    };
    std::map<int, int> tag_country;   // tag -> index in countries_
    std::vector<bool> used(countries_.size(), false);
    // countries listed twice (same codes: Russia, Latin and Cyrillic): by script
    for (size_t a = 0; a < countries_.size(); ++a) {
        if (used[a]) continue;
        std::vector<size_t> group{a};
        for (size_t b = a + 1; b < countries_.size(); ++b)
            if (countries_[b].iso3 == countries_[a].iso3 && countries_[b].iso2 == countries_[a].iso2) group.push_back(b);
        if (group.size() < 2) continue;
        std::pair<double, double> ref;
        bool have = false;
        for (size_t g : group) {
            auto r = kRefCentroid.find(countries_[g].name);
            if (r != kRefCentroid.end()) { ref = r->second; have = true; break; }
        }
        if (!have) continue;
        std::vector<int> cand;
        for (auto& s : stats)
            if (!tag_country.count(s.first)) cand.push_back(s.first);
        std::sort(cand.begin(), cand.end(), [&](int x, int y) { return d2(stats[x], ref) < d2(stats[y], ref); });
        cand.resize(std::min(cand.size(), group.size()));
        for (size_t g : group)
            for (int t : cand)
                if (!tag_country.count(t) && (stats[t].cyr > 0.5) == is_cyrillic(countries_[g].name)) {
                    tag_country[t] = static_cast<int>(g);
                    used[g] = true;
                    break;
                }
    }
    // the rest: greedy nearest reference point
    struct Pair { double d; int tag; size_t c; };
    std::vector<Pair> pairs;
    for (auto& s : stats) {
        if (tag_country.count(s.first)) continue;
        for (size_t c = 0; c < countries_.size(); ++c) {
            if (used[c]) continue;
            auto r = kRefCentroid.find(countries_[c].name);
            if (r != kRefCentroid.end()) pairs.push_back({d2(s.second, r->second), s.first, c});
        }
    }
    std::sort(pairs.begin(), pairs.end(), [](const Pair& x, const Pair& y) { return x.d < y.d; });
    for (const Pair& p : pairs) {
        if (tag_country.count(p.tag) || used[p.c]) continue;
        tag_country[p.tag] = static_cast<int>(p.c);
        used[p.c] = true;
    }
    if (!trees_)
        for (auto& kv : tag_country) countries_[static_cast<size_t>(kv.second)].tag = kv.first;

    // roads: every record's coordinates
    n_rd_ = (static_cast<int64_t>(rd_.size) - kHeader) / kRdRec;
    rd_x_.resize(static_cast<size_t>(n_rd_));
    rd_y_.resize(static_cast<size_t>(n_rd_));
    std::vector<uint8_t> flags(static_cast<size_t>(n_rd_));
    rc_rd_scan(rd_.data + kHeader, n_rd_, rd_x_.data(), rd_y_.data(), flags.data());
    return true;
}

// --- queries -----------------------------------------------------------------------------------

const Country* AddressData::country_by_name(const std::string& upper_name) const {
    for (const auto& c : countries_)
        if (NameList::upper(trim(c.name)) == upper_name) return &c;
    return nullptr;
}

City AddressData::city_record(int64_t i) const {
    City c;
    if (i < 0 || i >= n_cty_) return c;
    const uint8_t* r = cty_.data + kHeader + i * kCtyRec;
    c.record = i;
    c.name = blob_item(cty_names_, i);
    c.lon_min = le32(r + 6) / 1e5;
    c.lat_min = le32(r + 10) / 1e5;
    c.lon_max = le32(r + 14) / 1e5;
    c.lat_max = le32(r + 18) / 1e5;
    c.lon = cty_x_[static_cast<size_t>(i)] / 1e5;
    c.lat = cty_y_[static_cast<size_t>(i)] / 1e5;
    return c;
}

City AddressData::nearest_city(double lon, double lat) const {
    int64_t best = -1;
    double bd = 1e300;
    const int64_t x = static_cast<int64_t>(std::llround(lon * 1e5)), y = static_cast<int64_t>(std::llround(lat * 1e5));
    double cosl = std::cos(lat * 3.14159265358979 / 180);
    for (int64_t i = 0; i < n_cty_; ++i) {
        double dx = (cty_x_[static_cast<size_t>(i)] - x) * cosl, dy = static_cast<double>(cty_y_[static_cast<size_t>(i)] - y);
        double d = dx * dx + dy * dy;
        if (d < bd) { bd = d; best = i; }
    }
    return city_record(best);
}

City AddressData::road_city(int64_t record) const {
    if (record < 0 || record >= n_rd_) return City();
    const uint8_t* r = rd_.data + kHeader + record * kRdRec;
    int64_t town = r[0] | r[1] << 8 | r[2] << 16;
    if (town >= n_cty_) return City();
    return city_record(town);
}

const Country* AddressData::road_country(int64_t record) const {
    if (record < 0 || record >= n_rd_) return nullptr;
    size_t row = rd_.data[kHeader + record * kRdRec + 3];
    return row < countries_.size() ? &countries_[row] : nullptr;
}

const Country* AddressData::country_at(double lon, double lat) const {
    City c = nearest_city(lon, lat);
    if (c.record < 0) return nullptr;
    int tag = cty_tag_[static_cast<size_t>(c.record)];
    for (const auto& k : countries_)
        if (k.tag == tag) return &k;
    return nullptr;
}

// A search tree's list range (its 12-byte header: first and last entry).
bool AddressData::tree_range(const std::vector<uint8_t>& tree, uint32_t off, uint32_t& first, uint32_t& last) const {
    if (static_cast<uint64_t>(off) + 12 > tree.size()) return false;
    first = static_cast<uint32_t>(le32(tree.data() + off));
    last = static_cast<uint32_t>(le32(tree.data() + off + 4));
    return last >= first;
}

// A street list entry's name in eeuz.prl.
std::string AddressData::prl_name(uint32_t e) const {
    if (12ull * e + 12 > rl_.size()) return std::string();
    uint32_t o = static_cast<uint32_t>(le32(rl_.data() + 12ull * e + 7));
    if (o >= prl_.size()) return std::string();
    const char* s = reinterpret_cast<const char*>(prl_.data() + o);
    return std::string(s, strnlen(s, prl_.size() - o));
}

const NameList& AddressData::city_names(const Country& c) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = city_names_.find(c.tag);
    if (it != city_names_.end()) return *it->second;
    std::vector<std::string> parts;
    uint32_t first, last;
    if (trees_) {   // the country's city tree: its city list entries
        if (c.tag >= 0 && static_cast<size_t>(c.tag) < cal_tree_.size() && tree_range(ct_, cal_tree_[static_cast<size_t>(c.tag)], first, last))
            for (uint32_t e = first; e <= last && 54ull * e + 54 <= cl_.size(); ++e) {
                const char* n = reinterpret_cast<const char*>(cl_.data() + 54ull * e + 4);
                parts.push_back(place_part(std::string(n, strnlen(n, 46))));
            }
    } else {
        for (int64_t i = 0; i < n_cty_; ++i)
            if (cty_tag_[static_cast<size_t>(i)] == c.tag) parts.push_back(place_part(blob_item(cty_names_, i)));
    }
    rc_blob* joined = join(parts);
    NameList* list = new NameList(rc_upper_sorted_unique(joined));
    rc_blob_free(joined);
    return *city_names_.emplace(c.tag, std::unique_ptr<NameList>(list)).first->second;
}

City AddressData::city(const Country& c, const std::string& upper_name) {
    uint32_t lo, hi;
    if (trees_ && c.tag >= 0 && static_cast<size_t>(c.tag) < cal_tree_.size() && tree_range(ct_, cal_tree_[static_cast<size_t>(c.tag)], lo, hi)) {
        int64_t any = -1;
        for (uint32_t e = lo; e <= hi && 54ull * e + 54 <= cl_.size(); ++e) {
            const char* n = reinterpret_cast<const char*>(cl_.data() + 54ull * e + 4);
            std::string full(n, strnlen(n, 46));
            if (NameList::upper(place_part(full)) != upper_name) continue;
            int64_t rec = le32(cl_.data() + 54ull * e);
            if (full.find(',') == std::string::npos) return city_record(rec);   // the place itself
            if (any < 0) any = rec;
        }
        return city_record(any);
    }
    int64_t first = -1;
    for (int64_t i = 0; i < n_cty_; ++i) {
        if (cty_tag_[static_cast<size_t>(i)] != c.tag) continue;
        std::string part = place_part(blob_item(cty_names_, i));
        if (part.size() != upper_name.size() && part.size() * 2 < upper_name.size()) continue;
        if (NameList::upper(part) == upper_name) {
            // several records can carry the place's name ("SOFIA", "SOFIA, ..."): the
            // one without a parent place is the place itself
            if (blob_item(cty_names_, i).find(',') == std::string::npos) return city_record(i);
            if (first < 0) first = i;
        }
    }
    return city_record(first);
}

const NameList& AddressData::street_names(const City& city) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = street_names_.find(city.record);
    if (it != street_names_.end()) return *it->second;
    if (trees_) {   // the city's street tree: its street list entries' natural names
        std::vector<std::string> names;
        uint32_t lo, hi;
        if (city.record >= 0 && city.record < n_cty_) {
            uint32_t e = cty_cl_[static_cast<size_t>(city.record)];
            if (54ull * e + 54 <= cl_.size() && tree_range(rt_, static_cast<uint32_t>(le32(cl_.data() + 54ull * e + 50)), lo, hi))
                for (uint32_t k = lo; k <= hi; ++k) {
                    std::string n = prl_name(k);
                    if (!n.empty() && n.find(';') == std::string::npos) names.push_back(n);   // not the "core;rest" variants
                }
        }
        rc_blob* joined = join(names);
        NameList* list = new NameList(rc_upper_sorted_unique(joined));
        rc_blob_free(joined);
        return *street_names_.emplace(city.record, std::unique_ptr<NameList>(list)).first->second;
    }
    std::vector<int64_t> ids;
    const int32_t x0 = static_cast<int32_t>((city.lon_min - kStreetPad) * 1e5), x1 = static_cast<int32_t>((city.lon_max + kStreetPad) * 1e5);
    const int32_t y0 = static_cast<int32_t>((city.lat_min - kStreetPad) * 1e5), y1 = static_cast<int32_t>((city.lat_max + kStreetPad) * 1e5);
    for (int64_t i = 0; i < n_rd_; ++i) {
        int32_t x = rd_x_[static_cast<size_t>(i)], y = rd_y_[static_cast<size_t>(i)];
        if (x >= x0 && x <= x1 && y >= y0 && y <= y1) ids.push_back(i);
    }
    rc_blob* names = rc_record_names(rd_.data + kHeader, n_rd_, kRdRec, kRdNameOff, kRdNameSize, ids.data(),
                                     static_cast<int64_t>(ids.size()));
    NameList* list = new NameList(rc_upper_sorted_unique(names));
    rc_blob_free(names);
    return *street_names_.emplace(city.record, std::unique_ptr<NameList>(list)).first->second;
}

std::string AddressData::road_name(int64_t record) const {
    if (record < 0 || record >= n_rd_) return std::string();
    rc_blob* b = rc_record_names(rd_.data + kHeader, n_rd_, kRdRec, kRdNameOff, kRdNameSize, &record, 1);
    std::string s = rc_blob_count(b) ? blob_item(b, 0) : std::string();
    rc_blob_free(b);
    s = trim(s);
    // an unnamed road's record is named "[<record number>]" (the original discs, and the OSM
    // builder's): no name to show
    if (s.size() > 2 && s.front() == '[' && s.back() == ']' &&
        s.find_first_not_of("0123456789", 1) == s.size() - 1)
        return std::string();
    return s;
}

std::vector<StreetPoint> AddressData::street_points(const City& city, const std::string& upper_name) {
    std::vector<StreetPoint> out;
    if (trees_) {   // the city's street list entries of that name: their road records
        uint32_t lo, hi;
        if (city.record < 0 || city.record >= n_cty_) return out;
        uint32_t e = cty_cl_[static_cast<size_t>(city.record)];
        if (54ull * e + 54 > cl_.size() || !tree_range(rt_, static_cast<uint32_t>(le32(cl_.data() + 54ull * e + 50)), lo, hi)) return out;
        for (uint32_t k = lo; k <= hi; ++k) {
            if (NameList::upper(prl_name(k)) != upper_name) continue;
            int64_t rd = le32(rl_.data() + 12ull * k);
            if (rd < 0 || rd >= n_rd_) continue;
            out.push_back({rd, rd_x_[static_cast<size_t>(rd)] / 1e5, rd_y_[static_cast<size_t>(rd)] / 1e5});
        }
        return out;
    }
    const int32_t x0 = static_cast<int32_t>((city.lon_min - kStreetPad) * 1e5), x1 = static_cast<int32_t>((city.lon_max + kStreetPad) * 1e5);
    const int32_t y0 = static_cast<int32_t>((city.lat_min - kStreetPad) * 1e5), y1 = static_cast<int32_t>((city.lat_max + kStreetPad) * 1e5);
    std::vector<int64_t> ids;
    for (int64_t i = 0; i < n_rd_; ++i) {
        int32_t x = rd_x_[static_cast<size_t>(i)], y = rd_y_[static_cast<size_t>(i)];
        if (x >= x0 && x <= x1 && y >= y0 && y <= y1) ids.push_back(i);
    }
    if (ids.empty()) return out;
    rc_blob* names = rc_record_names(rd_.data + kHeader, n_rd_, kRdRec, kRdNameOff, kRdNameSize, ids.data(),
                                     static_cast<int64_t>(ids.size()));
    rc_blob* up = rc_fold(names, 1);
    for (int64_t k = 0; k < rc_blob_count(up); ++k)
        if (trim(blob_item(up, k)) == upper_name)
            out.push_back({ids[static_cast<size_t>(k)], rd_x_[static_cast<size_t>(ids[static_cast<size_t>(k)])] / 1e5,
                           rd_y_[static_cast<size_t>(ids[static_cast<size_t>(k)])] / 1e5});
    rc_blob_free(up);
    rc_blob_free(names);
    return out;
}

int64_t AddressData::nearest_road(double lon, double lat, double max_deg) const {
    const int32_t x = static_cast<int32_t>(std::lround(lon * 1e5)), y = static_cast<int32_t>(std::lround(lat * 1e5));
    const int32_t r = static_cast<int32_t>(max_deg * 1e5);
    double cosl = std::cos(lat * 3.14159265358979 / 180);
    int64_t best = -1;
    double bd = 1e300;
    for (int64_t i = 0; i < n_rd_; ++i) {
        int32_t dx = rd_x_[static_cast<size_t>(i)] - x, dy = rd_y_[static_cast<size_t>(i)] - y;
        if (dx > r || dx < -r || dy > r || dy < -r) continue;
        double d = dx * cosl * dx * cosl + static_cast<double>(dy) * dy;
        if (d < bd && !road_name(i).empty()) { bd = d; best = i; }
    }
    return best;
}

void AddressData::load_house_numbers() {
    Bytes prd = disc_->file("db/eeuz.prd");
    if (!prd || prd.size < 16 || std::memcmp(prd.data, "zip", 3) != 0) return;
    uint32_t block = static_cast<uint32_t>(le32(prd.data + 4)), total = static_cast<uint32_t>(le32(prd.data + 8));
    int64_t n_blocks = (static_cast<int64_t>(total) + block - 1) / block;
    std::vector<uint32_t> offsets(static_cast<size_t>(n_blocks + 1));
    std::memcpy(offsets.data(), prd.data + 16, offsets.size() * 4);
    unsigned threads = std::max(1u, std::thread::hardware_concurrency());
    rc_ints* r = rc_prd_ranges(prd.data, offsets.data(), n_blocks, block, total, kHeader, static_cast<int32_t>(threads));
    if (!r) return;
    int64_t rows, cols;
    rc_ints_shape(r, &rows, &cols);
    const int64_t* d = rc_ints_data(r);
    std::lock_guard<std::mutex> lock(hn_mutex_);
    hn_id_.assign(d, d + rows);
    hn_lo_.assign(d + rows, d + 2 * rows);
    hn_hi_.assign(d + 2 * rows, d + 3 * rows);
    hn_ready_ = true;
    rc_ints_free(r);
}

std::vector<HouseRange> AddressData::house_ranges(const std::vector<StreetPoint>& street) {
    std::vector<HouseRange> out;
    std::lock_guard<std::mutex> lock(hn_mutex_);
    if (!hn_ready_) return out;
    for (const StreetPoint& p : street) {
        auto it = std::lower_bound(hn_id_.begin(), hn_id_.end(), p.record);
        if (it == hn_id_.end() || *it != p.record) continue;
        size_t k = static_cast<size_t>(it - hn_id_.begin());
        out.push_back({hn_lo_[k], hn_hi_[k], p.lon, p.lat});
    }
    std::sort(out.begin(), out.end(), [](const HouseRange& a, const HouseRange& b) { return a.lo < b.lo; });
    return out;
}

}  // namespace nav
