// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "edb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "poi.h"
#include "rns510core.h"

namespace nav {

// --- entities ---------------------------------------------------------------------------------

namespace {
void put_be(std::string& out, uint64_t v, int n) {
    for (int k = n - 1; k >= 0; --k) out.push_back(static_cast<char>((v >> (8 * k)) & 0xFF));
}
int bytes_for(uint64_t v) {
    int n = 1;
    while (n < 8 && v >= (uint64_t{1} << (8 * n))) ++n;
    return n;
}
}  // namespace

void EntityWriter::null_() { out_.push_back(static_cast<char>(0x20)); }
void EntityWriter::boolean(bool v) { out_.push_back(static_cast<char>(v ? 0x25 : 0x24)); }

void EntityWriter::integer(int64_t value) {
    bool neg = value < 0;
    uint64_t v = neg ? static_cast<uint64_t>(-1 - value) : static_cast<uint64_t>(value);
    if (value >= INT32_MIN && value <= INT32_MAX) {   // addInt
        if (v < 16) { out_.push_back(static_cast<char>((neg ? 0x50 : 0x40) + v)); return; }
        int n = std::min(bytes_for(v), 4);
        out_.push_back(static_cast<char>((neg ? 0x84 : 0x80) + (n - 1)));
        put_be(out_, v, n);
        return;
    }
    int n = bytes_for(v);   // addLong
    out_.push_back(static_cast<char>((neg ? 0xA8 : 0xA0) + (n - 1)));
    put_be(out_, v, n);
}

void EntityWriter::real(double v) {
    if (v == 0) { out_.push_back(static_cast<char>(0x28)); return; }
    uint64_t bits;
    std::memcpy(&bits, &v, sizeof bits);
    out_.push_back(static_cast<char>(0x11));
    put_be(out_, bits, 8);
}

void EntityWriter::sized(uint8_t small_base, uint8_t small_max, uint8_t long_base, const std::string& v, uint8_t empty) {
    size_t n = v.size();
    if (n == 0) {
        out_.push_back(static_cast<char>(empty));
    } else if (n <= small_max) {
        out_.push_back(static_cast<char>(small_base + n));
    } else if (n < 256) {
        out_.push_back(static_cast<char>(long_base));
        put_be(out_, n, 1);
    } else if (n < 65536) {
        out_.push_back(static_cast<char>(long_base + 1));
        put_be(out_, n, 2);
    } else {
        out_.push_back(static_cast<char>(long_base + 2));
        put_be(out_, n, 4);
    }
    out_ += v;
}

void EntityWriter::str(const std::string& v) { sized(0xBF, 15, 0x00, v, 0x21); }
void EntityWriter::blob(const std::string& v) { sized(0xCF, 15, 0x04, v, 0x22); }
void EntityWriter::raw(const std::string& entity) { sized(0xDF, 16, 0x08, entity, 0x23); }

void EntityWriter::coordinate(double lat, double lon) {
    // Coordinate: 2^32 units per full turn (radiantToInternal), offset by 2^31 on the wire
    auto internal = [](double deg) {
        return static_cast<int32_t>(static_cast<int64_t>(std::llround(deg / 360.0 * 4294967296.0)));
    };
    out_.push_back(static_cast<char>(0x12));
    put_be(out_, static_cast<uint32_t>(internal(lat)) ^ 0x80000000u, 4);
    put_be(out_, static_cast<uint32_t>(internal(lon)) ^ 0x80000000u, 4);
}

void EntityWriter::distance(int64_t value) {
    if (value == 0) { out_.push_back(static_cast<char>(0x26)); return; }
    bool neg = value < 0;
    uint64_t v = neg ? static_cast<uint64_t>(-1 - value) : static_cast<uint64_t>(value);
    int n = std::min(bytes_for(v), 4);
    out_.push_back(static_cast<char>((neg ? 0x8C : 0x88) + (n - 1)));
    put_be(out_, v, n);
}

void entity_coordinate(const EntityItem& it, double& lat, double& lon) {
    lat = lon = 0;
    if (it.kind != EntityItem::Coord || it.s.size() < 8) return;
    auto at = [&](size_t k) {
        uint32_t v = 0;
        for (size_t j = 0; j < 4; ++j) v = (v << 8) | static_cast<uint8_t>(it.s[k + j]);
        return static_cast<int32_t>(v ^ 0x80000000u);
    };
    lat = at(0) * 360.0 / 4294967296.0;
    lon = at(4) * 360.0 / 4294967296.0;
}

void EntityWriter::open() { scopes_.push_back(out_.size()); }

void EntityWriter::close() {
    if (scopes_.empty()) return;
    size_t start = scopes_.back();
    scopes_.pop_back();
    std::string body = out_.substr(start);
    out_.resize(start);
    raw(body);
}

std::vector<EntityItem> entity_items(const std::string& e) {
    std::vector<EntityItem> out;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(e.data());
    size_t n = e.size(), k = 0;
    auto be = [&](size_t at, size_t len) {
        uint64_t v = 0;
        for (size_t j = 0; j < len; ++j) v = (v << 8) | p[at + j];
        return v;
    };
    while (k < n) {
        uint8_t t = p[k++];
        EntityItem it;
        size_t len = 0;
        if (t & 0x80) {
            if (t & 0x40) {   // short string / blob / entity
                len = (t & 15u) + 1;
                uint8_t kind = t & 48;
                it.kind = kind == 0 ? EntityItem::Str : kind == 16 ? EntityItem::Blob : EntityItem::Ent;
                if (kind == 48) break;
                if (k + len > n) break;
                it.s.assign(e, k, len);
            } else if (t & 0x20) {   // long
                len = (t & 7u) + 1;
                if (k + len > n) break;
                uint64_t v = be(k, len);
                it.kind = EntityItem::Long;
                it.i = (t & 8) ? -1 - static_cast<int64_t>(v) : static_cast<int64_t>(v);
            } else {   // int or distance
                len = (t & 3u) + 1;
                if (k + len > n) break;
                uint64_t v = be(k, len);
                it.kind = (t & 8) ? EntityItem::Distance : EntityItem::Int;
                it.i = (t & 4) ? -1 - static_cast<int64_t>(v) : static_cast<int64_t>(v);
            }
        } else if (t >= 32) {
            switch (t & 112) {
                case 32:
                    switch (t & 15) {
                        case 0: it.kind = EntityItem::Null; break;
                        case 1: it.kind = EntityItem::Str; break;
                        case 2: it.kind = EntityItem::Blob; break;
                        case 3: it.kind = EntityItem::Ent; break;
                        case 4: it.kind = EntityItem::Bool; it.i = 0; break;
                        case 5: it.kind = EntityItem::Bool; it.i = 1; break;
                        case 6: it.kind = EntityItem::Distance; break;
                        case 7: it.kind = EntityItem::Float; break;
                        case 8: it.kind = EntityItem::Double; break;
                        default: return out;
                    }
                    break;
                case 64: it.kind = EntityItem::Int; it.i = t - 64; break;
                case 80: it.kind = EntityItem::Int; it.i = -1 - (t - 80); break;
                case 96: it.kind = EntityItem::Long; it.i = t - 96; break;
                case 112: it.kind = EntityItem::Long; it.i = -1 - (t - 112); break;
                default: return out;
            }
        } else if (t >= 16) {
            static const size_t kLen[4] = {4, 8, 8, 16};
            len = kLen[t & 3];
            if ((t & 12) || k + len > n) break;
            it.kind = (t & 3) == 0 ? EntityItem::Float : (t & 3) == 1 ? EntityItem::Double : (t & 3) == 2 ? EntityItem::Coord : EntityItem::Rect;
            it.s.assign(e, k, len);
        } else {   // string / blob / entity with a 1, 2, 4 or 8 byte length
            static const size_t kSize[4] = {1, 2, 4, 8};
            size_t ls = kSize[t & 3];
            if (k + ls > n || (t & 12) == 12) break;
            len = static_cast<size_t>(be(k, ls));
            k += ls;
            if (k + len > n) break;
            uint8_t kind = t & 12;
            it.kind = kind == 0 ? EntityItem::Str : kind == 4 ? EntityItem::Blob : EntityItem::Ent;
            it.s.assign(e, k, len);
        }
        k += len;
        out.push_back(std::move(it));
    }
    return out;
}

// --- the database -----------------------------------------------------------------------------

namespace {

// One query's rows.
struct Rows {
    rc_rows* r = nullptr;
    int64_t n = 0, cols = 0;
    const int8_t* types = nullptr;
    const int64_t* ints = nullptr;
    const double* floats = nullptr;
    const int64_t* off = nullptr;
    const char* data = nullptr;

