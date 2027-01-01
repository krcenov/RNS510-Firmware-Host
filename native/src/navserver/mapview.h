// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// The map: on the unit the navigation engine draws the map on a graphics layer under
// the HMI, and the HMI paints its colour key (magenta) where the map shows through.
// Here the engine's layer is a native window kept directly under the firmware's
// screen window, and the screen window gets magenta as its transparent colour key.
// Both let clicks through to the bezel frame below, which hands them to the screen.
//
// The views are the HMI's map views (CreateViewRsp handles): their desktop rectangle
// (SetWindowReq), visibility, zoom step, orientation, mode and car symbol position.
// Roads come from the disc's tiles; colours from the firmware's map configuration
// (mapconfig_day.xml).
#pragma once
#include <cstdint>
#include <functional>
#include <shared_mutex>
#include <string>
#include <vector>

#include "route.h"

namespace nav {

// The unit's zoom steps (DBAL.OUT map_scale_table_eurometric): scale 1:n, label, road layer.
struct MapScale {
    int64_t denominator;
    const char* label;
    int layer;
};
extern const MapScale kMapScales[];
extern const int kMapScaleCount;
// The same steps in yards and miles (the disc has only the metric table): the HMI's distance
// unit set to miles asks for these (SetScaleUnitReq MAP_SCALE_UNIT_IMPERIAL).
extern const MapScale kMapScalesImperial[];
void set_imperial_scales(bool imperial);
bool imperial_scales();
// The zoom steps in use (metric or imperial), kMapScaleCount of them.
const MapScale* map_scales();
// Metres per screen pixel at a zoom step.
double metres_per_pixel(int step);

struct ViewState {
    int32_t handle = 0;                                 // the view's engine handle
    bool visible = false;
    int left = 0, top = 0, right = 800, bottom = 480;   // desktop pixels (SetWindowReq)
    bool has_window = false;
    int car_x = -1, car_y = -1;                         // car symbol in the view (SetCarSymbolPositionReq)
    int scale = 8;                                      // zoom step (index into kMapScales)
    bool north_up = true;
    bool perspective = false;                           // 2.5D / 3D (drawn tilted)
    bool follow = true;                                 // vehicle follow; else user interaction
    double center_lat = 0, center_lon = 0;              // the centre without vehicle follow
    bool has_center = false;
    bool overview = false;                              // MAP_MODE_OVERVIEW_MAP: fitted to the shown routes
    int area_left = 0, area_top = 0, area_right = 0, area_bottom = 0;   // the part not covered by the HMI
    bool has_area = false;                              // (SetVisibleAreaReq, view pixels)
};

class MapLayer {
public:
    // Starts the layer's thread. fea: the background map (may be null); map_config: the
    // firmware's mapconfig_day.xml (colours), may be empty.
    void start(RoadNet* net, const class FeaFile* fea, const std::string& map_config,
               std::function<void(const std::string&)> log = nullptr);
    // The lock the open map is read under (navserver's g_map_rw): each frame holds it shared.
    void map_lock(std::shared_mutex* m);
    // The map was reopened (another disc): the cached tiles, parcels and names are dropped.
    void map_changed(const class FeaFile* fea);
    // The disc's countries (eeu.ctr index -> ISO 3166 alpha-3): road-number label styles.
    void countries(std::vector<std::string> iso3_by_index);
    // Points of interest: the data (once loaded) and the partitions shown (ShowPOIReq).
    void pois(const class PoiData* data);
    void poi_partitions(std::vector<int64_t> partitions);
    void view(int32_t handle, const std::function<void(ViewState&)>& change);
    bool view_state(int32_t handle, ViewState& out);
    void car(double lat, double lon, double heading);
    // The colour theme (SetThemeReq): "DayColorTheme" or "NightColorTheme"; false: unknown.
    bool theme(const std::string& name);
    void route(std::vector<Pt> points);   // the guided route; empty: none
    // A calculated route shown besides the guided one (the alternative routes to choose from):
    // style 0 fastest (red), 1 shortest (blue), 2 economic (orange); highlighted drawn above the
    // others; empty: hidden.
    void show_route(int32_t id, std::vector<Pt> points, int style, bool highlighted);
    // Traffic messages on the map (AddMapTrafficInformationReq): the firmware's TMC sign (icon
    // 1..23 of mappoiicons.prop TrafficInfo) at the message's location, red where it lies on the
    // guided route, grey elsewhere; a lower priority number drawn on top.
    struct TrafficSign { int32_t id; int icon; int priority; double lat, lon; };
    void traffic(const std::vector<TrafficSign>& signs);
    void remove_traffic(const std::vector<int32_t>& ids);
    // What is under a tap on a view (PickItemsReq): the POI icons drawn within radius
    // pixels of (x, y) in the view, nearest first.
    struct Picked { int64_t partition; double lat, lon; };
    std::vector<Picked> pick(int32_t handle, int x, int y, int radius);
};
extern MapLayer g_map;

}  // namespace nav
