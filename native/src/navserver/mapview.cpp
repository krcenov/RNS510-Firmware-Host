#include "mapview.h"

#define NOMINMAX
#include <windows.h>
#include <d2d1_1.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <thread>

namespace nav {

// 1:n, label, road layer (0 = mp0 ... 4 = mg4); index 0 most detailed
const MapScale kMapScales[] = {
    {5000, "50m", 0},       {10000, "100m", 0},     {20000, "200m", 0},     {50000, "500m", 1},
    {100000, "1km", 1},     {200000, "2km", 2},     {500000, "5km", 3},     {1000000, "10km", 3},
    {2000000, "20km", 4},   {5000000, "50km", 4},   {10000000, "100km", 4}, {20000000, "200km", 4},
    {50000000, "500km", 4},
};
const int kMapScaleCount = static_cast<int>(sizeof kMapScales / sizeof kMapScales[0]);

MapLayer g_map;

namespace {

constexpr double kScreenHeightM = 0.0849;   // the unit's 6.5" 5:3 screen: 480 pixels
constexpr double kMPerDeg = 111320.0, kPi = 3.14159265358979323846;
constexpr COLORREF kColourKey = RGB(255, 0, 255);
constexpr int kDesignClasses = 5;          // the firmware's road design classes 0-4
constexpr int kFerry = kDesignClasses;     // and ferries
constexpr int kTileNewPerFrame = 48;       // tiles decoded per frame (a wide view fills in over frames)
constexpr size_t kGeometryCache = 3000;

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
    D2D1_COLOR_F background = D2D1::ColorF(0xd8e0d0);
    D2D1_COLOR_F line[kDesignClasses + 1], outline[kDesignClasses + 1];
    D2D1_COLOR_F route = D2D1::ColorF(0x1c8bfe), route_outline = D2D1::ColorF(0x204098);
    D2D1_COLOR_F car = D2D1::ColorF(0xe03020), car_outline = D2D1::ColorF(0xffffff);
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
    c.outline[kFerry] = c.line[kFerry];
}

// A tile's roads as Direct2D geometry, one path per design class, in metres from the
// tile's origin (east, south).
struct TileGeometry {
    double lon0 = 0, lat0 = 0;
    ID2D1PathGeometry* path[kDesignClasses + 1] = {};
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
    bool dirty = true;
    RoadNet* net = nullptr;
    Colours colours;
};
State g;

class Renderer {
public:
    void run();

private:
    bool find_screen();
    void place();
    void render();
    void draw_view(ID2D1DeviceContext* dc, const ViewState& v, RECT screen, int64_t& budget);
    GeometryP geometry(int layer, int64_t id, int64_t& budget);
    ID2D1PathGeometry* polyline_geometry(const std::vector<Pt>& pts, double lon0, double lat0);

