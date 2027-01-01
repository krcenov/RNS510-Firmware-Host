// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
#include "mapview.h"
#include "fea.h"
#include "poi.h"

#define NOMINMAX
#include <windows.h>
#include <d2d1_1.h>
#include <dwrite_3.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <list>
#include <regex>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <sstream>
#include <thread>
#include <tuple>

namespace nav {

// 1:n, label, road layer (0 = mp0 ... 4 = mg4); index 0 most detailed
const MapScale kMapScales[] = {
    // labels "<number> <unit>": the HMI splits them at the space (MapZoomScaleItem), the unit
    // one of m, ft, yd, km, mi
    {5000, "50 m", 0},       {10000, "100 m", 0},     {20000, "200 m", 0},     {50000, "500 m", 1},
    {100000, "1 km", 1},     {200000, "2 km", 2},     {500000, "5 km", 3},     {1000000, "10 km", 3},
    {2000000, "20 km", 4},   {5000000, "50 km", 4},   {10000000, "100 km", 4}, {20000000, "200 km", 4},
    {50000000, "500 km", 4},
};
const int kMapScaleCount = static_cast<int>(sizeof kMapScales / sizeof kMapScales[0]);
// yards (0.9144 m) and miles (1609.344 m): scale 1:n with n = the label's length in centimetres,
// as in the metric table (1:5,000 is "50 m"); the same road layers step for step
const MapScale kMapScalesImperial[] = {
    {4572, "50 yd", 0},      {9144, "100 yd", 0},     {18288, "200 yd", 0},    {45720, "500 yd", 1},
    {160934, "1 mi", 1},     {321869, "2 mi", 2},     {804672, "5 mi", 3},     {1609344, "10 mi", 3},
    {3218688, "20 mi", 4},   {8046720, "50 mi", 4},   {16093440, "100 mi", 4}, {32186880, "200 mi", 4},
    {48280320, "300 mi", 4},
};
static_assert(sizeof kMapScalesImperial / sizeof kMapScalesImperial[0] == sizeof kMapScales / sizeof kMapScales[0],
              "one imperial step per metric step");
namespace {
std::atomic<bool> g_imperial{false};
}
void set_imperial_scales(bool imperial) { g_imperial = imperial; }
bool imperial_scales() { return g_imperial; }
const MapScale* map_scales() { return g_imperial ? kMapScalesImperial : kMapScales; }

MapLayer g_map;

namespace {

constexpr double kScreenHeightM = 0.0849;   // the unit's 6.5" 5:3 screen: 480 pixels
constexpr double kMPerDeg = 111320.0, kPi = 3.14159265358979323846;
constexpr COLORREF kColourKey = RGB(255, 0, 255);
constexpr int kDesignClasses = 5;          // the firmware's road design classes 0-4
constexpr int kFerry = kDesignClasses;     // and ferries
constexpr int kTileNewPerFrame = 48;       // tiles decoded per frame (a wide view fills in over frames)
constexpr size_t kGeometryCache = 3000;
constexpr double kTilt = 52.0, kFovY = 40.0;
constexpr double kFarViews = 3.5;              // 2.5D: how far ahead is drawn, in view heights
constexpr int kFeaNewPerFrame = 96;
constexpr float kStreetFontPx = 15.0f;          // street names
constexpr int kMaxLabels = 24;
constexpr int kMaxShields = 40;
constexpr int kMaxPois = 60;              // the overlap rule thins them
constexpr float kNumberFontPx = 14.0f;          // road numbers
constexpr int64_t kLabelMaxScale = 20000;       // street names up to 1:20,000 (mp0: the generalised layers have no names)            // background parcels decoded per frame
constexpr int64_t kFeaMaxParcels = 2500;       // more in one view: not drawn   // 2.5D: the map plane's tilt and the camera's field of view (degrees)

template <class T> void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// eeu.si road class -> design class (-1: not drawn)
int design_class(int klass) {
    switch (klass) {
        case 0: return 0;           // freeway
        case 1: return 1;           // expressway
        case 2: return 2;           // artery
        case 3: return 3;           // street
        case 5: return 2;           // ramp
        case 9: case 11: return kFerry;
        case 10: return -1;         // walkway
        default: return 4;          // frontage, connector, misc, access
    }
}

struct Colours {
    std::map<std::string, D2D1_COLOR_F> config;   // "/Feature/Lake/Areacolor" -> colour
    D2D1_COLOR_F background = D2D1::ColorF(0xd8e0d0);
    D2D1_COLOR_F line[kDesignClasses + 1], outline[kDesignClasses + 1];
    D2D1_COLOR_F route = D2D1::ColorF(0x1c8bfe), route_outline = D2D1::ColorF(0x204098);
    D2D1_COLOR_F car = D2D1::ColorF(0xe03020), car_outline = D2D1::ColorF(0xffffff);
    D2D1_COLOR_F street_text = D2D1::ColorF(0x000000), halo = D2D1::ColorF(0xffffff, 0.85f);
    Colours() {
        const uint32_t l[] = {0xf0f0f0, 0xe0e010, 0xf8f8b0, 0xf8f8f8, 0xc8c8c8, 0x30469e};
        const uint32_t o[] = {0x204098, 0x707070, 0x686868, 0x787878, 0x787878, 0x30469e};
        for (int k = 0; k <= kDesignClasses; ++k) {
            line[k] = D2D1::ColorF(l[k]);
            outline[k] = D2D1::ColorF(o[k]);
        }
    }
};

D2D1_COLOR_F argb(const std::string& v) {
    uint32_t x = static_cast<uint32_t>(std::stoul(v, nullptr, 16));
    return D2D1::ColorF(x & 0xffffff, ((x >> 24) & 0xff) / 255.0f);
}

// The firmware's map configuration: <node name="..."> paths to <entry key="CurrentValue" value="0xaarrggbb"/>.
void read_colours(const std::string& path, Colours& c) {
    std::ifstream f(path);
    if (!f) return;
    std::stringstream ss;
    ss << f.rdbuf();
    std::string x = ss.str(), node;
    std::vector<std::string> stack;
    std::map<std::string, std::string> values;
    for (size_t k = 0; (k = x.find('<', k)) != std::string::npos; ++k) {
        if (x.compare(k, 12, "<node name=\"") == 0) {
            size_t e = x.find('"', k + 12);
            stack.push_back(x.substr(k + 12, e - k - 12));
            if (x[x.find('>', e) - 1] == '/') stack.pop_back();
        } else if (x.compare(k, 7, "</node>") == 0) {
            if (!stack.empty()) stack.pop_back();
        } else if (x.compare(k, 32, "<entry key=\"CurrentValue\" value=") == 0) {
            size_t a = x.find('"', k + 32) + 1, e = x.find('"', a);
            std::string p;
            for (const auto& s : stack) p += "/" + s;
            values[p] = x.substr(a, e - a);
        }
    }
    for (auto& kv : values)
        if (kv.first.compare(0, 14, "/Map/MapConfig") == 0) c.config[kv.first.substr(14)] = argb(kv.second);
    auto get = [&](const std::string& p, D2D1_COLOR_F& out) {
        auto it = values.find("/Map/MapConfig" + p);
        if (it != values.end()) out = argb(it->second);
    };
    get("/Feature/Background/Areacolor", c.background);
    for (int k = 0; k < kDesignClasses; ++k) {
        get("/RoadNetwork/Design/Class" + std::to_string(k) + "/Linecolor", c.line[k]);
        get("/RoadNetwork/Design/Class" + std::to_string(k) + "/Outlinecolor", c.outline[k]);
    }
    get("/Feature/Ferry/Linecolor", c.line[kFerry]);
    get("/Labeling/Colors/Label_custom_12", c.street_text);   // maplabel.cfg: named roads use text colour 12
    get("/Labeling/Colors/Label_custom_09", c.halo);          // white by day, black at night
    c.halo.a = 0.85f;
    c.outline[kFerry] = c.line[kFerry];
}

// maplabel.cfg: road-number label styles per (country, route class): shape, the part of
// the number shown (regex), text / border / background colour (palette indices).
struct LabelStyle {
    std::string shape, pattern;
    int fg = 2, border = -1, bg = 0;
};

std::string trim_field(std::string t) {
    size_t a = t.find_first_not_of(" \t\""), b = t.find_last_not_of(" \t\"\r");
    return a == std::string::npos ? std::string() : t.substr(a, b - a + 1);
}

std::map<std::pair<std::string, int>, LabelStyle> read_label_styles(const std::string& path) {
    std::map<std::pair<std::string, int>, LabelStyle> out;
    std::ifstream f(path);
    std::string line;
    while (std::getline(f, line)) {
        size_t k = line.find_first_not_of(" \t");
        if (k == std::string::npos || line[k] != '"') continue;
        // fields split at commas outside quotes
        std::vector<std::string> v;
        std::string cur;
        bool quoted = false;
        for (char c : line.substr(k)) {
            if (c == '"') quoted = !quoted;
            if (c == ',' && !quoted) { v.push_back(trim_field(cur)); cur.clear(); }
            else cur += c;
        }
        v.push_back(trim_field(cur));
        if (v.size() < 10) continue;
        try {
            LabelStyle st;
            st.shape = v[3];
            st.pattern = v[5];
            st.fg = std::stoi(v[7]);
            st.border = std::stoi(v[8]);
            st.bg = std::stoi(v[9]);
            out[{v[0], std::stoi(v[1])}] = st;
        } catch (...) {
        }
    }
    return out;
}

// eeuz.fea feature types: drawing order (areas bottom to top, then lines) and the map
// configuration's colour for them (its feature names; built-in where it has none).
struct FeaStyle {
    int type;
    const char* config;     // "/Feature/<name>/..."
    uint32_t fallback;
    float width;            // lines: pixels
};
const FeaStyle kAreas[] = {
    {125, "/Feature/Ocean/Areacolor", 0x80a8c8, 0}, {11, "/Feature/Island/Areacolor", 0xd8e0d0, 0},
    {110, "/Feature/Island/Areacolor", 0xd8e0d0, 0}, {80, "/Feature/Bay/Areacolor", 0x80a8c8, 0},
    {10, "/Feature/Nationalpark/Areacolor", 0x90c090, 0}, {12, "/Feature/Statepark/Areacolor", 0x90c090, 0},
    {14, "/Feature/Wood/Areacolor", 0x90c090, 0}, {35, "/Feature/City/Areacolor", 0xc8b898, 0},
    {55, "/Feature/Citypark/Areacolor", 0x88a870, 0}, {207, "/Feature/Industry/Areacolor", 0xb4b4b4, 0},
    {201, "/Feature/Hospital/Areacolor", 0xa8a8a8, 0}, {202, "/Feature/Parkinglot/Areacolor", 0xa09070, 0},
    {203, "/Feature/Parkinggarage/Areacolor", 0xa09070, 0}, {204, "/Feature/Golfcourse/Areacolor", 0x88a870, 0},
    {206, "/Feature/Shopping/Areacolor", 0xa09070, 0}, {208, "/Feature/University/Areacolor", 0xa09070, 0},
    {210, "/Feature/Sport/Areacolor", 0xa09070, 0}, {211, "/Feature/Cemetery/Areacolor", 0x88a870, 0},
    {214, "/Feature/Beach/Areacolor", 0xd0df93, 0}, {150, "/Feature/Airport/Areacolor", 0x989898, 0},
    {155, "/Feature/Airport/Areacolor", 0x989898, 0}, {75, "/Feature/Lake/Areacolor", 0x80a8c8, 0},
    {90, "/Feature/River/Areacolor", 0x80a8c8, 0}, {95, "/Feature/Canal/Areacolor", 0x80a8c8, 0},
};
const FeaStyle kLines[] = {
    {95, "/Feature/Canal/Linecolor", 0x80a8c8, 1.5f}, {90, "/Feature/River/Linecolor", 0x80a8c8, 2.0f},
    {200, "/Feature/Railway/Outlinecolor", 0x787878, 2.0f}, {183, "/Feature/Countryborder/Linecolor", 0x484810, 1.5f},
};

// One fea parcel as geometry: per (category, type, scale flags) a path, in metres from
// the parcel's first point.
struct FeaGeometry {
    double lon0 = 0, lat0 = 0;
    struct Group {
        int category, type, flags;
        ID2D1PathGeometry* path;
    };
    std::vector<Group> groups;
    struct RouteLabel {
        int flags, route_class, group, country;
        std::string code;
        std::vector<Pt> pts;   // candidate positions
    };
    std::vector<RouteLabel> labels;
    ~FeaGeometry() {
        for (auto& gr : groups) release(gr.path);
    }
};
using FeaGeometryP = std::shared_ptr<FeaGeometry>;

// A tile's roads as Direct2D geometry, one path per design class, in metres from the
// tile's origin (east, south).
struct NamedSegment {
    int64_t record;   // eeu.rd: the name
    int cls;          // design class
    double lon, lat;  // the middle of the segment
    double length;    // metres
};

struct TileGeometry {
    double lon0 = 0, lat0 = 0;
    ID2D1PathGeometry* path[kDesignClasses + 1] = {};
    std::vector<NamedSegment> named;
    ~TileGeometry() {
        for (auto& p : path) release(p);
    }
};
using GeometryP = std::shared_ptr<TileGeometry>;

struct State {
    std::mutex m;
    std::map<int32_t, ViewState> views;
    double car_lat = 0, car_lon = 0, car_heading = 0;
    std::vector<Pt> route;
    uint64_t route_version = 0;
    struct Shown {
        std::vector<Pt> points;
        int style = 0;
        bool highlighted = false;
    };
    std::map<int32_t, Shown> shown;   // alternative routes, by route id
    uint64_t shown_version = 0;
    bool dirty = true;
    std::shared_mutex* map_rw = nullptr;   // the open map's lock (held shared while drawing)
    uint64_t map_generation = 0;           // +1 each time the map is reopened
    RoadNet* net = nullptr;
    const FeaFile* fea = nullptr;
    Colours colours;          // the theme shown: day or night
    Colours day, night;       // mapconfig_day.xml / mapconfig_night.xml
    std::string font_file;   // the unit's font for street names
    std::string number_font_file;   // and for road numbers (Semibold)
    std::map<std::pair<std::string, int>, LabelStyle> label_styles;
    std::vector<std::string> iso3;  // eeu.ctr index -> ISO 3166 alpha-3
    const PoiData* poi = nullptr;
    std::vector<int64_t> poi_partitions;   // shown on the map (ShowPOIReq), sorted
    // the POI icons each view showed last (view pixels), for taps on the map
    struct DrawnPoi { D2D1_RECT_F r; int64_t partition; double lat, lon; };
    std::map<int32_t, std::vector<DrawnPoi>> drawn_pois;
    std::map<int32_t, MapLayer::TrafficSign> traffic;   // by message id
    std::string map_dir;   // the firmware's map folder (tffs0\data\map\): its traffic signs
    std::function<void(const std::string&)> log;
};
State g;

// One view's drawing parameters.
struct Frame {
    double mpp = 1, clat = 0, clon = 0, kx = 1;
    int64_t denominator = 0;
    float ax = 0, ay = 0, rot = 0;
    int32_t handle = 0;   // the view's
    int layer = 0;
    double lon0 = 0, lon1 = 0, lat0 = 0, lat1 = 0;   // the tiles' box
    // metres from (lon, lat) of a geometry's origin -> flat view pixels
    D2D1::Matrix3x2F view_of(double lon, double lat) const {
        float dx = static_cast<float>((lon - clon) * kx), dy = static_cast<float>(-(lat - clat) * kMPerDeg);
        return D2D1::Matrix3x2F::Translation(dx, dy) * D2D1::Matrix3x2F::Scale(static_cast<float>(1 / mpp), static_cast<float>(1 / mpp)) *
               D2D1::Matrix3x2F::Rotation(rot) * D2D1::Matrix3x2F::Translation(ax, ay);
    }
    // a point's flat view pixel (no tilt)
    D2D1_POINT_2F flat(double lon, double lat) const {
        return view_of(lon, lat).TransformPoint(D2D1::Point2F(0, 0));
    }
    // 2.5D: flat view pixel -> view pixel (false: behind the camera)
    bool tilted = false;
    double w = 800, h = 480, D = 1, sn = 0, cs = 1;
    bool project(D2D1_POINT_2F p, D2D1_POINT_2F& out) const {
        if (!tilted) { out = p; return true; }
        double z = (p.y - ay) * sn;
        if (z >= D * 0.95) return false;
        double k = D / (D - z);
        out = D2D1::Point2F(static_cast<float>(w / 2 + (p.x - w / 2) * k),
                            static_cast<float>(h / 2 + (ay + (p.y - ay) * cs - h / 2) * k));
        return true;
    }
    void set_box(double reach_m) {
        double dlat = reach_m / kMPerDeg, dlon = reach_m / kx;
        lon0 = clon - dlon;
        lon1 = clon + dlon;
        lat0 = clat - dlat;
        lat1 = clat + dlat;
    }
};

class Renderer {
public:
    void run();

private:
    bool find_screen();
    void place();
    void render();
    void draw_view(ID2D1DeviceContext* dc, const ViewState& v, RECT screen, int64_t& budget);
    void draw_map(ID2D1DeviceContext* t, const Frame& f, const D2D1::Matrix3x2F& place, int64_t& budget);
    void draw_labels(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0);
    void draw_pois(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0);
    ID2D1Bitmap* poi_bitmap(ID2D1DeviceContext* dc, int64_t partition);
    void draw_traffic(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0, bool perspective);
    ID2D1Bitmap* file_bitmap(ID2D1DeviceContext* dc, const std::string& name);
    void init_text();
    const std::string& name_of(int64_t record);
    GeometryP geometry(int layer, int64_t id, int64_t& budget);
    FeaGeometryP fea_geometry(int layer, int ix, int iy, int64_t& budget);
    void draw_features(ID2D1DeviceContext* t, const Frame& f, const D2D1::Matrix3x2F& place, ID2D1SolidColorBrush* brush, int64_t& budget);
    ID2D1PathGeometry* polyline_geometry(const std::vector<Pt>& pts, double lon0, double lat0);

