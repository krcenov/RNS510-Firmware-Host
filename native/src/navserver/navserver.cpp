// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// navserver -- a stand-in for the RNS510's navigation engine (navcore): the
// firmware's Java HMI reaches the engine over TCP on 127.0.0.1, one port per
// service (naviservice.xml / naviclient.xml). Each message is framed as
//   int32 protocol id (1 = generic binary), int32 payload size, payload
// and a payload is
//   int32 message id, int32 sequence id, int32 listener id, int32 object
//   handle, then the message's own fields (proto.h).
// On connect the engine answers with MsgConnectionAck (id 6: header, bool
// accepted, int32 interface / functional / correction version); the interface
// version must equal the client's port type's.
//
// Requests are decoded with the protocol table (fwstub.Setup,
// written from the user's firmware) and answered by the handlers below with
// data from the map disc; any other request gets its response with zero /
// empty / null fields (and new handles for object references).
//
// Usage: navserver <log file> <protocol table> <map disc folder or ISO> [lat lon] [--map-config <mapconfig_day.xml>]
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "address.h"
#include "disc.h"
#include "disccheck.h"
#include "proto.h"
#include "rns510core.h"
#include "route.h"
#include "mapview.h"
#include "fea.h"
#include "poi.h"
#include "edb.h"

using namespace nav;

bool disc_check_wanted(const std::string& settings);   // host.properties disccheck (below)
bool load_map(const std::string& path, std::string& error);   // (below)
bool switch_map(const std::string& path, std::string& error);   // (below)
std::atomic<bool> g_nomap{false};   // no map at all (empty hard disk, no map disc): no database
// The open map (g_disc, g_addr, g_net, g_fea, g_edb, g_poi): read under a shared lock by the request
// handlers, statement runs, the map layer's frames and the simulated drive; a change of map (the
// user continuing with a new DVD, or its eject) reopens it under the exclusive lock.
std::shared_mutex g_map_rw;
namespace {

struct Service {
    int port;
    const char* name;                   // the port type
    int interface_version;              // its INTERFACE_VERSION
    std::vector<std::string> packages;  // the API packages of its messages
};

const std::string kApi = "vdo.nav.api.";
// naviservice.xml's service points with their port types' interface versions
const Service kServices[] = {
    {4710, "NavServicePortType", 60,
     {kApi + "navi.", kApi + "map.", kApi + "route.", kApi + "guidance.", kApi + "positioning.", kApi + "waypoint.",
      kApi + "roadwayblocking.", kApi + "trafficassessment.", kApi + "downloadmanager.", kApi + "shared."}},
    {4711, "LocationManagerPortType", 7, {kApi + "location.", kApi + "shared."}},
    {4712, "SpellerModelPortType", 5, {kApi + "location.", kApi + "shared."}},
    {4713, "MediaManagerPortType", 9, {kApi + "media.", kApi + "shared."}},
    {4714, "MediaMdlPortType", 13, {kApi + "media.", kApi + "shared."}},
    {4719, "ExtensionsDatabaseModelPortType", 2, {kApi + "edb.", kApi + "shared."}},
    {2305, "PhonemeDataRetrieverPortType", 2, {kApi + "phoneme.", kApi + "shared."}},
    {2802, "CorridorServicePortType", 1, {kApi + "corridor.", kApi + "shared."}},
};

constexpr int kProtocolGeneric = 1;
constexpr int kMsgConnectionAck = 6;

std::mutex g_log_mutex;
FILE* g_log = stdout;

void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fflush(g_log);
}

Protocol g_proto;
Disc g_disc;
AddressData g_addr;
RoadNet g_net;
FeaFile g_fea;
PoiData g_poi;
Edb g_edb;
std::atomic<int32_t> g_next_handle{1000};   // handles of the objects this engine hands out
int32_t next_handle() { return g_next_handle++; }

// --- the car --------------------------------------------------------------------------------

struct Car {
    double lat = 42.6977, lon = 23.3219;   // default: Sofia
    float heading = 0, speed = 0, altitude = 550;
};
Car g_car;

// The API's coordinates are radians (vdo.nav.api.shared.types.geom.Coordinate: the HMI
// converts with 180 / pi, and with cfc Coordinate.fromRadiant for the database); this
// engine works in degrees and converts at the boundary.
constexpr double kDegPerRad = 180.0 / 3.14159265358979323846;
Value coordinate(double lat, double lon, double alt = 0) {
    return O("Coordinate", {{"latitude", R(lat / kDegPerRad)}, {"longitude", R(lon / kDegPerRad)}, {"altitude", R(alt)}});
}

// Position(coordinate, heading, speed, validity LATLON|ALTITUDE|HEADING|SPEED, real sensor)
Value car_position() {
    return O("Position", {{"coordinate", coordinate(g_car.lat, g_car.lon, g_car.altitude)},
                          {"heading", R(g_car.heading)},
                          {"speed", R(g_car.speed)},
                          {"validity", I(15)},
                          {"datasource", E("DS_REAL_SENSOR")}});
}

// The car's street address (StreetAddressType): from the map; empty without one (the HMI reads its
// fields either way).
Value car_street_address() {
    std::string country, iso2, town, street;
    if (!g_nomap) {
        const Country* c = g_addr.country_at(g_car.lon, g_car.lat);
        City city = g_addr.nearest_city(g_car.lon, g_car.lat);
        street = g_addr.road_name(g_addr.nearest_road(g_car.lon, g_car.lat, 0.01));
        town = city.name.substr(0, city.name.find(','));
        if (c) country = c->name, iso2 = c->iso2;
    }
    return O("StreetAddressType", {{"country", S(country)}, {"city", S(town)}, {"street", S(street)}, {"iso2CountryCode", S(iso2)},
                                   {"positionProperty", E("POSITION_PROPERTY_URBAN")}, {"datasource", E("DS_REAL_SENSOR")}});
}

// MapMatchingPosition(position, MapMatchingResult(on road, street, fully attributed))
Value car_mm_position() {
    return O("MapMatchingPosition", {{"position", car_position()},
                                     {"mapmatching_result", O("MapMatchingResult", {{"status", E("PS_ONROAD")},
                                                                                    {"roadclass", E("ROAD_CLASS_STREET")},
                                                                                    {"fullyAttributed", B(true)}})}});
}

// --- the map disc's identity -----------------------------------------------------------------

struct DiscInfo {
    std::string area = "Europe", supplier, version, part_number, system_name;
    std::map<std::string, std::string> part, number, system;   // DBINFO.TXT per brand
};
DiscInfo g_info;
DiscCheck g_check;   // the unit's checks of the map disc (accepted: navigation may use it)

std::string field_value(const std::string& line) {
    size_t q = line.find('"');
    std::string v = q == std::string::npos ? line.substr(line.find_last_of(" \t") + 1)
                                           : line.substr(q + 1, line.find('"', q + 1) - q - 1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\r')) v.pop_back();
    return v;
}

// cdrom.toc ("Area:", "Supplier:", "Version:") and DBINFO.TXT (part / version
// number and system name per brand), of `disc` into `g_info`-like `info`.
void read_disc_info(Disc& disc, DiscInfo& info) {
    Bytes toc = disc.file("cdrom.toc");
    std::string text(reinterpret_cast<const char*>(toc.data), toc.size);
    size_t k = 0;
    while (k < text.size()) {
        size_t e = text.find_first_of("\r\n\0", k);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(k, e - k);
        k = e + 1;
        size_t c = line.find(':');
        if (c == std::string::npos) continue;
        std::string key = line.substr(0, c), v = line.substr(c + 1);
        v.erase(0, v.find_first_not_of(" \t"));
        while (!v.empty() && (v.back() == ' ' || v.back() == '\t')) v.pop_back();
        if (key == "Area") info.area = v;
        else if (key == "Supplier") info.supplier = v;
        else if (key == "Version") info.version = v;
    }
    Bytes db = disc.file("DBINFO.TXT");
    std::string t(reinterpret_cast<const char*>(db.data), db.size);
    k = 0;
    while (k < t.size()) {
        size_t e = t.find('\n', k);
        if (e == std::string::npos) e = t.size();
        std::string line = t.substr(k, e - k);
        k = e + 1;
        size_t u = line.find('_'), sp = line.find_first_of(" \t");
        if (u == std::string::npos || sp == std::string::npos || u > sp) continue;
        std::string key = line.substr(0, u), brand = line.substr(u + 1, sp - u - 1);
        if (key == "PartNumber") info.part[brand] = field_value(line);
        else if (key == "VersionNumber") info.number[brand] = field_value(line);
        else if (key == "SystemName") info.system[brand] = field_value(line);
    }
}

// --- the map database on the hard disk, and the DVD->HDD install -------------------------------
//
// The unit runs navigation from the map on its hard disk; a map DVD is only copied there. The
// host does the same: navigation always runs from the sandbox's hdd/navdb folder. With nothing
// there yet, the map disc the host was started with is copied in at start-up (the firmware shows
// the download) and navigation runs from that disc meanwhile. A map disc inserted later (Media >
// Insert disc) gets the unit's checks and its "new navigation DVD" question; the copy is written
// beside the map in use (hdd/navdb.new, whose files are not open) and replaces it at the next
// start. A map installed from the SD card is copied the same way, without the firmware's screens.
struct MediaInstall {
    std::mutex m;
    bool copying = false;      // a copy the firmware shows is running now
    bool sd_copying = false;   // an SD card map is being copied (no firmware screens)
    bool hdd_ready = true;     // the HDD holds a usable map (fast path: always)
    bool dvd_in = false;       // a map DVD is in the drive, until ejected
    int progress = 100;        // the copy's progress, 0..100
    std::string hdd_dir;       // where the copy is written (and booted from next time)
    // --- post-boot insert (Media > Insert disc) ------------------------------------------------
    bool insert_pending = false;   // a disc was inserted after boot; the copy popup is up, waiting
                                   // for the firmware's commitCopyDatabase (StartCopyingToHdd)
    bool dvd_in_use = false;       // the inserted disc was chosen as the database (continue with the
                                   // new DVD): navigation runs from it until the copy or an eject
    bool running_from_dvd = false; // navigation's map is the inserted disc (switch_map), until ejected
    bool hdd_consistent = false;   // emit one NAV_MEDIA_STATE_DB_CONSISTENT (dismisses the download
                                   // screen) before NAV_MEDIA_STATE_DB_IN_USE_BY_NAVI
    std::string dvd_path;          // the map disc in the drive (folder or ISO)
    std::string settings, firmware_lib;   // for the unit's checks of an inserted disc
};
MediaInstall g_media;
DiscInfo g_dvd_info;   // the identity of the map disc in the drive

// NAV_MEDIA_STATE_DB_* names for the HDD and the DVD, from the state above.
std::string hdd_state() {
    std::lock_guard<std::mutex> lock(g_media.m);
    if (!g_check.accepted) return "NAV_MEDIA_STATE_DB_NONE";
    if (g_media.copying && g_media.progress < 100) return "NAV_MEDIA_STATE_DB_UPDATE_IN_PROGRESS";
    // the moment the copy finishes: CONSISTENT clears the firmware's HddUpdateRunning (hides the
    // "Navigation data is being downloaded" overlay), then IN_USE_BY_NAVI marks the DB in use
    if (g_media.hdd_consistent) return "NAV_MEDIA_STATE_DB_CONSISTENT";
    return g_media.hdd_ready ? "NAV_MEDIA_STATE_DB_IN_USE_BY_NAVI" : "NAV_MEDIA_STATE_DB_NONE";
}
std::string dvd_state() {
    std::lock_guard<std::mutex> lock(g_media.m);
    if (!g_media.dvd_in) return "NAV_MEDIA_STATE_DB_NONE";
    // the disc is in use as the database once the user continues with the new DVD, and while it is
    // copied (the map is shown behind the "Navigation data is being downloaded" screen); otherwise
    // it is a valid disc in the drive that may be removed
    return (g_media.copying || g_media.dvd_in_use) ? "NAV_MEDIA_STATE_DB_IN_USE_BY_NAVI" : "NAV_MEDIA_STATE_DB_CONSISTENT";
}

// A map's version, as the HMI shows it (coverage, vendor, version, part number, per-brand): the
// map in use (g_info) or the disc in the drive (g_dvd_info).
Value media_version(DiscInfo& info = g_info) {
    std::string vs = info.number["VW"];
    std::vector<Value> infos;
    const char* brands[][2] = {{"VW", "NAV_MEDIA_DBINFO_TYPE_VW"},
                               {"Skoda", "NAV_MEDIA_DBINFO_TYPE_SKODA"},
                               {"Bentley", "NAV_MEDIA_DBINFO_TYPE_BENTLEY"},
                               {"Seat", "NAV_MEDIA_DBINFO_TYPE_SEAT"}};
    for (auto& b : brands)
        infos.push_back(O("NavMediaDBInfo", {{"type", E(b[1])},
                                             {"partNumber", S(info.part[b[0]])},
                                             {"versionNumber", S(info.number[b[0]])},
                                             {"systemName", S(info.system[b[0]])}}));
    return O("NavMediaDBVersion",
             {{"navMediaCoverage", O("NavMediaCoverage", {{"navMediaCoverage", S(info.area)}})},
              {"navMediaVendor", O("NavMediaVendor", {{"navMediaVendor", S(info.supplier)}})},
              {"navMediaVersion", O("NavMediaVersion", {{"navMediaVersion", S(vs)}})},
              {"navMediaPartNumber", O("NavMediaPartNumber", {{"navMediaPartNumber", S(info.part["VW"])}})},
              {"navMediaDBInfo", A(infos)}});
}

// NavMediaInfo for one medium type, reflecting the install state.
Value media_info(const std::string& type) {
    if (type == "NAV_MEDIA_TYPE_HDD") {
        std::string state = hdd_state();
        Value v = O("NavMediaInfo", {{"navMediaType", E("NAV_MEDIA_TYPE_HDD")},
                                     {"navMediaAccess", I(1)},
                                     {"navMediaStateDB", E(state)}});
        if (state == "NAV_MEDIA_STATE_DB_UPDATE_IN_PROGRESS") {
            int p;
            { std::lock_guard<std::mutex> lock(g_media.m); p = g_media.progress; }
            v.set("navMediaUpdateProgress", O("NavMediaUpdateProgress", {{"navMediaUpdateProgress", I(p)}}));
        } else if (state == "NAV_MEDIA_STATE_DB_IN_USE_BY_NAVI") {
            v.set("navMediaDBVersion", media_version());
            v.set("navMediaDBRootPath", S("/hdd/navdb"));
        }
        return v;
    }
    if (type == "NAV_MEDIA_TYPE_DVD") {
        std::string state = dvd_state();
        // DVD gone from the drive: a typed NONE (not an empty NavMediaInfo). An empty one makes the
        // firmware's media handler treat it as "no database" and ask to insert a navigation DVD, even
        // though the hard-disk map is in use.
        if (state == "NAV_MEDIA_STATE_DB_NONE")
            return O("NavMediaInfo", {{"navMediaType", E("NAV_MEDIA_TYPE_DVD")}, {"navMediaAccess", I(1)},
                                     {"navMediaStateDB", E("NAV_MEDIA_STATE_DB_NONE")}});
        Value v = O("NavMediaInfo", {{"navMediaType", E("NAV_MEDIA_TYPE_DVD")},
                                     {"navMediaAccess", I(1)},
                                     {"navMediaStateDB", E(state)},
                                     {"navMediaDBVersion", media_version(g_dvd_info)}});
        if (state == "NAV_MEDIA_STATE_DB_IN_USE_BY_NAVI") v.set("navMediaDBRootPath", S("/cddos"));
        return v;
    }
    return O("NavMediaInfo");   // COR and NONE: empty
}

// the HDD media info (kept for callers): installed and in use, or empty when the disc is refused
Value media_info_hdd() { return media_info("NAV_MEDIA_TYPE_HDD"); }

// --- the speller (destination input) ----------------------------------------------------------

struct Speller {
    std::mutex m;
    const Country* country = nullptr;
    City city;
    std::string street;
    std::vector<StreetPoint> street_points;
    std::string number;
    std::unique_ptr<NameList> numbers;   // the street's house numbers

    void reset() {
        country = nullptr;
        city = City();
        street.clear();
        street_points.clear();
        number.clear();
        numbers.reset();
    }
};
std::mutex g_spellers_mutex;
std::map<int32_t, std::shared_ptr<Speller>> g_spellers;

std::shared_ptr<Speller> speller(int32_t handle) {
    std::lock_guard<std::mutex> lock(g_spellers_mutex);
    auto& s = g_spellers[handle];
    if (!s) s = std::make_shared<Speller>();
    return s;
}

// The list of names a place type offers now (nullptr: none).
const NameList* place_list(Speller& s, const std::string& type) {
    if (type == "PLACE_CATALOG") return &g_addr.country_names();
    if (type == "PLACE_CITY" && s.country) return &g_addr.city_names(*s.country);
    if (type == "PLACE_STREET" && s.city.record >= 0) return &g_addr.street_names(s.city);
    if (type == "PLACE_HOUSENUMBER" && !s.street.empty()) {
        if (!s.numbers) {
            std::string joined;
            for (const HouseRange& r : g_addr.house_ranges(s.street_points))
                for (int64_t n = r.lo; n <= r.hi && n - r.lo < 2000; ++n) joined += std::to_string(n) + '\n';
            if (!joined.empty()) joined.pop_back();
            rc_blob* b = rc_blob_from_joined(joined.data(), static_cast<int64_t>(joined.size()), '\n');
            s.numbers.reset(new NameList(rc_upper_sorted_unique(b)));
            rc_blob_free(b);
        }
        return s.numbers.get();
    }
    return nullptr;
}

std::string subtype_of(const std::string& type) {
    return type == "PLACE_CATALOG" ? "PLACE_SUBTYPE_CATALOG_COUNTRY" : "PLACE_SUBTYPE_NONE";
}

Value place(const std::string& type, const std::string& value) {
    return O("Place", {{"value", S(value)},
                       {"description", S(value)},
                       {"attribute", O("PlaceAttribute", {{"type", E(type)}, {"subtype", E(subtype_of(type))}})},
                       {"category", E(type == "PLACE_STREET" ? "PLACE_CATEGORY_LINE" : "PLACE_CATEGORY_AREA")}});
}

Value address_of(Speller& s) {
    std::vector<Value> places;
    std::string description;
    if (s.country) places.push_back(place("PLACE_CATALOG", s.country->name));
    if (s.city.record >= 0) {
        std::string city = s.city.name.substr(0, s.city.name.find(','));
        places.push_back(place("PLACE_CITY", city));
        description = city;
    }
    if (!s.street.empty()) {
        places.push_back(place("PLACE_STREET", s.street));
        description = s.street + ", " + description;
    }
    if (!s.number.empty()) {
        places.push_back(place("PLACE_HOUSENUMBER", s.number));
        description = s.street + " " + s.number + ", " + s.city.name.substr(0, s.city.name.find(','));
    }
    return O("Address", {{"description", S(description)}, {"placeList", O("PlaceList", {{"placeList", A(places)}})}});
}

Value location_state(Speller& s) {
    std::vector<Value> editable{E("PLACE_CATALOG")};
    if (s.country) editable.push_back(E("PLACE_CITY"));
    if (s.city.record >= 0) editable.push_back(E("PLACE_STREET"));
    if (!s.street.empty()) {
        const NameList* numbers = place_list(s, "PLACE_HOUSENUMBER");
        if (numbers && numbers->size()) editable.push_back(E("PLACE_HOUSENUMBER"));
    }
    return O("LocationState", {{"validForGuidance", B(s.city.record >= 0)},
                               {"editablePlaceType", A(editable)},
                               {"characterSetType", E("CHARACTER_SET_NONE")},
                               {"address", address_of(s)}});
}

// The point a speller's address stands for: house number, street or city centre.
void address_point(Speller& s, double& lat, double& lon, std::string& type) {
    lat = s.city.lat;
    lon = s.city.lon;
    type = "LOCATION_ADDRESS_CITY_CENTER";
    if (!s.street_points.empty()) {
        const StreetPoint& p = s.street_points[s.street_points.size() / 2];
        lat = p.lat;
        lon = p.lon;
        type = "LOCATION_ADDRESS_STREET";
    }
    if (!s.number.empty()) {
        // the stretch whose range holds the number, else the nearest range
        int64_t n = std::atoll(s.number.c_str()), bd = INT64_MAX;
        for (const HouseRange& r : g_addr.house_ranges(s.street_points)) {
            int64_t d = n < r.lo ? r.lo - n : n > r.hi ? n - r.hi : 0;
            if (d < bd) {
                bd = d;
                lat = r.lat;
                lon = r.lon;
                type = "LOCATION_ADDRESS_HOUSENUMBER";
            }
        }
    }
}

// A location at a point (a POI, a map point, a coordinate entered): the address of the
// nearest street there
Value location_at(double lat, double lon) {
    // the street there, and the town and country its record names (as the unit's db_city);
    // the nearest town when there is no street or the record names none
    int64_t road = g_addr.nearest_road(lon, lat, 0.01);
    const Country* c = g_addr.road_country(road);
    if (!c) c = g_addr.country_at(lon, lat);
    City city = g_addr.road_city(road);
    if (city.record < 0) city = g_addr.nearest_city(lon, lat);
    std::string town = city.name.substr(0, city.name.find(','));
    std::string street = g_addr.road_name(road);
    std::vector<Value> places;
    if (c) places.push_back(place("PLACE_CATALOG", c->name));
    if (!town.empty()) places.push_back(place("PLACE_CITY", town));
    if (!street.empty()) places.push_back(place("PLACE_STREET", street));
    std::string description = street.empty() ? town : town.empty() ? street : street + ", " + town;
    return O("Location", {{"address", O("Address", {{"description", S(description)}, {"placeList", O("PlaceList", {{"placeList", A(places)}})}})},
                          {"locationType", E(street.empty() ? "LOCATION_COORDINATE_OFF_ROAD" : "LOCATION_COORDINATE_ON_ROAD")},
                          {"coordinate", coordinate(lat, lon)},
                          {"navDBInfo", O("NavDBInfo", {{"dbVersion", I(std::atoi(g_info.number["VW"].c_str()))},
                                                        {"cityName", S(town)},
                                                        {"streetName", S(street)},
                                                        {"onRoadCoordinate", coordinate(lat, lon)},
                                                        {"translationType", E("TRANSLATION_TYPE_LATIN")}})}});
}

// a request's coordinate field (radians) in degrees
bool degrees_of(const Value* c, double& lat, double& lon) {
    if (!c || c->null() || !c->get("latitude") || !c->get("longitude")) return false;
    lat = c->get("latitude")->d * kDegPerRad;
    lon = c->get("longitude")->d * kDegPerRad;
    return true;
}

Value location_of(Speller& s) {
    if (s.city.record < 0) return Value();
    double lat, lon;
    std::string type;
    address_point(s, lat, lon, type);
    std::vector<Value> editable;
    Value state = location_state(s);
    if (const Value* e = state.get("editablePlaceType")) editable = e->items;
    return O("Location", {{"address", address_of(s)},
                          {"locationType", E(type)},
                          {"coordinate", coordinate(lat, lon)},
                          {"navDBInfo", O("NavDBInfo", {{"dbVersion", I(std::atoi(g_info.number["VW"].c_str()))},
                                                        {"cityName", S(s.city.name)},
                                                        {"streetName", S(s.street)},
                                                        {"onRoadCoordinate", coordinate(lat, lon)},
                                                        {"editablePlaceTypes", A(editable)},
                                                        {"translationType", E("TRANSLATION_TYPE_LATIN")}})}});
}

// A location handed back to startInput: its places (by value) restore the input.
void restore(Speller& s, const Value& location) {
    const Value* addr = location.get("address");
    const Value* list = addr ? addr->get("placeList") : nullptr;
    const Value* places = list ? list->get("placeList") : nullptr;
    if (!places) return;
    for (const Value& p : places->items) {
        const Value* attr = p.get("attribute");
        std::string type = attr ? attr->str_of("type") : std::string();
        std::string v = NameList::upper(p.str_of("value"));
        if (type == "PLACE_CATALOG") s.country = g_addr.country_by_name(v);
        else if (type == "PLACE_CITY" && s.country) s.city = g_addr.city(*s.country, v);
        else if (type == "PLACE_STREET" && s.city.record >= 0) {
            s.street = v;
            s.street_points = g_addr.street_points(s.city, v);
        } else if (type == "PLACE_HOUSENUMBER") s.number = v;
    }
}

// Choosing a place resets the places below it.
void set_place(Speller& s, const std::string& type, const std::string& value) {
    if (type == "PLACE_CATALOG") {
        s.country = g_addr.country_by_name(value);
        s.city = City();
        s.street.clear();
        s.street_points.clear();
        s.number.clear();
        s.numbers.reset();
    } else if (type == "PLACE_CITY" && s.country) {
        s.city = g_addr.city(*s.country, value);
        s.street.clear();
        s.street_points.clear();
        s.number.clear();
        s.numbers.reset();
    } else if (type == "PLACE_STREET" && s.city.record >= 0) {
        s.street = value;
        s.street_points = g_addr.street_points(s.city, value);
        s.number.clear();
        s.numbers.reset();
    } else if (type == "PLACE_HOUSENUMBER") {
        s.number = value;
    }
}

// --- sessions, listeners and notifications ------------------------------------------------------

bool send_message(SOCKET s, const Writer& payload);
std::string simple(const std::string& full);
std::string clip(std::string s, size_t n);

struct Session {
    SOCKET socket = INVALID_SOCKET;
    const Service* svc = nullptr;
    int conn = 0;
    std::mutex send_mutex;
    void send(const Writer& w) {
        std::lock_guard<std::mutex> lock(send_mutex);
        send_message(socket, w);
    }
};
using SessionP = std::shared_ptr<Session>;

// An aspect listener: the client registered it on an object (handle) for an aspect;
// the engine named it (the id its notifications carry).
struct Listener {
    std::weak_ptr<Session> session;
    int32_t id;
};
std::mutex g_listeners_mutex;
std::multimap<std::pair<int32_t, int32_t>, Listener> g_listeners;   // (object handle, aspect id)

// A notification (an ...Nfy message: sequence -1, the listener's id, the sender's handle)
// to every listener of the object's aspect; handle -1: of that aspect on any object.
void notify(int32_t handle, int32_t aspect, const std::string& type, const Value& fields) {
    const Type* t = g_proto.type(type);
    if (!t) { logf("notify: no message %s\n", type.c_str()); return; }
    std::vector<std::pair<int32_t, Listener>> to;
    {
        std::lock_guard<std::mutex> lock(g_listeners_mutex);
        for (const auto& kv : g_listeners)
            if (kv.first.second == aspect && (handle < 0 || kv.first.first == handle)) to.push_back({kv.first.first, kv.second});
    }
    for (const auto& hl : to) {
        SessionP s = hl.second.session.lock();
        if (!s) continue;
        // Aspect ids are numbered per API package (media aspect 2 "info changed" is not the
        // extensions database's aspect 2): a message goes only to the services whose packages
        // have it. Sending the media notification down the extensions database's connection made
        // the HMI drop that connection, and every POI search after a disc change failed.
        bool ours = false;
        for (const std::string& p : s->svc->packages) ours = ours || t->name.rfind(p, 0) == 0;
        if (!ours) {
            logf("[%s #%d] notify %s: not this service's message (listener %d of aspect %d), not sent\n", s->svc->name, s->conn,
                 type.c_str(), hl.second.id, aspect);
            continue;
        }
        Writer w;
        w.i32(t->message_id);
        w.i32(-1);   // sequence -1: a callback, not an answer (cfc ModelProxy / ListenerTask)
        w.i32(hl.second.id);
        w.i32(hl.first);
        g_proto.encode_message(w, *t, fields, next_handle);
        s->send(w);
        logf("[%s #%d] notify %s (listener %d, handle %d) %s\n", s->svc->name, s->conn, type.c_str(), hl.second.id, hl.first,
             clip(fields.dump().substr(type.size()), 400).c_str());
    }
}

bool has_listener(int32_t handle, int32_t aspect) {
    std::lock_guard<std::mutex> lock(g_listeners_mutex);
    return g_listeners.count({handle, aspect}) != 0;
}

// Any listener for an aspect, on any object: used to wait until the HMI's media handler has
// registered before sending it the install notifications.
bool has_listener_any(int32_t aspect) {
    std::lock_guard<std::mutex> lock(g_listeners_mutex);
    for (const auto& kv : g_listeners)
        if (kv.first.second == aspect) return true;
    return false;
}

// --- journeys, routes and guidance ---------------------------------------------------------------

// aspect ids (vdo/nav/api/*/aspect/*Aspect.ID)
constexpr int32_t kRouteStatusChanged = 50398464, kRouteSectionChanged = 50398208, kJourneyStatusChanged = 50397952;
constexpr int32_t kJourneysChanged = 50397440;   // the journey model: JourneyModelJourneysChangedAspect
constexpr int32_t kGuidanceActiveChanged = 33817088, kGuidanceStatusChanged = 33817600, kManeuverChanged = 33818112;
constexpr int32_t kManeuverProximityChanged = 33817856;
constexpr int32_t kManeuverTriggerChanged = 33818704;

// Manoeuvre triggers (MANEUVERTRIGGER_TYPE_MANEUVERICON): how near the next manoeuvre is, in
// stages the HMI's visual guidance follows -- 4 far (the road ahead), 3 the pre-announcement,
// 2 the announcement, 1 at the manoeuvre (distance bar, turn-in street, junction view). The
// stages' distances by the speed driven (motorway, country road, town; the tier taken once per
// manoeuvre); the disc has none. A manoeuvre's stage only counts down.
int speed_tier(double kmh) { return kmh >= 90 ? 0 : kmh >= 60 ? 1 : 2; }
int trigger_stage(double to_m, int tier, double* from_m) {
    static const double kM[3][3] = {{2000, 1000, 400}, {800, 400, 150}, {300, 150, 50}};   // stages 3, 2, 1
    const double* d = kM[tier];
    for (int i = 2; i >= 0; --i)   // nearest first: d[2] is stage 1's
        if (to_m <= d[i]) { *from_m = d[i]; return 3 - i; }
    *from_m = to_m;
    return 4;
}

Value trigger_value(int stage, int64_t maneuver, double to_m, double from_m, bool urban) {
    return O("ManeuverTriggerChangedNfy", {{"maneuverTrigger", I(stage)}, {"maxManeuverTriggers", I(4)},
                                           {"relatedManeuverDescription", I(maneuver)},
                                           {"maneuverTriggerType", E("MANEUVERTRIGGER_TYPE_MANEUVERICON")},
                                           {"distanceToManeuverDescription", I(static_cast<int64_t>(std::max(0.0, to_m)))},
                                           {"distanceToManeuverDescriptionInitial", I(static_cast<int64_t>(from_m))},
                                           {"positionProperty", E(urban ? "POSITION_PROPERTY_URBAN" : "POSITION_PROPERTY_NONURBAN")},
                                           {"announcementPartition", I(3)}});
}
// --- spoken guidance ----------------------------------------------------------------------------
//
// The firmware speaks what the engine sends it: sentences (GuidanceSentenceChangedNfy) in the voice
// language it set (SetVoiceLanguageReq), checked against that language before they are queued. Its
// speech layer splits them into the voice prompts it knows and speaks the rest as text. The engine
// composes them per manoeuvre stage: German in the prompts' own words, English otherwise.
constexpr int32_t kGuidanceSentenceChanged = 33817344, kVoiceLanguageChanged = 33819136;
constexpr int32_t kTrafficSituationChanged = 117900304;   // roadwayblocking TrafficSituationChangedAspect
std::mutex g_voice_mutex;
std::string g_voice_lang = "en_GB";
std::atomic<int32_t> g_sentence_key{1};

std::string voice_language() {
    std::lock_guard<std::mutex> lock(g_voice_mutex);
    return g_voice_lang;
}

// "in dreihundert metern" / "in 300 metres", rounded to the steps the prompts have
std::string distance_phrase(bool de, double m) {
    static const char* const kDeOnes[] = {"", "ein", "zwei", "drei", "vier", "fünf", "sechs", "sieben", "acht", "neun",
                                          "zehn", "elf", "zwölf", "dreizehn", "vierzehn", "fünfzehn", "sechszehn", "siebzehn",
                                          "achtzehn", "neunzehn", "zwanzig"};
    static const char* const kDeTens[] = {"", "", "zwanzig", "dreißig", "vierzig", "fünfzig", "sechzig", "siebzig", "achtzig", "neunzig"};
    if (m < 75) return de ? "in fünfzig metern" : "In 50 metres,";
    if (m < 950) {
        int h = static_cast<int>(std::lround(m / 50.0)) * 50;   // 100, 150, 200, 250, 300...
        if (h > 300) h = h / 100 * 100;
        if (!de) return "In " + std::to_string(h) + " metres,";
        std::string w = std::string(h / 100 == 1 ? "ein" : kDeOnes[h / 100]) + "hundert" + (h % 100 ? "fünfzig" : "");
        return "in " + w + " metern";
    }
    if (m < 1250) return de ? "in einem kilometer" : "In 1 kilometre,";
    if (m < 1750) return de ? "in ein-einhalb kilometern" : "In one and a half kilometres,";
    if (m < 2250) return de ? "in zwei kilometern" : "In 2 kilometres,";
    if (m < 2750) return de ? "in zwei-einhalb kilometern" : "In two and a half kilometres,";
    int km = static_cast<int>(std::lround(m / 1000.0));
    if (km > 20) km = km / 10 * 10;
    if (km > 90) km = 90;
    if (!de) return "In " + std::to_string(km) + " kilometres,";
    return std::string("in ") + (km <= 20 ? kDeOnes[km] : kDeTens[km / 10]) + " kilometern";
}

// the sentence for a manoeuvre: "now" at stage 1, else the distance; empty when there is none
std::string guidance_sentence(const nav::Route& r, size_t k, double to_m, bool now, const std::string& lang) {
    static const char* const kDeOrd[] = {"ersten", "ersten", "zweiten", "dritten", "vierten", "fünften", "sechsten", "siebten", "achten"};
    static const char* const kEnOrd[] = {"first", "first", "second", "third", "fourth", "fifth", "sixth", "seventh", "eighth"};
    if (k >= r.maneuvers.size()) return std::string();
    bool de = lang.compare(0, 2, "de") == 0;
    const Maneuver& m = r.maneuvers[k];
    std::string when = now ? (de ? "jetzt" : "Now") : distance_phrase(de, to_m);
    if (m.pictogram == "Arrived")
        return now ? (de ? "das ziel ist erreicht." : "You have reached your destination.")
                   : (de ? when + " ist das ziel erreicht." : when + " you will reach your destination.");
    if (m.pictogram.compare(0, 10, "Roundabout") == 0) {
        int e = std::max(1, std::min(8, m.exit));
        return de ? when + " im kreisverkehr die " + kDeOrd[e] + " ausfahrt ausfahren."
                  : when + " at the roundabout, take the " + kEnOrd[e] + " exit.";
    }
    double a = m.angle, f = std::fabs(a);
    const char* side_de = a > 0 ? "rechts" : "links";
    const char* side_en = a > 0 ? "right" : "left";
    if (f <= 20) return de ? when + " geradeaus." : when + " continue straight on.";
    if (f >= 160) return de ? when + " bitte wenden." : when + " please turn around.";
    if (f <= 45) return de ? when + " halb " + side_de + " halten." : when + " keep " + side_en + ".";
    if (f >= 120) return de ? when + " scharf " + side_de + " abbiegen." : when + " turn sharp " + side_en + ".";
    return de ? when + " " + side_de + " abbiegen." : when + " turn " + side_en + ".";
}

void notify(int32_t handle, int32_t aspect, const std::string& type, const Value& fields);

// The media aspect ids (vdo/nav/api/media/aspect/*Aspect.ID): 1 eject request, 2 info changed,
// 3 copy request, 4 select media (a new disc compared with the HDD/corridor).
constexpr int32_t kRequestMediaEject = 1, kMediaInfoChanged = 2, kRequestCopyDatabase = 3, kSelectMedia = 4;
// positioning aspect ids (vdo/nav/api/positioning/aspect/*Aspect.ID)
constexpr int32_t kStreetAddress = 37121, kMapMatchingPosition = 37122;

void media_info_changed(const std::string& type) {
    notify(-1, kMediaInfoChanged, "MediaInfoChangedNfy", O("MediaInfoChangedNfy", {{"mediaInfo", media_info(type)}}));
}

// Copy every file of a map disc into a hard-disk folder (emptied first). With `shown`, it drives the
// firmware's progress bar at the copy's natural speed: about once a second, in steps of >=10%
// (flooding notifications redraws and flickers the screen). The 1 MB buffer MUST be on the heap --
// a 1 MB array on this worker thread's stack overflows it (a silent crash). navdb.id (the map's VW
// version number, `id`) is written last: only a folder that has it holds a complete copy.
// Returns false when a file could not be copied (then no navdb.id).
bool copy_map_to_hdd(Disc& src, const std::filesystem::path& root, const std::string& id, bool shown) {
    std::vector<Disc::Entry> files = src.list();
    uint64_t total = 0;
    for (auto& f : files) total += f.size;
    if (total == 0) total = 1;

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);

    std::atomic<uint64_t> copied{0};
    std::atomic<bool> copy_done{false}, ok{true};
    std::thread copier([&] {
        std::vector<char> buf(1 << 20);
        for (auto& f : files) {
            std::filesystem::path dst = root / std::filesystem::u8path(f.path);
            std::error_code e;
            std::filesystem::create_directories(dst.parent_path(), e);
            std::string src_file;
            uint64_t off = 0;
            if (!src.locate(f.path, src_file, off)) { ok = false; continue; }
            FILE* in = _wfopen(std::filesystem::u8path(src_file).wstring().c_str(), L"rb");
            FILE* out = _wfopen(dst.wstring().c_str(), L"wb");
            uint64_t left = f.size;
            if (in && out) {
                if (off) _fseeki64(in, static_cast<long long>(off), SEEK_SET);
                while (left > 0) {
                    size_t want = static_cast<size_t>(left < buf.size() ? left : buf.size());
                    size_t got = fread(buf.data(), 1, want, in);
                    if (got == 0 || fwrite(buf.data(), 1, got, out) != got) break;
                    left -= got;
                    copied.fetch_add(got);
                }
            }
            if (!in || !out || left) ok = false;
            if (in) fclose(in);
            if (out) fclose(out);
        }
        copy_done.store(true);
    });

    int shown_p = 0;
    while (!copy_done.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        int p = static_cast<int>(copied.load() * 95 / total);
        if (shown && p >= shown_p + 10) {
            shown_p = p;
            { std::lock_guard<std::mutex> lock(g_media.m); g_media.progress = shown_p; }
            media_info_changed("NAV_MEDIA_TYPE_HDD");
        }
    }
    copier.join();
    if (!ok) {
        logf("copy: some files of %s could not be copied to %s\n", src.path().c_str(), root.u8string().c_str());
        return false;
    }
    FILE* mk = _wfopen((root / L"navdb.id").wstring().c_str(), L"wb");
    if (!mk) return false;
    fwrite(id.data(), 1, id.size(), mk);
    fclose(mk);
    return true;
}