    HWND wnd_ = nullptr, screen_ = nullptr;
    ID2D1Factory1* factory_ = nullptr;
    ID2D1HwndRenderTarget* target_ = nullptr;
    ID2D1StrokeStyle1* stroke_ = nullptr;
    std::map<std::pair<int, int64_t>, std::list<std::pair<std::pair<int, int64_t>, GeometryP>>::iterator> index_;
    std::list<std::pair<std::pair<int, int64_t>, GeometryP>> lru_;
    ID2D1PathGeometry* route_ = nullptr;
    uint64_t route_version_ = ~0ull;
    double route_lon0_ = 0, route_lat0_ = 0;
    bool more_ = false;   // tiles left to load: draw again soon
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
    dc->BeginDraw();
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    dc->Clear(D2D1::ColorF(0, 0, 0));
    for (const ViewState& v : views) draw_view(dc, v, sr, budget);
    if (dc->EndDraw() == static_cast<HRESULT>(D2DERR_RECREATE_TARGET)) release(target_);
    release(dc);
}

void Renderer::draw_view(ID2D1DeviceContext* dc, const ViewState& v, RECT screen, int64_t& budget) {
    const float x0 = static_cast<float>(v.left - screen.left), y0 = static_cast<float>(v.top - screen.top);
    const float w = static_cast<float>(v.right - v.left), h = static_cast<float>(v.bottom - v.top);
    const int step = std::max(0, std::min(kMapScaleCount - 1, v.scale));
    const double mpp = kMapScales[step].denominator * kScreenHeightM / 480.0;   // metres per pixel
    double clat, clon, heading;
    {
        std::lock_guard<std::mutex> lock(g.m);
        clat = g.car_lat;
        clon = g.car_lon;
        heading = g.car_heading;
    }
    if (!v.follow && v.has_center) {
        clat = v.center_lat;
        clon = v.center_lon;
    }
    // the anchor: where the centre point is drawn (the car symbol in vehicle follow)
    const float ax = x0 + (v.follow && v.car_x >= 0 ? static_cast<float>(v.car_x) : w / 2);
    const float ay = y0 + (v.follow && v.car_y >= 0 ? static_cast<float>(v.car_y) : h / 2);
    const float rot = v.north_up ? 0.0f : static_cast<float>(-heading);
    const double kx = kMPerDeg * std::cos(clat * kPi / 180), ky = kMPerDeg;
    auto view_of = [&](double lon0, double lat0) {   // metres from (lon0, lat0) -> view pixels
        float dx = static_cast<float>((lon0 - clon) * kx), dy = static_cast<float>(-(lat0 - clat) * ky);
        return D2D1::Matrix3x2F::Translation(dx, dy) * D2D1::Matrix3x2F::Scale(static_cast<float>(1 / mpp), static_cast<float>(1 / mpp)) *
               D2D1::Matrix3x2F::Rotation(rot) * D2D1::Matrix3x2F::Translation(ax, ay);
    };
    dc->PushAxisAlignedClip(D2D1::RectF(x0, y0, x0 + w, y0 + h), D2D1_ANTIALIAS_MODE_ALIASED);
    dc->SetTransform(D2D1::Matrix3x2F::Identity());
    ID2D1SolidColorBrush* brush = nullptr;
    dc->CreateSolidColorBrush(g.colours.background, &brush);
    dc->FillRectangle(D2D1::RectF(x0, y0, x0 + w, y0 + h), brush);

    // the tiles around the view (its diagonal in every direction: any rotation)
    const int layer = kMapScales[step].layer;
    const double reach = std::hypot(w, h) * mpp;
    const double dlat = reach / ky, dlon = reach / kx;
    std::vector<GeometryP> tiles;
    for (int64_t id : g.net->tiles_in_box(layer, clon - dlon, clon + dlon, clat - dlat, clat + dlat)) {
        GeometryP geo = geometry(layer, id, budget);
        if (geo) tiles.push_back(geo);
    }
    // widths (pixels) by design class: detailed layers wider
    static const float kWide[kDesignClasses + 1] = {9, 8, 7, 5, 3, 3};
    static const float kNarrow[kDesignClasses + 1] = {5, 4, 3, 2, 1.5f, 2};
    const float* width = layer <= 1 ? kWide : kNarrow;
    for (int pass = 0; pass < 2; ++pass)              // outlines, then the roads over them
        for (int c = kDesignClasses; c >= 0; --c) {    // minor roads first, motorways on top
            const float wpx = width[c] + (pass == 0 ? 2.0f : 0.0f);
            brush->SetColor(pass == 0 ? g.colours.outline[c] : g.colours.line[c]);
            for (const GeometryP& geo : tiles) {
                if (!geo->path[c]) continue;
                dc->SetTransform(view_of(geo->lon0, geo->lat0));
                dc->DrawGeometry(geo->path[c], brush, wpx, stroke_);
            }
        }
    // the guided route
    if (route_) {
        dc->SetTransform(view_of(route_lon0_, route_lat0_));
        brush->SetColor(g.colours.route_outline);
        dc->DrawGeometry(route_, brush, 9.0f, stroke_);
        brush->SetColor(g.colours.route);
        dc->DrawGeometry(route_, brush, 6.0f, stroke_);
    }
    // the car: an arrow along its heading
    dc->SetTransform(D2D1::Matrix3x2F::Rotation(static_cast<float>(heading) + rot) * D2D1::Matrix3x2F::Translation(ax, ay));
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

void MapLayer::start(RoadNet* net, const std::string& map_config) {
    g.net = net;
    if (!map_config.empty()) read_colours(map_config, g.colours);
    std::thread([] { Renderer().run(); }).detach();
}

void MapLayer::view(int32_t handle, const std::function<void(ViewState&)>& change) {
    std::lock_guard<std::mutex> lock(g.m);
    change(g.views[handle]);
    g.dirty = true;
}

bool MapLayer::view_state(int32_t handle, ViewState& out) {
    std::lock_guard<std::mutex> lock(g.m);
    auto it = g.views.find(handle);
    if (it == g.views.end()) return false;
    out = it->second;
    return true;
}

void MapLayer::car(double lat, double lon, double heading) {
    std::lock_guard<std::mutex> lock(g.m);
    g.car_lat = lat;
    g.car_lon = lon;
    g.car_heading = heading;
    g.dirty = true;
}

void MapLayer::route(std::vector<Pt> points) {
    std::lock_guard<std::mutex> lock(g.m);
    g.route = std::move(points);
    ++g.route_version;
    g.dirty = true;
}

}  // namespace nav