    HWND wnd_ = nullptr, screen_ = nullptr;
    ID2D1Factory1* factory_ = nullptr;
    ID2D1HwndRenderTarget* target_ = nullptr;
    ID2D1StrokeStyle1* stroke_ = nullptr;
    std::map<std::pair<int, int64_t>, std::list<std::pair<std::pair<int, int64_t>, GeometryP>>::iterator> index_;
    std::list<std::pair<std::pair<int, int64_t>, GeometryP>> lru_;
    std::map<std::tuple<int, int, int>, std::list<std::pair<std::tuple<int, int, int>, FeaGeometryP>>::iterator> fea_index_;
    std::list<std::pair<std::tuple<int, int, int>, FeaGeometryP>> fea_lru_;
    ID2D1PathGeometry* route_ = nullptr;
    uint64_t route_version_ = ~0ull;
    double route_lon0_ = 0, route_lat0_ = 0;
    struct ShownGeometry {
        ID2D1PathGeometry* path = nullptr;
        double lon0 = 0, lat0 = 0;
        int style = 0;
        bool highlighted = false;
    };
    std::vector<ShownGeometry> shown_;
    uint64_t shown_version_ = 0;
    uint64_t map_generation_ = 0;   // the map the caches below were filled from
    bool more_ = false;   // tiles left to load: draw again soon
    IDWriteFactory5* dwrite_ = nullptr;
    IWICImagingFactory* wic_ = nullptr;
    std::map<int64_t, ID2D1Bitmap*> poi_bitmaps_;   // per partition (for the current target)
    std::map<std::string, ID2D1Bitmap*> file_bitmaps_;   // the map folder's PNGs, by name
    IDWriteTextFormat* street_format_ = nullptr;
    std::map<int64_t, std::string> names_;            // eeu.rd record -> name
    std::vector<GeometryP> frame_tiles_;              // the tiles drawn in this view (their named segments)
    std::vector<FeaGeometryP> frame_parcels_;         // the background parcels drawn (their road numbers)
    int frame_fea_bit_ = 0;
    IDWriteTextFormat* number_format_ = nullptr;
    void draw_shield(ID2D1DeviceContext* dc, const std::string& shape, D2D1_RECT_F r, D2D1_COLOR_F bg, D2D1_COLOR_F border, bool framed);
    int64_t fea_budget_ = 0;
    ID2D1BitmapRenderTarget* flat_ = nullptr;   // 2.5D: the flat map before the projection
    ID2D1DeviceContext* flat_dc_ = nullptr;
    D2D1_SIZE_U flat_size_ = {0, 0};
};

LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_ERASEBKGND) return 1;
    return DefWindowProcW(h, msg, w, l);
}