// The start-up install: no map on the hard disk yet, so the map disc the host started with is copied
// there while navigation runs from the disc. Runs on its own thread after start-up. (The animated
// download screen does not show here: at boot the firmware is not yet in navigation, so its
// HddUpdateRunning rule does not fire. A disc inserted later is the path that shows it.)
void run_install() {
    // wait until the firmware's media handler has registered (up to ~60 s)
    for (int i = 0; i < 600 && !has_listener_any(kMediaInfoChanged); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

    std::string hdd_dir;
    { std::lock_guard<std::mutex> lock(g_media.m); hdd_dir = g_media.hdd_dir; }
    logf("install: copying the map to the hard disk (%s)\n", hdd_dir.c_str());

    // the DVD holds a valid database, the HDD is being written
    media_info_changed("NAV_MEDIA_TYPE_DVD");
    notify(-1, kRequestCopyDatabase, "RequestCopyDatabaseNfy",
           O("RequestCopyDatabaseNfy", {{"navMediaRequestCopyDatabase",
                                          O("NavMediaRequestCopyDatabase", {{"navMediaVersionDVD", media_version(g_dvd_info)},
                                                                            {"navMediaVersionHDD", media_version()}})}}));
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // UPDATE_IN_PROGRESS, progress 0

    bool ok = copy_map_to_hdd(g_disc, std::filesystem::u8path(hdd_dir), g_info.number["VW"], true);

    { std::lock_guard<std::mutex> lock(g_media.m); g_media.progress = 100; g_media.hdd_ready = true; g_media.copying = false; }
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // IN_USE_BY_NAVI: "Finished entering navigation files"
    logf(ok ? "install: finished; the next start runs from the hard disk, the DVD may be removed\n"
            : "install: the copy failed; the next start copies the disc again\n");
}

// A map disc inserted while running, confirmed by the user: copy it to the hard disk with the real
// "Navigation data is being downloaded" screen, as the unit does with a newer map. The firmware is
// already in navigation, so its HddUpdateRunning rule shows the animated overlay. The copy goes to
// hdd/navdb.new (the map in use stays open and readable) and replaces hdd/navdb at the next start.
void run_post_boot_install() {
    std::string hdd_dir, source;
    { std::lock_guard<std::mutex> lock(g_media.m); hdd_dir = g_media.hdd_dir; source = g_media.dvd_path; }

    Disc src;
    std::string error;
    if (!src.open(source, error)) {
        logf("insert dvd: cannot read the map disc (%s): %s\n", source.c_str(), error.c_str());
        { std::lock_guard<std::mutex> lock(g_media.m); g_media.copying = false; g_media.hdd_ready = true; g_media.dvd_in = false; }
        media_info_changed("NAV_MEDIA_TYPE_HDD");
        return;
    }
    logf("insert dvd: copying the inserted map to the hard disk (%s -> %s.new)\n", source.c_str(), hdd_dir.c_str());

    // the DVD is in use while it is copied, the HDD update is running
    media_info_changed("NAV_MEDIA_TYPE_DVD");   // IN_USE_BY_NAVI (copying)
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // UPDATE_IN_PROGRESS, progress 0 (firmware: HddUpdateRunning)

    // ask to eject the DVD now the HDD update is running: this is what makes the firmware show the
    // "Navigation data is being downloaded" overlay. The firmware's rule net shows it (t116,
    // Overlay_PO_NAV_TEMP_DVD_EJECT_NAVDATA_MAIN) on SystemEvent_NAV_DVD_EJECTED when an HDD update
    // is running (the HddUpdateRunning event only set the flag that selects that screen). With the
    // update running the firmware does not actually eject; it just shows the download and waits for
    // the copy to finish. A short delay lets it process the update before the eject request.
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    notify(-1, kRequestMediaEject, "RequestMediaEjectNfy", O("RequestMediaEjectNfy", {{"navMediaType", E("NAV_MEDIA_TYPE_DVD")}}));

    bool ok = copy_map_to_hdd(src, std::filesystem::u8path(hdd_dir + ".new"), g_dvd_info.number["VW"], true);

    // finished: CONSISTENT clears the firmware's HddUpdateRunning (hides the download overlay), then
    // IN_USE_BY_NAVI. The disc stays in the drive (CONSISTENT) -- the firmware shows "Finished
    // entering navigation files, DVD may now be removed"; the user ejecting it removes it.
    { std::lock_guard<std::mutex> lock(g_media.m); g_media.progress = 100; g_media.hdd_ready = true; g_media.copying = false; g_media.hdd_consistent = true; g_media.dvd_in_use = false; }
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // CONSISTENT
    { std::lock_guard<std::mutex> lock(g_media.m); g_media.hdd_consistent = false; }
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // IN_USE_BY_NAVI
    media_info_changed("NAV_MEDIA_TYPE_DVD");   // CONSISTENT: a valid disc still in the drive
    logf(ok ? "insert dvd: finished; the new map is used from the next start, the DVD may be removed\n"
            : "insert dvd: the copy failed; the map on the hard disk is kept\n");
}

// Start the post-boot copy once (guarded): the firmware confirmed the inserted disc. Called from the
// commitMedia (continue with the new DVD) and commitCopyDatabase (copy to the hard disk) handlers --
// whichever the firmware sends for the screen the user was on.
void start_post_boot_copy() {
    bool start = false;
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        if (g_media.dvd_in && g_media.insert_pending && !g_media.copying) {
            g_media.insert_pending = false;
            g_media.copying = true;
            g_media.hdd_ready = false;
            g_media.progress = 0;
            start = true;
        }
    }
    if (start) std::thread(run_post_boot_install).detach();
}

// The DVD was ejected: report the drive empty, then (when a map is on the hard disk) re-assert the
// HDD database in use. The second notification is what closes the firmware's "the DVD will be
// ejected now, please wait" screen -- its media handler sends SystemEvent_SYSTEM_MEDIA_EJECTED when
// an HDD-in-use change arrives while a DVD eject is in progress -- and keeps navigation on the HDD
// map (an empty/NONE notification instead would make it ask for a navigation DVD).
void eject_dvd_done() {
    // navigation ran from the disc: back to the hard disk's map -- the disc's copy when it was
    // installed meanwhile (hdd/navdb.new, complete once it has navdb.id), else the old one
    std::string hdd_map;
    bool from_dvd;
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        from_dvd = g_media.running_from_dvd;
        g_media.running_from_dvd = false;
        hdd_map = g_media.hdd_dir;
    }
    if (from_dvd && !hdd_map.empty()) {
        std::error_code ec;
        std::string fresh = hdd_map + ".new", error;
        switch_map(std::filesystem::exists(std::filesystem::u8path(fresh) / "navdb.id", ec) ? fresh : hdd_map, error);
    }
    media_info_changed("NAV_MEDIA_TYPE_DVD");   // the drive is empty now
    bool hdd;
    { std::lock_guard<std::mutex> lock(g_media.m); hdd = g_media.hdd_ready; }
    if (hdd) media_info_changed("NAV_MEDIA_TYPE_HDD");   // IN_USE_BY_NAVI: navigation stays on the HDD map
}

void run_first_install();   // (below)

// The unit's checks of a disc, the failed ones as "- <check>: <detail>" lines (empty: accepted).
std::string disc_refusal(Disc& d) {
    std::string settings, lib;
    { std::lock_guard<std::mutex> lock(g_media.m); settings = g_media.settings; lib = g_media.firmware_lib; }
    if (!disc_check_wanted(settings)) return "";
    DiscCheck c = check_disc(d, lib);
    if (c.accepted) return "";
    std::string out;
    for (const auto& it : c.items)
        if (it.level == DiscCheck::kFail) out += "- " + it.name + ": " + it.detail + "\n";
    return out.empty() ? "- refused\n" : out;
}

// Media > Insert disc (folder, drive or ISO) -- the host's "insertdvd <path>". The answer, one word
// per line before "end": "nomap" (not a map disc: the media player takes it), "busy" (a map is being
// copied), "refused" and the failed checks, or "ok" ("ok same": the map on the hard disk has the same
// version). An accepted disc is reported to the firmware as the unit's engine does (SelectMedia: the
// disc's version and the hard disk's). The firmware compares them itself: the same version only makes
// the disc available, another one brings its "new navigation DVD" question; the user confirms.
std::string insert_dvd(const std::string& path) {
    Disc d;
    std::string error;
    if (path.empty() || !d.open(path, error)) return "nomap\n";
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        if (g_media.hdd_dir.empty()) return "nomap\n";
        // the disc already in the drive (the start-up disc, being copied to an empty hard disk or
        // in use): nothing changes
        if (g_media.dvd_in && _stricmp(g_media.dvd_path.c_str(), path.c_str()) == 0) return "ok\n";
        if (g_media.copying || g_media.sd_copying) return "busy\n";
    }
    std::string refused = disc_refusal(d);
    if (!refused.empty()) {
        logf("insert dvd: %s refused by the unit's checks\n%s", path.c_str(), refused.c_str());
        return "refused\n" + refused;
    }
    DiscInfo info;
    read_disc_info(d, info);
    if (g_nomap) {   // an empty hard disk: copied at once (run_first_install)
        {
            std::lock_guard<std::mutex> lock(g_media.m);
            g_media.dvd_path = path;
            g_media.dvd_in = true;
            g_media.insert_pending = false;
            g_media.dvd_in_use = false;
            g_media.copying = true;
            g_media.hdd_ready = false;
            g_media.progress = 0;
            g_dvd_info = info;
        }
        logf("insert dvd: map disc %s, version %s, onto the empty hard disk\n", path.c_str(), info.number["VW"].c_str());
        std::thread(run_first_install).detach();
        return "ok\n";
    }
    bool same = info.number["VW"] == g_info.number["VW"];
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        g_media.dvd_path = path;
        g_media.dvd_in = true;
        g_media.insert_pending = true;
        g_media.dvd_in_use = false;
        g_dvd_info = info;
    }
    logf("insert dvd: map disc %s, version %s (hard disk: %s)\n", path.c_str(), info.number["VW"].c_str(), g_info.number["VW"].c_str());
    std::thread([] {
        // a disc in the drive at start-up: wait until the firmware's media handler has registered
        for (int i = 0; i < 600 && !has_listener_any(kSelectMedia); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        media_info_changed("NAV_MEDIA_TYPE_DVD");   // CONSISTENT: a valid disc in the drive
        Value sm = O("NavMediaSelectMedia", {{"navMediaVersionDVD", media_version(g_dvd_info)},
                                             {"navMediaVersionOfSecondMedia", media_version()},
                                             {"navSecondMediaType", E("NAV_MEDIA_TYPE_HDD")}});
        notify(-1, kSelectMedia, "SelectMediaNfy", O("SelectMediaNfy", {{"navMediaSelectMedia", sm}}));
    }).detach();
    return same ? "ok same\n" : "ok\n";
}