    Rows(rc_db* db, const std::string& sql) : r(rc_db_query(db, sql.c_str(), nullptr, 0)) {
        if (!r) return;
        rc_rows_shape(r, &n, &cols);
        types = rc_rows_types(r);
        ints = rc_rows_ints(r);
        floats = rc_rows_floats(r);
        off = rc_rows_offsets(r);
        data = rc_rows_data(r);
    }
    ~Rows() { if (r) rc_rows_free(r); }
    Rows(const Rows&) = delete;
    Rows& operator=(const Rows&) = delete;

    int type(int64_t row, int64_t col) const { return types[row * cols + col]; }
    int64_t integer(int64_t row, int64_t col) const { return ints[row * cols + col]; }
    std::string bytes(int64_t row, int64_t col) const {
        int64_t k = row * cols + col;
        return std::string(data + off[k], data + off[k + 1]);
    }
    // the cell as an entity element: NULL, integer, float (as a double), text or blob
    void put(EntityWriter& w, int64_t row, int64_t col) const {
        int64_t k = row * cols + col;
        switch (types[k]) {
            case 1: w.integer(ints[k]); break;
            case 2: w.real(floats[k]); break;
            case 3: w.str(bytes(row, col)); break;
            case 4: w.blob(bytes(row, col)); break;
            default: w.null_();
        }
    }
};

// "a, b, c" of the ids, or "" (every row)
std::string id_list(const std::vector<int64_t>& ids) {
    std::ostringstream s;
    for (size_t k = 0; k < ids.size(); ++k) s << (k ? ", " : "") << ids[k];
    return s.str();
}

std::string where_in(const std::string& column, const std::vector<int64_t>& ids, const char* lead = " WHERE ") {
    return ids.empty() ? std::string() : lead + column + " IN (" + id_list(ids) + ")";
}

// a parameter: the ints in it (an id list), or none
std::vector<int64_t> ints_of(const std::map<int32_t, std::string>& params, int32_t index) {
    std::vector<int64_t> out;
    auto it = params.find(index);
    if (it == params.end()) return out;
    for (const EntityItem& e : entity_items(it->second))
        if (e.kind == EntityItem::Int || e.kind == EntityItem::Long) out.push_back(e.i);
    return out;
}

// attribute flags (parameter 1): bit 16 the base row, bit t-1 the extra attributes of type t
bool wants(int64_t flags, int type) { return (flags >> (type - 1)) & 1; }

}  // namespace

Edb::~Edb() {
    if (db_) rc_db_close(db_);
}

bool Edb::open(Disc& disc, std::string& error) {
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
    db_ = db;
    return true;
}

bool Edb::execute(const std::string& name, const std::map<int32_t, std::string>& params, int32_t steps,
                  std::string& rows, std::string& error) {
    std::lock_guard<std::mutex> lock(m_);
    if (!db_) { error = "no database"; return false; }
    std::vector<int64_t> ids = ints_of(params, 0);
    std::vector<int64_t> f = ints_of(params, 1);
    int64_t flags = f.empty() ? 0 : f[0];
    EntityWriter w;
    error_.clear();
    note_.clear();
    bool ok;
    if (name == "GetLanguageAttributes") ok = languages(ids, flags, w);
    else if (name == "GetCategoryAttributes") ok = categories(ids, flags, w);
    else if (name == "GetIconAttributes") ok = icons(ids, w);
    else if (name == "GetPoiPartitionAttributes") ok = partitions(ids, flags, w);
    else if (name == "GetDatabaseAttributes") ok = database_attributes(w);
    else if (name == "GetPoisAroundPoint") ok = pois_around(params, steps, w);
    else if (name == "GetPoiAttributes") ok = poi_attributes(ids, flags, w);
    else { error = "statement " + name + " is not answered here"; return false; }
    if (!ok) { error = error_.empty() ? std::string(rc_db_error(db_)) : error_; return false; }
    rows = w.bytes();
    return true;
}

// [Language_ID, IsoLanguageCode, Language_String_ID] (LanguageResultInfo)
bool Edb::languages(const std::vector<int64_t>& ids, int64_t, EntityWriter& w) {
    Rows r(db_, "SELECT Language_ID, IsoLanguageCode, Language_String_ID FROM Language_BaseAttributes" + where_in("Language_ID", ids));
    if (!r.r) return false;
    for (int64_t i = 0; i < r.n; ++i) {
        w.open();
        for (int c = 0; c < 3; ++c) r.put(w, i, c);
        w.close();
    }
    return true;
}

// [Category_ID, Icon_ID, Name_String_ID, name, sortorder, brand, {1, parent}..., {2, child}...,
//  {3, partition}..., {5, Language_ID, Translation_String_ID, translation}...] (CategoryResultDetailedInfo)
bool Edb::categories(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w) {
    Rows base(db_,
              "SELECT c.Category_ID, c.Icon_ID, c.Name_String_ID, s.Value, c.sortorder, c.brand FROM Category_BaseAttributes c "
              "LEFT JOIN String_BaseAttributes s ON s.String_ID = c.Name_String_ID" + where_in("c.Category_ID", ids));
    if (!base.r) return false;
    std::multimap<int64_t, int64_t> parents, children, parts;
    if (wants(flags, 1) || wants(flags, 2)) {
        Rows rel(db_, "SELECT Category_ID, Parent_Category_ID FROM Category_ParentCategory_Relation");
        if (!rel.r) return false;
        for (int64_t i = 0; i < rel.n; ++i) {
            parents.emplace(rel.integer(i, 0), rel.integer(i, 1));
            children.emplace(rel.integer(i, 1), rel.integer(i, 0));
        }
    }
    if (wants(flags, 3)) {
        Rows rel(db_, "SELECT Category_ID, PoiPartition_ID FROM PoiPartition_Category_Relation");
        if (!rel.r) return false;
        for (int64_t i = 0; i < rel.n; ++i) parts.emplace(rel.integer(i, 0), rel.integer(i, 1));
    }
    struct Translation { int64_t language, string_id; std::string text; };
    std::multimap<int64_t, Translation> translations;
    if (wants(flags, 5)) {
        Rows t(db_,
               "SELECT c.Category_ID, t.Language_ID, t.Translation_String_ID, s.Value FROM Category_BaseAttributes c "
               "JOIN String_TranslationString_Relation t ON t.String_ID = c.Name_String_ID "
               "LEFT JOIN String_BaseAttributes s ON s.String_ID = t.Translation_String_ID");
        if (!t.r) return false;
        for (int64_t i = 0; i < t.n; ++i)
            translations.emplace(t.integer(i, 0), Translation{t.integer(i, 1), t.integer(i, 2), t.bytes(i, 3)});
    }
    auto pairs = [&](const std::multimap<int64_t, int64_t>& m, int64_t id, int type) {
        auto range = m.equal_range(id);
        for (auto it = range.first; it != range.second; ++it) {
            w.open();
            w.integer(type);
            w.integer(it->second);
            w.close();
        }
    };
    for (int64_t i = 0; i < base.n; ++i) {
        int64_t id = base.integer(i, 0);
        w.open();
        for (int c = 0; c < 6; ++c) base.put(w, i, c);
        if (wants(flags, 1)) pairs(parents, id, 1);
        if (wants(flags, 2)) pairs(children, id, 2);
        if (wants(flags, 3)) pairs(parts, id, 3);
        auto range = translations.equal_range(id);
        for (auto it = range.first; it != range.second; ++it) {
            w.open();
            w.integer(5);
            w.integer(it->second.language);
            w.integer(it->second.string_id);
            w.str(it->second.text);
            w.close();
        }
        w.close();
    }
    return true;
}

// [Icon_ID, null, null, {1, null, null, x, y, w, h, HotSpotX, HotSpotY, PNG}] (IconResultDetailedInfo);
// the 2D day images
bool Edb::icons(const std::vector<int64_t>& ids, EntityWriter& w) {
    Rows r(db_,
           "SELECT ib.Image_ID, ibba.x, ibba.y, ibba.w, ibba.h, ibba.HotSpotX, ibba.HotSpotY, ibba.ImageData "
           "FROM Image_BaseAttributes AS ib "
           "LEFT JOIN Image_ImageBlob_Relation AS iir ON ib.Image_ID = iir.Image_ID "
           "LEFT JOIN ImageSet_BaseAttributes AS iba ON iba.ImageSet_ID = iir.ImageSet_ID "
           "LEFT JOIN String_BaseAttributes AS sba ON sba.String_ID = iba.Name_String_ID "
           "LEFT JOIN ImageBlob_BaseAttributes AS ibba ON ibba.ImageBlob_ID = iir.ImageBlob_ID "
           "WHERE sba.Value = '2D.34.39.PNG.Day'" + where_in("ib.Image_ID", ids, " AND "));
    if (!r.r) return false;
    for (int64_t i = 0; i < r.n; ++i) {
        w.open();
        r.put(w, i, 0);
        w.null_();
        w.null_();
        w.open();
        w.integer(1);
        w.null_();
        w.null_();
        for (int c = 1; c < 8; ++c) r.put(w, i, c);
        w.close();
        w.close();
    }
    return true;
}

// [PoiPartition_ID, Icon_ID, {1, LpgAvailable, MapZoomLevel, MapPriority, AlertDistance}, {2, Category_ID}...]
// (CategoryResultPartitionAttributesInfo)
bool Edb::partitions(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w) {
    Rows r(db_,
           "SELECT PoiPartition_ID, Icon_ID, LpgAvailable, MapZoomLevel, MapPriority, AlertDistance FROM PoiPartition_BaseAttributes" +
               where_in("PoiPartition_ID", ids));
    if (!r.r) return false;
    std::multimap<int64_t, int64_t> cats;
    if (wants(flags, 2)) {
        Rows rel(db_, "SELECT PoiPartition_ID, Category_ID FROM PoiPartition_Category_Relation");
        if (!rel.r) return false;
        for (int64_t i = 0; i < rel.n; ++i) cats.emplace(rel.integer(i, 0), rel.integer(i, 1));
    }
    for (int64_t i = 0; i < r.n; ++i) {
        w.open();
        r.put(w, i, 0);
        r.put(w, i, 1);
        if (wants(flags, 1)) {
            w.open();
            w.integer(1);
            if (r.type(i, 2) == 1) w.boolean(r.integer(i, 2) != 0);
            else w.null_();
            for (int c = 3; c < 6; ++c) r.put(w, i, c);
            w.close();
        }
        auto range = cats.equal_range(r.integer(i, 0));
        for (auto it = range.first; it != range.second; ++it) {
            w.open();
            w.integer(2);
            w.integer(it->second);
            w.close();
        }
        w.close();
    }
    return true;
}

namespace {
// a name as shown: the Latin form (a local script form follows a tab)
std::string latin(std::string s) {
    size_t tab = s.find('\t');
    if (tab != std::string::npos) s.resize(tab);
    return s;
}
std::string upper(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}
std::string digits(const std::string& s) {
    std::string d;
    for (char c : s) if (c >= '0' && c <= '9') d.push_back(c);
    return d;
}
// a filter as the HMI sends it: an SQL LIKE pattern ("%text%"), ASCII case ignored;
// '%' any run of characters, '_' one character
bool like(const std::string& text, const std::string& pattern) {
    std::string t = upper(text), p = upper(pattern);
    size_t ti = 0, pi = 0, star = std::string::npos, mark = 0;
    while (ti < t.size()) {
        if (pi < p.size() && (p[pi] == '_' || p[pi] == t[ti])) { ++ti; ++pi; }
        else if (pi < p.size() && p[pi] == '%') { star = pi++; mark = ti; }
        else if (star != std::string::npos) { pi = star + 1; ti = ++mark; }
        else return false;
    }
    while (pi < p.size() && p[pi] == '%') ++pi;
    return pi == p.size();
}
std::string param_str(const std::map<int32_t, std::string>& params, int32_t index) {
    auto it = params.find(index);
    if (it == params.end()) return std::string();
    for (const EntityItem& e : entity_items(it->second))
        if (e.kind == EntityItem::Str) return e.s;
    return std::string();
}
}  // namespace

// GetPoisAroundPoint: parameters 0 the point (a coordinate), 1 the partitions, 2 the radius
// (a distance, decimetres), 6 the filter (1 name, 2 phone, 3 both), 7 / 8 its values; the
// nearest `steps` POIs: [distance, Poi_ID, coordinate, PoiPartition_ID, Name_String_ID, name]
// (PoiResultBasicInfo), then the distance searched to (SearchHandler.takePOISearchResultsAroundPoint)
bool Edb::pois_around(const std::map<int32_t, std::string>& params, int32_t steps, EntityWriter& w) {
    if (!pois_ || !pois_->ready()) { error_ = "the POIs are still loading"; return false; }
    double lat = 0, lon = 0;
    auto p0 = params.find(0);
    if (p0 != params.end())
        for (const EntityItem& e : entity_items(p0->second))
            if (e.kind == EntityItem::Coord) entity_coordinate(e, lat, lon);
    std::vector<int64_t> parts = ints_of(params, 1);
    std::sort(parts.begin(), parts.end());
    int64_t radius_dm = 2000000;
    auto p2 = params.find(2);
    if (p2 != params.end())
        for (const EntityItem& e : entity_items(p2->second))
            if (e.kind == EntityItem::Distance || e.kind == EntityItem::Int) radius_dm = e.i;
    std::vector<int64_t> ft = ints_of(params, 6);
    int64_t filter = ft.empty() ? 0 : ft[0];
    std::string name_filter, phone_filter;
    if (filter == 1 || filter == 3) name_filter = param_str(params, 7);
    if (filter == 2) phone_filter = param_str(params, 7);
    if (filter == 3) phone_filter = param_str(params, 8);
    size_t want = steps > 0 ? static_cast<size_t>(steps) : 200;

    std::vector<std::pair<double, int64_t>> near = pois_->around(lat, lon, radius_dm / 10.0, parts);
    char note[160];
    snprintf(note, sizeof note, "around %.5f, %.5f within %.1f km, %zu partitions: %zu POIs", lat, lon, radius_dm / 1e4,
             parts.size(), near.size());
    note_ = note;
    struct Hit { double d; int64_t index, name_id; std::string name; };
    std::vector<Hit> hits;
    constexpr size_t kBatch = 2000;
    for (size_t k = 0; k < near.size() && hits.size() < want; k += kBatch) {
        size_t end = std::min(near.size(), k + kBatch);
        if (name_filter.empty() && phone_filter.empty()) end = std::min(end, k + (want - hits.size()));
        std::vector<int64_t> ids;
        std::map<int64_t, size_t> at;   // Poi_ID -> position in near
        for (size_t j = k; j < end; ++j) {
            int64_t id = pois_->id(near[j].second);
            ids.push_back(id);
            at[id] = j;
        }
        Rows r(db_, "SELECT b.Poi_ID, b.Name_String_ID, ifnull(b.Name, s.Value), b.PhoneNumber FROM Poi_BaseAttributes b "
                    "LEFT JOIN String_BaseAttributes s ON s.String_ID = b.Name_String_ID WHERE b.Poi_ID IN (" + id_list(ids) + ")");
        if (!r.r) return false;
        std::vector<Hit> batch;
        for (int64_t i = 0; i < r.n; ++i) {
            std::string name = latin(r.bytes(i, 2));
            if (!name_filter.empty() && !like(name, name_filter)) continue;
            if (!phone_filter.empty() && !like(r.bytes(i, 3), phone_filter) && !like(digits(r.bytes(i, 3)), phone_filter)) continue;
            size_t j = at[r.integer(i, 0)];
            batch.push_back({near[j].first, near[j].second, r.type(i, 1) == 1 ? r.integer(i, 1) : -1, name});
        }
        std::sort(batch.begin(), batch.end(), [](const Hit& a, const Hit& b) { return a.d < b.d; });
        for (Hit& h : batch) {
            if (hits.size() >= want) break;
            hits.push_back(std::move(h));
        }
    }
    for (const Hit& h : hits) {
        size_t s = static_cast<size_t>(h.index);
        w.open();
        w.distance(static_cast<int64_t>(h.d * 10));
        w.integer(pois_->id(h.index));
        w.coordinate(pois_->lat()[s], pois_->lon()[s]);
        w.integer(pois_->partition()[s]);
        if (h.name_id >= 0) w.integer(h.name_id);
        else w.null_();
        w.str(h.name);
        w.close();
    }
    w.distance(hits.size() >= want && !hits.empty() ? static_cast<int64_t>(hits.back().d * 10) : radius_dm);
    return true;
}

// GetPoiAttributes: [Poi_ID, PoiPartition_ID, coordinate, Name_String_ID, name, {1, HouseNumber,
// Street, Village, City, Region, Country, IsoCountry, PhoneNumber: each String_ID and text}]
// (PoiResultDetailedInfo)
bool Edb::poi_attributes(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w) {
    if (ids.empty()) return true;
    static const char* const kAddress[] = {"HouseNumber", "Street", "Village", "City", "Region", "Country", "IsoCountry", "PhoneNumber"};
    std::string cols, joins;
    for (int k = 0; k < 8; ++k) {
        std::string t = "s" + std::to_string(k), c = std::string("a.") + kAddress[k] + "_String_ID";
        cols += ", " + c + ", " + t + ".Value";
        joins += " LEFT JOIN String_BaseAttributes " + t + " ON " + t + ".String_ID = " + c;
    }
    Rows r(db_, "SELECT b.Poi_ID, b.PoiPartition_ID, b.Coordinate, b.Name_String_ID, ifnull(b.Name, n.Value)" + cols +
                    " FROM Poi_BaseAttributes b LEFT JOIN String_BaseAttributes n ON n.String_ID = b.Name_String_ID"
                    " LEFT JOIN Poi_AddressAttributes a ON a.Poi_ID = b.Poi_ID" + joins +
                    " WHERE b.Poi_ID IN (" + id_list(ids) + ")");
    if (!r.r) return false;
    for (int64_t i = 0; i < r.n; ++i) {
        w.open();
        r.put(w, i, 0);
        r.put(w, i, 1);
        int64_t morton = r.integer(i, 2);
        double lon = 0, lat = 0;
        rc_morton_decode(&morton, 1, &lon, &lat);
        w.coordinate(lat, lon);
        r.put(w, i, 3);
        w.str(latin(r.bytes(i, 4)));
        if (wants(flags, 1)) {
            w.open();
            w.integer(1);
            for (int k = 0; k < 8; ++k) {
                r.put(w, i, 5 + 2 * k);
                if (r.type(i, 6 + 2 * k) == 3) w.str(latin(r.bytes(i, 6 + 2 * k)));
                else w.null_();
            }
            w.close();
        }
        w.close();
    }
    return true;
}

// [Category, Name, Value] (DatabaseAttributesResultInfo)
bool Edb::database_attributes(EntityWriter& w) {
    Rows r(db_, "SELECT Category, Name, Value FROM DatabaseAttribute");
    if (!r.r) return false;
    for (int64_t i = 0; i < r.n; ++i) {
        w.open();
        for (int c = 0; c < 3; ++c) r.put(w, i, c);
        w.close();
    }
    return true;
}

}  // namespace nav