struct FindScreen {
    HWND found = nullptr;
};

BOOL CALLBACK find_proc(HWND h, LPARAM l) {
    wchar_t cls[64];
    if (!IsWindowVisible(h) || !GetClassNameW(h, cls, 64) || wcscmp(cls, L"SunAwtWindow") != 0) return TRUE;
    RECT r;
    GetClientRect(h, &r);
    if (r.right - r.left == 800 && r.bottom - r.top == 480) {
        reinterpret_cast<FindScreen*>(l)->found = h;
        return FALSE;
    }
    return TRUE;
}

bool Renderer::find_screen() {
    if (screen_ && IsWindow(screen_) && IsWindowVisible(screen_)) return true;
    FindScreen f;
    EnumWindows(find_proc, reinterpret_cast<LPARAM>(&f));
    screen_ = f.found;
    if (screen_ && wnd_) SetWindowLongPtrW(wnd_, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(GetWindow(screen_, GW_OWNER)));
    return screen_ != nullptr;
}

// The layer directly under the screen window, over the same rectangle; the screen's magenta
// becomes transparent.
void Renderer::place() {
    LONG_PTR ex = GetWindowLongPtrW(screen_, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) {
        SetWindowLongPtrW(screen_, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        SetLayeredWindowAttributes(screen_, kColourKey, 255, LWA_COLORKEY);
    }
    RECT r;
    GetWindowRect(screen_, &r);
    SetWindowPos(wnd_, screen_, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

void Renderer::run() {
    WNDCLASSW wc{};
    wc.lpfnWndProc = proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RNS510MapLayer";
    RegisterClassW(&wc);
    wnd_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName,
                           L"RNS510 map", WS_POPUP, 0, 0, 800, 480, nullptr, nullptr, wc.hInstance, nullptr);
    SetLayeredWindowAttributes(wnd_, 0, 255, LWA_ALPHA);
    D2D1_FACTORY_OPTIONS opt{};
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &opt, reinterpret_cast<void**>(&factory_));
    D2D1_STROKE_STYLE_PROPERTIES1 sp = D2D1::StrokeStyleProperties1(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND, 10.0f,
        D2D1_DASH_STYLE_SOLID, 0.0f, D2D1_STROKE_TRANSFORM_TYPE_FIXED);   // widths in pixels at any zoom
    factory_->CreateStrokeStyle(sp, nullptr, 0, &stroke_);
    init_text();
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic_));
    auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    for (;;) {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 50, QS_ALLINPUT);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        bool any = false, dirty;
        {
            std::lock_guard<std::mutex> lock(g.m);
            for (auto& v : g.views) any = any || (v.second.visible && v.second.has_window);
            dirty = g.dirty;
            g.dirty = false;
        }
        if (!any || !find_screen()) {
            if (IsWindowVisible(wnd_)) ShowWindow(wnd_, SW_HIDE);
            continue;
        }
        place();
        auto now = std::chrono::steady_clock::now();
        if (dirty || more_ || now - last > std::chrono::milliseconds(500)) {
            std::shared_mutex* rw;
            uint64_t generation;
            {
                std::lock_guard<std::mutex> lock(g.m);
                rw = g.map_rw;
                generation = g.map_generation;
            }
            std::shared_lock<std::shared_mutex> map_lock;
            if (rw) map_lock = std::shared_lock<std::shared_mutex>(*rw);
            if (generation != map_generation_) {   // another map: nothing cached from the old one
                map_generation_ = generation;
                index_.clear();
                lru_.clear();
                fea_index_.clear();
                fea_lru_.clear();
                names_.clear();
                frame_tiles_.clear();
                frame_parcels_.clear();
                for (auto& kv : poi_bitmaps_) release(kv.second);
                poi_bitmaps_.clear();
            }
            render();
            last = now;
        }
    }
}

GeometryP Renderer::geometry(int layer, int64_t id, int64_t& budget) {
    auto key = std::make_pair(layer, id);
    auto it = index_.find(key);
    if (it != index_.end()) {
        lru_.splice(lru_.begin(), lru_, it->second);
        return it->second->second;
    }
    if (budget <= 0) {
        more_ = true;
        return nullptr;
    }
    --budget;
    TileP t = g.net->draw_tile(layer, id);
    auto geo = std::make_shared<TileGeometry>();
    if (!t->xy.empty()) {
        geo->lon0 = t->xy[0].lon;
        geo->lat0 = t->xy[0].lat;
    }
    const double kx = kMPerDeg * std::cos(geo->lat0 * kPi / 180), ky = kMPerDeg;
    ID2D1GeometrySink* sink[kDesignClasses + 1] = {};
    for (int64_t i = 0; i < t->m; ++i) {
        int c = design_class(t->klass[static_cast<size_t>(i)]);
        if (c < 0) continue;
        if (!geo->path[c]) {
            factory_->CreatePathGeometry(&geo->path[c]);
            geo->path[c]->Open(&sink[c]);
        }
        std::vector<Pt> pts = t->points(i);
        if (static_cast<size_t>(i) < t->road_id.size() && t->road_id[static_cast<size_t>(i)] >= 0 && c != kFerry) {
            const Pt& mid = pts[pts.size() / 2];
            double len = 0;
            for (size_t k = 1; k < pts.size(); ++k) len += dist_m(pts[k - 1], pts[k]);
            geo->named.push_back({t->road_id[static_cast<size_t>(i)], c, mid.lon, mid.lat, len});
        }
        auto pt = [&](const Pt& p) {
            return D2D1::Point2F(static_cast<float>((p.lon - geo->lon0) * kx), static_cast<float>(-(p.lat - geo->lat0) * ky));
        };
        sink[c]->BeginFigure(pt(pts[0]), D2D1_FIGURE_BEGIN_HOLLOW);
        for (size_t k = 1; k < pts.size(); ++k) sink[c]->AddLine(pt(pts[k]));
        sink[c]->EndFigure(D2D1_FIGURE_END_OPEN);
    }
    for (auto& s : sink)
        if (s) {
            s->Close();
            release(s);
        }
    lru_.emplace_front(key, geo);
    index_[key] = lru_.begin();
    if (lru_.size() > kGeometryCache) {
        index_.erase(lru_.back().first);
        lru_.pop_back();
    }
    return geo;
}

ID2D1PathGeometry* Renderer::polyline_geometry(const std::vector<Pt>& pts, double lon0, double lat0) {
    if (pts.size() < 2) return nullptr;
    ID2D1PathGeometry* p = nullptr;
    ID2D1GeometrySink* s = nullptr;
    factory_->CreatePathGeometry(&p);
    p->Open(&s);
    const double kx = kMPerDeg * std::cos(lat0 * kPi / 180), ky = kMPerDeg;
    auto pt = [&](const Pt& q) {
        return D2D1::Point2F(static_cast<float>((q.lon - lon0) * kx), static_cast<float>(-(q.lat - lat0) * ky));
    };
    s->BeginFigure(pt(pts[0]), D2D1_FIGURE_BEGIN_HOLLOW);
    for (size_t k = 1; k < pts.size(); ++k) s->AddLine(pt(pts[k]));
    s->EndFigure(D2D1_FIGURE_END_OPEN);
    s->Close();
    release(s);
    return p;
}