// The first map for an empty hard disk. The engine asks only when the hard disk holds another map
// (TestAndCopyDVDtoHDD compares the disc numbers); with none it copies at once. So does the host:
// the disc goes to hdd/navdb with the firmware's copy state, progress and download screen, and
// navigation then runs from the copy at once -- nothing of a map was open before.
void run_first_install() {
    for (int i = 0; i < 600 && !has_listener_any(kMediaInfoChanged); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    std::string hdd_dir, source;
    { std::lock_guard<std::mutex> lock(g_media.m); hdd_dir = g_media.hdd_dir; source = g_media.dvd_path; }
    logf("install: the first map, %s -> %s\n", source.c_str(), hdd_dir.c_str());
    g_check.accepted = true;   // the disc passed the unit's checks: the hard disk's state is the copy's now
    media_info_changed("NAV_MEDIA_TYPE_DVD");   // IN_USE_BY_NAVI (copying)
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // UPDATE_IN_PROGRESS, progress 0
    // the eject request with the update running brings the "Navigation data is being downloaded"
    // screen (see run_post_boot_install)
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    notify(-1, kRequestMediaEject, "RequestMediaEjectNfy", O("RequestMediaEjectNfy", {{"navMediaType", E("NAV_MEDIA_TYPE_DVD")}}));
    Disc src;
    std::string error;
    bool ok = src.open(source, error) && copy_map_to_hdd(src, std::filesystem::u8path(hdd_dir), g_dvd_info.number["VW"], true);
    if (ok && load_map(hdd_dir, error)) {
        g_nomap = false;
        notify(-1, kStreetAddress, "StreetAddressChangedNfy", O("StreetAddressChangedNfy", {{"address", car_street_address()}}));
        logf("install: finished; navigation runs from the hard disk, the DVD may be removed\n");
    } else {
        ok = false;
        g_check.accepted = false;
        logf("install: the first map failed: %s\n", error.empty() ? "the copy failed" : error.c_str());
    }
    { std::lock_guard<std::mutex> lock(g_media.m); g_media.progress = 100; g_media.hdd_ready = ok; g_media.copying = false; g_media.hdd_consistent = ok; }
    media_info_changed("NAV_MEDIA_TYPE_HDD");   // CONSISTENT, then IN_USE_BY_NAVI: "Finished entering navigation files"
    { std::lock_guard<std::mutex> lock(g_media.m); g_media.hdd_consistent = false; }
    media_info_changed("NAV_MEDIA_TYPE_HDD");
    media_info_changed("NAV_MEDIA_TYPE_DVD");   // CONSISTENT: a valid disc still in the drive
}

// Media > Install map from SD card -- the host's "installmap <folder>": the unit's checks, then the
// map copied to hdd/navdb.new in the background, used from the next start (no firmware screens).
std::string install_sd_map(const std::string& path) {
    Disc d;
    std::string error;
    if (path.empty() || !d.open(path, error)) return "nomap\n";
    std::string hdd_dir;
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        if (g_media.hdd_dir.empty()) return "nomap\n";
        if (g_media.copying || g_media.sd_copying) return "busy\n";
        hdd_dir = g_media.hdd_dir;
    }
    std::string refused = disc_refusal(d);
    if (!refused.empty()) return "refused\n" + refused;
    DiscInfo info;
    read_disc_info(d, info);
    { std::lock_guard<std::mutex> lock(g_media.m); g_media.sd_copying = true; }
    std::thread([path, hdd_dir, id = info.number["VW"]] {
        Disc src;
        std::string err;
        bool ok = src.open(path, err) && copy_map_to_hdd(src, std::filesystem::u8path(hdd_dir + ".new"), id, false);
        { std::lock_guard<std::mutex> lock(g_media.m); g_media.sd_copying = false; }
        logf(ok ? "SD map: %s copied to the hard disk; used from the next start\n" : "SD map: copying %s failed\n", path.c_str());
    }).detach();
    return "ok\n";
}

// Media > Eject disc -- the host's "ejectdvd": refused while the disc is being copied.
std::string eject_dvd() {
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        if (g_media.copying) return "busy\n";
        if (!g_media.dvd_in) return "ok\n";
        g_media.dvd_in = false;
        g_media.insert_pending = false;
        g_media.dvd_in_use = false;
    }
    logf("media: the map disc was ejected\n");
    std::thread([] { eject_dvd_done(); }).detach();
    return "ok\n";
}

Value guidance_sentence_value(const std::string& text, int64_t maneuver, double to_m, bool forced) {
    return O("GuidanceSentenceDescription",
             {{"sentenceDescriptionType", E("SENTENCE_DESCRIPTION_GUIDANCE")},
              {"sentenceKey", I(g_sentence_key++)},
              {"details", S("")},
              {"sentence", S(text)},
              {"priority", I(forced ? 1 : 2)},
              {"timestampSent", I(0)},
              {"timestampExpire", I(0)},
              {"duration", I(0)},
              {"interruptible", B(true)},
              {"ignoreSilent", B(forced)},
              {"language", S(voice_language())},
              {"unitOfMeasurement", E("UNIT_OF_MEASUREMENT_METRICAL")},
              {"forced", B(forced)},
              {"firstRelatedManeuverDescription", I(maneuver)},
              {"countRelatedManeuverDescriptions", I(1)},
              {"distanceToManeuverDescription", I(static_cast<int64_t>(std::max(0.0, to_m)))},
              {"distanceToManeuverDescriptionInitial", I(static_cast<int64_t>(std::max(0.0, to_m)))},
              {"positionProperty", E("POSITION_PROPERTY_URBAN")}});
}

// speak the sentence for manoeuvre k (index) of the guided route
void announce(int32_t guidance_model, const nav::Route& r, int64_t k, double to_m, bool now, bool forced) {
    if (k < 0) return;
    std::string text = guidance_sentence(r, static_cast<size_t>(k), to_m, now, voice_language());
    if (text.empty()) return;
    logf("guidance: say \"%s\"%s\n", text.c_str(), forced ? " (forced)" : "");
    notify(guidance_model, kGuidanceSentenceChanged, "GuidanceSentenceChangedNfy",
           O("GuidanceSentenceChangedNfy", {{"guidanceSentences", A({guidance_sentence_value(text, k + 1, to_m, forced)})}}));
}

constexpr int32_t kMapConfigurationChanged = 33685760;

struct RouteObj {
    int32_t handle = 0, journey = 0, info = 0;
    int mode = 0;                                  // the router's: 0 fastest, 1 shortest, 2 economic
    std::mutex m;
    bool done = false, ok = false;
    std::atomic<bool> guided{false};               // its guidance (the drive) began: once
    std::string why;
    nav::Route route;
};
using RouteP = std::shared_ptr<RouteObj>;
std::mutex g_routes_mutex;
std::map<int32_t, Pt> g_journey_dest;             // journey -> its destination
std::map<int32_t, std::vector<int>> g_journey_modes;   // journey -> its alternative routes' options (router modes)
std::map<int32_t, int> g_journey_mode;                  // journey -> its route option (the one route without alternatives)
std::set<int32_t> g_shown_routes;                  // routes shown besides the guided one (SetRouteAppearanceReq)

// RouteOptionType <-> the router's mode (fastest 0, shortest 1, economic 2; "optimal": fastest)
int mode_of_option(const std::string& type) {
    if (type == "ROUTE_OPTION_SHORT_ROUTE") return 1;
    if (type == "ROUTE_OPTION_ECONOMIC_ROUTE") return 2;
    return 0;
}
const char* option_of_mode(int mode) {
    return mode == 1 ? "ROUTE_OPTION_SHORT_ROUTE" : mode == 2 ? "ROUTE_OPTION_ECONOMIC_ROUTE" : "ROUTE_OPTION_FASTEST_ROUTE";
}
std::map<int32_t, std::vector<int32_t>> g_journey_routes;
std::map<int32_t, RouteP> g_routes;                // by route and by route info handle
int32_t g_journey_model = 0, g_guidance_model = 0;

struct Guidance {
    std::mutex m;
    RouteP route;
    double along = 0;   // metres driven along the route
};
Guidance g_guidance;

RouteP route_obj(int32_t handle) {
    std::lock_guard<std::mutex> lock(g_routes_mutex);
    auto it = g_routes.find(handle);
    return it == g_routes.end() ? nullptr : it->second;
}

// In the overview (MAP_MODE_OVERVIEW_MAP) the view fits the shown routes: the smallest zoom step
// at which they fit the part of the view the HMI leaves free (SetVisibleAreaReq), centred there.
void fit_overview(int32_t view) {
    std::vector<int32_t> ids;
    {
        std::lock_guard<std::mutex> lock(g_routes_mutex);
        ids.assign(g_shown_routes.begin(), g_shown_routes.end());
    }
    double lat0 = 90, lat1 = -90, lon0 = 180, lon1 = -180;
    for (int32_t id : ids) {
        RouteP ro = route_obj(id);
        if (!ro) continue;
        std::lock_guard<std::mutex> lock(ro->m);
        for (const Pt& p : ro->route.points) {
            lat0 = std::min(lat0, p.lat); lat1 = std::max(lat1, p.lat);
            lon0 = std::min(lon0, p.lon); lon1 = std::max(lon1, p.lon);
        }
    }
    if (lat0 > lat1) return;
    g_map.view(view, [&](ViewState& v) {
        if (!v.overview) return;
        int w = v.right - v.left, h = v.bottom - v.top;
        int al = v.has_area ? v.area_left : 0, at = v.has_area ? v.area_top : 0;
        int ar = v.has_area ? v.area_right : w, ab = v.has_area ? v.area_bottom : h;
        double clat = (lat0 + lat1) / 2, clon = (lon0 + lon1) / 2;
        double cosl = std::cos(clat * 3.14159265358979323846 / 180.0);
        double dy = (lat1 - lat0) * 111320.0, dx = (lon1 - lon0) * 111320.0 * cosl;
        int step = kMapScaleCount - 1;
        for (int k = 0; k < kMapScaleCount; ++k)
            if (dx / metres_per_pixel(k) <= 0.9 * (ar - al) && dy / metres_per_pixel(k) <= 0.9 * (ab - at)) { step = k; break; }
        double mpp = metres_per_pixel(step);
        // the routes' centre at the free area's centre: the view's centre shifted by the difference
        double ex = (w / 2.0 - (al + ar) / 2.0) * mpp, ny = ((at + ab) / 2.0 - h / 2.0) * mpp;
        v.center_lat = clat + ny / 111320.0;
        v.center_lon = clon + ex / (111320.0 * cosl);
        v.has_center = true;
        v.follow = false;
        v.scale = step;
    });
}

// a MapTrafficInformation's sign: message id, icon, priority, first location (radians)
MapLayer::TrafficSign traffic_sign(const Value& m) {
    MapLayer::TrafficSign s{static_cast<int32_t>(m.int_of("msgID")), static_cast<int>(m.int_of("catID")),
                            static_cast<int>(m.int_of("catPriority")), 0, 0};
    const Value* at = m.get("locations");
    if (at && !at->items.empty() && !at->items[0].null()) {
        const Value& c = at->items[0];
        const Value* lat = c.get("latitude");
        const Value* lon = c.get("longitude");
        s.lat = lat ? lat->d * kDegPerRad : 0;
        s.lon = lon ? lon->d * kDegPerRad : 0;
    }
    return s;
}

// a route's status: in progress, fully available, or an error
Value status_fields(RouteObj& r, bool section) {
    bool done, ok;
    {
        std::lock_guard<std::mutex> lock(r.m);
        done = r.done;
        ok = r.ok;
    }
    auto pick = [&](const char* busy, const char* avail, const char* err) { return E(!done ? busy : ok ? avail : err); };
    Value v = O(section ? "RouteSectionStatusSet" : "RouteStatusSet",
                {{"StatusManeuver", pick("STATUS_MANEUVER_FULLYINPROGRESS", "STATUS_MANEUVER_FULLYAVAILABLE", "STATUS_MANEUVER_ERROR")},
                 {"StatusRoutePath", pick("STATUS_ROUTEPATH_FULLYINPROGRESS", "STATUS_ROUTEPATH_FULLYAVAILABLE", "STATUS_ROUTEPATH_ERROR")},
                 {"StatusGeneral", pick("STATUS_GENERAL_INITIAL", "STATUS_GENERAL_INITIAL", "STATUS_GENERAL_ERROR")},
                 {"StatusStreetList", pick("STATUS_STREETLIST_INITIAL", "STATUS_STREETLIST_AVAILABLE", "STATUS_STREETLIST_ERROR")},
                 {"StatusSpecialityList", pick("STATUS_SPECIALITYLIST_INITIAL", "STATUS_SPECIALITYLIST_AVAILABLE", "STATUS_SPECIALITYLIST_ERROR")},
                 {"StatusManeuverList", pick("STATUS_MANEUVERLIST_INITIAL", "STATUS_MANEUVERLIST_AVAILABLE", "STATUS_MANEUVERLIST_ERROR")},
                 {"StatusRouteCriteriaViolation", I(0)},
                 {"StatusRoadClassStatistic", pick("STATUS_ROADCLASSSTATISTIC_INITIAL", "STATUS_ROADCLASSSTATISTIC_AVAILABLE", "STATUS_ROADCLASSSTATISTIC_ERROR")},
                 {"RoutePathCalculationProgress", I(done ? 100 : 0)},
                 {"RoutePathDetailProgress", I(done ? 100 : 0)},
                 {"StatusRoutePathDetail", pick("STATUS_ROUTEPATHDETAIL_FULLYINPROGRESS", "STATUS_ROUTEPATHDETAIL_FULLYAVAILABLE", "STATUS_ROUTEPATHDETAIL_ERROR")},
                 {"ErrorCode", E(!done || ok ? "ERROR_INITIAL" : "ERROR_NOROUTEFOUND")}});
    return v;
}

// the same with every "...Changed" flag set (a notification)
Value changed(Value v) {
    const Type* t = g_proto.type(v.s);
    if (t)
        for (const Field& f : t->fields)
            if (f.name.size() > 7 && f.name.compare(f.name.size() - 7, 7, "Changed") == 0) v.set(f.name, B(true));
    return v;
}

void guidance_began(RouteP r);
void traffic_on_new_route(RouteP r);

// A route's calculation: on a worker thread; its listeners hear when it is done.
void calculate(RouteP r, Pt from, Pt to) {
    std::thread([r, from, to] {
        nav::Route route;
        std::string why;
        Options options;
        options.mode = r->mode;
        bool ok = g_net.route(from, to, options, route, why);
        {
            std::lock_guard<std::mutex> lock(r->m);
            r->route = std::move(route);
            r->ok = ok;
            r->why = why;
            r->done = true;
        }
        logf("route %d (%s): %s\n", r->handle, option_of_mode(r->mode),
             ok ? (std::to_string(static_cast<int>(r->route.length)) + " m, " + std::to_string(static_cast<int>(r->route.time)) +
                   " s, " + std::to_string(r->route.maneuvers.size()) + " manoeuvres").c_str()
                : why.c_str());
        // the client registers its listeners after the handles came back: wait a moment for them
        for (int k = 0; k < 20 && !has_listener(r->handle, kRouteStatusChanged); ++k)
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        notify(r->handle, kRouteSectionChanged, "RouteSectionChangedNfy",
               O("RouteSectionChangedNfy", {{"reason", E("ROUTE_ROUTESECTION_STATUSCHANGED")},
                                            {"routePathCalculationReason", E("ROUTEPATH_CALCULATIONREASON_INITIAL")},
                                            {"routeSectionId", I(0)},
                                            {"route__H", I(r->handle)},
                                            {"routeSectionStatusSet", changed(status_fields(*r, true))}}));
        notify(r->handle, kRouteStatusChanged, "RouteStatusChangedNfy",
               O("RouteStatusChangedNfy", {{"route__H", I(r->handle)},
                                           {"status", changed(status_fields(*r, false))},
                                           {"routePathCalculationReason", E("ROUTEPATH_CALCULATIONREASON_INITIAL")}}));
        bool guided;
        {
            std::lock_guard<std::mutex> lock(g_guidance.m);
            guided = g_guidance.route == r;
        }
        if (guided) guidance_began(r);
    }).detach();
}

Value routes_of(int32_t journey) {
    std::lock_guard<std::mutex> lock(g_routes_mutex);
    std::vector<Value> h;
    for (int32_t r : g_journey_routes[journey]) h.push_back(I(r));
    return A(h);
}

// --- the guided route: the current manoeuvre and how far it is -------------------------------------

Value maneuver_value(const nav::Route& r, size_t k) {
    const Maneuver& m = r.maneuvers[k];
    bool dest = m.pictogram == "Arrived";
    bool ring = m.pictogram.compare(0, 10, "Roundabout") == 0;
    double prev = k ? m.at - r.maneuvers[k - 1].at : m.at;
    double next = k + 1 < r.maneuvers.size() ? r.maneuvers[k + 1].at - m.at : 0;
    Value names = O("ManeuverStreetNameSet", {{"roadClass", E("ROAD_CLASS_STREET")},
                                              {"streetNames", A({O("ManeuverName", {{"name", S(m.name)}, {"speakable", B(true)}})})}});
    Pt p = r.point_at(m.at);
    // the subclass its type names: the HMI casts a TURN to ManeuverDescriptionTurn (and a
    // DESTINATION to ManeuverDescriptionDestination) -- the base class made its guidance task throw
    const char* cls = ring ? "ManeuverDescriptionRoundabout" : dest ? "ManeuverDescriptionDestination" : "ManeuverDescriptionTurn";
    Value v = O(cls,
                {{"ID", I(static_cast<int64_t>(k) + 1)},
                 {"trafficFlow", E("TRAFFIC_FLOW_RIGHT")},
                 {"distanceToPreviousManeuverDescription", I(static_cast<int64_t>(prev))},
                 {"distanceToNextManeuverDescription", I(static_cast<int64_t>(next))},
                 {"maneuverDescriptionType", E(dest ? "MANEUVERDESCRIPTION_TYPE_DESTINATION" : ring ? "MANEUVERDESCRIPTION_TYPE_ROUNDABOUT"
                                                                                                  : "MANEUVERDESCRIPTION_TYPE_TURN")},
                 {"entryStreetnames", O("ManeuverStreetNameSet", {{"roadClass", E("ROAD_CLASS_STREET")},
                                                                  {"streetNames", A({O("ManeuverName", {{"name", S(r.street_at(m.at - 1))}})})}})},
                 {"exitStreetnames", names},
                 {"bargraphUpperLimit", I(300)},
                 {"location", O("Location", {{"locationType", E("LOCATION_COORDINATE_ON_ROAD")}, {"coordinate", coordinate(p.lat, p.lon)}})},
                 {"images", A({O("NavigationImage", {{"name", S(m.pictogram)}, {"navigationImageType", E("NAVIGATIONIMAGE_TYPE_MANEUVERICON")}})})}});
    if (ring) v.set("orientationBarNumberOfExit", I(m.exit));
    if (dest) {
        v.set("destinationType", E("MANEUVERDESCRIPTION_DESTINATION_TYPE_FINAL_STAGE"));
        v.set("characteristic", E("MANEUVERDESCRIPTION_DESTINATION_CHARACTERISTIC_INTERSECTION"));
        v.set("side", E("MANEUVERDESCRIPTION_DESTINATION_SIDE_ON_ROUTE"));
    } else if (!ring) {
        // the direction by the turn's angle (+ right): straight within 20 degrees, keep within 45,
        // a U-turn beyond 160
        double a = m.angle;
        const char* dir = std::fabs(a) <= 20 ? "TURN_DIRECTION_STRAIGHT_ON"
                          : std::fabs(a) >= 160 ? "TURN_DIRECTION_UTURN"
                          : std::fabs(a) <= 45 ? (a > 0 ? "TURN_DIRECTION_KEEP_RIGHT" : "TURN_DIRECTION_KEEP_LEFT")
                                               : (a > 0 ? "TURN_DIRECTION_TURN_RIGHT" : "TURN_DIRECTION_TURN_LEFT");
        v.set("turnDirectionType", E(dir));
        v.set("junctionType", E("JUNCTION_TYPE_STANDARD_CROSSING"));
    }
    return v;
}

// the manoeuvre ahead of the car on the guided route (index), -1 without guidance
int64_t next_maneuver_index(const nav::Route& r, double along) {
    for (size_t k = 0; k < r.maneuvers.size(); ++k)
        if (r.maneuvers[k].at > along + 1.0) return static_cast<int64_t>(k);
    return r.maneuvers.empty() ? -1 : static_cast<int64_t>(r.maneuvers.size()) - 1;
}

Value guidance_status(bool active) {
    return O("GuidanceStatusSet", {{"guidanceStatus", E(active ? "GUIDANCE_STATUS_ON_ROUTE" : "GUIDANCE_STATUS_INITIAL")},
                                   {"guidanceStatusManeuver", E(active ? "GUIDANCE_STATUS_MANEUVER_AVAILABLE" : "GUIDANCE_STATUS_MANEUVER_NOT_AVAILABLE")},
                                   {"guidanceStatusSpecialArea", E("GUIDANCE_STATUS_SPECIAL_AREA_OUTSIDE")},
                                   {"lastStage", B(true)},
                                   {"guidanceStatusRoute", E(active ? "GUIDANCE_STATUS_ROUTE_ON" : "GUIDANCE_STATUS_ROUTE_INITIAL")}});
}

Value proximity(const nav::Route& r, double along) {
    int64_t k = next_maneuver_index(r, along);
    double to_m = k >= 0 ? r.maneuvers[static_cast<size_t>(k)].at - along : 0;
    return O("ManeuverProximity", {{"maneuverDescriptionId", I(k + 1)},
                                   {"distanceToManeuverDescription", I(static_cast<int64_t>(std::max(0.0, to_m)))},
                                   {"distanceToFinalStage", I(static_cast<int64_t>(std::max(0.0, r.length - along)))},
                                   // the way left (the route list drops the streets behind it)
                                   {"distanceOnRoadToLastNode", I(static_cast<int64_t>(std::max(0.0, r.length - along)))},
                                   {"distanceToNextStage", I(static_cast<int64_t>(std::max(0.0, r.length - along)))},
                                   {"distanceToStages", A({O("StageDistances", {{"distanceToStage", I(static_cast<int64_t>(std::max(0.0, r.length - along)))}})})}});
}

Value car_mm_position();

// The guided route is ready: its first manoeuvre, and the car starts along it.
void guidance_began(RouteP r) {
    if (!r->ok || r->route.maneuvers.empty()) return;
    // the calculation's end and the start of guidance may both get here
    if (r->guided.exchange(true)) return;
    g_map.route(r->route.points);
    notify(g_guidance_model, kManeuverChanged, "ManeuverChangedNfy",
           O("ManeuverChangedNfy", {{"maneuverDescription", maneuver_value(r->route, static_cast<size_t>(next_maneuver_index(r->route, 0)))}}));
    notify(g_guidance_model, kManeuverProximityChanged, "ManeuverProximityChangedNfy",
           O("ManeuverProximityChangedNfy", {{"maneuverProximity", proximity(r->route, 0)}}));
    // The simulated drive (no GPS on this computer): along the route at the speeds it was
    // calculated with; positions, the distance to the next manoeuvre, the manoeuvres and the
    // street go out as the car moves. Guidance ends on arrival.
    std::thread([r] {
        const double dt = 0.5;
        int64_t last_k = next_maneuver_index(r->route, 0);
        int last_stage = 0, tier = -1;
        std::string last_street;
        for (;;) {
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(dt * 1000)));
            std::shared_lock<std::shared_mutex> map_lock(g_map_rw);
            double along, heading = 0;
            {
                std::lock_guard<std::mutex> lock(g_guidance.m);
                if (g_guidance.route != r) return;   // guidance stopped or another route
                const nav::Route& R = r->route;
                // the speed the route was costed with here
                double t0 = R.time_at(g_guidance.along), t1 = R.time_at(g_guidance.along + 20);
                double v = t1 > t0 ? 20.0 / (t1 - t0) : 8.0;
                g_guidance.along = std::min(R.length, g_guidance.along + v * dt);
                along = g_guidance.along;
                Pt p = R.point_at(along, &heading);
                g_car.lat = p.lat;
                g_car.lon = p.lon;
                g_car.heading = static_cast<float>(heading);
                g_car.speed = static_cast<float>(along >= R.length ? 0 : v * 3.6);
            }
            {
        std::vector<std::string> iso3;
        for (const Country& c : g_addr.countries()) {
            if (iso3.size() <= static_cast<size_t>(c.index)) iso3.resize(static_cast<size_t>(c.index) + 1);
            iso3[static_cast<size_t>(c.index)] = c.iso3;
        }
        g_map.countries(iso3);
    }
    g_map.car(g_car.lat, g_car.lon, g_car.heading);
            notify(-1, kMapMatchingPosition, "MapMatchingPositionChangedNfy", O("MapMatchingPositionChangedNfy", {{"position", car_mm_position()}}));
            notify(g_guidance_model, kManeuverProximityChanged, "ManeuverProximityChangedNfy",
                   O("ManeuverProximityChangedNfy", {{"maneuverProximity", proximity(r->route, along)}}));
            int64_t k = next_maneuver_index(r->route, along);
            if (k != last_k) {
                last_k = k;
                last_stage = 0;
                tier = -1;
                notify(g_guidance_model, kManeuverChanged, "ManeuverChangedNfy",
                       O("ManeuverChangedNfy", {{"maneuverDescription", maneuver_value(r->route, static_cast<size_t>(k))}}));
            }
            if (k >= 0) {
                double to_m = r->route.maneuvers[static_cast<size_t>(k)].at - along, from_m = 0;
                if (tier < 0) tier = speed_tier(g_car.speed);
                int stage = trigger_stage(to_m, tier, &from_m);
                if (last_stage == 0 || stage < last_stage) {
                    bool first = last_stage == 0;
                    last_stage = stage;
                    notify(g_guidance_model, kManeuverTriggerChanged, "ManeuverTriggerChangedNfy",
                           trigger_value(stage, k + 1, to_m, from_m, tier == 2));
                    if (stage < 4 && !(first && stage == 1 && k > 0)) announce(g_guidance_model, r->route, k, to_m, stage == 1, false);
                }
            }
            std::string street = r->route.street_at(along);
            if (street != last_street) {
                last_street = street;
                const Country* c = g_addr.country_at(g_car.lon, g_car.lat);
                notify(-1, kStreetAddress, "StreetAddressChangedNfy",
                       O("StreetAddressChangedNfy", {{"address", O("StreetAddressType", {{"country", S(c ? c->name : std::string())},
                                                                                         {"city", S(g_addr.nearest_city(g_car.lon, g_car.lat).name)},
                                                                                         {"street", S(street)},
                                                                                         {"iso2CountryCode", S(c ? c->iso2 : std::string())},
                                                                                         {"positionProperty", E("POSITION_PROPERTY_URBAN")}})}}));
            }
            if (along >= r->route.length) {   // arrived
                logf("guidance: arrived\n");
                g_map.route({});
                {
                    std::lock_guard<std::mutex> lock(g_guidance.m);
                    if (g_guidance.route == r) g_guidance.route.reset();
                }
                notify(g_guidance_model, kGuidanceActiveChanged, "GuidanceActiveChangedNfy", O("GuidanceActiveChangedNfy", {{"guidanceActive", B(false)}}));
                notify(g_guidance_model, kGuidanceStatusChanged, "GuidanceStatusChangedNfy",
                       O("GuidanceStatusChangedNfy", {{"guidanceStatusSet", changed(guidance_status(false))}}));
                return;
            }
        }
    }).detach();
    traffic_on_new_route(r);
}

