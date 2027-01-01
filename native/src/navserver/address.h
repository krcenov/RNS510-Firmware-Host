// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// Address data for destination input, from the map disc: countries (eeu.ctr), cities and
// streets, and house-number ranges (eeuz.prd). Every list is sorted, upper-case and distinct,
// so a typed prefix is one index range.
//
// Cities and streets come the way the unit's own search finds them when the disc has the
// search trees: a country's city tree (eeu.cal's cityTreeOffset into eeuz.ct) gives its city
// list entries (eeuz.cl), a city's entry its street tree (roadTreeOffset into eeuz.rt) and that
// its street list entries (eeuz.rl -> the names in eeuz.prl and the eeu.rd records). A city's
// country is the eeu.cal record its eeu.cty record names (cataloglistIdMain). Discs without
// the trees fall back to the map viewer's way: cities grouped by that field and streets by
// the eeu.rd records inside a city's padded box.
#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "disc.h"

struct rc_blob;

namespace nav {

// A sorted list of distinct upper-case names (UTF-8).
class NameList {
public:
    NameList() = default;
    explicit NameList(rc_blob* sorted);   // takes ownership
    ~NameList();
    NameList(const NameList&) = delete;
    NameList& operator=(const NameList&) = delete;

    int64_t size() const;
    std::string at(int64_t i) const;
    int64_t find(const std::string& upper_name) const;   // -1 if absent
    // The names starting with `prefix` (upper-cased like Python's str.upper):
    // [lo, hi), and the characters that can follow it there.
    void range(const std::string& prefix, int64_t& lo, int64_t& hi) const;
    std::string next_chars(int64_t lo, int64_t hi, const std::string& prefix) const;
    static std::string upper(const std::string& s);

private:
    rc_blob* blob_ = nullptr;
};

struct Country {
    int index = 0;
    std::string name, iso3, iso2;
    int tag = -1;   // its eeu.cal catalog id (the cities' country)
};

struct City {
    int64_t record = -1;
    std::string name;                                     // full eeu.cty name ("PLACE, PARENT")
    double lon_min = 0, lat_min = 0, lon_max = 0, lat_max = 0;
    double lon = 0, lat = 0;                              // representative point
};

struct StreetPoint {
    int64_t record;   // eeu.rd record
    double lon, lat;
};

struct HouseRange {
    int64_t lo, hi;
    double lon, lat;
};

class AddressData {
public:
    bool load(Disc& disc, std::string& error);

    const std::vector<Country>& countries() const { return countries_; }
    const NameList& country_names() const { return *country_names_; }
    const Country* country_by_name(const std::string& upper_name) const;
    const Country* country_at(double lon, double lat) const;   // the country of the nearest city

    // The place names of a country's cities.
    const NameList& city_names(const Country& c);
    // The city record of a name chosen from city_names (the first one in the country).
    City city(const Country& c, const std::string& upper_name);
    City nearest_city(double lon, double lat) const;
    // Street names in a city's padded box, and one street's records there.
    const NameList& street_names(const City& city);
    std::vector<StreetPoint> street_points(const City& city, const std::string& upper_name);
    std::string road_name(int64_t record) const;
    // A street record's own town and country, as the unit's db_city reads them: eeu.rd's
    // cityAndCountryID, the eeu.cty record in bytes 0-2 and the eeu.ctr row in byte 3. A town
    // record -1 / nullptr when the record holds none that exists (then use nearest_city)
    City road_city(int64_t record) const;
    const Country* road_country(int64_t record) const;
    int64_t nearest_road(double lon, double lat, double max_deg) const;
    // House-number ranges of a street's records, sorted by their low number (empty until loaded).
    std::vector<HouseRange> house_ranges(const std::vector<StreetPoint>& street);
    void load_house_numbers();   // the eeuz.prd pass (seconds): run on a worker thread

    // eeu.cty: how many town records, and one of them
    int64_t city_count() const { return n_cty_; }
    City city_record(int64_t i) const;

private:

    Disc* disc_ = nullptr;
    std::vector<Country> countries_;
    std::unique_ptr<NameList> country_names_;
    // eeu.cty
    Bytes cty_;
    int64_t n_cty_ = 0;
    std::vector<uint16_t> cty_tag_;
    std::vector<int32_t> cty_x_, cty_y_;   // representative points, 1e-5 degrees
    rc_blob* cty_names_ = nullptr;         // every record's name
    std::map<int, std::unique_ptr<NameList>> city_names_;   // by country tag
    // eeu.rd
    Bytes rd_;
    int64_t n_rd_ = 0;
    std::vector<int32_t> rd_x_, rd_y_;
    std::map<int64_t, std::unique_ptr<NameList>> street_names_;   // by city record
    // the search trees (when the disc has them): decompressed bodies, without their headers
    bool trees_ = false;
    std::vector<uint8_t> cl_, ct_, rt_, rl_, prl_;
    std::vector<uint32_t> cal_tree_;   // per catalog id: its city tree's offset in eeuz.ct
    std::vector<uint32_t> cty_cl_;     // per eeu.cty record: its entry in its country's city list
    bool tree_range(const std::vector<uint8_t>& tree, uint32_t off, uint32_t& first, uint32_t& last) const;
    std::string prl_name(uint32_t rl_entry) const;
    // eeuz.prd
    std::mutex hn_mutex_;
    bool hn_ready_ = false;
    std::vector<int64_t> hn_id_, hn_lo_, hn_hi_;
    std::mutex mutex_;
};

}  // namespace nav