void Renderer::render() {
    RECT sr;
    GetWindowRect(screen_, &sr);
    D2D1_SIZE_U size = D2D1::SizeU(static_cast<UINT32>(sr.right - sr.left), static_cast<UINT32>(sr.bottom - sr.top));
    if (!target_) {
        factory_->CreateHwndRenderTarget(D2D1::RenderTargetProperties(), D2D1::HwndRenderTargetProperties(wnd_, size), &target_);
        if (!target_) return;
    } else if (target_->GetPixelSize().width != size.width || target_->GetPixelSize().height != size.height) {
        target_->Resize(size);
    }
    ID2D1DeviceContext* dc = nullptr;
    target_->QueryInterface(__uuidof(ID2D1DeviceContext), reinterpret_cast<void**>(&dc));
    if (!dc) return;
    std::vector<ViewState> views;
    {
        std::lock_guard<std::mutex> lock(g.m);
        for (auto& v : g.views)
            if (v.second.visible && v.second.has_window) views.push_back(v.second);
        if (g.shown_version != shown_version_) {
            for (ShownGeometry& s : shown_) release(s.path);
            shown_.clear();
            shown_version_ = g.shown_version;
            for (int pass = 0; pass < 2; ++pass)   // the highlighted one last: drawn on top
                for (const auto& e : g.shown) {
                    if (e.second.highlighted != (pass == 1) || e.second.points.size() < 2) continue;
                    ShownGeometry s;
                    s.lon0 = e.second.points[0].lon;
                    s.lat0 = e.second.points[0].lat;
                    s.style = e.second.style;
                    s.highlighted = e.second.highlighted;
                    s.path = polyline_geometry(e.second.points, s.lon0, s.lat0);
                    shown_.push_back(s);
                }
        }
        if (g.route_version != route_version_) {
            release(route_);
            route_version_ = g.route_version;
            if (g.route.size() >= 2) {
                route_lon0_ = g.route[0].lon;
                route_lat0_ = g.route[0].lat;
                route_ = polyline_geometry(g.route, route_lon0_, route_lat0_);
            }
        }
    }
    more_ = false;
    int64_t budget = kTileNewPerFrame;
    fea_budget_ = kFeaNewPerFrame;
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0, 0, 0));
    for (const ViewState& v : views) draw_view(dc, v, sr, budget);
    if (dc->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) {
        release(flat_dc_);
        release(flat_);
        flat_size_ = {0, 0};
        for (auto& kv : poi_bitmaps_) release(kv.second);
        poi_bitmaps_.clear();
        for (auto& kv : file_bitmaps_) release(kv.second);
        file_bitmaps_.clear();
        release(target_);
    }
    release(dc);
}

// The flat map of a view into `t`: geo point -> pixel = view_of(...) * place.
FeaGeometryP Renderer::fea_geometry(int layer, int ix, int iy, int64_t& budget) {
    auto key = std::make_tuple(layer, ix, iy);
    auto it = fea_index_.find(key);
    if (it != fea_index_.end()) {
        fea_lru_.splice(fea_lru_.begin(), fea_lru_, it->second);
        return it->second->second;
    }
    if (budget <= 0) {
        more_ = true;
        return nullptr;
    }
    --budget;
    auto geo = std::make_shared<FeaGeometry>();
    std::vector<Feature> feats = g.fea->parcel(layer, ix, iy);
    for (const Feature& ft : feats)
        if (!ft.pts.empty()) {
            geo->lon0 = ft.pts[0].lon;
            geo->lat0 = ft.pts[0].lat;
            break;
        }
    const double kx = kMPerDeg * std::cos(geo->lat0 * kPi / 180), ky = kMPerDeg;
    std::map<std::tuple<int, int, int>, ID2D1GeometrySink*> sinks;
    for (const Feature& ft : feats) {
        // road-number labels (category 16, type 195): attr = [label type, rank, 0, country];
        // label type bits 2-4 the route class, bits 5-7 the importance group
        if (ft.category == kFeaLabel && ft.type == 195 && ft.attr.size() >= 4 && !ft.name.empty()) {
            geo->labels.push_back({ft.scale_flags, (ft.attr[0] >> 2) & 7, ft.attr[0] >> 5, ft.attr[3], ft.name, ft.pts});
            continue;
        }
        if (ft.category != kFeaPoly && ft.category != kFeaLine) continue;
        auto gk = std::make_tuple(static_cast<int>(ft.category), static_cast<int>(ft.type), static_cast<int>(ft.scale_flags));
        ID2D1GeometrySink*& sink = sinks[gk];
        if (!sink) {
            ID2D1PathGeometry* path = nullptr;
            factory_->CreatePathGeometry(&path);
            path->Open(&sink);
            sink->SetFillMode(D2D1_FILL_MODE_ALTERNATE);
            geo->groups.push_back({ft.category, ft.type, ft.scale_flags, path});
        }
        bool area = ft.category == kFeaPoly;
        for (const auto& part : ft.parts) {
            if (part.second - part.first < (area ? 3u : 2u)) continue;
            auto pt = [&](const Pt& p) {
                return D2D1::Point2F(static_cast<float>((p.lon - geo->lon0) * kx), static_cast<float>(-(p.lat - geo->lat0) * ky));
            };
            sink->BeginFigure(pt(ft.pts[part.first]), area ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
            for (size_t k = part.first + 1; k < part.second; ++k) sink->AddLine(pt(ft.pts[k]));
            sink->EndFigure(area ? D2D1_FIGURE_END_CLOSED : D2D1_FIGURE_END_OPEN);
        }
    }
    for (auto& kv : sinks) {
        kv.second->Close();
        release(kv.second);
    }
    fea_lru_.emplace_front(key, geo);
    fea_index_[key] = fea_lru_.begin();
    if (fea_lru_.size() > kGeometryCache) {
        fea_index_.erase(fea_lru_.back().first);
        fea_lru_.pop_back();
    }
    return geo;
}

// The background map (eeuz.fea): the layer listing this scale, features whose scale flag
// for it is set; areas, then lines.
void Renderer::draw_features(ID2D1DeviceContext* t, const Frame& f, const D2D1::Matrix3x2F& place, ID2D1SolidColorBrush* brush,
                             int64_t& budget) {
    int layer, bit;
    if (!g.fea || !g.fea->layer_for_scale(f.denominator, layer, bit)) return;
    int ix0, iy0, ix1, iy1;
    if (!g.fea->cells(layer, f.lon0, f.lat0, f.lon1, f.lat1, ix0, iy0, ix1, iy1)) return;
    if (static_cast<int64_t>(ix1 - ix0 + 1) * (iy1 - iy0 + 1) > kFeaMaxParcels) return;
    std::vector<FeaGeometryP> parcels;
    frame_parcels_.clear();
    frame_fea_bit_ = bit;
    for (int iy = iy0; iy <= iy1; ++iy)
        for (int ix = ix0; ix <= ix1; ++ix) {
            FeaGeometryP p = fea_geometry(layer, ix, iy, fea_budget_);
            if (p) parcels.push_back(p);
            if (p) frame_parcels_.push_back(p);
        }
    auto colour = [&](const FeaStyle& st) {
        auto it = g.colours.config.find(st.config);
        return it != g.colours.config.end() ? it->second : D2D1::ColorF(st.fallback);
    };
    for (const FeaStyle& st : kAreas) {
        brush->SetColor(colour(st));
        for (const FeaGeometryP& p : parcels)
            for (const auto& gr : p->groups)
                if (gr.category == kFeaPoly && gr.type == st.type && (gr.flags >> bit & 1)) {
                    t->SetTransform(f.view_of(p->lon0, p->lat0) * place);
                    t->FillGeometry(gr.path, brush);
                }
    }
    for (const FeaStyle& st : kLines) {
        brush->SetColor(colour(st));
        for (const FeaGeometryP& p : parcels)
            for (const auto& gr : p->groups)
                if (gr.category == kFeaLine && gr.type == st.type && (gr.flags >> bit & 1)) {
                    t->SetTransform(f.view_of(p->lon0, p->lat0) * place);
                    t->DrawGeometry(gr.path, brush, st.width, stroke_);
                }
    }
    t->SetTransform(D2D1::Matrix3x2F::Identity());
}

void Renderer::draw_map(ID2D1DeviceContext* t, const Frame& f, const D2D1::Matrix3x2F& place, int64_t& budget) {
    ID2D1SolidColorBrush* brush = nullptr;
    t->CreateSolidColorBrush(g.colours.line[0], &brush);
    draw_features(t, f, place, brush, budget);
    std::vector<GeometryP> tiles;
    for (int64_t id : g.net->tiles_in_box(f.layer, f.lon0, f.lon1, f.lat0, f.lat1)) {
        GeometryP geo = geometry(f.layer, id, budget);
        if (geo) tiles.push_back(geo);
    }
    frame_tiles_ = tiles;
    // widths (pixels) by design class: detailed layers wider
    static const float kWide[kDesignClasses + 1] = {9, 8, 7, 5, 3, 3};
    static const float kNarrow[kDesignClasses + 1] = {5, 4, 3, 2, 1.5f, 2};
    const float* width = f.layer <= 1 ? kWide : kNarrow;
    for (int pass = 0; pass < 2; ++pass)              // outlines, then the roads over them
        for (int c = kDesignClasses; c >= 0; --c) {    // minor roads first, motorways on top
            const float wpx = width[c] + (pass == 0 ? 2.0f : 0.0f);
            brush->SetColor(pass == 0 ? g.colours.outline[c] : g.colours.line[c]);
            for (const GeometryP& geo : tiles) {
                if (!geo->path[c]) continue;
                t->SetTransform(f.view_of(geo->lon0, geo->lat0) * place);
                t->DrawGeometry(geo->path[c], brush, wpx, stroke_);
            }
        }
    // the alternative routes in the colours of the HMI's choice buttons (by style = router mode:
    // fastest red, shortest blue, economic orange), the highlighted one wider
    static const D2D1_COLOR_F kStyle[3] = {D2D1::ColorF(0.85f, 0.10f, 0.10f), D2D1::ColorF(0.10f, 0.55f, 0.85f),
                                           D2D1::ColorF(0.95f, 0.55f, 0.05f)};
    for (const ShownGeometry& s : shown_) {
        if (!s.path) continue;
        t->SetTransform(f.view_of(s.lon0, s.lat0) * place);
        brush->SetColor(D2D1::ColorF(0, 0, 0, 0.6f));
        t->DrawGeometry(s.path, brush, s.highlighted ? 10.0f : 7.0f, stroke_);
        brush->SetColor(kStyle[std::max(0, std::min(2, s.style))]);
        t->DrawGeometry(s.path, brush, s.highlighted ? 7.0f : 4.5f, stroke_);
    }
    if (route_) {   // the guided route
        t->SetTransform(f.view_of(route_lon0_, route_lat0_) * place);
        brush->SetColor(g.colours.route_outline);
        t->DrawGeometry(route_, brush, 9.0f, stroke_);
        brush->SetColor(g.colours.route);
        t->DrawGeometry(route_, brush, 6.0f, stroke_);
    }
    t->SetTransform(D2D1::Matrix3x2F::Identity());
    release(brush);
}

// The unit's font for street names (font 2, "named road", in maplabel.cfg): its own
// VW Thesis TrueType file from the firmware, through DirectWrite.
void Renderer::init_text() {
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory5), reinterpret_cast<IUnknown**>(&dwrite_));
    if (!dwrite_) return;
    IDWriteFontCollection1* collection = nullptr;
    std::wstring family = L"Segoe UI";
    if (!g.font_file.empty()) {
        IDWriteFontSetBuilder1* builder = nullptr;
        IDWriteFontFile* file = nullptr;
        dwrite_->CreateFontSetBuilder(&builder);
        std::wstring wpath(g.font_file.begin(), g.font_file.end());
        if (builder && !g.number_font_file.empty()) {
            std::wstring w2(g.number_font_file.begin(), g.number_font_file.end());
            IDWriteFontFile* f2 = nullptr;
            if (SUCCEEDED(dwrite_->CreateFontFileReference(w2.c_str(), nullptr, &f2))) builder->AddFontFile(f2);
            release(f2);
        }
        if (builder && SUCCEEDED(dwrite_->CreateFontFileReference(wpath.c_str(), nullptr, &file)) && SUCCEEDED(builder->AddFontFile(file))) {
            IDWriteFontSet* set = nullptr;
            builder->CreateFontSet(&set);
            if (set) dwrite_->CreateFontCollectionFromFontSet(set, &collection);
            release(set);
        }
        release(file);
        release(builder);
        for (UINT32 fi = 0; collection && fi < collection->GetFontFamilyCount(); ++fi) {
            IDWriteFontFamily* fam = nullptr;
            IDWriteLocalizedStrings* names = nullptr;
            collection->GetFontFamily(fi, &fam);
            if (fam) fam->GetFamilyNames(&names);
            if (names) {
                UINT32 len = 0;
                names->GetStringLength(0, &len);
                family.assign(len, L'\0');
                std::vector<wchar_t> buf(len + 1);
                names->GetString(0, buf.data(), len + 1);
                family.assign(buf.data(), len);
            }
            release(names);
            release(fam);
            if (family.find(L"Semibold") == std::wstring::npos) break;   // the regular face
        }
    }
    HRESULT hr = dwrite_->CreateTextFormat(family.c_str(), collection, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                           DWRITE_FONT_STRETCH_NORMAL, kStreetFontPx, L"en-gb", &street_format_);
    // road numbers: the Semibold face (its own family in the set), else the same family bold
    std::wstring semibold = family + L" Semibold";
    BOOL exists = FALSE;
    UINT32 idx = 0;
    if (collection) collection->FindFamilyName(semibold.c_str(), &idx, &exists);
    dwrite_->CreateTextFormat(exists ? semibold.c_str() : family.c_str(), collection,
                              exists ? DWRITE_FONT_WEIGHT_NORMAL : DWRITE_FONT_WEIGHT_BOLD, DWRITE_FONT_STYLE_NORMAL,
                              DWRITE_FONT_STRETCH_NORMAL, kNumberFontPx, L"en-gb", &number_format_);
    if (g.log) {
        std::string fam(family.begin(), family.end());
        g.log("map: street names in \"" + fam + "\" from " + (g.font_file.empty() ? std::string("the system") : g.font_file) +
              (SUCCEEDED(hr) ? "" : " (text format failed)"));
    }
    release(collection);
}