// --- traffic: the engine's assessment of the messages, and detours ----------------------------
//
// The firmware hands the engine each traffic message (AddTrafficInformationReq: its location and
// length) and keeps it while the engine has it assessed: TrafficSituationChangedNfy NEW, with
// the guided route's details when the message lies on it (the jam's length and delay on the route,
// how far ahead) -- its dynamic route then weighs the delay. Past its threshold it asks for a
// detour (CalculateDetourReq): here a route from the car to the destination that keeps off the
// jams, announced as a new route under the detour's id (TrafficSituationChangedNfy NEW_ROUTE with
// the messages on it); the firmware compares both by their road classes
// (GetRoadClassStatisticReq) and selects the detour (SelectDetourReq; with "TMC auto" itself,
// else after asking), which becomes the guided route.

struct TrafficMsg {
    int64_t id = 0, version = 0;
    double lat = 0, lon = 0;   // the location: the jam's head (degrees)
    int length = 0;            // metres
    int event = 0;             // ALERT-C event
    double heading = std::nan("");   // the route's direction there, once seen on the guided route
};
std::mutex g_traffic_m;
std::map<int64_t, TrafficMsg> g_traffic;

struct Detour {
    nav::Route route;
    double along = 0;   // where the car was on the guided route when it was calculated
};
std::map<int32_t, std::map<int32_t, Detour>> g_detours;   // guided route -> detour id -> detour
int32_t g_next_detour = 0;
std::atomic<int32_t> g_next_blocking{0};
std::map<int32_t, std::vector<Pt>> g_blockings;   // a blocking's key -> its stretch's points (the HMI's blockings)
void block_and_reroute(RouteP ro, int32_t key, double a0, double a1);

// Where a message lies on a route, ahead of `from` metres along it: the jam [tail, head] in metres
// along, its delay and the route point indices; on = false when it is not on the route.
struct OnRoute {
    bool on = false;
    double head = 0, tail = 0, heading = 0;
    Pt tail_pt{};   // where the jam begins
    int delay = 0;
    int64_t index_from = 0, index_to = 0;
};

// the speed in a jam of this kind (km/h): stationary, queuing, accident, roadworks, else slow
double jam_kmh(int event) {
    switch (event) {
        case 101: return 5;
        case 108: return 15;
        case 201: return 10;
        case 701: return 20;
        default: return 15;
    }
}

int64_t point_index(const nav::Route& R, double along) {
    auto it = std::lower_bound(R.cum.begin(), R.cum.end(), along);
    return std::min<int64_t>(static_cast<int64_t>(it - R.cum.begin()), static_cast<int64_t>(R.points.size()) - 1);
}

OnRoute on_route(const nav::Route& R, const TrafficMsg& m, double from) {
    constexpr double kNearM = 50;   // the location this near the route is on it
    OnRoute o;
    const double kx = 111320.0 * std::cos(m.lat / kDegPerRad);
    double best = kNearM, at = -1, heading = 0;
    for (size_t k = 1; k < R.points.size() && k < R.cum.size(); ++k) {
        if (R.cum[k] < from) continue;
        const Pt &a = R.points[k - 1], &b = R.points[k];
        double ax = (a.lon - m.lon) * kx, ay = (a.lat - m.lat) * 111320.0, bx = (b.lon - m.lon) * kx, by = (b.lat - m.lat) * 111320.0;
        double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        double t = len2 > 0 ? std::max(0.0, std::min(1.0, -(ax * dx + ay * dy) / len2)) : 0;
        double d = std::hypot(ax + t * dx, ay + t * dy);
        if (d >= best) continue;
        double hd = std::atan2(dx, dy) * kDegPerRad;   // degrees from north
        // the other carriageway (the message's direction is the guided route's) does not count
        if (!std::isnan(m.heading) && std::fabs(std::remainder(hd - m.heading, 360.0)) > 60) continue;
        best = d;
        at = R.cum[k - 1] + t * (R.cum[k] - R.cum[k - 1]);
        heading = hd;
    }
    if (at < 0 || at < from) return o;
    o.on = true;
    o.head = at;
    o.tail = std::max(from, at - m.length);
    o.tail_pt = R.point_at(o.tail);
    o.heading = heading;
    double free_s = R.time_at(o.head) - R.time_at(o.tail);
    o.delay = static_cast<int>(std::max(0.0, (o.head - o.tail) / (jam_kmh(m.event) / 3.6) - free_s));
    o.index_from = point_index(R, o.tail);
    o.index_to = point_index(R, o.head);
    return o;
}

// --- the route list: the route's streets ------------------------------------------------------

struct StreetEntry {
    std::string name;
    double from = 0, length = 0;   // metres along the route
    size_t step = 0;               // its first step
    int klass = 0;                 // its lowest (most important) road class
};

// Consecutive steps of one name make an entry; unnamed bits belong to the street before them.
std::vector<StreetEntry> street_list(const nav::Route& r) {
    std::vector<StreetEntry> out;
    double along = 0;
    for (size_t i = 0; i < r.steps.size(); ++i) {
        const nav::Step& st = r.steps[i];
        if (!out.empty() && (st.name.empty() || st.name == out.back().name)) {
            out.back().length += st.length;
            out.back().klass = std::min(out.back().klass, st.klass);
        } else {
            StreetEntry e;
            e.name = st.name;
            e.from = along;
            e.length = st.length;
            e.step = i;
            e.klass = st.klass;
            out.push_back(e);
        }
        along += st.length;
    }
    return out;
}

// fromIndex..toIndex (the request's fields) of a list request, inside 0..n-1 (toIndex -1 or past the end: the rest)
void index_range(const Value* f, const Value* t, int64_t n, int64_t& from, int64_t& to) {
    from = f ? std::max<int64_t>(0, f->i) : 0;
    to = t ? t->i : -1;
    if (to < 0 || to >= n) to = n - 1;
    if (from > to) { from = 0; to = -1; }
}

// a street list entry's town: the one its street's record names, as the unit's street list
// (db_city); the nearest town when the record names none
City entry_city(const Pt& p) {
    City c = g_addr.road_city(g_addr.nearest_road(p.lon, p.lat, 0.002));
    return c.record >= 0 ? c : g_addr.nearest_city(p.lon, p.lat);
}

Value street_entry_value(const nav::Route& r, const StreetEntry& e) {
    Pt mid = r.point_at(e.from + e.length / 2);
    // the HMI (RouteListMessage): accumulatedLength is the entry's length, shown in the list;
    // distanceOnRoadToLastNode the way left at its start (less the length: at its end, which
    // drops the streets driven past)
    return O("StreetListEntry", {{"accumulatedLength", I(static_cast<int64_t>(e.length))},
                                 {"distanceOnRoadToLastNode", I(static_cast<int64_t>(r.length - e.from))},
                                 {"cityName", S(entry_city(mid).name)},
                                 {"contextChange", E("AREA_INFO_NO_INFO")},
                                 {"countryChanged", B(false)},
                                 {"depth", I(0)},
                                 {"routePathIndex", I(static_cast<int64_t>(e.step))},
                                 {"lastSegID", I(0)},
                                 {"length", I(static_cast<int64_t>(e.length))},
                                 {"maxRank", I(0)},
                                 {"minClass", I(e.klass)},
                                 {"rampFlag", I(0)},
                                 {"skipReason", I(0)},
                                 {"skipToIndex", I(0)},
                                 {"streetName", S(e.name)},
                                 {"streetNameType", I(0)},
                                 {"streetNameCountryCode", S("")},
                                 {"streetNumber", S("")},
                                 {"streetNumberType", I(0)},
                                 {"streetNumberCountryCode", S("")},
                                 {"streetNameToBePreferred", B(true)},
                                 {"toBeSkipped", B(false)},
                                 {"urbanFlag", I(0)}});
}

Value journey_route_id(int32_t journey, int32_t route, int32_t detour) {
    return O("JourneyRouteId", {{"journeyId", I(journey)}, {"routeId", I(route)}, {"routeSectionId", I(0)}, {"routeSectionDetourId", I(detour)}});
}

// The message's situation: assessed, with the details of each route it lies on.
Value situation(const TrafficMsg& m, const std::vector<std::pair<Value, OnRoute>>& on, double car_along) {
    std::vector<Value> details;
    int delay = 0;
    for (const auto& r : on) {
        delay = std::max(delay, r.second.delay);
        details.push_back(O("TrafficSituationDetails",
                            {{"route", r.first},
                             {"onRouteInformation", O("OnRouteInformation", {{"DelayOfTrafficInformationOnRouteIgnoredForDetour", B(false)},
                                                                             {"affectedLengthOnRouteInMeters", I(static_cast<int64_t>(r.second.head - r.second.tail))},
                                                                             {"delayOnRouteInSeconds", I(r.second.delay)},
                                                                             {"delayOnRouteDeltaInSeconds", I(0)},
                                                                             {"distanceToTrafficEventOnRouteInMeters", I(static_cast<int64_t>(std::max(0.0, r.second.tail - car_along)))},
                                                                             {"exitDistance", I(-1)},
                                                                             {"exitPosition", coordinate(r.second.tail_pt.lat, r.second.tail_pt.lon)},
                                                                             {"routePathIndexFrom", I(r.second.index_from)},
                                                                             {"routePathIndexTo", I(r.second.index_to)},
                                                                             {"lastExit", B(false)},
                                                                             {"routePathId", I(0)}})}}));
    }
    return O("TrafficSituation", {{"trafficMessageId", I(m.id)},
                                  {"versionNumber", I(m.version)},
                                  {"assessmentStatus", E("RESOLVED")},
                                  {"carInJam", B(false)},
                                  {"delayInSeconds", I(delay)},
                                  {"TrafficSituationDetails", A(details)}});
}

void traffic_notify(const char* reason, std::vector<Value> situations, Value route = Value()) {
    notify(-1, kTrafficSituationChanged, "TrafficSituationChangedNfy",
           O("TrafficSituationChangedNfy", {{"trafficSituationReason", E(reason)},
                                            {"currentCarPosition", coordinate(g_car.lat, g_car.lon)},   // the listeners read it
                                            {"routeNewOrDeleted", route},
                                            {"trafficSituationArray", A(std::move(situations))}}));
}

// A message's situation on the guided route (if any); the first sighting fixes its direction.
Value guided_situation(TrafficMsg& m) {
    RouteP g;
    double along = 0;
    {
        std::lock_guard<std::mutex> lock(g_guidance.m);
        g = g_guidance.route;
        along = g_guidance.along;
    }
    std::vector<std::pair<Value, OnRoute>> on;
    if (g && g->ok) {
        OnRoute o = on_route(g->route, m, along);
        if (o.on) {
            if (std::isnan(m.heading)) m.heading = o.heading;
            on.push_back({journey_route_id(g->journey, g->handle, -1), o});
        }
    }
    return situation(m, on, along);
}

// A new guided route (guidance began, a detour taken): every message assessed again for it.
void traffic_on_new_route(RouteP r) {
    std::thread([r] {
        std::vector<int64_t> ids;
        {
            std::lock_guard<std::mutex> lock(g_traffic_m);
            for (const auto& kv : g_traffic) ids.push_back(kv.first);
        }
        for (int64_t id : ids) {
            Value s;
            {
                std::lock_guard<std::mutex> lock(g_traffic_m);
                auto it = g_traffic.find(id);
                if (it == g_traffic.end()) continue;
                s = guided_situation(it->second);
            }
            traffic_notify("INFORMATION_UPDATE", {s});   // one message per notification
        }
    }).detach();
}

// The jams on the guided route ahead of the car: their stretches' points, about 10 m apart.
std::vector<Pt> jam_points(const nav::Route& R, double along) {
    std::vector<Pt> out;
    std::lock_guard<std::mutex> lock(g_traffic_m);
    for (const auto& kv : g_traffic) {
        OnRoute o = on_route(R, kv.second, along);
        if (!o.on) continue;
        for (double a = o.tail; a <= o.head; a += 10) out.push_back(R.point_at(a));
        for (int64_t k = o.index_from; k <= o.index_to && k < static_cast<int64_t>(R.points.size()); ++k) out.push_back(R.points[static_cast<size_t>(k)]);
    }
    return out;
}

// --- positions on a route (the jam ahead, the blockings) ---------------------------------------

struct RoutePos {
    double along = 0, dist = 0;   // metres along the route; metres off it
    size_t point = 0;             // the shape point before it
};

// The route's nearest point to (lat, lon).
RoutePos nearest_on_route(const nav::Route& R, double lat, double lon) {
    RoutePos best;
    best.dist = 1e18;
    double kx = std::cos(lat / kDegPerRad) * 111320.0, ky = 111320.0;
    for (size_t k = 0; k + 1 < R.points.size(); ++k) {
        double ax = (R.points[k].lon - lon) * kx, ay = (R.points[k].lat - lat) * ky;
        double bx = (R.points[k + 1].lon - lon) * kx, by = (R.points[k + 1].lat - lat) * ky;
        double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
        double t = len2 > 0 ? std::max(0.0, std::min(1.0, -(ax * dx + ay * dy) / len2)) : 0.0;
        double px = ax + t * dx, py = ay + t * dy, d = std::sqrt(px * px + py * py);
        if (d < best.dist) {
            best.dist = d;
            best.point = k;
            best.along = R.cum[k] + t * (R.cum[k + 1] - R.cum[k]);
        }
    }
    if (R.points.size() == 1) best = RoutePos{0, 0, 0};
    return best;
}

// A PositionOnRoute `along` metres along the route (`off` metres from the point asked about).
Value position_on_route(const nav::Route& R, double along, double off) {
    along = std::max(0.0, std::min(R.length, along));
    size_t point = 0;
    while (point + 1 < R.cum.size() && R.cum[point + 1] <= along) ++point;
    size_t step = 0;
    double at = 0;
    for (; step + 1 < R.steps.size() && at + R.steps[step].length <= along; ++step) at += R.steps[step].length;
    double step_len = step < R.steps.size() ? R.steps[step].length : 0;
    Pt p = R.point_at(along);
    return O("PositionOnRoute", {{"SectionId", I(0)},
                                 {"DetourId", I(-1)},
                                 {"Position", coordinate(p.lat, p.lon)},
                                 {"DistanceToRoute", I(static_cast<int64_t>(off))},
                                 {"DistanceOnRoadToLastNode", I(static_cast<int64_t>(R.length - along))},
                                 {"IndexToShapePoint", I(static_cast<int64_t>(point))},
                                 {"IndexToNode", I(static_cast<int64_t>(step))},
                                 {"DistanceFromNode", I(static_cast<int64_t>(along - at))},
                                 {"DistanceToNode", I(static_cast<int64_t>(std::max(0.0, at + step_len - along)))}});
}

// metres along the route of a PositionOnRoute (from its way left)
double along_of(const nav::Route& R, const Value& pos) {
    const Value* d = pos.get("DistanceOnRoadToLastNode");
    return d ? R.length - static_cast<double>(d->i) : 0.0;
}

// the route that a route request names: the guided one if it isn't known by its handle
RouteP route_or_guided(int32_t handle) {
    RouteP ro = route_obj(handle);
    if (ro) return ro;
    std::lock_guard<std::mutex> lock(g_guidance.m);
    return g_guidance.route;
}

constexpr int32_t kRoadwayBlockingCalculationDone = 117900320, kBlockingDescription = 117900352;

// The stretch a0..a1 of route `ro` blocked (the jam ahead, a blocked segment): its points (about
// 10 m apart, and the route's own) are kept with the blocking's key, so detours keep off them.
// As the unit's engine does, it describes the blocking (BlockingDescription: its key and
// locations; the HMI then lists it and asks for a detour round it, CalculateDetourReq) and ends
// the calculation (RoadwayBlockingCalculationDone).
void block_and_reroute(RouteP ro, int32_t key, double a0, double a1) {
    std::vector<Pt> pts;
    std::vector<Value> locations;
    {
        std::lock_guard<std::mutex> lock(ro->m);
        const nav::Route& R = ro->route;
        for (double a = a0; a <= a1; a += 10) pts.push_back(R.point_at(a));
        for (size_t k = 0; k < R.points.size(); ++k)
            if (R.cum[k] >= a0 && R.cum[k] <= a1) pts.push_back(R.points[k]);
        for (double a : {a0, a1}) {
            Pt p = R.point_at(a);
            locations.push_back(O("Location", {{"locationType", E("LOCATION_COORDINATE_ON_ROAD")}, {"coordinate", coordinate(p.lat, p.lon)}}));
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_routes_mutex);
        g_blockings[key] = pts;
    }
    logf("blocking %d: %.0f..%.0f m of route %d (%zu points)\n", key, a0, a1, ro->handle, pts.size());
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    notify(-1, kBlockingDescription, "BlockingDescriptionNfy",
           O("BlockingDescriptionNfy", {{"blockedLocationList", O("BlockedLocationList", {{"blockedLocations", A(locations)},
                                                                                         {"count", I(static_cast<int64_t>(locations.size()))},
                                                                                         {"blockingKey", I(key)}})}}));
    notify(-1, kRoadwayBlockingCalculationDone, "RoadwayBlockingCalculationDoneNfy",
           O("RoadwayBlockingCalculationDoneNfy",
             {{"status", O("RoadwayBlockingStatus", {{"key", I(key)}, {"status", E("ROADWAY_BLOCKING_CALCULATION_SUCCESS")}})}}));
}

// the points detours keep off: the jams ahead and the blocked stretches
std::vector<Pt> avoided_points(const nav::Route& R, double along) {
    std::vector<Pt> out = jam_points(R, along);
    std::lock_guard<std::mutex> lock(g_routes_mutex);
    for (const auto& kv : g_blockings) out.insert(out.end(), kv.second.begin(), kv.second.end());
    return out;
}

// A detour taken (SelectDetourReq; CalculateDetourReq that keeps no current route: a blocking):
// it is the guided route from here (same handle), guidance goes on along it.
void take_detour(RouteP ro, int32_t detour) {
    auto next = std::make_shared<RouteObj>();
    {
        std::lock_guard<std::mutex> lock(g_routes_mutex);
        auto it = g_detours[ro->handle].find(detour);
        if (it == g_detours[ro->handle].end()) return;
        next->handle = ro->handle;
        next->journey = ro->journey;
        next->info = ro->info;
        next->mode = ro->mode;
        next->route = std::move(it->second.route);
        next->done = next->ok = true;
        g_detours.erase(ro->handle);
        g_routes[next->handle] = next;
        if (next->info) g_routes[next->info] = next;
    }
    {
        std::lock_guard<std::mutex> lock(g_guidance.m);
        if (g_guidance.route != ro) return;
        g_guidance.route = next;   // the old drive ends
        g_guidance.along = 0;
    }
    logf("detour %d taken: route %d now %d m\n", detour, next->handle, static_cast<int>(next->route.length));
    std::thread([next] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        notify(next->handle, kRouteSectionChanged, "RouteSectionChangedNfy",
               O("RouteSectionChangedNfy", {{"reason", E("ROUTE_ROUTESECTION_STATUSCHANGED")},
                                            {"routePathCalculationReason", E("ROUTEPATH_CALCULATIONREASON_DETOUR")},
                                            {"routeSectionId", I(0)},
                                            {"route__H", I(next->handle)},
                                            {"routeSectionStatusSet", changed(status_fields(*next, true))}}));
        notify(next->handle, kRouteStatusChanged, "RouteStatusChangedNfy",
               O("RouteStatusChangedNfy", {{"route__H", I(next->handle)},
                                           {"status", changed(status_fields(*next, false))},
                                           {"routePathCalculationReason", E("ROUTEPATH_CALCULATIONREASON_DETOUR")}}));
        guidance_began(next);
    }).detach();
}

// metres per road class of a route from `from` to `to` metres along it
void class_lengths(const nav::Route& R, double from, double to, std::map<int, double>& out) {
    double at = 0;
    for (const Step& st : R.steps) {
        double a = std::max(at, from), b = std::min(at + st.length, to);
        if (b > a) out[st.klass] += b - a;
        at += st.length;
    }
}

Value class_statistic(const std::map<int, double>& by_class, Value id) {
    std::vector<Value> entries;
    for (const auto& c : by_class) {
        std::string cls = g_proto.enum_name("vdo.nav.api.shared.types.db.RoadClass", c.first);
        if (cls.empty()) cls = "ROAD_CLASS_MISC";
        entries.push_back(O("RoadClassStatisticEntry", {{"roadClass", E(cls.c_str())},
                                                        {"roadRank", E("ROAD_RANK_0")},
                                                        {"roadClassLength", I(static_cast<int64_t>(c.second + 0.5))}}));
    }
    return O("RoadClassStatistic", {{"journeyRouteId", id}, {"country", S("")}, {"roadClassStatisticEntries", A(entries)}, {"waypointID", I(-1)}});
}

// --- map views ------------------------------------------------------------------------------

// --- the extensions database (EDB) -----------------------------------------------------------------

// Database lists (standard POI, personal POI, Sirius), connections to their databases,
// and predefined statements on a connection; a statement's results go to the
// connection's statement-status listeners (aspect 3) as ExecuteDoneNfy.
constexpr int32_t kStatementStatusAspect = 3;
const char* const kEdb = "vdo.nav.api.edb.";

struct EdbStatement {
    int32_t connection = 0;
    std::string name;
    std::map<int32_t, std::string> params;   // entities by index
    int32_t request_id = -1, steps = 200;
    std::string status = "NAV_STMT_STATUS_IDLE";
};
std::mutex g_edb_mutex;
std::map<std::string, int32_t> g_edb_lists;          // list name ("POI", "PersonalPoi", "NA_SIRIUS") -> handle
std::map<int32_t, std::string> g_edb_connections;   // connection -> database name
std::map<int32_t, EdbStatement> g_edb_statements;

// The POI database was replaced (another map): its list's status listeners (aspect 1,
// DatabaseListStatusAspect) hear it removed, then added. The HMI's POI controller closes its
// connection on the first and, on the second, opens a new one and reloads its categories.
constexpr int32_t kDatabaseListStatusAspect = 1;
void edb_database_changed() {
    int32_t list;
    {
        std::lock_guard<std::mutex> lock(g_edb_mutex);
        auto it = g_edb_lists.find("POI");
        if (it == g_edb_lists.end()) return;   // the HMI has not asked for it yet: it reads the new one
        list = it->second;
    }
    for (const char* reason : {"NAV_LIST_CHANGE_REASON_REMOVE_DB", "NAV_LIST_CHANGE_REASON_ADD_DB"}) {
        notify(list, kDatabaseListStatusAspect, std::string(kEdb) + "msg.DatabaseListStatusChangedNfy",
               O(std::string(kEdb) + "msg.DatabaseListStatusChangedNfy",
                 {{"listId", I(list)}, {"count", I(g_edb.ready() ? 1 : 0)}, {"databaseName", S("POI")}, {"reason", E(reason)}}));
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
    }
}

int32_t edb_list(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_edb_mutex);
    int32_t& h = g_edb_lists[name];
    if (!h) h = next_handle();
    return h;
}

// the databases in a list: the disc's POI database in the standard list
std::vector<std::string> edb_names(int32_t list) {
    std::lock_guard<std::mutex> lock(g_edb_mutex);
    auto it = g_edb_lists.find("POI");
    if (g_edb.ready() && it != g_edb_lists.end() && it->second == list) return {"POI"};
    return {};
}

int32_t edb_connect(const std::string& database) {
    int32_t h = next_handle();
    std::lock_guard<std::mutex> lock(g_edb_mutex);
    g_edb_connections[h] = database;
    return h;
}

// A statement run: its rows, or an error status
Value edb_result(int32_t statement, int32_t request_id, bool with_ids) {
    EdbStatement st;
    {
        std::lock_guard<std::mutex> lock(g_edb_mutex);
        auto it = g_edb_statements.find(statement);
        if (it == g_edb_statements.end()) return Value();
        st = it->second;
    }
    std::string rows, error;
    auto t0 = std::chrono::steady_clock::now();
    bool ok = g_edb.execute(st.name, st.params, st.steps, rows, error);   // (the caller holds g_map_rw)
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    std::string status = ok ? "NAV_STMT_STATUS_FINISHED" : "NAV_STMT_STATUS_ERROR";
    {
        std::lock_guard<std::mutex> lock(g_edb_mutex);
        auto it = g_edb_statements.find(statement);
        if (it != g_edb_statements.end()) it->second.status = status;
    }
    if (ok) logf("[edb] %s: %zu bytes of rows, %.0f ms %s\n", st.name.c_str(), rows.size(), ms, g_edb.note().c_str());
    else logf("[edb] %s: %s\n", st.name.c_str(), error.c_str());
    Value v = O(with_ids ? std::string(kEdb) + "msg.ExecuteDoneNfy" : std::string(kEdb) + "types.edb.ExecuteResult",
                {{"statementStatus", E(status)}, {"status", E(status)},
                 {"errorCode", E(ok ? "NAV_ERRORCODE_OK" : "NAV_ERRORCODE_GENERAL_ERROR")},
                 {"data", S(rows)}});
    if (with_ids) {
        v.set("statement__H", I(statement));
        v.set("requestId", I(request_id));
    }
    return v;
}

