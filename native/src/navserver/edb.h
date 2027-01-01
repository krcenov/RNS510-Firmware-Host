// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The extensions database (EDB): the navcore service the HMI reads POI.DB3
// through (vdo.nav.api.edb). The HMI never sends SQL; it runs the disc's
// predefined statements by name (POI.DB3's PredefinedStatement table) with
// parameters, and reads their rows as Entities (vdo.nav.cfc.types.Entity), a
// compact self-describing format. The disc's statements are scripts for the
// unit's own interpreter; the ones the HMI uses are answered here directly,
// each row laid out the way the HMI's readers (edalwrapper/utils/*Info)
// take it.
#pragma once
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "disc.h"

struct rc_db;

namespace nav {

// Entity encoding (EntityWriter): one header byte per element; nested
// entities hold elements; multi-byte numbers big-endian.
class EntityWriter {
public:
    void null_();
    void boolean(bool v);
    void integer(int64_t v);   // an int, or a long past 32 bits
    void real(double v);
    void str(const std::string& v);
    void blob(const std::string& v);
    void coordinate(double lat, double lon);
    void distance(int64_t v);   // decimetres
    void open();                // a nested entity ...
    void close();               // ... ends
    void raw(const std::string& entity);   // an encoded entity, nested
    std::string bytes() const { return out_; }

private:
    void sized(uint8_t small_base, uint8_t small_max, uint8_t long_base, const std::string& v, uint8_t empty);
    std::string out_;
    std::vector<size_t> scopes_;
};

// One element of an entity, read.
struct EntityItem {
    enum Kind { Null, Bool, Int, Long, Float, Double, Str, Blob, Coord, Distance, Rect, Ent } kind = Null;
    int64_t i = 0;
    double d = 0;
    std::string s;   // string, blob or nested entity bytes
};
std::vector<EntityItem> entity_items(const std::string& entity);
// a Coord item's degrees
void entity_coordinate(const EntityItem& it, double& lat, double& lon);

class PoiData;

class Edb {
public:
    Edb() = default;
    Edb(const Edb&) = delete;
    Edb& operator=(const Edb&) = delete;
    ~Edb();
    bool open(Disc& disc, std::string& error);
    bool ready() const { return db_ != nullptr; }
    void pois(const PoiData* p) { pois_ = p; }   // the loaded POI positions (searches)
    std::string note() const { return note_; }   // the last run's notes (for the log)
    // One statement: its parameters (entities by index) and the most rows wanted
    // (BeginExecute's steps) -> the rows (an entity's bytes). False: a statement not
    // answered here, or the database failed.
    bool execute(const std::string& name, const std::map<int32_t, std::string>& params, int32_t steps,
                 std::string& rows, std::string& error);

private:
    bool pois_around(const std::map<int32_t, std::string>& params, int32_t steps, EntityWriter& w);
    bool poi_attributes(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w);
    bool languages(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w);
    bool categories(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w);
    bool icons(const std::vector<int64_t>& ids, EntityWriter& w);
    bool partitions(const std::vector<int64_t>& ids, int64_t flags, EntityWriter& w);
    bool database_attributes(EntityWriter& w);

    rc_db* db_ = nullptr;
    const PoiData* pois_ = nullptr;
    std::mutex m_;
    std::string error_, note_;
};

}  // namespace nav