// A POI category's icon (PNG from POI.DB3) as a bitmap of the window's target.
ID2D1Bitmap* Renderer::poi_bitmap(ID2D1DeviceContext* dc, int64_t partition) {
    auto it = poi_bitmaps_.find(partition);
    if (it != poi_bitmaps_.end()) return it->second;
    ID2D1Bitmap* bmp = nullptr;
    const PoiIcon* ic = g.poi->icon(partition);
    if (ic && wic_ && !ic->png.empty()) {
        IWICStream* stream = nullptr;
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* conv = nullptr;
        if (SUCCEEDED(wic_->CreateStream(&stream)) &&
            SUCCEEDED(stream->InitializeFromMemory(const_cast<BYTE*>(ic->png.data()), static_cast<DWORD>(ic->png.size()))) &&
            SUCCEEDED(wic_->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnLoad, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic_->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            dc->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
        release(conv);
        release(frame);
        release(dec);
        release(stream);
    }
    poi_bitmaps_[partition] = bmp;
    return bmp;
}

// The POIs of the categories shown on the map (ShowPOIReq), within their zoom limit, with
// their own icons, upright at their positions (the icon's hotspot on the point).
void Renderer::draw_pois(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0) {
    std::vector<int64_t> parts;
    {
        std::lock_guard<std::mutex> lock(g.m);
        parts = g.poi_partitions;
    }
    std::vector<State::DrawnPoi> shown;
    struct Publish {   // what this view shows, for taps (also when nothing)
        int32_t handle;
        std::vector<State::DrawnPoi>& list;
        ~Publish() {
            std::lock_guard<std::mutex> lock(g.m);
            g.drawn_pois[handle] = std::move(list);
        }
    } publish{f.handle, shown};
    if (!g.poi || !g.poi->ready() || parts.empty()) return;
    const double span_m = f.h * f.mpp;
    std::vector<int64_t> ids = g.poi->in_box(f.lon0, f.lon1, f.lat0, f.lat1, span_m, parts);
    // nearest the car first (the disc gives every partition the same MapPriority), so the
    // icons that make way are the far ones
    struct At { float d; int64_t i; D2D1_POINT_2F p; };
    std::vector<At> at;
    for (int64_t i : ids) {
        size_t s = static_cast<size_t>(i);
        D2D1_POINT_2F p;
        if (!f.project(f.flat(g.poi->lon()[s], g.poi->lat()[s]), p) || p.x < 0 || p.y < 0 || p.x > f.w || p.y > f.h) continue;
        float dx = p.x - static_cast<float>(f.ax), dy = p.y - static_cast<float>(f.ay);
        at.push_back({dx * dx + dy * dy, i, p});
    }
    std::sort(at.begin(), at.end(), [](const At& a, const At& b) { return a.d < b.d; });
    int drawn = 0;
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    std::vector<D2D1_RECT_F> placed;
    constexpr float kGap = 3;   // pixels kept clear between icons
    for (const At& a : at) {
        if (drawn >= kMaxPois) break;
        size_t s = static_cast<size_t>(a.i);
        D2D1_POINT_2F p = a.p;
        const PoiIcon* ic = g.poi->icon(g.poi->partition()[s]);
        ID2D1Bitmap* bmp = ic ? poi_bitmap(dc, g.poi->partition()[s]) : nullptr;
        if (!bmp) continue;
        D2D1_SIZE_F sz = bmp->GetSize();
        D2D1_RECT_F r = D2D1::RectF(x0 + p.x - ic->hotspot_x, y0 + p.y - ic->hotspot_y, x0 + p.x - ic->hotspot_x + sz.width,
                                    y0 + p.y - ic->hotspot_y + sz.height);
        bool clash = false;
        for (const D2D1_RECT_F& q : placed)
            clash = clash || !(r.right + kGap < q.left || q.right + kGap < r.left || r.bottom + kGap < q.top || q.bottom + kGap < r.top);
        if (clash) continue;
        placed.push_back(r);
        shown.push_back({D2D1::RectF(r.left - x0, r.top - y0, r.right - x0, r.bottom - y0), g.poi->partition()[s],
                         g.poi->lat()[s], g.poi->lon()[s]});
        dc->DrawBitmap(bmp, r);
        ++drawn;
    }
}

// A PNG of the firmware's map folder as a bitmap of the window's target (null if missing).
ID2D1Bitmap* Renderer::file_bitmap(ID2D1DeviceContext* dc, const std::string& name) {
    auto it = file_bitmaps_.find(name);
    if (it != file_bitmaps_.end()) return it->second;
    ID2D1Bitmap* bmp = nullptr;
    if (wic_ && !g.map_dir.empty()) {
        std::string path = g.map_dir + name;
        std::wstring wpath(path.begin(), path.end());
        IWICBitmapDecoder* dec = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICFormatConverter* conv = nullptr;
        if (SUCCEEDED(wic_->CreateDecoderFromFilename(wpath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic_->CreateFormatConverter(&conv)) &&
            SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
            dc->CreateBitmapFromWicBitmap(conv, nullptr, &bmp);
        release(conv);
        release(frame);
        release(dec);
        if (!bmp && g.log) g.log("map: no " + path);
    }
    file_bitmaps_[name] = bmp;
    return bmp;
}

// The traffic signs (the engine's TMC symbols): the icon ids of mappoiicons.prop TrafficInfo are
// the map folder's sign pictures in the order of their file names, each in red (_R, on the guided
// route) and grey (_G), over the triangle's shadow; centred on the message's location, upright.
void Renderer::draw_traffic(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0, bool perspective) {
    static const char* const kSigns[] = {"ACCIDENT", "BAD_ROAD", "BAD_VISIBLE", "CLOSED", "DANGEROUS_VEHICLE", "DANGER",
                                         "DEFAULT", "DEFECT", "DELAY", "GHOST", "OBSTRUCTION", "PARKING",
                                         "PARTLY_CLOSED", "QUEUEING", "RADIO", "ROADWORK", "SEVERE", "SLIPPERY",
                                         "SLOW", "SMOG", "STATIONARY", "VEHICLE", "WINDS"};
    constexpr int kSignCount = static_cast<int>(sizeof kSigns / sizeof kSigns[0]);
    constexpr double kOnRouteM = 40;   // a sign this near the guided route is on it
    struct Sign { MapLayer::TrafficSign s; bool on_route; };
    std::vector<Sign> signs;
    {
        std::lock_guard<std::mutex> lock(g.m);
        for (const auto& kv : g.traffic) {
            const MapLayer::TrafficSign& s = kv.second;
            const double kx = kMPerDeg * std::cos(s.lat * kPi / 180);
            bool on = false;
            for (size_t k = 1; k < g.route.size() && !on; ++k) {
                // the point's distance to the segment, in metres on a local plane
                double ax = (g.route[k - 1].lon - s.lon) * kx, ay = (g.route[k - 1].lat - s.lat) * kMPerDeg;
                double bx = (g.route[k].lon - s.lon) * kx, by = (g.route[k].lat - s.lat) * kMPerDeg;
                if (std::min(ax, bx) > kOnRouteM || std::max(ax, bx) < -kOnRouteM || std::min(ay, by) > kOnRouteM ||
                    std::max(ay, by) < -kOnRouteM)
                    continue;
                double dx = bx - ax, dy = by - ay, len2 = dx * dx + dy * dy;
                double t = len2 > 0 ? std::max(0.0, std::min(1.0, -(ax * dx + ay * dy) / len2)) : 0;
                on = std::hypot(ax + t * dx, ay + t * dy) <= kOnRouteM;
            }
            signs.push_back({s, on});
        }
    }
    if (signs.empty()) return;
    // the most important (lowest priority number) last, on top
    std::sort(signs.begin(), signs.end(), [](const Sign& a, const Sign& b) { return a.s.priority > b.s.priority; });
    ID2D1Bitmap* shadow = file_bitmap(dc, perspective ? "TMC_SHADOW_TYPE1_3D.png" : "TMC_SHADOW_TYPE1_2D.png");
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    for (const Sign& s : signs) {
        D2D1_POINT_2F p;
        if (!f.project(f.flat(s.s.lon, s.s.lat), p) || p.x < -40 || p.y < -40 || p.x > f.w + 40 || p.y > f.h + 40) continue;
        int k = s.s.icon >= 1 && s.s.icon <= kSignCount ? s.s.icon - 1 : 6;   // else DEFAULT
        ID2D1Bitmap* bmp = file_bitmap(dc, std::string(kSigns[k]) + (s.on_route ? "_R.png" : "_G.png"));
        if (!bmp) continue;
        D2D1_SIZE_F sz = bmp->GetSize();
        const float cx = x0 + p.x, cy = y0 + p.y;
        if (shadow) {   // the shadow falls to the lower right
            D2D1_SIZE_F ss = shadow->GetSize();
            dc->DrawBitmap(shadow, D2D1::RectF(cx - ss.width / 2 + 3, cy - ss.height / 2 + 3, cx + ss.width / 2 + 3, cy + ss.height / 2 + 3));
        }
        dc->DrawBitmap(bmp, D2D1::RectF(cx - sz.width / 2, cy - sz.height / 2, cx + sz.width / 2, cy + sz.height / 2));
    }
}

// The firmware's label palette (Labeling/Colors/Label_custom_NN, day values).
D2D1_COLOR_F label_colour(int index) {
    char key[64];
    snprintf(key, sizeof key, "/Labeling/Colors/Label_custom_%02d", index < 0 ? 0 : index);
    auto it = g.colours.config.find(key);
    return it != g.colours.config.end() ? it->second : D2D1::ColorF(index == 2 ? 0x000000 : 0xffffff);
}

// A road-number badge in a maplabel.cfg shape (US bitmap shields as a framed rectangle).
void Renderer::draw_shield(ID2D1DeviceContext* dc, const std::string& shape, D2D1_RECT_F r, D2D1_COLOR_F bg, D2D1_COLOR_F border, bool framed) {
    ID2D1SolidColorBrush* fill = nullptr;
    ID2D1SolidColorBrush* line = nullptr;
    dc->CreateSolidColorBrush(bg, &fill);
    dc->CreateSolidColorBrush(border, &line);
    const float cy = (r.top + r.bottom) / 2, h2 = (r.bottom - r.top) / 2;
    auto polygon = [&](std::initializer_list<D2D1_POINT_2F> pts) {
        ID2D1PathGeometry* g2 = nullptr;
        ID2D1GeometrySink* s2 = nullptr;
        factory_->CreatePathGeometry(&g2);
        g2->Open(&s2);
        auto it = pts.begin();
        s2->BeginFigure(*it, D2D1_FIGURE_BEGIN_FILLED);
        for (++it; it != pts.end(); ++it) s2->AddLine(*it);
        s2->EndFigure(D2D1_FIGURE_END_CLOSED);
        s2->Close();
        release(s2);
        dc->FillGeometry(g2, fill);
        if (framed) dc->DrawGeometry(g2, line, 1.5f);
        release(g2);
    };
    if (shape.compare(0, 12, "rect_hexagon") == 0) {
        float cut = h2 * 0.8f;
        polygon({D2D1::Point2F(r.left - cut / 2, cy), D2D1::Point2F(r.left + cut / 2, r.top), D2D1::Point2F(r.right - cut / 2, r.top),
                 D2D1::Point2F(r.right + cut / 2, cy), D2D1::Point2F(r.right - cut / 2, r.bottom), D2D1::Point2F(r.left + cut / 2, r.bottom)});
    } else if (shape == "rect_roundframe" || shape == "style_round_half" || shape == "shield") {
        float rad = shape == "style_round_half" ? h2 : 4.0f;
        D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(r, rad, rad);
        dc->FillRoundedRectangle(rr, fill);
        if (framed) dc->DrawRoundedRectangle(rr, line, shape == "shield" ? 2.5f : 1.5f);
    } else if (shape == "pentagon") {
        polygon({D2D1::Point2F(r.left, r.top), D2D1::Point2F(r.right, r.top), D2D1::Point2F(r.right, r.bottom - 4),
                 D2D1::Point2F((r.left + r.right) / 2, r.bottom + 3), D2D1::Point2F(r.left, r.bottom - 4)});
    } else if (shape == "rhombus") {
        float cx = (r.left + r.right) / 2;
        polygon({D2D1::Point2F(r.left - 4, cy), D2D1::Point2F(cx, r.top - 3), D2D1::Point2F(r.right + 4, cy), D2D1::Point2F(cx, r.bottom + 3)});
    } else {   // rect, rect_frame, bitmap
        dc->FillRectangle(r, fill);
        if (framed && shape != "rect") dc->DrawRectangle(r, line, 1.5f);
    }
    release(fill);
    release(line);
}

const std::string& Renderer::name_of(int64_t record) {
    auto it = names_.find(record);
    if (it != names_.end()) return it->second;
    if (names_.size() > 200000) names_.clear();
    return names_[record] = g.net->road_name(record);
}

// Street names at the detailed zoom steps (mp0): one label per name, on its longest stretch in
// view, major roads first; upright, not overlapping, black with a white halo.
void Renderer::draw_labels(ID2D1DeviceContext* dc, const Frame& f, float x0, float y0) {
    if (!street_format_) return;
    struct Cand { const std::string* name; int cls; double length; D2D1_POINT_2F at; };
    std::map<std::string, Cand> best;
    for (const GeometryP& geo : frame_tiles_)
        for (const NamedSegment& ns : (f.denominator <= kLabelMaxScale ? geo->named : std::vector<NamedSegment>())) {
            const std::string& name = name_of(ns.record);
            if (name.empty()) continue;
            D2D1_POINT_2F p;
            if (!f.project(f.flat(ns.lon, ns.lat), p)) continue;
            if (p.x < 0 || p.y < 0 || p.x > f.w || p.y > f.h) continue;
            auto it = best.find(name);
            if (it == best.end() || ns.cls < it->second.cls || (ns.cls == it->second.cls && ns.length > it->second.length))
                best[name] = {&name_of(ns.record), ns.cls, ns.length, p};
        }
    std::vector<Cand> cands;
    for (auto& kv : best) cands.push_back(kv.second);
    std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) {
        return a.cls != b.cls ? a.cls < b.cls : a.length > b.length;
    });
    ID2D1SolidColorBrush* ink = nullptr;
    ID2D1SolidColorBrush* halo = nullptr;
    dc->CreateSolidColorBrush(g.colours.street_text, &ink);
    dc->CreateSolidColorBrush(g.colours.halo, &halo);
    std::vector<D2D1_RECT_F> placed;
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    auto free_at = [&](const D2D1_RECT_F& r) {
        if (r.left < x0 || r.top < y0 || r.right > x0 + f.w || r.bottom > y0 + f.h) return false;
        for (const D2D1_RECT_F& q : placed)
            if (!(r.right + 2 < q.left || q.right + 2 < r.left || r.bottom + 2 < q.top || q.bottom + 2 < r.top)) return false;
        return true;
    };
    // road numbers: the country's style for the route class (maplabel.cfg), best route
    // class and importance first
    if (number_format_) {
        struct Shield { int cls, group; const LabelStyle* st; std::string text; D2D1_POINT_2F at; };
        std::vector<Shield> shields;
        for (const FeaGeometryP& p : frame_parcels_)
            for (const auto& lb : p->labels) {
                if (!(lb.flags >> frame_fea_bit_ & 1)) continue;
                std::string iso = lb.country >= 0 && static_cast<size_t>(lb.country) < g.iso3.size() ? g.iso3[static_cast<size_t>(lb.country)] : "";
                auto st = g.label_styles.find({iso, lb.route_class});
                if (st == g.label_styles.end()) {
                    if (g.label_styles.count({iso, 0}) || g.label_styles.count({iso, 1})) continue;   // the country shows none of this class
                    st = g.label_styles.find({"???", lb.route_class});
                }
                if (st == g.label_styles.end() || st->second.shape.empty()) continue;
                std::string text = lb.code;
                if (!st->second.pattern.empty()) {
                    try {
                        std::smatch m;
                        if (std::regex_search(lb.code, m, std::regex(st->second.pattern))) text = m.str(0);
                    } catch (...) {
                    }
                }
                for (const Pt& q : lb.pts) {
                    D2D1_POINT_2F sp;
                    if (!f.project(f.flat(q.lon, q.lat), sp) || sp.x < 10 || sp.y < 10 || sp.x > f.w - 10 || sp.y > f.h - 10) continue;
                    shields.push_back({lb.route_class, lb.group, &st->second, text, sp});
                }
            }
        // best route class and importance first; then nearest the car (the anchor)
        auto from_car = [&](const Shield& x) { return std::hypot(x.at.x - f.ax, x.at.y - f.ay); };
        std::stable_sort(shields.begin(), shields.end(), [&](const Shield& a, const Shield& b) {
            if (a.cls != b.cls) return a.cls < b.cls;
            if (a.group != b.group) return a.group > b.group;
            return from_car(a) < from_car(b);
        });
        int shown = 0;
        std::map<std::string, int> per_code;
        for (const Shield& sh : shields) {
            if (shown >= kMaxShields || per_code[sh.text] >= 2) continue;
            std::wstring text(sh.text.begin(), sh.text.end());
            IDWriteTextLayout* layout = nullptr;
            dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), number_format_, 200.0f, 30.0f, &layout);
            if (!layout) continue;
            DWRITE_TEXT_METRICS m;
            layout->GetMetrics(&m);
            const float half_h = 9, pad = 5;
            D2D1_RECT_F r = D2D1::RectF(x0 + sh.at.x - m.width / 2 - pad, y0 + sh.at.y - half_h, x0 + sh.at.x + m.width / 2 + pad, y0 + sh.at.y + half_h);
            if (free_at(r)) {
                placed.push_back(r);
                ++shown;
                ++per_code[sh.text];
                draw_shield(dc, sh.st->shape, r, label_colour(sh.st->bg), label_colour(sh.st->border), sh.st->border >= 0);
                ink->SetColor(label_colour(sh.st->fg));
                dc->DrawTextLayout(D2D1::Point2F(x0 + sh.at.x - m.width / 2, y0 + sh.at.y - m.height / 2), layout, ink);
            }
            release(layout);
        }
        ink->SetColor(g.colours.street_text);
    }
    for (const Cand& c : cands) {
        if (static_cast<int>(placed.size()) >= kMaxLabels) break;
        int n = MultiByteToWideChar(CP_UTF8, 0, c.name->c_str(), -1, nullptr, 0);
        std::wstring text(static_cast<size_t>(std::max(n - 1, 0)), L'\0');
        if (n > 1) MultiByteToWideChar(CP_UTF8, 0, c.name->c_str(), -1, &text[0], n);
        IDWriteTextLayout* layout = nullptr;
        dwrite_->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()), street_format_, 600.0f, 40.0f, &layout);
        if (!layout) continue;
        DWRITE_TEXT_METRICS m;
        layout->GetMetrics(&m);
        D2D1_RECT_F r = D2D1::RectF(x0 + c.at.x - m.width / 2 - 3, y0 + c.at.y - m.height / 2 - 1,
                                    x0 + c.at.x + m.width / 2 + 3, y0 + c.at.y + m.height / 2 + 1);
        bool clash = r.left < x0 || r.top < y0 || r.right > x0 + f.w || r.bottom > y0 + f.h;
        for (const D2D1_RECT_F& q : placed)
            clash = clash || !(r.right < q.left || q.right < r.left || r.bottom < q.top || q.bottom < r.top);
        if (!clash) {
            placed.push_back(r);
            D2D1_POINT_2F o = D2D1::Point2F(r.left + 3, r.top + 1);
            for (int dx = -1; dx <= 1; ++dx)
                for (int dy = -1; dy <= 1; ++dy)
                    if (dx || dy) dc->DrawTextLayout(D2D1::Point2F(o.x + dx, o.y + dy), layout, halo);
            dc->DrawTextLayout(o, layout, ink);
        }
        release(layout);
    }
    release(ink);
    release(halo);
}