// BeginExecute: the run on a worker, its result after the reply (the client files the
// request id it is given before results can be matched to it)
void edb_begin(int32_t statement, int32_t request_id, int32_t steps) {
    int32_t connection;
    {
        std::lock_guard<std::mutex> lock(g_edb_mutex);
        auto it = g_edb_statements.find(statement);
        if (it == g_edb_statements.end()) return;
        it->second.request_id = request_id;
        it->second.steps = steps;
        it->second.status = "NAV_STMT_STATUS_ACTIVE";
        connection = it->second.connection;
    }
    std::thread([=] {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        Value done;
        {
            std::shared_lock<std::shared_mutex> map_lock(g_map_rw);
            done = edb_result(statement, request_id, true);
        }
        if (!done.null()) notify(connection, kStatementStatusAspect, std::string(kEdb) + "msg.ExecuteDoneNfy", done);
    }).detach();
}

// all of a statement's parameters as one entity (an entity per parameter)
std::string edb_all_params(const EdbStatement& st) {
    EntityWriter w;
    int32_t last = st.params.empty() ? -1 : st.params.rbegin()->first;
    for (int32_t k = 0; k <= last; ++k) {
        auto it = st.params.find(k);
        w.raw(it == st.params.end() ? std::string() : it->second);
    }
    return w.bytes();
}

// --- handlers ---------------------------------------------------------------------------------

struct Request {
    const Value& fields;
    int32_t handle;
    const std::string& name;   // simple class name
    SessionP session;
};
using Handler = std::function<Value(const Request&)>;

// The requests that read the map database: with no map at all they get the default answer (the
// firmware doesn't offer them then: Navigation is greyed out). Everything else -- listeners, models,
// languages, the media state, the car's position, the map view's settings, the POI database (it
// checks itself) -- is answered as usual. Guidance, detours and the route lists need a route, which
// can't be calculated without a map.
bool needs_map(const std::string& name) {
    static const std::set<std::string> kNames = {
        "CreateLocationCoordinateWithEntryPointsReq", "CreateLocationCoordinateEnhancedReq", "SetLocationReq",
        "GetListCountReq", "GetPossibleCharactersReq", "GetListOfPossibilitiesReq", "SetPlaceReq", "SetPlaceByValueReq",
        "FinishInputReq", "CalculateRoutesFromToReq", "GetStreetListReq", "StartGuidanceReq", "CalculateDetourReq",
        "BlockOnRouteReq", "SelectDetourReq", "AddTrafficInformationReq", "RemoveTrafficInformationReq"};
    return kNames.count(name) != 0;
}