void Renderer::draw_view(ID2D1DeviceContext* dc, const ViewState& v, RECT screen, int64_t& budget) {
    Frame f;
    const float x0 = static_cast<float>(v.left - screen.left), y0 = static_cast<float>(v.top - screen.top);
    const float w = static_cast<float>(v.right - v.left), h = static_cast<float>(v.bottom - v.top);
    const int step = std::max(0, std::min(kMapScaleCount - 1, v.scale));
    const MapScale& sc = map_scales()[step];
    f.mpp = sc.denominator * kScreenHeightM / 480.0;   // metres per pixel
    f.layer = sc.layer;
    f.denominator = sc.denominator;
    double heading;
    {
        std::lock_guard<std::mutex> lock(g.m);
        f.clat = g.car_lat;
        f.clon = g.car_lon;
        heading = g.car_heading;
    }
    if (!v.follow && v.has_center) {
        f.clat = v.center_lat;
        f.clon = v.center_lon;
    }
    // the anchor (in the view): where the centre point is drawn (the car symbol in vehicle follow)
    f.ax = v.follow && v.car_x >= 0 ? static_cast<float>(v.car_x) : w / 2;
    f.ay = v.follow && v.car_y >= 0 ? static_cast<float>(v.car_y) : h / 2;
    f.rot = v.north_up ? 0.0f : static_cast<float>(-heading);
    f.kx = kMPerDeg * std::cos(f.clat * kPi / 180);
    f.w = w;
    f.h = h;
    f.handle = v.handle;

    dc->PushAxisAlignedClip(D2D1::RectF(x0, y0, x0 + w, y0 + h), D2D1_ANTIALIAS_MODE_ALIASED);
    ID2D1SolidColorBrush* brush = nullptr;
    dc->CreateSolidColorBrush(g.colours.background, &brush);
    dc->FillRectangle(D2D1::RectF(x0, y0, x0 + w, y0 + h), brush);

    if (!v.perspective) {
        const double reach = std::hypot(w, h) * f.mpp;   // the view's diagonal around the centre: any rotation
        f.set_box(reach);
        draw_map(dc, f, D2D1::Matrix3x2F::Translation(x0, y0), budget);
    } else {
        // 2.5D: the map plane tilted back by kTilt about the horizontal line through the
        // anchor, seen by a perspective camera at distance D (vertical field of view
        // kFovY); the plane through the anchor keeps the flat view's scale. The flat map
        // is drawn into a bitmap covering what the camera sees, which is then drawn
        // through the projection.
        const double t = kTilt * kPi / 180, sn = std::sin(t), cs = std::cos(t);
        const double D = (h / 2.0) / std::tan(kFovY / 2 * kPi / 180);
        f.tilted = true;
        f.w = w;
        f.h = h;
        f.D = D;
        f.sn = sn;
        f.cs = cs;
        // the far edge: the top of the view, or far ahead if the horizon shows
        double den = cs * D + (0 - h / 2.0) * sn;
        double far_y = den > 1e-6 ? f.ay + D * (0 - f.ay) / den : f.ay - kFarViews * h;
        far_y = std::max(far_y, static_cast<double>(f.ay) - kFarViews * h);
        double k_far = D / (D - (far_y - f.ay) * sn);
        double half_far = (w / 2.0) / k_far + std::fabs(f.ax - w / 2.0);
        double bx0 = std::min(0.0, w / 2.0 - half_far), bx1 = std::max(static_cast<double>(w), w / 2.0 + half_far);
        double by0 = far_y, by1 = h;
        // bitmap pixels per flat pixel: big extents drawn coarser (the far part is small on screen)
        double scale = std::min(1.0, std::min(4096.0 / (bx1 - bx0), 4096.0 / (by1 - by0)));
        UINT32 bw = static_cast<UINT32>(std::ceil((bx1 - bx0) * scale)), bh = static_cast<UINT32>(std::ceil((by1 - by0) * scale));
        if (!flat_ || flat_size_.width < bw || flat_size_.height < bh) {
            release(flat_dc_);
            release(flat_);
            flat_size_ = D2D1::SizeU(std::max(bw, flat_size_.width), std::max(bh, flat_size_.height));
            dc->CreateCompatibleRenderTarget(nullptr, &flat_size_, nullptr, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &flat_);
            if (flat_) flat_->QueryInterface(__uuidof(ID2D1DeviceContext), reinterpret_cast<void**>(&flat_dc_));
        }
        if (flat_dc_) {
            const double reach = std::hypot(bx1 - bx0, by1 - by0) * f.mpp;
            f.set_box(reach);
            flat_dc_->BeginDraw();
            flat_dc_->Clear(g.colours.background);
            draw_map(flat_dc_, f,
                     D2D1::Matrix3x2F::Translation(static_cast<float>(-bx0), static_cast<float>(-by0)) *
                         D2D1::Matrix3x2F::Scale(static_cast<float>(scale), static_cast<float>(scale)),
                     budget);
            flat_dc_->EndDraw();
            ID2D1Bitmap* bitmap = nullptr;
            flat_->GetBitmap(&bitmap);
            // flat (x, y) -> screen: a homography, as a 4x4 on row vectors (x, y, 0, 1)
            const double fx = f.ax, fy = f.ay, q = sn / D;
            D2D1_MATRIX_4X4_F m = D2D1::Matrix4x4F(
                1.0f, 0.0f, 0.0f, 0.0f,
                static_cast<float>(-(w / 2.0) * q), static_cast<float>(cs - (h / 2.0) * q), 0.0f, static_cast<float>(-q),
                0.0f, 0.0f, 1.0f, 0.0f,
                static_cast<float>((w / 2.0) * fy * q), static_cast<float>(fy * (1 - cs) + (h / 2.0) * fy * q), 0.0f,
                static_cast<float>(1 + fy * q));
            dc->SetTransform(D2D1::Matrix3x2F::Translation(x0, y0));
            dc->DrawBitmap(bitmap, D2D1::RectF(static_cast<float>(bx0), static_cast<float>(by0), static_cast<float>(bx1), static_cast<float>(by1)),
                           1.0f, D2D1_INTERPOLATION_MODE_LINEAR, D2D1::RectF(0, 0, static_cast<float>(bw), static_cast<float>(bh)), &m);
            dc->SetTransform(D2D1::Matrix3x2F::Identity());
            release(bitmap);
        }
    }

    draw_pois(dc, f, x0, y0);
    draw_labels(dc, f, x0, y0);
    draw_traffic(dc, f, x0, y0, v.perspective);

    // the car: an arrow along its heading, at the anchor (flattened on the tilted plane)
    const float squash = v.perspective ? static_cast<float>(std::cos(kTilt * kPi / 180) * 0.5 + 0.5) : 1.0f;
    dc->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(heading) + f.rot) * D2D1::Matrix3x2F::Scale(1.0f, squash) *
                     D2D1::Matrix3x2F::Translation(x0 + f.ax, y0 + f.ay));
    ID2D1PathGeometry* arrow = nullptr;
    ID2D1GeometrySink* s = nullptr;
    factory_->CreatePathGeometry(&arrow);
    arrow->Open(&s);
    s->BeginFigure(D2D1::Point2F(0, -16), D2D1_FIGURE_BEGIN_FILLED);
    s->AddLine(D2D1::Point2F(11, 12));
    s->AddLine(D2D1::Point2F(0, 6));
    s->AddLine(D2D1::Point2F(-11, 12));
    s->EndFigure(D2D1_FIGURE_END_CLOSED);
    s->Close();
    release(s);
    brush->SetColor(g.colours.car);
    dc->FillGeometry(arrow, brush);
    brush->SetColor(g.colours.car_outline);
    dc->DrawGeometry(arrow, brush, 2.0f);
    release(arrow);
    release(brush);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->PopAxisAlignedClip();
}

}  // namespace

void MapLayer::start(RoadNet* net, const FeaFile* fea, const std::string& map_config, std::function<void(const std::string&)> log) {
    g.net = net;
    g.log = log;
    g.fea = fea;
    if (!map_config.empty()) {
        read_colours(map_config, g.day);
        g.night = g.day;
        size_t dir_end = map_config.find_last_of("\\/");
        g.map_dir = map_config.substr(0, dir_end + 1);
        read_colours(g.map_dir + "mapconfig_night.xml", g.night);
        g.colours = g.day;
        // the firmware's fonts: .../tffs0/data/map/mapconfig_day.xml -> .../tffs0/lib/sys/fonts/
        size_t k = map_config.find("tffs0");
        if (k != std::string::npos) {
            std::string font = map_config.substr(0, k) + "tffs0\\lib\\sys\\fonts\\VWThesisSansCaps.ttf";
            if (GetFileAttributesA(font.c_str()) != INVALID_FILE_ATTRIBUTES) g.font_file = font;
            std::string semi = map_config.substr(0, k) + "tffs0\\lib\\sys\\fonts\\VWThesisSansSemiboldCaps.ttf";
            if (GetFileAttributesA(semi.c_str()) != INVALID_FILE_ATTRIBUTES) g.number_font_file = semi;
        }
        // the label styles beside it
        size_t slash = map_config.find_last_of("\\/");
        if (slash != std::string::npos) {
            g.label_styles = read_label_styles(map_config.substr(0, slash + 1) + "maplabel.cfg");
            if (g.log) g.log("map: " + std::to_string(g.label_styles.size()) + " road-number label styles (maplabel.cfg)");
        }
    }
    std::thread([] { Renderer().run(); }).detach();
}