const std::map<std::string, Handler>& handlers() {
    static const std::map<std::string, Handler> h = {
        // the framework: registering for an aspect returns the new listener's id
        {"MsgModelRegisterForAspect",
         [](const Request& r) {
             int32_t id = next_handle();
             std::lock_guard<std::mutex> lock(g_listeners_mutex);
             g_listeners.emplace(std::make_pair(r.handle, static_cast<int32_t>(r.fields.int_of("aspectId"))), Listener{r.session, id});
             return O("MsgResultInt", {{"intResult", I(id)}});
         }},
        // deregistering returns the removed listener's id (MsgResultInt): the client's
        // ListenerVoidFuture reads it, and a reply of another type left its caller waiting
        {"MsgModelDeregisterForAspect",
         [](const Request& r) {
             int32_t removed = 0;
             std::lock_guard<std::mutex> lock(g_listeners_mutex);
             auto range = g_listeners.equal_range({r.handle, static_cast<int32_t>(r.fields.int_of("aspectId"))});
             for (auto it = range.first; it != range.second;) {
                 SessionP s = it->second.session.lock();
                 if (!s || s == r.session) {
                     removed = it->second.id;
                     it = g_listeners.erase(it);
                 } else {
                     it = std::next(it);
                 }
             }
             return O("MsgResultInt", {{"intResult", I(removed)}});
         }},

        // the engine's configuration: British English, metric
        {"GetDisplayLanguageReq",
         [](const Request&) {
             return O("GetDisplayLanguageRsp",
                      {{"displayLanguage", O("DisplayLanguage", {{"language", S("en_GB")}, {"transtype", E("TRANSLATION_TYPE_NONE")}})}});
         }},
        {"GetVoiceLanguageReq", [](const Request&) { return O("StringResultRsp", {{"result", S(voice_language())}}); }},
        // the voice language the firmware loaded (its speech layer's): sentences come in it
        {"SetVoiceLanguageReq",
         [](const Request& r) {
             std::string lang = r.fields.str_of("voiceLanguage");
             bool ok = r.fields.str_of("languageChangeRequestStatus") == "REQUEST_STATUS_SUCCESS";
             if (ok && !lang.empty()) {
                 std::lock_guard<std::mutex> lock(g_voice_mutex);
                 g_voice_lang = lang;
             }
             Value nfy = O("VoiceLanguageChangedNfy", {{"language", S(ok ? lang : voice_language())},
                                                       {"languageChangeRequest", E(r.fields.str_of("languageChangeRequest"))},
                                                       {"languageChangeRequestStatus", E(r.fields.str_of("languageChangeRequestStatus"))}});
             std::thread([nfy] { notify(-1, kVoiceLanguageChanged, "VoiceLanguageChangedNfy", nfy); }).detach();
             return Value();
         }},
        {"GetUnitOfMeasurementReq", [](const Request&) { return O("GetUnitOfMeasurementRsp", {{"unit", I(0)}}); }},   // metric

        // the map database (the media asked for: only the hard disk holds one). A disc the unit
        // refuses: no database anywhere, the drive holding a disc that isn't a navigation DVD.
        {"GetMediaInfoReq",
         [](const Request& r) {
             std::string type = r.fields.str_of("navMediaType");
             if (type == "NAV_MEDIA_TYPE_HDD" || type == "NAV_MEDIA_TYPE_DVD")
                 return O("GetMediaInfoRsp", {{"mediaInfo", media_info(type)}});
             // no usable database (a refused disc, or no map at all): the medium "none" in the state
             // that asks for the navigation DVD. The HMI ends its run-up ("Navigation is starting
             // up...", NavMediaHandlerControlAdapter.onRunUp -> mediaInformationReceived) only when
             // some medium reports a state other than NONE or CONSISTENT, so the unit's engine must
             // report this without a disc as well.
             if (!g_check.accepted && type == "NAV_MEDIA_TYPE_NONE")
                 return O("GetMediaInfoRsp", {{"mediaInfo", O("NavMediaInfo", {{"navMediaType", E("NAV_MEDIA_TYPE_NONE")},
                                                                                {"navMediaStateDB", E("NAV_MEDIA_STATE_DB_NONE_NAVI_DVD_INSERTED")}})}});
             return O("GetMediaInfoRsp", {{"mediaInfo", O("NavMediaInfo")}});
         }},
        // the medium navigation uses: the hard disk once installed; the DVD while it is being
        // copied; none when the disc is refused
        {"GetCurrentMediaTypeReq",
         [](const Request&) {
             std::string t = "NAV_MEDIA_TYPE_NONE";
             if (g_check.accepted) {
                 std::lock_guard<std::mutex> lock(g_media.m);
                 t = g_media.hdd_ready ? "NAV_MEDIA_TYPE_HDD" : g_media.dvd_in ? "NAV_MEDIA_TYPE_DVD" : "NAV_MEDIA_TYPE_NONE";
             }
             return O("NavMediaTypeRsp", {{"navMediaType", E(t)}});
         }},
        // the firmware confirms the copy (the user accepted the "copy to hard disk" popup). For a
        // post-boot insert this starts the copy, which shows the "Navigation data is being
        // downloaded" screen; for the boot-time install the copy is already running.
        {"CommitCopyDatabaseReq",
         [](const Request&) {
             logf("media: firmware confirmed the copy to the hard disk\n");
             start_post_boot_copy();
             return Value();
         }},
        // the disc selection the firmware may have missed (its media handler asks at run-up): the
        // disc waiting for the user's answer, compared with the hard disk; none otherwise
        {"GetSelectMediaReq",
         [](const Request&) {
             bool pending;
             { std::lock_guard<std::mutex> lock(g_media.m); pending = g_media.dvd_in && g_media.insert_pending; }
             if (!pending)
                 return O("GetSelectMediaRsp", {{"navMediaSelectMedia", O("NavMediaSelectMedia", {{"navSecondMediaType", E("NAV_MEDIA_TYPE_NONE")}})}});
             return O("GetSelectMediaRsp",
                      {{"navMediaSelectMedia", O("NavMediaSelectMedia", {{"navMediaVersionDVD", media_version(g_dvd_info)},
                                                                         {"navMediaVersionOfSecondMedia", media_version()},
                                                                         {"navSecondMediaType", E("NAV_MEDIA_TYPE_HDD")}})}});
         }},
        {"GetRequestCopyDatabaseReq",
         [](const Request&) {
             bool copying;
             { std::lock_guard<std::mutex> lock(g_media.m); copying = g_media.copying; }
             if (!copying) return O("GetRequestCopyDatabaseRsp", {{"navMediaRequestCopyDatabase", Value()}});
             return O("GetRequestCopyDatabaseRsp",
                      {{"navMediaRequestCopyDatabase", O("NavMediaRequestCopyDatabase", {{"navMediaVersionDVD", media_version(g_dvd_info)},
                                                                                         {"navMediaVersionHDD", media_version()}})}});
         }},
        {"EjectMediaReq",
         [](const Request& r) {
             if (r.fields.str_of("navMediaType") == "NAV_MEDIA_TYPE_DVD") {
                 { std::lock_guard<std::mutex> lock(g_media.m); g_media.dvd_in = false; g_media.dvd_in_use = false; }
                 logf("media: DVD ejected after the install\n");
                 std::thread([] { eject_dvd_done(); }).detach();
             }
             return Value();
         }},
        {"CommitMediaEjectReq",
         [](const Request& r) {
             if (r.fields.str_of("navMediaType") == "NAV_MEDIA_TYPE_DVD") {
                 { std::lock_guard<std::mutex> lock(g_media.m); g_media.dvd_in = false; g_media.dvd_in_use = false; }
                 std::thread([] { eject_dvd_done(); }).detach();
             }
             return Value();
         }},

        // the car's position: GPS 3D fix, on a street
        {"GetGpsPositionReq", [](const Request&) { return O("GetPositionRsp", {{"position", car_position()}}); }},
        {"GetDeadReckoningPositionReq", [](const Request&) { return O("GetPositionRsp", {{"position", car_position()}}); }},
        {"GetMapMatchingPositionReq", [](const Request&) { return O("GetMapMatchingPositionRsp", {{"position", car_mm_position()}}); }},
        {"GetGpsDetailedPositionReq",
         [](const Request&) {
             return O("GetGpsDetailedPositionRsp",
                      {{"position", O("GpsDetailedPosition", {{"tracking_status", E("GS_3D")}, {"visible_sats", I(9)},
                                                              {"tracked_sats", I(8)}, {"used_sats", I(8)},
                                                              {"almanac_available", B(true)}, {"pdop", R(1.5)},
                                                              {"vdop", R(1.2)}, {"hdop", R(0.9)},
                                                              {"latitude", R(g_car.lat)}, {"longitude", R(g_car.lon)},
                                                              {"position_accuracy", R(5)}, {"altitude", R(g_car.altitude)},
                                                              {"altitude_accuracy", R(10)}, {"hor_speed", R(g_car.speed)},
                                                              {"hor_speed_accuracy", R(1)}, {"hor_heading", R(g_car.heading)},
                                                              {"hor_heading_accuracy", R(10)}, {"validity", I(524287)},
                                                              {"datasource", E("DS_REAL_SENSOR")}})}});
         }},
        // where the car is: country, city and street from the disc
        {"GetStreetAddressReq", [](const Request&) { return O("GetStreetAddressRsp", {{"address", car_street_address()}}); }},

        // a location at a coordinate (POIs, map points, a coordinate entered)
        {"CreateLocationCoordinateWithEntryPointsReq",
         [](const Request& r) {
             double lat, lon;
             if (!degrees_of(r.fields.get("centerPoint"), lat, lon)) return Value();
             return O("LocationResultRsp", {{"result", location_at(lat, lon)}});
         }},
        {"CreateLocationCoordinateEnhancedReq",
         [](const Request& r) {
             double lat, lon;
             if (!degrees_of(r.fields.get("coord"), lat, lon)) return Value();
             return O("LocationResultRsp", {{"result", location_at(lat, lon)}});
         }},

        // destination input: the speller
        {"SetLocationReq",   // startInput(location): restore its places, else start in the car's country
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             s->reset();
             const Value* loc = r.fields.get("location");
             if (loc && !loc->null()) restore(*s, *loc);
             if (!s->country) s->country = g_addr.country_at(g_car.lon, g_car.lat);
             return O("LocationStateResultRsp", {{"locationState", location_state(*s)}});
         }},
        {"GetListCountReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             const NameList* l = place_list(*s, r.fields.str_of("placeType"));
             return O("IntResultRsp", {{"result", I(l ? l->size() : 0)}});
         }},
        {"GetPossibleCharactersReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             const NameList* l = place_list(*s, r.fields.str_of("placeType"));
             std::string prefix = NameList::upper(r.fields.str_of("prefix"));
             int64_t lo = 0, hi = 0;
             if (l) l->range(prefix, lo, hi);
             std::string completion = prefix, chars;
             if (l && hi > lo) {
                 // the names' common start beyond the prefix
                 std::string a = l->at(lo), b = l->at(hi - 1);
                 size_t k = 0;
                 while (k < a.size() && k < b.size() && a[k] == b[k]) ++k;
                 while (k > prefix.size() && k < a.size() && (static_cast<unsigned char>(a[k]) & 0xC0) == 0x80) --k;
                 completion = a.substr(0, std::max(k, prefix.size()));
                 chars = l->next_chars(lo, hi, completion);
             }
             bool complete = hi > lo && l->at(lo) == completion;
             std::string best = chars.empty() ? std::string() : chars.substr(0, (static_cast<unsigned char>(chars[0]) & 0x80) ? 2 : 1);
             return O("GetPossibleCharactersRsp",
                      {{"result", O("PlaceState", {{"completion", S(completion)},
                                                   {"selectableCharacters", S(chars)},
                                                   {"startIndex", I(hi > lo ? lo : 0)},
                                                   {"count", I(hi - lo)},
                                                   {"bestChar", S(best)},
                                                   {"complete", B(complete)}})}});
         }},
        {"GetListOfPossibilitiesReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             std::string type = r.fields.str_of("placeType");
             const NameList* l = place_list(*s, type);
             std::vector<Value> items;
             int64_t first = r.fields.int_of("index"), n = r.fields.int_of("count");
             for (int64_t i = std::max<int64_t>(first, 0); l && i < l->size() && i < first + n; ++i)
                 items.push_back(O("PlaceValue", {{"value", S(l->at(i))},
                                                  {"attributes", O("PlaceAttribute", {{"type", E(type)}, {"subtype", E(subtype_of(type))}})},
                                                  {"index", I(i)}}));
             return O("GetListOfPossibilitiesRsp", {{"result", A(items)}});
         }},
        {"SetPlaceReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             std::string type = r.fields.str_of("placeType");
             const NameList* l = place_list(*s, type);
             if (l) set_place(*s, type, l->at(r.fields.int_of("index")));
             return O("LocationStateResultRsp", {{"locationState", location_state(*s)}});
         }},
        {"SetPlaceByValueReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             set_place(*s, r.fields.str_of("placeType"), NameList::upper(r.fields.str_of("placeValue")));
             return O("LocationStateResultRsp", {{"locationState", location_state(*s)}});
         }},
        {"FinishInputReq",
         [](const Request& r) {
             auto s = speller(r.handle);
             std::lock_guard<std::mutex> lock(s->m);
             return O("LocationResultRsp", {{"result", location_of(*s)}});
         }},
        {"GetPossiblePlaceTypesReq",
         [](const Request&) {
             std::vector<Value> d;
             for (const char* t : {"PLACE_CATALOG", "PLACE_CITY", "PLACE_STREET", "PLACE_HOUSENUMBER"})
                 d.push_back(O("PlaceDescriptor", {{"spellable", B(true)},
                                                   {"attributes", O("PlaceAttribute", {{"type", E(t)}, {"subtype", E(subtype_of(t))}})}}));
             return O("GetPossiblePlaceTypesRsp", {{"result", A(d)}});
         }},
        // map views (the map manager, handle 2, creates them with SetWindowReq): what they show
        {"SetWindowReq",
         [](const Request& r) {
             int32_t view = r.handle;
             Value answer;
             if (r.handle == 2) {   // the map manager: a new view over this rectangle
                 view = next_handle();
                 answer = O("CreateViewRsp", {{"result__H", I(view)}});
             }
             g_map.view(view, [&](ViewState& v) {
                 v.left = static_cast<int>(r.fields.int_of("left"));
                 v.top = static_cast<int>(r.fields.int_of("top"));
                 v.right = static_cast<int>(r.fields.int_of("right"));
                 v.bottom = static_cast<int>(r.fields.int_of("bottom"));
                 v.has_window = true;
             });
             return answer;
         }},
        {"SetVisibleReq",
         [](const Request& r) {
             g_map.view(r.handle, [&](ViewState& v) { v.visible = r.fields.int_of("visible") != 0; });
             return Value();
         }},
        {"SetCarSymbolPositionReq",
         [](const Request& r) {
             g_map.view(r.handle, [&](ViewState& v) {
                 v.car_x = static_cast<int>(r.fields.int_of("posX"));
                 v.car_y = static_cast<int>(r.fields.int_of("posY"));
             });
             return Value();
         }},
        {"SetViewCharacteristicsReq",
         [](const Request& r) {
             g_map.view(r.handle, [&](ViewState& v) {
                 v.north_up = r.fields.str_of("orientation") == "MAP_ORIENTATION_NORTH_UP";
                 v.perspective = r.fields.str_of("perspective") != "MAP_PERSPECTIVE_2D";
             });
             return Value();
         }},
        {"SetVisibleAreaReq",
         [](const Request& r) {
             g_map.view(r.handle, [&](ViewState& v) {
                 v.area_left = static_cast<int>(r.fields.int_of("left"));
                 v.area_top = static_cast<int>(r.fields.int_of("top"));
                 v.area_right = static_cast<int>(r.fields.int_of("right"));
                 v.area_bottom = static_cast<int>(r.fields.int_of("bottom"));
                 v.has_area = v.area_right > v.area_left && v.area_bottom > v.area_top;
             });
             return O("GetReturnCodeRsp", {{"returnCode", E("MAP_RETURN_CODE_SUCCESS")}});
         }},
        // a calculated route on the map (the alternative routes while the user chooses): shown,
        // highlighted or hidden; in the overview the view fits the shown routes
        {"SetRouteAppearanceReq",
         [](const Request& r) {
             int32_t id = static_cast<int32_t>(r.fields.int_of("routeId"));
             const Value* a = r.fields.get("appearance");
             int64_t appearance = a ? a->i : 0;
             RouteP ro = route_obj(id);
             bool shown = (appearance & 3) == 1 || (appearance & 3) == 2;
             std::vector<Pt> points;
             if (ro && shown) {
                 std::lock_guard<std::mutex> lock(ro->m);
                 points = ro->route.points;
             }
             g_map.show_route(id, points, ro ? ro->mode : 0, (appearance & 3) == 2);
             {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 if (shown && !points.empty()) g_shown_routes.insert(id);
                 else g_shown_routes.erase(id);
             }
             fit_overview(r.handle);
             return O("GetReturnCodeRsp", {{"returnCode", E("MAP_RETURN_CODE_SUCCESS")}});
         }},
        {"SetMapModeReq",
         [](const Request& r) {
             bool follow = r.fields.str_of("mapMode") == "MAP_MODE_VEHICLE_FOLLOW";
             bool overview = r.fields.str_of("mapMode") == "MAP_MODE_OVERVIEW_MAP";
             g_map.view(r.handle, [&](ViewState& v) {
                 v.overview = overview;
                 if (!follow && !v.has_center) {   // user interaction starts where the car is
                     v.center_lat = g_car.lat;
                     v.center_lon = g_car.lon;
                     v.has_center = true;
                 }
                 v.follow = follow;
             });
             return Value();
         }},
        {"CenterOnCurrentCarPositionReq",
         [](const Request& r) {
             g_map.view(r.handle, [&](ViewState& v) {
                 v.center_lat = g_car.lat;
                 v.center_lon = g_car.lon;
                 v.has_center = true;
             });
             return Value();
         }},
        {"CenterOnReq",
         [](const Request& r) {
             const Value* c = r.fields.get("position");
             if (c && !c->null())
                 g_map.view(r.handle, [&](ViewState& v) {
                     v.center_lat = c->get("latitude")->d * kDegPerRad;
                     v.center_lon = c->get("longitude")->d * kDegPerRad;
                     v.has_center = true;
                 });
             return Value();
         }},
        {"GetCenterPositionReq",
         [](const Request& r) {
             ViewState v;
             double lat = g_car.lat, lon = g_car.lon;
             if (g_map.view_state(r.handle, v) && !v.follow && v.has_center) {
                 lat = v.center_lat;
                 lon = v.center_lon;
             }
             return O("GetScreenPositionRsp", {{"position", coordinate(lat, lon)}});
         }},
        // the zoom steps: the unit's scale table, most detailed first
        // POI categories on the map: MapPOIPartition(dbName, dbPartitions: an entity of partition
        // rows [PoiPartition_ID, Icon_ID, {1, ...}, {2, Category_ID}], EdalWrapper.createCategoryEntityForMap)
        {"ShowPOIReq",
         [](const Request& r) {
             std::vector<int64_t> parts;
             const Value* list = r.fields.get("partitions");
             for (const Value& p : list ? list->items : std::vector<Value>()) {
                 if (p.str_of("dbName") != "POI") continue;
                 for (const EntityItem& row : entity_items(p.str_of("dbPartitions"))) {
                     if (row.kind == EntityItem::Int) { parts.push_back(row.i); continue; }
                     if (row.kind != EntityItem::Ent) continue;
                     std::vector<EntityItem> cols = entity_items(row.s);
                     if (!cols.empty() && cols[0].kind == EntityItem::Int) parts.push_back(cols[0].i);
                 }
             }
             std::sort(parts.begin(), parts.end());
             parts.erase(std::unique(parts.begin(), parts.end()), parts.end());
             logf("map: POI partitions shown: %zu\n", parts.size());
             g_map.poi_partitions(parts);
             return Value();
         }},
        // traffic messages on the map (MapTMSClientImpl: the assessed messages, their sign -- the
        // icon id of mappoiicons.prop -- priority and location in radians)
        {"AddMapTrafficInformationBulkReq",
         [](const Request& r) {
             const Value* list = r.fields.get("messages");
             std::vector<MapLayer::TrafficSign> signs;
             for (const Value& m : list ? list->items : std::vector<Value>()) signs.push_back(traffic_sign(m));
             g_map.traffic(signs);
             return Value();
         }},
        {"AddMapTrafficInformationReq",
         [](const Request& r) {
             const Value* m = r.fields.get("message");
             if (m && !m->null()) g_map.traffic({traffic_sign(*m)});
             return Value();
         }},
        {"RemoveMapTrafficInformationBulkReq",
         [](const Request& r) {
             const Value* list = r.fields.get("msgIDs");
             std::vector<int32_t> ids;
             for (const Value& v : list ? list->items : std::vector<Value>()) ids.push_back(static_cast<int32_t>(v.i));
             g_map.remove_traffic(ids);
             return Value();
         }},
        {"RemoveMapTrafficInformationReq",
         [](const Request& r) {
             g_map.remove_traffic({static_cast<int32_t>(r.fields.int_of("msgID"))});
             return Value();
         }},
        // the scale unit set: the map configuration's listeners hear that the scales changed and
        // fetch them again (MapConfigZoomTableControlAdapter builds the zoom button's table from them)
        {"SetScaleUnitReq",
         [](const Request& r) {
             // the steps change in place (same count, same layers); the HMI fetches them again
             // and sets its scale, which redraws the map
             set_imperial_scales(r.fields.str_of("scaleUnit") == "MAP_SCALE_UNIT_IMPERIAL");
             int32_t handle = r.handle;
             std::thread([handle] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(20));
                 notify(handle, kMapConfigurationChanged, "ConfigurationChangedNfy",
                        O("ConfigurationChangedNfy", {{"type", E("MAP_CONFIGURATION_EVENT_SCALE_CHANGED")}}));
             }).detach();
             return Value();
         }},
        // what is under a tap on the map: per POI partition the nearest icon drawn there; the
        // HMI then searches that partition around the point itself (GetPoisAroundPoint)
        {"PickItemsReq",
         [](const Request& r) {
             std::vector<Value> found;
             const Value* at = r.fields.get("coordinate");
             if ((r.fields.int_of("itemMask") & 4) && at && !at->null()) {   // MAP_PICKABLE_ITEM_POI
                 std::set<int64_t> seen;
                 for (const MapLayer::Picked& p : g_map.pick(r.handle, static_cast<int>(at->int_of("coordX")),
                                                            static_cast<int>(at->int_of("coordY")),
                                                            static_cast<int>(r.fields.int_of("radius", 20)))) {
                     if (!seen.insert(p.partition).second) continue;
                     found.push_back(O("Location", {{"locationType", E("LOCATION_COORDINATE_POI")},
                                                    {"coordinate", coordinate(p.lat, p.lon)},
                                                    {"objectDescriptor", O("ObjectDescriptor", {{"Id", I(p.partition)},
                                                                                                {"Label", S("")},
                                                                                                {"DBName", S("POI")}})}}));
                 }
             }
             return O("PickItemsRsp", {{"objectLocations", A(found)}});
         }},
        // day and night colours (mapconfig_day.xml / mapconfig_night.xml)
        {"GetThemesReq", [](const Request&) { return O("GetThemesRsp", {{"themes", A({S("DayColorTheme"), S("NightColorTheme")})}}); }},
        {"SetThemeReq",
         [](const Request& r) {
             bool ok = g_map.theme(r.fields.str_of("name"));
             return O("GetReturnCodeRsp", {{"returnCode", E(ok ? "MAP_RETURN_CODE_SUCCESS" : "MAP_RETURN_CODE_FAILURE")}});
         }},
        {"GetPossibleScalesReq",
         [](const Request&) {
             std::vector<Value> d;
             const MapScale* scales = map_scales();
             for (int k = 0; k < kMapScaleCount; ++k)
                 d.push_back(O("MapScaleDescription", {{"scaleMetric", I(scales[k].denominator / 100)},
                                                       {"scaleLabel", S(scales[k].label)},
                                                       {"scaleFactor", R(static_cast<double>(scales[k].denominator))},
                                                       {"zoomStep", B(true)}}));
             const char* unit = imperial_scales() ? "MAP_SCALE_UNIT_IMPERIAL" : "MAP_SCALE_UNIT_METRIC";
             return O("GetPossibleScalesRsp", {{"scales", O("MapScaleInfo", {{"scaleUnit", E(unit)}, {"scaleDescription", A(d)}})}});
         }},
        {"SetScaleReq",
         [](const Request& r) {
             int64_t scale = std::max<int64_t>(0, std::min<int64_t>(kMapScaleCount - 1, r.fields.int_of("scale")));
             g_map.view(r.handle, [&](ViewState& v) { v.scale = static_cast<int>(scale); });
             return O("IntResultRsp", {{"result", I(scale)}});
         }},
        {"GetScaleReq",
         [](const Request& r) {
             ViewState v;
             return O("IntResultRsp", {{"result", I(g_map.view_state(r.handle, v) ? v.scale : 8)}});
         }},
        // the location manager: locations from the speller are already complete
        {"NormalizeLocationReq",
         [](const Request& r) {
             const Value* loc = r.fields.get("location");
             return O("LocationResultRsp", {{"result", loc ? *loc : Value()}});
         }},
        {"IsLocationValidReq",
         [](const Request& r) {
             const Value* loc = r.fields.get("location");
             return O("IsLocationValidRsp", {{"valid", B(loc && !loc->null() && loc->get("coordinate") && !loc->get("coordinate")->null())}});
         }},
        {"ValidateLocationReq",
         [](const Request& r) {
             const Value* loc = r.fields.get("location");
             return O("ValidationResultRsp", {{"result", O("ValidationResult", {{"invalidPlace", E("PLACE_NONE")},
                                                                                {"location", loc ? *loc : Value()}})}});
         }},
        // journeys and routes
        {"GetJourneyModelReq",
         [](const Request&) {
             if (!g_journey_model) g_journey_model = next_handle();
             return O("GetJourneyModelRsp", {{"journeyModel__H", I(g_journey_model)}});
         }},
        {"CreateJourneyReq",   // the destination: the last stage's location
         [](const Request& r) {
             int32_t h = next_handle();
             Pt dest{0, 0};
             const Value* d = r.fields.get("journeyDescription");
             const Value* stages = d ? d->get("stageList") : nullptr;
             if (stages && !stages->items.empty()) {
                 const Value* loc = stages->items.back().get("location");
                 const Value* c = loc ? loc->get("coordinate") : nullptr;
                 if (c && !c->null()) dest = {c->get("longitude")->d * kDegPerRad, c->get("latitude")->d * kDegPerRad};
             }
             // the routes' options: the destination stage's list (route i by option i: the HMI shows
             // route i with option i's colour), else the journey's one
             std::vector<int> modes;
             const Value* list = stages && !stages->items.empty() ? stages->items.back().get("routeOptions") : nullptr;
             if (list)
                 for (const Value& o : list->items)
                     if (!o.null()) modes.push_back(mode_of_option(o.str_of("routeOptionType")));
             const Value* option = d ? d->get("routeOption") : nullptr;
             int single = option && !option->null() ? mode_of_option(option->str_of("routeOptionType")) : 0;
             if (modes.empty()) modes.push_back(single);
             std::string names;
             for (int m : modes) names += std::string(names.empty() ? "" : ", ") + option_of_mode(m);
             std::lock_guard<std::mutex> lock(g_routes_mutex);
             g_journey_dest[h] = dest;
             g_journey_modes[h] = modes;
             g_journey_mode[h] = single;
             logf("journey %d: to %.5f, %.5f (%zu stages; %s; alternatives %s)\n", h, dest.lat, dest.lon,
                  stages ? stages->items.size() : 0, option_of_mode(single), names.c_str());
             // the journey model's listeners hear of it (the traffic client keeps its id for the
             // guided route's traffic details)
             std::thread([h] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(100));
                 notify(g_journey_model, kJourneysChanged, "JourneyModelJourneysChangedNfy",
                        O("JourneyModelJourneysChangedNfy", {{"reason", E("JOURNEYMODEL_JOURNEY_ADDED")}, {"journey__H", I(h)}}));
             }).detach();
             return O("CreateJourneyRsp", {{"result__H", I(h)}});
         }},
        // the route, and with "alternatives" (the HMI's alternative routes) as many more, at most
        // three in all: the first by the user's route option, the others by the router's other modes
        // (fastest, shortest, economic), each with its option (GetRouteOptionsReq)
        {"CalculateRoutesFromToReq",
         [](const Request& r) {
             int extra = static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(2, r.fields.int_of("alternatives"))));
             Pt dest;
             std::vector<int> wanted;
             {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 dest = g_journey_dest[r.handle];
                 // without alternatives the journey's own option; with them, the stage's list
                 wanted = extra == 0 ? std::vector<int>{g_journey_mode[r.handle]} : g_journey_modes[r.handle];
             }
             std::vector<int> modes;
             for (int m : wanted)
                 if (static_cast<int>(modes.size()) < 1 + extra && std::find(modes.begin(), modes.end(), m) == modes.end()) modes.push_back(m);
             for (int m = 0; m < 3 && static_cast<int>(modes.size()) < 1 + extra; ++m)
                 if (std::find(modes.begin(), modes.end(), m) == modes.end()) modes.push_back(m);
             if (modes.empty()) modes.push_back(0);
             std::vector<RouteP> routes;
             std::vector<Value> handles;
             {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 std::vector<int32_t>& list = g_journey_routes[r.handle];
                 list.clear();
                 for (int m : modes) {
                     auto ro = std::make_shared<RouteObj>();
                     ro->handle = next_handle();
                     ro->journey = r.handle;
                     ro->mode = m;
                     g_routes[ro->handle] = ro;
                     list.push_back(ro->handle);
                     routes.push_back(ro);
                     handles.push_back(I(ro->handle));
                 }
             }
             for (const RouteP& ro : routes) calculate(ro, Pt{g_car.lon, g_car.lat}, dest);
             return O("RouteArrayRsp", {{"result__H", A(handles)}});
         }},
        // a route's length per road class: the HMI works out the travel time from it with its own
        // speed table (RemainingTravelTimeCalculator) -- the alternative routes' buttons, the
        // remaining time. The router's road classes are numbered as the API's RoadClass.
        {"GetRoadClassStatisticReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return Value();
             std::map<int, double> by_class;
             {
                 std::lock_guard<std::mutex> lock(ro->m);
                 class_lengths(ro->route, 0, ro->route.length, by_class);
             }
             std::vector<Value> stats{class_statistic(by_class, journey_route_id(ro->journey, ro->handle, -1))};
             // its detours (the dynamic route compares them): the part driven, then the detour
             std::lock_guard<std::mutex> lock(g_routes_mutex);
             for (const auto& kv : g_detours[ro->handle]) {
                 std::map<int, double> d;
                 class_lengths(ro->route, 0, kv.second.along, d);
                 class_lengths(kv.second.route, 0, kv.second.route.length, d);
                 stats.push_back(class_statistic(d, journey_route_id(ro->journey, ro->handle, kv.first)));
             }
             return O("GetRoadClassStatisticRsp", {{"result", O("RoadClassStatisticSummary", {{"roadClassStatistics", A(stats)}})}});
         }},
        // the route list (Route -> Routenliste): its streets in order
        {"GetCountStreetListReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return O("IntResultRsp", {{"result", I(0)}});
             std::lock_guard<std::mutex> lock(ro->m);
             return O("IntResultRsp", {{"result", I(static_cast<int64_t>(street_list(ro->route).size()))}});
         }},
        {"GetStreetListReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return Value();
             std::vector<Value> entries;
             int64_t steps = 0;
             {
                 std::lock_guard<std::mutex> lock(ro->m);
                 std::vector<StreetEntry> list = street_list(ro->route);
                 int64_t from, to;
                 index_range(r.fields.get("fromIndex"), r.fields.get("toIndex"), static_cast<int64_t>(list.size()), from, to);
                 for (int64_t k = from; k <= to; ++k) entries.push_back(street_entry_value(ro->route, list[static_cast<size_t>(k)]));
                 steps = static_cast<int64_t>(ro->route.steps.size());
             }
             Value l = O("StreetList", {{"journeyRouteId", journey_route_id(ro->journey, ro->handle, -1)},
                                        {"lastNodeIndex", I(steps)}, {"streetListEntries", A(entries)}});
             return O("GetStreetListRsp", {{"result", O("StreetListSummary", {{"streetLists", A({l})}})}});
         }},
        // the manoeuvre list (Route -> Manoeverliste): the route's manoeuvres as guidance describes them
        {"GetCountManeuverListReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return O("IntResultRsp", {{"result", I(0)}});
             std::lock_guard<std::mutex> lock(ro->m);
             return O("IntResultRsp", {{"result", I(static_cast<int64_t>(ro->route.maneuvers.size()))}});
         }},
        {"GetManeuverListReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return Value();
             std::vector<Value> entries;
             int64_t steps = 0;
             {
                 std::lock_guard<std::mutex> lock(ro->m);
                 const nav::Route& rt = ro->route;
                 int64_t from, to;
                 index_range(r.fields.get("fromIndex"), r.fields.get("toIndex"), static_cast<int64_t>(rt.maneuvers.size()), from, to);
                 for (int64_t k = from; k <= to; ++k)
                     entries.push_back(O("ManeuverListEntry",
                                         {{"routePathIndex", I(k)},
                                          {"maneuver", maneuver_value(rt, static_cast<size_t>(k))},
                                          {"distanceOnRoadToLastNode", I(static_cast<int64_t>(rt.length - rt.maneuvers[static_cast<size_t>(k)].at))}}));
                 steps = static_cast<int64_t>(rt.steps.size());
             }
             Value l = O("ManeuverList", {{"journeyRouteId", journey_route_id(ro->journey, ro->handle, -1)},
                                          {"lastNodeIndex", I(steps)}, {"maneuverListEntries", A(entries)}});
             return O("GetManeuverListRsp", {{"result", O("ManeuverListSummary", {{"maneuverLists", A({l})}})}});
         }},
        // tolls, ferries, tunnels on the route: none known to the host
        {"GetSpecialityListReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return Value();
             Value l = O("SpecialityList", {{"journeyRouteId", journey_route_id(ro->journey, ro->handle, -1)},
                                            {"lastNodeIndex", I(0)}, {"specialityListEntries", A({})}});
             return O("GetSpecialityListRsp", {{"result", O("SpecialityListSummary", {{"specialityLists", A({l})}})}});
         }},
        // no speed table of its own: the HMI then takes its built-in one (by road class)
        {"GetSpeedTableReq", [](const Request&) { return O("GetSpeedTableRsp", {{"table", Value()}}); }},
        {"GetRouteOptionsReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             int mode = ro ? ro->mode : 0;
             return O("GetRouteOptionsRsp", {{"result", A({O("RouteOption", {{"routeOptionType", E(option_of_mode(mode))},
                                                                              {"routeConstraint", I(0)}})})}});
         }},
        {"GetRoutesReq", [](const Request& r) { return O("RouteArrayRsp", {{"result__H", routes_of(r.handle)}}); }},
        {"GetRouteStatusSetReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             return ro ? O("GetRouteStatusSetRsp", {{"routeStatusSet", status_fields(*ro, false)}}) : Value();
         }},
        {"GetRouteSectionStatusSetReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             return ro ? O("GetRouteSectionStatusSetRsp", {{"routeSectionStatusSet", status_fields(*ro, true)}}) : Value();
         }},
        {"GetSectionCountReq", [](const Request&) { return O("IntResultRsp", {{"result", I(1)}}); }},
        {"GetRouteIdReq", [](const Request& r) { return O("IntResultRsp", {{"result", I(r.handle)}}); }},
        {"GetJourneyIdReq", [](const Request& r) { return O("IntResultRsp", {{"result", I(r.handle)}}); }},
        {"GetRouteInfoReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (!ro) return Value();
             std::lock_guard<std::mutex> lock(g_routes_mutex);
             if (!ro->info) {
                 ro->info = next_handle();
                 g_routes[ro->info] = ro;
             }
             return O("GetRouteInfoRsp", {{"result__H", I(ro->info)}});
         }},
        {"IsGuidedReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             return O("BooleanResultRsp", {{"result", B(g_guidance.route && g_guidance.route->handle == r.handle)}});
         }},

        // guidance
        {"GetGuidanceModelReq",
         [](const Request&) {
             if (!g_guidance_model) g_guidance_model = next_handle();
             return O("GetGuidanceModelRsp", {{"guidanceModel__H", I(g_guidance_model)}});
         }},
        {"StartGuidanceReq",
         [](const Request& r) {
             RouteP ro = route_obj(static_cast<int32_t>(r.fields.int_of("route__H")));
             {
                 std::lock_guard<std::mutex> lock(g_guidance.m);
                 g_guidance.route = ro;
                 if (ro) ro->guided = false;   // guided again (after a stop): the drive starts anew
                 g_guidance.along = 0;
             }
             logf("guidance started on route %d\n", ro ? ro->handle : -1);
             std::thread([ro] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(200));
                 notify(g_guidance_model, kGuidanceActiveChanged, "GuidanceActiveChangedNfy",
                        O("GuidanceActiveChangedNfy", {{"guidanceActive", B(true)}, {"guidedRoute__H", I(ro ? ro->handle : 0)}}));
                 notify(g_guidance_model, kGuidanceStatusChanged, "GuidanceStatusChangedNfy",
                        O("GuidanceStatusChangedNfy", {{"guidanceStatusSet", changed(guidance_status(true))}}));
                 bool done = false;
                 if (ro) {
                     std::lock_guard<std::mutex> lock(ro->m);
                     done = ro->done;
                 }
                 if (done) guidance_began(ro);   // else when its calculation ends
             }).detach();
             return Value();
         }},
        {"StopGuidanceReq",
         [](const Request&) {
             {
                 std::lock_guard<std::mutex> lock(g_guidance.m);
                 g_guidance.route.reset();
             }
             {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 g_detours.clear();
             }
             g_map.route({});
             std::thread([] {
                 notify(g_guidance_model, kGuidanceActiveChanged, "GuidanceActiveChangedNfy",
                        O("GuidanceActiveChangedNfy", {{"guidanceActive", B(false)}}));
                 notify(g_guidance_model, kGuidanceStatusChanged, "GuidanceStatusChangedNfy",
                        O("GuidanceStatusChangedNfy", {{"guidanceStatusSet", changed(guidance_status(false))}}));
             }).detach();
             return Value();
         }},
        // a traffic message for the engine to place (the firmware sends point locations with their
        // coordinates): assessed as resolved -- the traffic screens list it -- with its details on
        // the guided route
        {"AddTrafficInformationReq",
         [](const Request& r) {
             const Value* m = r.fields.get("tiMsg");
             if (!m || m->null()) return Value();
             TrafficMsg t;
             t.id = m->int_of("tiMsgID");
             t.version = m->int_of("versionNumber");
             const Value* loc = m->get("tiLocationDescription");
             const Value* codes = loc ? loc->get("locationCodes") : nullptr;
             const Value* list = codes ? codes->get("InfoList") : nullptr;
             if (list && !list->items.empty()) {
                 t.lat = list->items[0].int_of("latitude") / 1e5;
                 t.lon = list->items[0].int_of("longitude") / 1e5;
             }
             const Value* ev = m->get("tiEventDescription");
             const Value* evc = ev ? ev->get("eventCodes") : nullptr;
             const Value* evl = evc ? evc->get("EventList") : nullptr;
             if (evl && !evl->items.empty()) t.event = static_cast<int>(evl->items[0].i);
             const Value* cost = m->get("tiCostDescription");
             t.length = cost ? static_cast<int>(cost->int_of("totalLength")) : 0;
             {
                 std::lock_guard<std::mutex> lock(g_traffic_m);
                 auto old = g_traffic.find(t.id);
                 if (old != g_traffic.end()) t.heading = old->second.heading;
                 g_traffic[t.id] = t;
             }
             int64_t id = t.id;
             std::thread([id] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(300));
                 Value s;
                 {
                     std::lock_guard<std::mutex> lock(g_traffic_m);
                     auto it = g_traffic.find(id);
                     if (it == g_traffic.end()) return;
                     s = guided_situation(it->second);
                 }
                 traffic_notify("INFORMATION_NEW", {s});
             }).detach();
             return Value();
         }},
        // the message gone: no longer assessed
        {"RemoveTrafficInformationReq",
         [](const Request& r) {
             int64_t id = r.fields.int_of("tiMsgID"), version = 0;
             {
                 std::lock_guard<std::mutex> lock(g_traffic_m);
                 auto it = g_traffic.find(id);
                 if (it != g_traffic.end()) {
                     version = it->second.version;
                     g_traffic.erase(it);
                 }
             }
             std::thread([id, version] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(300));
                 traffic_notify("INFORMATION_DELETE", {O("TrafficSituation", {{"trafficMessageId", I(id)},
                                                                              {"versionNumber", I(version)},
                                                                              {"assessmentStatus", E("NOT_ASSESSED")}})});
             }).detach();
             return Value();
         }},
        // a detour for the guided route: from the car to the destination, off the jams on it
        {"CalculateDetourReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             double along = 0;
             bool guided;
             {
                 std::lock_guard<std::mutex> lock(g_guidance.m);
                 guided = ro && g_guidance.route == ro;
                 along = g_guidance.along;
             }
             if (!guided || !ro->ok) return O("IntResultRsp", {{"result", I(-1)}});
             int32_t detour = ++g_next_detour;
             bool keep = r.fields.int_of("keepCurrent") != 0;   // 0: the detour replaces the route (a blocking)
             std::thread([ro, along, detour, keep] {
                 Detour d;
                 d.along = along;
                 Options options;
                 options.mode = ro->mode;
                 options.blocked = avoided_points(ro->route, along);
                 std::string why;
                 bool ok = g_net.route(ro->route.point_at(along), ro->route.dst, options, d.route, why);
                 logf("detour %d of route %d: %s (%zu blocked points)\n", detour, ro->handle,
                      ok ? (std::to_string(static_cast<int>(d.route.length)) + " m, " + std::to_string(static_cast<int>(d.route.time)) + " s").c_str()
                         : why.c_str(),
                      options.blocked.size());
                 std::vector<Value> on;
                 if (ok) {
                     std::lock_guard<std::mutex> lock(g_traffic_m);
                     for (auto& kv : g_traffic) {
                         OnRoute o = on_route(d.route, kv.second, 0);
                         if (o.on) on.push_back(situation(kv.second, {{journey_route_id(ro->journey, ro->handle, detour), o}}, 0));
                     }
                 }
                 {
                     std::lock_guard<std::mutex> lock(g_routes_mutex);
                     if (ok) g_detours[ro->handle][detour] = std::move(d);
                 }
                 if (ok && !keep) {
                     take_detour(ro, detour);
                     return;
                 }
                 // the firmware waits for it either way (a failed detour has no statistic: not taken)
                 traffic_notify("INFORMATION_NEW_ROUTE", on, journey_route_id(ro->journey, ro->handle, detour));
             }).detach();
             return O("IntResultRsp", {{"result", I(detour)}});
         }},
        {"DestroyDetourReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (ro) {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 g_detours[ro->handle].erase(static_cast<int32_t>(r.fields.int_of("sectionDetourId")));
             }
             return O("DestroyDetourRsp");
         }},
        // the detour taken: it is the guided route from here (same handle), guidance goes on along it
        // the jam ahead (Route -> Stau voraus) finds the car and the jam's end on the route
        {"GetPositionOnRouteRectIndexReq",
         [](const Request& r) {
             RouteP ro = route_or_guided(r.handle);
             double la0, lo0, la1, lo1;
             if (!ro || !degrees_of(r.fields.get("topLeft"), la0, lo0) || !degrees_of(r.fields.get("bottomRight"), la1, lo1))
                 return O("GetPositionOnRouteRsp", {{"result", A({})}});
             std::lock_guard<std::mutex> lock(ro->m);
             RoutePos p = nearest_on_route(ro->route, (la0 + la1) / 2, (lo0 + lo1) / 2);
             return O("GetPositionOnRouteRsp", {{"result", A({position_on_route(ro->route, p.along, p.dist)})}});
         }},
        {"GetPositionOnRouteRectReq",
         [](const Request& r) {
             RouteP ro = route_or_guided(r.handle);
             double la0, lo0, la1, lo1;
             if (!ro || !degrees_of(r.fields.get("topLeft"), la0, lo0) || !degrees_of(r.fields.get("bottomRight"), la1, lo1))
                 return O("GetPositionOnRouteRsp", {{"result", A({})}});
             std::lock_guard<std::mutex> lock(ro->m);
             RoutePos p = nearest_on_route(ro->route, (la0 + la1) / 2, (lo0 + lo1) / 2);
             return O("GetPositionOnRouteRsp", {{"result", A({position_on_route(ro->route, p.along, p.dist)})}});
         }},
        // the point and the place `distance` metres on from it (the jam's start and end)
        {"GetPositionOnRoutePointReq",
         [](const Request& r) {
             RouteP ro = route_or_guided(r.handle);
             double lat, lon;
             if (!ro || !degrees_of(r.fields.get("position"), lat, lon)) return O("GetPositionOnRouteRsp", {{"result", A({})}});
             int64_t distance = r.fields.int_of("distance");
             std::lock_guard<std::mutex> lock(ro->m);
             RoutePos p = nearest_on_route(ro->route, lat, lon);
             return O("GetPositionOnRouteRsp", {{"result", A({position_on_route(ro->route, p.along, p.dist),
                                                               position_on_route(ro->route, p.along + static_cast<double>(distance), 0)})}});
         }},
        {"GetPositionOnRouteIndexReq",
         [](const Request& r) {
             RouteP ro = route_or_guided(r.handle);
             if (!ro) return O("GetPositionOnRouteRsp", {{"result", A({})}});
             int64_t index = r.fields.int_of("routePathIndex");
             std::lock_guard<std::mutex> lock(ro->m);
             double at = 0;
             for (int64_t k = 0; k < index && k < static_cast<int64_t>(ro->route.steps.size()); ++k) at += ro->route.steps[static_cast<size_t>(k)].length;
             return O("GetPositionOnRouteRsp", {{"result", A({position_on_route(ro->route, at, 0)})}});
         }},
        {"CalculateDistanceReq",
         [](const Request& r) {
             const Value* a = r.fields.get("firstPos");
             const Value* b = r.fields.get("secondPos");
             int64_t d = 0;
             if (a && b && a->get("DistanceOnRoadToLastNode") && b->get("DistanceOnRoadToLastNode"))
                 d = std::llabs(a->get("DistanceOnRoadToLastNode")->i - b->get("DistanceOnRoadToLastNode")->i);
             return O("IntResultRsp", {{"result", I(d)}});
         }},
        // a stretch of the guided route blocked (the jam ahead, a blocking): a new route round it
        // from the car; the HMI hears RoadwayBlockingCalculationDone, then the route's change
        {"BlockOnRouteReq",
         [](const Request& r) {
             int32_t key = ++g_next_blocking;
             RouteP ro = route_or_guided(static_cast<int32_t>(r.fields.int_of("route__H")));
             const Value* ps = r.fields.get("positions");
             if (!ro || !ps || ps->items.size() < 2)
                 return O("RoadwayBlockingStatusRsp", {{"status", O("RoadwayBlockingStatus", {{"key", I(key)}, {"status", E("ROADWAY_BLOCKING_CALCULATION_FAILURE")}})}});
             double a0, a1;
             {
                 std::lock_guard<std::mutex> lock(ro->m);
                 a0 = along_of(ro->route, ps->items[0]);
                 a1 = along_of(ro->route, ps->items[1]);
             }
             if (a1 < a0) std::swap(a0, a1);
             std::thread([ro, key, a0, a1] { block_and_reroute(ro, key, a0, a1); }).detach();
             return O("RoadwayBlockingStatusRsp", {{"status", O("RoadwayBlockingStatus", {{"key", I(key)}, {"status", E("ROADWAY_BLOCKING_CALCULATION_IN_PROGRESS")}})}});
         }},
        {"DeleteBlockingReq",
         [](const Request& r) {
             int64_t key = r.fields.int_of("key");
             {
                 std::lock_guard<std::mutex> lock(g_routes_mutex);
                 g_blockings.erase(static_cast<int32_t>(key));
             }
             logf("blocking %d deleted\n", static_cast<int>(key));
             // the HMI finishes the deletion when the engine reports it (then recalculates the route)
             std::thread([key] {
                 std::this_thread::sleep_for(std::chrono::milliseconds(100));
                 notify(-1, kRoadwayBlockingCalculationDone, "RoadwayBlockingCalculationDoneNfy",
                        O("RoadwayBlockingCalculationDoneNfy",
                          {{"status", O("RoadwayBlockingStatus", {{"key", I(key)}, {"status", E("ROADWAY_BLOCKING_REMOVE_SUCCESS")}})}}));
             }).detach();
             return O("RoadwayBlockingStatusRsp", {{"status", O("RoadwayBlockingStatus", {{"key", I(key)}, {"status", E("ROADWAY_BLOCKING_REMOVE_IN_PROGRESS")}})}});
         }},
        {"SelectDetourReq",
         [](const Request& r) {
             RouteP ro = route_obj(r.handle);
             if (ro) take_detour(ro, static_cast<int32_t>(r.fields.int_of("sectionDetourId")));
             return O("SelectDetourRsp");
         }},
        // the driver asked (the right knob): the sentence for the manoeuvre ahead
        {"RequestGuidanceSentencesReq",
         [](const Request& r) {
             bool forced = r.fields.int_of("isUserForcedAnnouncement") != 0;
             RouteP ro;
             double along = 0;
             {
                 std::lock_guard<std::mutex> lock(g_guidance.m);
                 ro = g_guidance.route;
                 along = g_guidance.along;
             }
             if (ro && ro->ok) {
                 std::thread([ro, along, forced] {
                     int64_t k = next_maneuver_index(ro->route, along);
                     if (k >= 0) announce(g_guidance_model, ro->route, k, ro->route.maneuvers[static_cast<size_t>(k)].at - along, false, forced);
                 }).detach();
             }
             return Value();
         }},
        {"IsGuidanceActiveReq",
         [](const Request&) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             return O("BooleanResultRsp", {{"result", B(g_guidance.route != nullptr)}});
         }},
        {"GetGuidedRouteReq",
         [](const Request&) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             return O("GetGuidedRouteRsp", {{"route__H", I(g_guidance.route ? g_guidance.route->handle : 0)}});
         }},
        {"GetGuidanceStatusSetReq",
         [](const Request&) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             return O("GetGuidanceStatusSetRsp", {{"guidanceStatusSet", guidance_status(g_guidance.route != nullptr)}});
         }},
        {"GetManeuverReq",
         [](const Request&) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             RouteP ro = g_guidance.route;
             if (!ro || !ro->ok || ro->route.maneuvers.empty()) return O("GetManeuverRsp");
             return O("GetManeuverRsp", {{"currentManeuver", maneuver_value(ro->route, static_cast<size_t>(next_maneuver_index(ro->route, g_guidance.along)))}});
         }},
        {"GetManeuverProximityReq",
         [](const Request&) {
             std::lock_guard<std::mutex> lock(g_guidance.m);
             RouteP ro = g_guidance.route;
             if (!ro || !ro->ok) return O("GetManeuverProximityRsp");
             return O("GetManeuverProximityRsp", {{"maneuverProximityElement", proximity(ro->route, g_guidance.along)}});
         }},
        {"DestroySpellerReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_spellers_mutex);
             g_spellers.erase(r.handle);
             return Value();
         }},

        // the extensions database: lists, connections, predefined statements
        {"GetStandardPoiDatabaseListReq", [](const Request&) { return O("DatabaseListResultRsp", {{"result__H", I(edb_list("POI"))}}); }},
        {"GetPersonalPoiDatabaseListReq",
         [](const Request&) { return O("DatabaseListResultRsp", {{"result__H", I(edb_list("PersonalPoi"))}}); }},
        {"GetSiriusDatabaseListReq", [](const Request&) { return O("DatabaseListResultRsp", {{"result__H", I(edb_list("NA_SIRIUS"))}}); }},
        {"GetDatabaseListByNameReq",
         [](const Request& r) { return O("DatabaseListResultRsp", {{"result__H", I(edb_list(r.fields.str_of("databaseName")))}}); }},
        {"GetDatabaseListReadyStatusReq",
         [](const Request&) { return O("GetDatabaseListReadyStatusRsp", {{"readyStatus", E("NAV_DATABASE_LIST_READY_STATUS_READY")}}); }},
        {"ListDatabaseNamesReq",
         [](const Request& r) {
             std::vector<Value> names;
             for (const std::string& n : edb_names(r.handle)) names.push_back(S(n));
             int32_t count = static_cast<int32_t>(names.size());
             return O("ListDatabaseNamesRsp",
                      {{"result", O(std::string(kEdb) + "types.edb.ListDatabaseNames",
                                    {{"listId", I(r.handle)}, {"count", I(count)}, {"offset", I(0)}, {"names", A(names)}})}});
         }},
        {"CreateConnectionByIndexReq",
         [](const Request& r) {
             std::vector<std::string> names = edb_names(r.handle);
             int64_t k = r.fields.int_of("index", -1);
             if (k < 0 || k >= static_cast<int64_t>(names.size())) return O("ConnectionResultRsp", {{"result__H", I(0)}});
             return O("ConnectionResultRsp", {{"result__H", I(edb_connect(names[static_cast<size_t>(k)]))}});
         }},
        {"CreateConnectionByNameReq",
         [](const Request& r) {
             std::string name = r.fields.str_of("name");
             std::vector<std::string> names = edb_names(r.handle);
             if (std::find(names.begin(), names.end(), name) == names.end()) return O("ConnectionResultRsp", {{"result__H", I(0)}});
             return O("ConnectionResultRsp", {{"result__H", I(edb_connect(name))}});
         }},
        {"GetConnectionStatusReq", [](const Request&) { return O("IntResultRsp", {{"result", I(1)}}); }},   // opened
        {"DestroyConnectionReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             int32_t c = static_cast<int32_t>(r.fields.int_of("connection__H"));
             g_edb_connections.erase(c);
             for (auto it = g_edb_statements.begin(); it != g_edb_statements.end();)
                 it = it->second.connection == c ? g_edb_statements.erase(it) : std::next(it);
             return Value();
         }},
        {"CreatePredefinedStatementReq",
         [](const Request& r) {
             int32_t h = next_handle();
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             EdbStatement& st = g_edb_statements[h];
             st.connection = r.handle;
             st.name = r.fields.str_of("name");
             return O("PredefinedStatementResultRsp", {{"result__H", I(h)}});
         }},
        {"CreatePredefinedStatementWithIdReq",
         [](const Request& r) {
             int32_t h = next_handle();
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             EdbStatement& st = g_edb_statements[h];
             st.connection = r.handle;
             st.name = r.fields.str_of("name");
             st.request_id = static_cast<int32_t>(r.fields.int_of("requestId", -1));
             return O("PredefinedStatementResultRsp", {{"result__H", I(h)}});
         }},
        {"DestroyPredefinedStatementReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             g_edb_statements.erase(static_cast<int32_t>(r.fields.int_of("name__H")));
             return Value();
         }},
        {"ReinitReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             if (it != g_edb_statements.end()) {
                 it->second.params.clear();
                 it->second.status = "NAV_STMT_STATUS_IDLE";
             }
             return Value();
         }},
        {"ResetStatementReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             if (it != g_edb_statements.end()) it->second.status = "NAV_STMT_STATUS_IDLE";
             return Value();
         }},
        {"SetParameterByIndexReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             if (it != g_edb_statements.end())
                 it->second.params[static_cast<int32_t>(r.fields.int_of("index"))] = r.fields.str_of("value");
             return Value();
         }},
        {"SetAllParametersReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             if (it != g_edb_statements.end()) {
                 it->second.params.clear();
                 int32_t k = 0;
                 for (const EntityItem& p : entity_items(r.fields.str_of("values"))) {
                     if (p.kind == EntityItem::Ent && !p.s.empty()) it->second.params[k] = p.s;
                     ++k;
                 }
             }
             return Value();
         }},
        {"GetAllParametersReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             return O("EntityResultRsp", {{"result", S(it == g_edb_statements.end() ? std::string() : edb_all_params(it->second))}});
         }},
        {"CreateQueryIdReq", [](const Request&) { return O("IntResultRsp", {{"result", I(next_handle())}}); }},
        {"GetRequestIdReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             return O("IntResultRsp", {{"result", I(it == g_edb_statements.end() ? -1 : it->second.request_id)}});
         }},
        {"GetStatusReq",
         [](const Request& r) {
             std::lock_guard<std::mutex> lock(g_edb_mutex);
             auto it = g_edb_statements.find(r.handle);
             return O("StatusSetResultRsp", {{"result", E(it == g_edb_statements.end() ? "NAV_STMT_STATUS_INVALID" : it->second.status)}});
         }},
        {"BeginExecuteReq",
         [](const Request& r) {
             int32_t id = next_handle();
             edb_begin(r.handle, id, static_cast<int32_t>(r.fields.int_of("numberOfSteps", 200)));
             return O("IntResultRsp", {{"result", I(id)}});
         }},
        {"BeginExecuteQReq",
         [](const Request& r) {
             int32_t id = static_cast<int32_t>(r.fields.int_of("queryId"));
             edb_begin(r.handle, id, static_cast<int32_t>(r.fields.int_of("numberOfSteps", 200)));
             return O("IntResultRsp", {{"result", I(id)}});
         }},
        {"ExecuteReq",
         [](const Request& r) {
             Value res = edb_result(r.handle, -1, false);
             return O("ExecuteResultRsp", {{"result", res.null() ? O(std::string(kEdb) + "types.edb.ExecuteResult",
                                                                    {{"statementStatus", E("NAV_STMT_STATUS_INVALID")}})
                                                                 : res}});
         }},
    };
    return h;
}