void MapLayer::map_lock(std::shared_mutex* m) {
    std::lock_guard<std::mutex> lock(g.m);
    g.map_rw = m;
}

void MapLayer::map_changed(const FeaFile* fea) {
    std::lock_guard<std::mutex> lock(g.m);
    g.fea = fea;
    g.poi = nullptr;
    ++g.map_generation;
    g.dirty = true;
}

void MapLayer::pois(const PoiData* data) {
    std::lock_guard<std::mutex> lock(g.m);
    g.poi = data;
    g.dirty = true;
}

void MapLayer::poi_partitions(std::vector<int64_t> partitions) {
    std::sort(partitions.begin(), partitions.end());
    std::lock_guard<std::mutex> lock(g.m);
    g.poi_partitions = std::move(partitions);
    g.dirty = true;
}

void MapLayer::countries(std::vector<std::string> iso3_by_index) {
    std::lock_guard<std::mutex> lock(g.m);
    g.iso3 = std::move(iso3_by_index);
}

void MapLayer::view(int32_t handle, const std::function<void(ViewState&)>& change) {
    std::lock_guard<std::mutex> lock(g.m);
    ViewState& v = g.views[handle];
    v.handle = handle;
    change(v);
    g.dirty = true;
}

bool MapLayer::view_state(int32_t handle, ViewState& out) {
    std::lock_guard<std::mutex> lock(g.m);
    auto it = g.views.find(handle);
    if (it == g.views.end()) return false;
    out = it->second;
    return true;
}

std::vector<MapLayer::Picked> MapLayer::pick(int32_t handle, int x, int y, int radius) {
    std::vector<std::pair<float, Picked>> hits;
    {
        std::lock_guard<std::mutex> lock(g.m);
        auto it = g.drawn_pois.find(handle);
        if (it == g.drawn_pois.end()) return {};
        for (const State::DrawnPoi& p : it->second) {
            // distance from the tap to the icon (0 inside it)
            float dx = std::max({p.r.left - x, 0.0f, x - p.r.right}), dy = std::max({p.r.top - y, 0.0f, y - p.r.bottom});
            float d = std::sqrt(dx * dx + dy * dy);
            if (d <= radius) hits.push_back({d, Picked{p.partition, p.lat, p.lon}});
        }
    }
    std::sort(hits.begin(), hits.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<Picked> out;
    for (auto& h : hits) out.push_back(h.second);
    return out;
}

bool MapLayer::theme(const std::string& name) {
    if (name != "DayColorTheme" && name != "NightColorTheme") return false;
    std::lock_guard<std::mutex> lock(g.m);
    g.colours = name == "NightColorTheme" ? g.night : g.day;
    g.dirty = true;
    if (g.log) g.log("map: theme " + name);
    return true;
}

void MapLayer::car(double lat, double lon, double heading) {
    std::lock_guard<std::mutex> lock(g.m);
    g.car_lat = lat;
    g.car_lon = lon;
    g.car_heading = heading;
    g.dirty = true;
}

void MapLayer::show_route(int32_t id, std::vector<Pt> points, int style, bool highlighted) {
    std::lock_guard<std::mutex> lock(g.m);
    if (points.empty()) g.shown.erase(id);
    else g.shown[id] = State::Shown{std::move(points), style, highlighted};
    ++g.shown_version;
    g.dirty = true;
}

double metres_per_pixel(int step) {
    step = std::max(0, std::min(kMapScaleCount - 1, step));
    return map_scales()[step].denominator * kScreenHeightM / 480.0;
}

void MapLayer::traffic(const std::vector<TrafficSign>& signs) {
    std::lock_guard<std::mutex> lock(g.m);
    for (const TrafficSign& s : signs) g.traffic[s.id] = s;
    g.dirty = true;
}

void MapLayer::remove_traffic(const std::vector<int32_t>& ids) {
    std::lock_guard<std::mutex> lock(g.m);
    for (int32_t id : ids) g.traffic.erase(id);
    g.dirty = true;
}

void MapLayer::route(std::vector<Pt> points) {
    std::lock_guard<std::mutex> lock(g.m);
    g.route = std::move(points);
    ++g.route_version;
    g.dirty = true;
}

}  // namespace nav