// --- the connection ---------------------------------------------------------------------------

bool send_all(SOCKET s, const uint8_t* p, size_t n) {
    while (n) {
        int k = send(s, reinterpret_cast<const char*>(p), static_cast<int>(n), 0);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

bool recv_all(SOCKET s, uint8_t* p, size_t n) {
    while (n) {
        int k = recv(s, reinterpret_cast<char*>(p), static_cast<int>(n), 0);
        if (k <= 0) return false;
        p += k;
        n -= static_cast<size_t>(k);
    }
    return true;
}

bool send_message(SOCKET s, const Writer& payload) {
    Writer frame;
    frame.i32(kProtocolGeneric);
    frame.i32(static_cast<int32_t>(payload.bytes.size()));
    frame.bytes.insert(frame.bytes.end(), payload.bytes.begin(), payload.bytes.end());
    return send_all(s, frame.bytes.data(), frame.bytes.size());
}

std::string simple(const std::string& full) { return full.substr(full.rfind('.') + 1); }

std::string clip(std::string s, size_t n) {
    if (s.size() > n) s = s.substr(0, n) + "...";
    return s;
}

void serve_client(SOCKET c, const Service* svc, int conn) {
    auto session = std::make_shared<Session>();
    session->socket = c;
    session->svc = svc;
    session->conn = conn;
    // the versions of the user's firmware (P lines of the protocol table), else 6276's
    Protocol::PortVersion version;
    version.interface_version = svc->interface_version;
    if (const Protocol::PortVersion* v = g_proto.port(svc->name)) version = *v;
    logf("[%s:%d #%d] connected, sending ack (interface version %d.%d.%d)\n", svc->name, svc->port, conn,
         version.interface_version, version.functional, version.correction);
    {
        Writer w;
        w.i32(kMsgConnectionAck);
        w.i32(0);
        w.i32(0);
        w.i32(0);
        w.u8(1);   // connection accepted
        w.i32(version.interface_version);
        w.i32(version.functional);
        w.i32(version.correction);
        session->send(w);
    }
    uint8_t head[8];
    while (recv_all(c, head, 8)) {
        Reader h(head, 8);
        int32_t protocol = h.i32(), size = h.i32();
        if (size < 16 || size > (64 << 20)) {
            logf("[%s #%d] bad frame (protocol %d, size %d)\n", svc->name, conn, protocol, size);
            break;
        }
        std::vector<uint8_t> payload(static_cast<size_t>(size));
        if (!recv_all(c, payload.data(), payload.size())) break;
        Reader r(payload.data(), payload.size());
        int32_t id = r.i32(), seq = r.i32(), listener = r.i32(), handle = r.i32();
        const Type* req = g_proto.request(id, svc->packages);
        const Exchange* ex = req ? g_proto.exchange(req->name, handle) : nullptr;
        const Type* rsp = ex ? g_proto.type(ex->response) : nullptr;
        if (!rsp) {
            // commitMedia (CommitMediaRsp): the generated protocol table has no exchange for it (its
            // name ends in Rsp, so it is not recognised as a request). The firmware sends it when the
            // user chooses to continue with a newly inserted DVD, and blocks on a void reply; answer
            // it so the flow reaches the "install or use the DVD temporarily?" popup. The copy itself
            // starts only when the user picks Install (commitCopyDatabase), not here.
            const Type* commit_media = g_proto.type("CommitMediaRsp");
            const Type* void_rsp = g_proto.type("MsgResultVoid");
            if (commit_media && void_rsp && id == commit_media->message_id) {
                logf("[%s #%d] commitMedia (continue with the new DVD)\n", svc->name, conn);
                Writer w;
                w.i32(void_rsp->message_id);
                w.i32(seq);
                w.i32(listener);
                w.i32(handle);
                g_proto.encode_message(w, *void_rsp, Value(), next_handle);
                session->send(w);
                // the engine now uses the new DVD as its database -- navigation changes to it -- and
                // reports it in use, so the firmware continues to the "install or use the DVD
                // temporarily?" popup. Install then copies it (commitCopyDatabase); "Use DVD" sends
                // nothing more: navigation already runs from the disc.
                std::thread([] {
                    std::string path, error;
                    { std::lock_guard<std::mutex> lock(g_media.m); path = g_media.dvd_path; }
                    bool ok = !path.empty() && switch_map(path, error);
                    {
                        std::lock_guard<std::mutex> lock(g_media.m);
                        g_media.dvd_in_use = true;
                        g_media.running_from_dvd = ok;
                    }
                    media_info_changed("NAV_MEDIA_TYPE_DVD");
                }).detach();
                continue;
            }
            logf("[%s #%d] UNKNOWN msg id=%d seq=%d listener=%d handle=%d (%d bytes)\n", svc->name, conn, id, seq, listener,
                 handle, size - 16);
            continue;
        }
        Value fields = g_proto.decode_message(r, *req);
        std::string name = simple(req->name);
        Value answer;
        auto hd = handlers().find(name);
        if (hd != handlers().end() && g_nomap && needs_map(name)) hd = handlers().end();   // no database
        if (hd != handlers().end()) {
            try {
                std::shared_lock<std::shared_mutex> map_lock(g_map_rw);
                answer = hd->second(Request{fields, handle, name, session});
            } catch (const std::exception& e) {
                logf("[%s #%d] %s failed: %s\n", svc->name, conn, name.c_str(), e.what());
            }
        }
        Writer w;
        w.i32(rsp->message_id);
        w.i32(seq);
        w.i32(listener);
        w.i32(handle);
        g_proto.encode_message(w, *rsp, answer, next_handle);
        session->send(w);
        logf("[%s #%d] %s%s (seq %d, handle %d) -> %s %s\n", svc->name, conn, name.c_str(),
             clip(fields.fields.empty() ? std::string() : fields.dump().substr(name.size()), 600).c_str(), seq, handle,
             simple(rsp->name).c_str(), clip(answer.null() ? std::string("(default)") : answer.dump().substr(simple(rsp->name).size()), 600).c_str());
    }
    logf("[%s #%d] closed\n", svc->name, conn);
    {
        std::lock_guard<std::mutex> lock(g_listeners_mutex);   // its listeners go with it
        for (auto it = g_listeners.begin(); it != g_listeners.end();) {
            SessionP s = it->second.session.lock();
            it = (!s || s == session) ? g_listeners.erase(it) : std::next(it);
        }
    }
    closesocket(c);
}

void listen_service(const Service* svc) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE;   // one engine per port: a second one fails instead of sharing it
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(svc->port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);   // this machine only
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 8) != 0) {
        logf("[%s] cannot listen on 127.0.0.1:%d (error %d)\n", svc->name, svc->port, WSAGetLastError());
        return;
    }
    logf("[%s] listening on 127.0.0.1:%d\n", svc->name, svc->port);
    static std::atomic<int> conns{0};
    while (true) {
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        std::thread(serve_client, c, svc, ++conns).detach();
    }
}

// --- traffic for the host (fwstub.Traffic) ------------------------------------------------------
//
// The unit's traffic messages come from the radio's TMC (RDS) or DAB; the PC has no tuner yet. Until
// it has one, the host shows simulated messages, placed by the engine on the roads ahead on the
// guided route: one every few kilometres, with the road's name and the towns around it. The host
// asks on 127.0.0.1:4730 with a line "traffic"; the answer: one line per message,
//   id|ALERT-C event|category|latitude|longitude|length m|road|from|to
// and "end". Without guidance, none. "drive": "<guided 0|1> <km/h>", the simulated drive's speed.
constexpr int kHostPort = 4730;

std::string traffic_lines() {
    RouteP r;
    double along = 0;
    {
        std::lock_guard<std::mutex> lock(g_guidance.m);
        r = g_guidance.route;
        along = g_guidance.along;
    }
    std::string out;
    if (!r || !r->ok) return out + "end\n";
    // placed once on the route as guidance began: they stay where they are when a detour
    // takes the car round them (the detour keeps the route's handle)
    static std::mutex placed_m;
    static std::map<int32_t, std::string> placed;
    std::lock_guard<std::mutex> placed_lock(placed_m);
    auto known = placed.find(r->handle);
    if (known != placed.end()) return known->second + "end\n";
    // the events of the route: ALERT-C event codes with the map icons' categories
    // (map/mappoiicons.prop TrafficInfo): stationary traffic, queuing traffic, accident, roadworks
    static const int kEvents[][2] = {{101, 2}, {108, 7}, {201, 6}, {701, 4}};
    static const double kAhead[] = {2500, 7000, 15000, 30000};
    const nav::Route& R = r->route;
    for (int k = 0; k < 4; ++k) {
        double at = kAhead[k] + std::fmod(static_cast<double>(r->handle) * 137.0, 900.0);   // stable per route
        if (at + 400 > R.length) break;
        double len = 800 + 600 * k;
        double head = at, tail = std::max(0.0, at - len);
        Pt p = R.point_at(head), q = R.point_at(tail);
        std::string road = R.street_at(head);
        std::string from = g_addr.nearest_city(q.lon, q.lat).name, to = g_addr.nearest_city(p.lon, p.lat).name;
        for (std::string* s : {&road, &from, &to})
            for (char& c : *s) if (c == '|' || c == '\n') c = ' ';
        char line[512];
        snprintf(line, sizeof line, "%d|%d|%d|%.5f|%.5f|%d|%s|%s|%s\n", r->handle * 8 + k, kEvents[k][0], kEvents[k][1], p.lat, p.lon,
                 static_cast<int>(len), road.c_str(), from.c_str(), to.c_str());
        out += line;
    }
    (void)along;
    placed[r->handle] = out;
    return out + "end\n";
}

void serve_host(SOCKET c) {
    std::string in;
    char buf[256];
    int n;
    while ((n = recv(c, buf, sizeof buf, 0)) > 0) {
        in.append(buf, n);
        size_t e;
        while ((e = in.find('\n')) != std::string::npos) {
            std::string cmd = in.substr(0, e);
            in.erase(0, e + 1);
            if (!cmd.empty() && cmd.back() == '\r') cmd.pop_back();
            std::string reply = "end\n";
            if (cmd == "traffic") {
                reply = traffic_lines();
            } else if (cmd.rfind("insertdvd ", 0) == 0) {   // Media > Insert disc (folder, drive, ISO)
                reply = insert_dvd(cmd.substr(10)) + "end\n";
            } else if (cmd.rfind("installmap ", 0) == 0) {   // Media > Install map from SD card
                reply = install_sd_map(cmd.substr(11)) + "end\n";
            } else if (cmd == "ejectdvd") {   // Media > Eject disc
                reply = eject_dvd() + "end\n";
            } else if (cmd == "dvd") {   // is the map disc still in? (the firmware may have ejected it)
                std::lock_guard<std::mutex> lock(g_media.m);
                reply = g_media.dvd_in ? "in\nend\n" : "out\nend\n";
            } else if (cmd == "drive") {   // the simulated drive: guided or not, the car's speed (km/h)
                bool guided;
                {
                    std::lock_guard<std::mutex> lock(g_guidance.m);
                    guided = g_guidance.route != nullptr;
                }
                char line[64];
                snprintf(line, sizeof line, "%d %d\nend\n", guided ? 1 : 0, static_cast<int>(g_car.speed + 0.5f));
                reply = line;
            }
            send(c, reply.data(), static_cast<int>(reply.size()), 0);
        }
    }
    closesocket(c);
}

void listen_host() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(kHostPort));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 4) != 0) {
        logf("[host] cannot listen on 127.0.0.1:%d (error %d)\n", kHostPort, WSAGetLastError());
        return;
    }
    logf("[host] listening on 127.0.0.1:%d\n", kHostPort);
    while (true) {
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        std::thread(serve_host, c).detach();
    }
}

}  // namespace

// navserver --route <disc> lat lon lat lon: one route, printed (a check of the router)
int route_check(int argc, char** argv) {
    std::string error;
    if (argc < 7 || !g_disc.open(argv[2], error)) { fprintf(stderr, "route check: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "route check: %s\n", error.c_str()); return 1; }
    if (!g_net.open(g_disc, g_addr, error)) { fprintf(stderr, "route check: %s\n", error.c_str()); return 1; }
    Route r;
    std::string why;
    Pt a{std::atof(argv[4]), std::atof(argv[3])}, b{std::atof(argv[6]), std::atof(argv[5])};
    auto t0 = std::chrono::steady_clock::now();
    bool ok = g_net.route(a, b, Options(), r, why);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!ok) {
        printf("no route (%s), %.0f ms\n", why.c_str(), ms);
        return 1;
    }
    printf("%.0f m, %.0f s, %zu steps, %zu points, %.0f ms\n", r.length, r.time, r.steps.size(), r.points.size(), ms);
    for (const Maneuver& m : r.maneuvers)
        printf("  %7.0f m  %-22s %-6.0f exit %d  %s\n", m.at, m.pictogram.c_str(), m.angle, m.exit, m.name.c_str());
    return 0;
}

int conform_check(int argc, char** argv);   // conform.cpp
int unitroute_check(int argc, char** argv);   // conform.cpp

// navserver --ranks <disc> lon0 lat0 lon1 lat1: how each road rank's mp0 segments hang together
// in a box (the unit's route search keeps to ranks >= r once it is a few hundred junctions away
// from the start and the destination, RouteCalculation::suppress): per rank, the segments, the
// separate networks they form and the share of the largest
int ranks_check(int argc, char** argv) {
    std::string error;
    RoadNet::rank_as_class = true;
    if (argc < 7 || !g_disc.open(argv[2], error)) { fprintf(stderr, "ranks: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "ranks: %s\n", error.c_str()); return 1; }
    if (!g_net.open(g_disc, g_addr, error)) { fprintf(stderr, "ranks: %s\n", error.c_str()); return 1; }
    double x0 = std::atof(argv[3]), y0 = std::atof(argv[4]), x1 = std::atof(argv[5]), y1 = std::atof(argv[6]);
    struct E { int rank; Key a, b; };
    std::vector<E> es;
    std::map<Key, int64_t> at;   // junction -> index
    auto id = [&](const Key& k) { auto it = at.emplace(k, static_cast<int64_t>(at.size())).first; return it->second; };
    const double k0 = 1e5;
    for (int64_t t : g_net.tiles_in_box(0, x0, x1, y0, y1)) {
        TileP tp = g_net.draw_tile(0, t);
        for (int64_t i = 0; i < tp->m; ++i) {
            const Key& a = tp->a[static_cast<size_t>(i)];
            if (a.first < x0 * k0 || a.first > x1 * k0 || a.second < y0 * k0 || a.second > y1 * k0) continue;
            es.push_back({tp->klass[static_cast<size_t>(i)], a, tp->b[static_cast<size_t>(i)]});
        }
    }
    std::vector<int64_t> ea(es.size()), eb(es.size());
    for (size_t i = 0; i < es.size(); ++i) { ea[i] = id(es[i].a); eb[i] = id(es[i].b); }
    int64_t count[8] = {};
    for (const E& e : es) ++count[e.rank & 7];
    printf("%zu segments in the box; by rank:", es.size());
    for (int r = 0; r < 8; ++r) if (count[r]) printf(" %d: %lld", r, static_cast<long long>(count[r]));
    printf("\n");
    for (int r = 1; r <= 4; ++r) {
        std::vector<int64_t> up(at.size());
        for (size_t v = 0; v < up.size(); ++v) up[v] = static_cast<int64_t>(v);
        auto find = [&](int64_t x) { while (up[x] != x) { up[x] = up[up[x]]; x = up[x]; } return x; };
        int64_t n = 0;
        for (size_t i = 0; i < es.size(); ++i) {
            if (es[i].rank < r) continue;
            ++n;
            int64_t a = find(ea[i]), b = find(eb[i]);
            if (a != b) up[a] = b;
        }
        std::map<int64_t, int64_t> size;
        for (size_t i = 0; i < es.size(); ++i) if (es[i].rank >= r) ++size[find(ea[i])];
        int64_t big = 0;
        for (auto& [k, v] : size) big = std::max(big, v);
        printf("rank %d+: %lld segments, %zu networks, largest %.1f%%\n", r, static_cast<long long>(n), size.size(),
               n ? 100.0 * static_cast<double>(big) / static_cast<double>(n) : 0.0);
    }
    // the generalised layers in the same box: their segments' ranks
    for (int L = 1; L < kLayers; ++L) {
        int64_t c[8] = {}, all = 0;
        for (int64_t t : g_net.tiles_in_box(L, x0, x1, y0, y1)) {
            TileP tp = g_net.draw_tile(L, t);
            for (int64_t i = 0; i < tp->m; ++i) {
                const Key& a = tp->a[static_cast<size_t>(i)];
                if (a.first < x0 * k0 || a.first > x1 * k0 || a.second < y0 * k0 || a.second > y1 * k0) continue;
                ++c[tp->klass[static_cast<size_t>(i)] & 7];
                ++all;
            }
        }
        printf("mg%d: %lld segments; by rank:", L, static_cast<long long>(all));
        for (int r = 0; r < 8; ++r) if (c[r]) printf(" %d: %lld", r, static_cast<long long>(c[r]));
        printf("\n");
    }
    return 0;
}

// navserver --segs <disc> lon lat [radius m]: the segments of every layer with an end near a
// point (ends, length, class), to compare the layers at a junction
int segs_check(int argc, char** argv) {
    std::string error;
    if (argc < 5 || !g_disc.open(argv[2], error)) { fprintf(stderr, "segs: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "segs: %s\n", error.c_str()); return 1; }
    if (!g_net.open(g_disc, g_addr, error)) { fprintf(stderr, "segs: %s\n", error.c_str()); return 1; }
    double lon = std::atof(argv[3]), lat = std::atof(argv[4]), rad = argc > 5 ? std::atof(argv[5]) : 30;
    double dy = rad / 111320.0, dx = dy / std::cos(lat * 3.14159265358979 / 180.0);
    for (int L = 0; L < kLayers; ++L)
        for (int64_t t : g_net.tiles_in_box(L, lon - dx, lon + dx, lat - dy, lat + dy)) {
            TileP tp = g_net.draw_tile(L, t);
            for (int64_t i = 0; i < tp->m; ++i) {
                const Key& a = tp->a[static_cast<size_t>(i)];
                const Key& b = tp->b[static_cast<size_t>(i)];
                auto close_to = [&](const Key& k) { return std::fabs(k.first / 1e5 - lon) <= dx && std::fabs(k.second / 1e5 - lat) <= dy; };
                if (!close_to(a) && !close_to(b)) continue;
                printf("L%d tile %lld seg %lld: %lld/%lld -> %lld/%lld  %.0f m class %d %s%s\n", L, static_cast<long long>(t),
                       static_cast<long long>(i), static_cast<long long>(a.first), static_cast<long long>(a.second),
                       static_cast<long long>(b.first), static_cast<long long>(b.second), tp->length[static_cast<size_t>(i)],
                       tp->klass[static_cast<size_t>(i)], tp->l2r[static_cast<size_t>(i)] ? ">" : "", tp->r2l[static_cast<size_t>(i)] ? "<" : "");
            }
        }
    return 0;
}

// navserver --tiles <disc> layer lon0 lat0 lon1 lat1: the tile numbers of a layer meeting a box
int tiles_check(int argc, char** argv) {
    std::string error;
    if (argc < 8 || !g_disc.open(argv[2], error)) { fprintf(stderr, "tiles: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "tiles: %s\n", error.c_str()); return 1; }
    if (!g_net.open(g_disc, g_addr, error)) { fprintf(stderr, "tiles: %s\n", error.c_str()); return 1; }
    for (int64_t t : g_net.tiles_in_box(std::atoi(argv[3]), std::atof(argv[4]), std::atof(argv[6]), std::atof(argv[5]), std::atof(argv[7])))
        printf("%lld\n", static_cast<long long>(t));
    return 0;
}

// navserver --address <disc> [country [city [street]]]: what the destination entry offers at each
// step (the countries, a country's cities, a city's streets, a street's road records and
// house-number ranges), from the disc's search data
int address_check(int argc, char** argv) {
    std::string error;
    if (argc < 3 || !g_disc.open(argv[2], error)) { fprintf(stderr, "address: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "address: %s\n", error.c_str()); return 1; }
    auto show = [](const NameList& l, const char* what) {
        printf("%lld %s:", static_cast<long long>(l.size()), what);
        for (int64_t i = 0; i < l.size() && i < 12; ++i) printf(" %s%s", l.at(i).c_str(), i + 1 < std::min<int64_t>(l.size(), 12) ? "," : "");
        printf(l.size() > 12 ? " ...\n" : "\n");
    };
    if (argc < 4) {
        for (const Country& c : g_addr.countries()) printf("%s (%s, catalog %d)\n", c.name.c_str(), c.iso3.c_str(), c.tag);
        return 0;
    }
    const Country* c = g_addr.country_by_name(NameList::upper(argv[3]));
    if (!c) { printf("no country %s\n", argv[3]); return 1; }
    const NameList& cities = g_addr.city_names(*c);
    show(cities, "cities");
    if (argc < 5) return 0;
    City city = g_addr.city(*c, NameList::upper(argv[4]));
    if (city.record < 0) { printf("no city %s\n", argv[4]); return 1; }
    printf("city record %lld: %s at %.5f %.5f\n", static_cast<long long>(city.record), city.name.c_str(), city.lon, city.lat);
    const NameList& streets = g_addr.street_names(city);
    show(streets, "streets");
    if (argc < 6) return 0;
    std::vector<StreetPoint> pts = g_addr.street_points(city, NameList::upper(argv[5]));
    printf("%zu road records:", pts.size());
    for (const StreetPoint& p : pts) printf(" %lld (%.5f %.5f)", static_cast<long long>(p.record), p.lon, p.lat);
    printf("\n");
    g_addr.load_house_numbers();
    for (const HouseRange& h : g_addr.house_ranges(pts)) printf("  house numbers %lld-%lld at %.5f %.5f\n", static_cast<long long>(h.lo), static_cast<long long>(h.hi), h.lon, h.lat);
    return 0;
}

// navserver --where <disc> lat lon: what the current-position screen shows there (the nearest
// street, and the town and country its eeu.rd record names), with the nearest town for comparison
int where_check(int argc, char** argv) {
    std::string error;
    if (argc < 5 || !g_disc.open(argv[2], error)) { fprintf(stderr, "where: %s\n", error.c_str()); return 1; }
    if (!g_addr.load(g_disc, error)) { fprintf(stderr, "where: %s\n", error.c_str()); return 1; }
    double lat = std::atof(argv[3]), lon = std::atof(argv[4]);
    int64_t road = g_addr.nearest_road(lon, lat, 0.01);
    City rc = g_addr.road_city(road);
    const Country* c = g_addr.road_country(road);
    printf("street: %s (eeu.rd %lld)\n", road >= 0 ? g_addr.road_name(road).c_str() : "-", static_cast<long long>(road));
    printf("its town: %s (eeu.cty %lld)\n", rc.record >= 0 ? rc.name.c_str() : "-", static_cast<long long>(rc.record));
    printf("its country: %s\n", c ? c->name.c_str() : "-");
    printf("nearest town: %s\n", g_addr.nearest_city(lon, lat).name.c_str());
    return 0;
}

// navserver --sql <disc> <query> [blob bytes]: rows of POI.DB3, printed (a look into the database)
int sql_check(int argc, char** argv) {
    std::string error, path;
    uint64_t offset = 0;
    if (argc < 4 || !g_disc.open(argv[2], error)) { fprintf(stderr, "sql: %s\n", error.c_str()); return 1; }
    Bytes f = g_disc.file("EDB/POI/POI.DB3");
    if (!f || !g_disc.locate("EDB/POI/POI.DB3", path, offset)) { fprintf(stderr, "sql: no POI.DB3\n"); return 1; }
    rc_db* db = rc_db_open(path.c_str(), static_cast<int64_t>(offset), static_cast<int64_t>(f.size));
    rc_rows* r = db ? rc_db_query(db, argv[3], nullptr, 0) : nullptr;
    if (!r) { fprintf(stderr, "sql: %s\n", db ? rc_db_error(db) : "cannot open"); return 1; }
    size_t blob_max = argc > 4 ? static_cast<size_t>(std::atoi(argv[4])) : 64;
    int64_t rows, cols;
    rc_rows_shape(r, &rows, &cols);
    const int8_t* types = rc_rows_types(r);
    const int64_t* ints = rc_rows_ints(r);
    const double* floats = rc_rows_floats(r);
    const int64_t* off = rc_rows_offsets(r);
    const char* data = rc_rows_data(r);
    for (int64_t i = 0; i < rows; ++i) {
        for (int64_t c = 0; c < cols; ++c) {
            int64_t k = i * cols + c;
            if (c) printf(" | ");
            switch (types[k]) {
                case 0: printf("NULL"); break;
                case 1: printf("%lld", static_cast<long long>(ints[k])); break;
                case 2: printf("%g", floats[k]); break;
                case 3: printf("%.*s", static_cast<int>(off[k + 1] - off[k]), data + off[k]); break;
                default: {
                    size_t n = static_cast<size_t>(off[k + 1] - off[k]);
                    printf("blob[%zu] ", n);
                    for (size_t b = 0; b < n && b < blob_max; ++b) {
                        unsigned char ch = static_cast<unsigned char>(data[off[k] + static_cast<int64_t>(b)]);
                        if (ch >= 32 && ch < 127) putchar(ch);
                        else printf("\\x%02x", ch);
                    }
                }
            }
        }
        putchar('\n');
    }
    rc_rows_free(r);
    rc_db_close(db);
    return 0;
}

// an entity, readable (for --edb)
void print_entity(const std::string& e, int depth, size_t& budget) {
    for (const EntityItem& it : entity_items(e)) {
        if (budget == 0) return;
        --budget;
        printf("%*s", depth * 2, "");
        switch (it.kind) {
            case EntityItem::Null: printf("null\n"); break;
            case EntityItem::Bool: printf("%s\n", it.i ? "true" : "false"); break;
            case EntityItem::Int: case EntityItem::Long: case EntityItem::Distance: printf("%lld\n", static_cast<long long>(it.i)); break;
            case EntityItem::Str: printf("\"%s\"\n", it.s.c_str()); break;
            case EntityItem::Blob: printf("blob[%zu]\n", it.s.size()); break;
            case EntityItem::Ent: printf("{\n"); print_entity(it.s, depth + 1, budget); printf("%*s}\n", depth * 2, ""); break;
            default: printf("(%zu bytes)\n", it.s.size());
        }
    }
}

// navserver --edb <disc> <statement> <flags> [ids...]: one predefined statement, its rows printed;
//            --edb <disc> GetPoisAroundPoint <lat> <lon> <radius m> <partition>... [name=<filter>]
int edb_check(int argc, char** argv) {
    std::string error, rows;
    if (argc < 5 || !g_disc.open(argv[2], error) || !g_edb.open(g_disc, error)) { fprintf(stderr, "edb: %s\n", error.c_str()); return 1; }
    std::map<int32_t, std::string> params;
    if (std::string(argv[3]) == "GetPoisAroundPoint") {
        if (argc < 8 || !g_poi.load(g_disc, error)) { fprintf(stderr, "edb: %s\n", error.c_str()); return 1; }
        g_edb.pois(&g_poi);
        EntityWriter at, parts, radius, filter, name;
        at.coordinate(std::atof(argv[4]), std::atof(argv[5]));
        radius.distance(static_cast<int64_t>(std::atof(argv[6]) * 10));
        for (int k = 7; k < argc; ++k) {
            std::string a = argv[k];
            if (a.rfind("name=", 0) == 0) {
                filter.integer(1);
                name.str("%" + a.substr(5) + "%");
                params[6] = filter.bytes();
                params[7] = name.bytes();
            } else {
                parts.integer(std::atoll(argv[k]));
            }
        }
        params[0] = at.bytes();
        params[1] = parts.bytes();
        params[2] = radius.bytes();
    } else {
        EntityWriter ids, flags;
        for (int k = 5; k < argc; ++k) ids.integer(std::atoll(argv[k]));
        flags.integer(std::atoll(argv[4]));
        params[0] = ids.bytes();
        params[1] = flags.bytes();
    }
    auto t0 = std::chrono::steady_clock::now();
    if (!g_edb.execute(argv[3], params, 20, rows, error)) { fprintf(stderr, "edb: %s\n", error.c_str()); return 1; }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    printf("%zu rows, %zu bytes, %.0f ms\n", entity_items(rows).size(), rows.size(), ms);
    size_t budget = 60;
    print_entity(rows, 0, budget);
    return 0;
}

// The host menu's "Check the map disc as the unit does" (host.properties disccheck=no turns
// the checks off); on when the file or the line is missing.
bool disc_check_wanted(const std::string& settings) {
    if (settings.empty()) return true;
    FILE* f = fopen(settings.c_str(), "rb");
    if (!f) return true;
    char line[512];
    bool on = true;
    while (fgets(line, sizeof line, f)) {
        std::string l(line);
        while (!l.empty() && (l.back() == '\n' || l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (l.rfind("disccheck", 0) != 0) continue;
        size_t eq = l.find_first_of("=:", 9);
        if (eq == std::string::npos) continue;
        std::string v = l.substr(eq + 1);
        v.erase(0, v.find_first_not_of(" \t"));
        on = v != "no";
    }
    fclose(f);
    return on;
}

// navserver --check-disc <map disc> [<firmware's lib/Arriba folder>]: the unit's checks of the
// disc, printed; exit code 0 when the unit would use it
int disc_check(int argc, char** argv) {
    std::string error;
    if (argc < 3 || !g_disc.open(argv[2], error, nullptr)) {
        fprintf(stderr, "check disc: %s\n", argc < 3 ? "no disc given" : error.c_str());
        return 2;
    }
    DiscCheck c = check_disc(g_disc, argc > 3 ? argv[3] : "");
    fputs(c.report().c_str(), stdout);
    return c.accepted ? 0 : 1;
}

std::string g_map_config;   // --map-config

// Open a map (the hard disk's copy or a disc) and start everything that reads it: the unit's checks,
// the extensions database, the background map, the map drawing, the disc's identity, then house
// numbers and POIs in the background. At start-up, or once the first map has been copied to an
// empty hard disk.
bool load_map(const std::string& path, std::string& error) {
    if (!g_disc.open(path, error) || !g_addr.load(g_disc, error) || !g_net.open(g_disc, g_addr, error)) return false;
    std::string settings, firmware_lib;
    { std::lock_guard<std::mutex> lock(g_media.m); settings = g_media.settings; firmware_lib = g_media.firmware_lib; }
    if (!disc_check_wanted(settings)) {
        g_check = DiscCheck();
        g_check.accepted = true;
        logf("disc check: off (Media > Check the map disc as the unit does)\n");
    } else {
        g_check = check_disc(g_disc, firmware_lib);
        std::string rep = g_check.report();
        size_t k = 0, e;
        while ((e = rep.find('\n', k)) != std::string::npos) {
            logf("disc check: %s\n", rep.substr(k, e - k).c_str());
            k = e + 1;
        }
    }
    if (!g_edb.open(g_disc, error)) logf("extensions database: %s\n", error.c_str());
    bool fea = g_fea.open(g_disc);
    logf("background map (eeuz.fea): %s, %d layers\n", fea ? "read" : "missing", static_cast<int>(g_fea.layers().size()));
    static bool map_started = false;
    if (!map_started) {
        map_started = true;
        g_map.map_lock(&g_map_rw);
        g_map.start(&g_net, fea ? &g_fea : nullptr, g_map_config, [](const std::string& m) { logf("%s\n", m.c_str()); });
    } else {
        g_map.map_changed(fea ? &g_fea : nullptr);   // another map in the same layer
    }
    // The car has no GPS here: it starts at the given position or the default, Sofia. A map that
    // does not reach there (a one-country disc) would leave it off the roads, so no route could
    // start; then the car goes to a road in the middle of the map's network instead.
    {
        Pt on;
        if (g_net.on_road({g_car.lon, g_car.lat}, on) && (on.lon != g_car.lon || on.lat != g_car.lat)) {
            logf("the car at %.5f, %.5f is off this map's roads: moved to %.5f, %.5f\n", g_car.lat, g_car.lon, on.lat, on.lon);
            g_car.lat = on.lat;
            g_car.lon = on.lon;
        }
    }
    g_map.car(g_car.lat, g_car.lon, g_car.heading);
    read_disc_info(g_disc, g_info);
    const Country* here = g_addr.country_at(g_car.lon, g_car.lat);
    logf("map %s: %s, %s, version %s (%s); %d countries; the car at %.5f, %.5f in %s\n", path.c_str(), g_info.area.c_str(),
         g_info.supplier.c_str(), g_info.number["VW"].c_str(), g_info.part["VW"].c_str(),
         static_cast<int>(g_addr.countries().size()), g_car.lat, g_car.lon, here ? here->name.c_str() : "?");
    std::thread([] {
        g_addr.load_house_numbers();
        logf("house numbers loaded\n");
        std::string err;
        if (g_poi.load(g_disc, err)) {
            logf("points of interest loaded: %zu\n", g_poi.lon().size());
            g_map.pois(&g_poi);
            g_edb.pois(&g_poi);
        } else {
            logf("points of interest: %s\n", err.c_str());
        }
    }).detach();
    error.clear();
    return true;
}

// Navigation changes to another map while running: the user continued with a newly inserted DVD
// (the engine uses it as its database from then on, whether it is then installed or used
// temporarily), or ejected the DVD in use (back to the hard disk's map). The map objects are
// rebuilt from scratch under the exclusive lock, so no request, statement, frame or drive step
// sees half of either map. Then the HMI is told its POI database went and came back: it closes its
// connection, opens a new one and reads the categories, icons and partitions again.
template <class T> void rebuild(T& obj) {
    obj.~T();
    new (&obj) T();
}

bool switch_map(const std::string& path, std::string& error) {
    logf("map: changing to %s\n", path.c_str());
    {
        std::lock_guard<std::mutex> lock(g_guidance.m);   // the firmware ends guidance for a new DVD
        g_guidance.route = nullptr;
    }
    {
        std::lock_guard<std::mutex> lock(g_spellers_mutex);   // they read the old map's names
        g_spellers.clear();
    }
    bool ok;
    {
        std::unique_lock<std::shared_mutex> lock(g_map_rw);
        g_map.pois(nullptr);
        rebuild(g_edb);
        rebuild(g_poi);
        rebuild(g_fea);
        rebuild(g_net);
        rebuild(g_addr);
        rebuild(g_disc);
        ok = load_map(path, error);
    }
    if (!ok) {
        logf("map: %s cannot be used: %s\n", path.c_str(), error.c_str());
        return false;
    }
    edb_database_changed();
    // the car may have moved onto the new map's roads (load_map): the HMI's position and street
    g_map.car(g_car.lat, g_car.lon, g_car.heading);
    notify(-1, kMapMatchingPosition, "MapMatchingPositionChangedNfy", O("MapMatchingPositionChangedNfy", {{"position", car_mm_position()}}));
    notify(-1, kStreetAddress, "StreetAddressChangedNfy", O("StreetAddressChangedNfy", {{"address", car_street_address()}}));
    return true;
}

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--check-disc") return disc_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--route") return route_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--ranks") return ranks_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--conform") return conform_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--unitroute") return unitroute_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--tiles") return tiles_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--segs") return segs_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--edb") return edb_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--sql") return sql_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--address") return address_check(argc, argv);
    if (argc > 1 && std::string(argv[1]) == "--where") return where_check(argc, argv);
    if (argc < 4) {
        fprintf(stderr, "usage: navserver <log file> <protocol table> <map disc folder or ISO, - for none> [lat lon] [--map-config <file>] "
                        "[--firmware-lib <folder>]\n       navserver --check-disc <map disc> [<firmware's lib/Arriba folder>]\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "a");
    if (f) g_log = f;
    std::string error;
    if (!g_proto.load(argv[2], error)) {
        logf("protocol table: %s (fwstub.Setup writes it)\n", error.c_str());
        return 1;
    }
    std::string map_config, firmware_lib, settings, hdd_dir;
    std::vector<std::string> pos;
    for (int k = 4; k < argc; ++k) {
        if (std::string(argv[k]) == "--map-config" && k + 1 < argc) map_config = argv[++k];
        else if (std::string(argv[k]) == "--firmware-lib" && k + 1 < argc) firmware_lib = argv[++k];
        else if (std::string(argv[k]) == "--settings" && k + 1 < argc) settings = argv[++k];
        else if (std::string(argv[k]) == "--hdd" && k + 1 < argc) hdd_dir = argv[++k];
        else pos.push_back(argv[k]);
    }
    // navigation runs from the map on the hard disk (hdd_dir), as on the unit. A complete copy made
    // while the last session ran (hdd/navdb.new, from a disc inserted then or the SD card) replaces
    // it first. With no map there yet, the map disc runs navigation and is copied in (run_install).
    auto exists_path = [](const std::string& pth) {
        return GetFileAttributesW(std::filesystem::u8path(pth).wstring().c_str()) != INVALID_FILE_ATTRIBUTES;
    };
    if (!hdd_dir.empty() && exists_path(hdd_dir + ".new/files.cfg") && exists_path(hdd_dir + ".new/navdb.id")) {
        std::error_code ec;
        std::filesystem::remove_all(std::filesystem::u8path(hdd_dir), ec);
        std::filesystem::rename(std::filesystem::u8path(hdd_dir + ".new"), std::filesystem::u8path(hdd_dir), ec);
        logf(ec ? "hard disk: the new map copy could not replace the old one (%s)\n"
                : "hard disk: the map copied last session is now installed (%s)\n", hdd_dir.c_str());
    }
    bool hdd_installed = !hdd_dir.empty() && exists_path(hdd_dir + "/files.cfg") && exists_path(hdd_dir + "/navdb.id");
    // The unit's test of its copy at start (TestHDD, 0xF73F01AC): the copy must have finished (its
    // hddstatus byte 1; here navdb.id) and pass the same checks as a disc (CDROM.TOC's version and
    // customer, GetDatabaseVersion + IsValidCustomer(HDD)). A copy that fails is no copy: the
    // status goes to 0, navigation asks for the DVD, and a map disc inserted then is copied at once
    // without a question (TestAndCopyDVDtoHDD), whatever its number -- also the same as the copy's.
    if (hdd_installed && disc_check_wanted(settings)) {
        Disc copy;
        std::string e;
        if (copy.open(hdd_dir, e)) {
            DiscCheck c = check_disc(copy, firmware_lib);
            if (!c.accepted) {
                hdd_installed = false;
                logf("hard disk: the map copied there fails the unit's checks; the unit treats it as no map\n");
                for (const auto& it : c.items)
                    if (it.level == DiscCheck::kFail) logf("hard disk: - %s: %s\n", it.name.c_str(), it.detail.c_str());
            }
        }
    }
    const std::string disc_arg = argv[3];
    const bool disc_in = !disc_arg.empty() && disc_arg != "-";   // a map disc in the drive at start-up
    g_map_config = map_config;
    {
        std::lock_guard<std::mutex> lock(g_media.m);
        g_media.hdd_dir = hdd_dir;
        g_media.settings = settings;
        g_media.firmware_lib = firmware_lib;
    }
    if (pos.size() >= 2) {
        g_car.lat = std::atof(pos[0].c_str());
        g_car.lon = std::atof(pos[1].c_str());
    }
    // the unit starts without any map too: no database, Navigation greyed out, "Please insert
    // navigation DVD"; everything else works
    std::string open_path = hdd_installed ? hdd_dir : disc_in ? disc_arg : std::string();
    if (hdd_installed) logf("running from the map on the hard disk: %s\n", open_path.c_str());
    if (open_path.empty()) {
        g_nomap = true;
        { std::lock_guard<std::mutex> lock(g_media.m); g_media.hdd_ready = false; }
        logf("no map: the hard disk has none and the drive is empty; the firmware asks for the navigation DVD\n");
    } else if (!load_map(open_path, error)) {
        g_nomap = true;
        { std::lock_guard<std::mutex> lock(g_media.m); g_media.hdd_ready = false; }
        logf("no map: %s (%s); the firmware asks for the navigation DVD\n", error.c_str(), open_path.c_str());
    }
    // no map on the hard disk yet: the map disc is in the drive and is copied there, if the unit
    // would use it
    if (!g_nomap && !hdd_dir.empty() && !hdd_installed && g_check.accepted) {
        std::lock_guard<std::mutex> lock(g_media.m);
        g_media.dvd_path = disc_arg;
        g_dvd_info = g_info;
        g_media.copying = true;
        g_media.hdd_ready = false;
        g_media.dvd_in = true;
        g_media.progress = 0;
        logf("install: a new map DVD -> it will be copied to the hard disk (%s)\n", hdd_dir.c_str());
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    std::vector<std::thread> threads;
    for (const Service& svc : kServices) threads.emplace_back(listen_service, &svc);
    threads.emplace_back(listen_host);   // the host's queries (traffic)
    {
        bool copy;
        { std::lock_guard<std::mutex> lock(g_media.m); copy = g_media.copying; }
        if (copy) std::thread(run_install).detach();
    }
    for (auto& t : threads) t.join();
    WSACleanup();
    return 0;
}
