// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
// rns510host.exe -- boots the unit's firmware from a firmware update disc and a map disc.
//
//   rns510host [--firmware <disc>] [--maps <disc> | --maps -] [--mixer <older firmware disc>]
//              [--sandbox <folder>] [--log <file>] [--choose] [--no-dialogs] [--java <java.exe>]
//   rns510host --check-disc [<map disc>] [--firmware <disc>] [--no-dialogs]
//
// --check-disc makes the unit's checks of a map disc (navserver/disccheck.cpp) and shows
// whether the unit would use it, without starting the firmware (with --no-dialogs: printed,
// exit code 0 when it would).
//
// A disc is its image (.iso / .nrg), its extracted folder or, for firmware, the HMI image
// itself (A_HDD.FRG). Without arguments the last discs are used (launcher.ini), or asked for
// with file dialogs (--choose asks again).
//
// The program carries the rest (a Java runtime, the fwstub agent, navserver, the native core
// and the host's sandbox files) appended to the exe, and unpacks it once per version to
// %LOCALAPPDATA%\RNS510FirmwareHost\app (always that folder, so Windows' firewall remembers
// its programs). Each firmware gets its own sandbox -- the unit's
// flash, written from the disc's HMI image once and then kept, as the firmware writes its
// settings there -- %LOCALAPPDATA%\RNS510FirmwareHost\firmware\<id>. The mixer and scheduler
// files of the multimedia layer, which firmware after 2680 doesn't carry, come from an older
// firmware's HMI image when one is given.
//
// Then: a free drive letter for the sandbox (the firmware sees it as the unit's root),
// fwstub.Setup writes the protocol table and the AHA control list from the firmware's jars,
// navserver starts on the map disc, then the firmware's Java application. When the firmware
// exits, navserver is stopped and the drive letter removed.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "launcher/frg.h"
#include "navserver/disc.h"
#include "navserver/disccheck.h"
#include "zlib.h"

namespace {

const wchar_t* kTitle = L"RNS510 Firmware Host";
const char kMagic[8] = {'R', 'N', 'S', '5', '1', '0', 'P', 'K'};
const char* kMixerFiles[] = {"vdo.mmx.mix.xml", "vdo.mmx.mix.rear.xml", "vdo.mmx.mixVideo.xml",
                             "vdo.mmx.mixVideoRear.xml", "vdo.mmx.sclEnt.xml", "vdo.mmx.sclVideo.xml"};
const char* kClassPath[] = {"tffs0\\lib\\RIO\\vdo.rio.impl.fwk.jar", "tffs0\\lib\\vm\\lib\\wrscomm.jar",
                            "tffs0\\lib\\vm\\lib\\util.jar",        "tffs0\\lib\\vm\\lib\\ic.jar",
                            "tffs0\\lib\\vm\\lib\\awt.jar",         "tffs0\\lib\\vm\\lib\\i18n.jar",
                            "tffs0\\lib\\vm\\lib\\core.jar",        "tffs0\\lib\\THIRDPARTY\\pjaddon.jar"};

bool g_dialogs = true;
HANDLE g_log = INVALID_HANDLE_VALUE;
std::wstring g_sandbox, g_drive;   // for clean_up(): the sandbox, and the drive mapped here

// The run's traces: its pid files, and the drive letter if mapped here (children end with the job).
void clean_up() {
    if (!g_sandbox.empty())
        for (const wchar_t* f : {L"\\launcher.pid", L"\\navserver.pid", L"\\mediaserver.pid", L"\\phoneserver.pid", L"\\jvm.pid"})
            DeleteFileW((g_sandbox + f).c_str());
    if (!g_drive.empty())
        DefineDosDeviceW(DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE, g_drive.c_str(), g_sandbox.c_str());
    g_drive.clear();
}

std::wstring wide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

std::string utf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

// A line to stdout (when the launcher's caller collects it) and to launcher.log.
void say(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf - 2, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    n = std::min(n, static_cast<int>(sizeof buf - 2));
    buf[n++] = '\n';
    DWORD w;
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (out && out != INVALID_HANDLE_VALUE) WriteFile(out, buf, n, &w, nullptr);
    if (g_log != INVALID_HANDLE_VALUE) WriteFile(g_log, buf, n, &w, nullptr);
}

// A small window with the current step, while the program's files, the unit's flash and the
// engine are prepared (first start: some seconds); closed when the firmware's window shows.
class Progress {
public:
    void show() {
        if (!g_dialogs || thread_) return;
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        thread_ = CreateThread(nullptr, 0, &Progress::run, this, 0, nullptr);
        WaitForSingleObject(ready_, 5000);
    }
    void step(const wchar_t* text) {
        if (label_) SendMessageW(label_, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text));
    }
    void close() {
        if (window_) PostMessageW(window_, WM_CLOSE, 0, 0);
        if (thread_) WaitForSingleObject(thread_, 2000);
        window_ = label_ = nullptr;
    }

private:
    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(h, m, w, l);
    }
    static DWORD WINAPI run(void* self) {
        Progress* p = static_cast<Progress*>(self);
        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = L"RNS510HostProgress";
        RegisterClassW(&wc);
        const int w = 460, h = 120;
        p->window_ = CreateWindowExW(0, wc.lpszClassName, kTitle, WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                                     (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h,
                                     nullptr, nullptr, wc.hInstance, nullptr);
        p->label_ = CreateWindowExW(0, L"STATIC", L"Starting...", WS_CHILD | WS_VISIBLE | SS_LEFT, 20, 25, w - 40, 40,
                                    p->window_, nullptr, wc.hInstance, nullptr);
        SendMessageW(p->label_, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), TRUE);
        SetEvent(p->ready_);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        return 0;
    }
    HANDLE thread_ = nullptr, ready_ = nullptr;
    HWND window_ = nullptr, label_ = nullptr;
};
Progress g_progress;

// A report window: a heading, the report in a read-only text box, and OK / Copy (Copy puts the
// text on the clipboard and leaves the window open). On top of the other windows; with `wait`
// it returns when closed, else it runs on its own thread while the start goes on.
class ReportWindow {
public:
    static void show(const std::wstring& heading, const std::wstring& body, bool wait) {
        if (!g_dialogs) return;
        auto* r = new ReportWindow{heading, body};
        HANDLE t = CreateThread(nullptr, 0, &ReportWindow::run, r, 0, nullptr);
        if (wait) WaitForSingleObject(t, INFINITE);
        CloseHandle(t);
    }

private:
    ReportWindow(std::wstring h, std::wstring b) : heading_(std::move(h)), body_(std::move(b)) {}
    enum { kOk = IDOK, kCopy = 101 };   // not IDCANCEL (2): Esc closes
    static std::wstring crlf(const std::wstring& s) {
        std::wstring o;
        for (wchar_t c : s) {
            if (c == L'\n') o += L'\r';
            o += c;
        }
        return o;
    }
    void copy() {
        if (!OpenClipboard(window_)) return;
        EmptyClipboard();
        std::wstring t = crlf(heading_ + L"\n\n" + body_);
        HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, (t.size() + 1) * sizeof(wchar_t));
        if (g) {
            memcpy(GlobalLock(g), t.c_str(), (t.size() + 1) * sizeof(wchar_t));
            GlobalUnlock(g);
            if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
        }
        CloseClipboard();
        SetWindowTextW(copy_, L"Copied");
    }
    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto* r = reinterpret_cast<ReportWindow*>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_COMMAND && r) {
            if (LOWORD(w) == kOk || LOWORD(w) == IDCANCEL) DestroyWindow(h);
            else if (LOWORD(w) == kCopy) r->copy();
            return 0;
        }
        if (m == WM_CLOSE) { DestroyWindow(h); return 0; }
        if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
        return DefWindowProcW(h, m, w, l);
    }
    static DWORD WINAPI run(void* self) {
        auto* r = static_cast<ReportWindow*>(self);
        WNDCLASSW wc{};
        wc.lpfnWndProc = proc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hIcon = LoadIcon(nullptr, IDI_WARNING);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
        wc.lpszClassName = L"RNS510HostReport";
        RegisterClassW(&wc);
        const int w = 640, h = 420;
        HWND win = CreateWindowExW(WS_EX_TOPMOST | WS_EX_DLGMODALFRAME, wc.lpszClassName, kTitle, WS_CAPTION | WS_SYSMENU,
                                   (GetSystemMetrics(SM_CXSCREEN) - w) / 2, (GetSystemMetrics(SM_CYSCREEN) - h) / 2, w, h,
                                   nullptr, nullptr, wc.hInstance, nullptr);
        r->window_ = win;
        SetWindowLongPtrW(win, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(r));
        RECT rc;
        GetClientRect(win, &rc);
        HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        HFONT mono = CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, FIXED_PITCH, L"Consolas");
        HWND head = CreateWindowExW(0, L"STATIC", r->heading_.c_str(), WS_CHILD | WS_VISIBLE | SS_LEFT, 12, 10, rc.right - 24, 36, win,
                                    nullptr, wc.hInstance, nullptr);
        HWND edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", crlf(r->body_).c_str(),
                                    WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                                    12, 50, rc.right - 24, rc.bottom - 100, win, nullptr, wc.hInstance, nullptr);
        r->copy_ = CreateWindowExW(0, L"BUTTON", L"Copy", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, rc.right - 212, rc.bottom - 40, 95, 28,
                                   win, reinterpret_cast<HMENU>(kCopy), wc.hInstance, nullptr);
        HWND ok = CreateWindowExW(0, L"BUTTON", L"OK", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, rc.right - 107, rc.bottom - 40, 95, 28,
                                  win, reinterpret_cast<HMENU>(kOk), wc.hInstance, nullptr);
        for (HWND c : {head, r->copy_, ok}) SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(font), TRUE);
        SendMessageW(edit, WM_SETFONT, reinterpret_cast<WPARAM>(mono ? mono : font), TRUE);
        ShowWindow(win, SW_SHOW);
        SetForegroundWindow(win);
        SetFocus(ok);
        MSG msg;
        while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
            if (IsDialogMessageW(win, &msg)) continue;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (mono) DeleteObject(mono);
        delete r;
        return 0;
    }
    std::wstring heading_, body_;
    HWND window_ = nullptr, copy_ = nullptr;
};

// Whether a process shows a window yet.
bool has_window(DWORD pid) {
    struct Find { DWORD pid; bool found; } f{pid, false};
    EnumWindows([](HWND h, LPARAM l) -> BOOL {
        Find* f = reinterpret_cast<Find*>(l);
        DWORD p = 0;
        GetWindowThreadProcessId(h, &p);
        if (p == f->pid && IsWindowVisible(h)) { f->found = true; return FALSE; }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&f));
    return f.found;
}

[[noreturn]] void fail(const std::string& message) {
    say("error: %s", message.c_str());
    clean_up();
    g_progress.close();
    if (g_dialogs) MessageBoxW(nullptr, wide(message).c_str(), kTitle, MB_OK | MB_ICONERROR);
    ExitProcess(1);
}

bool exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
bool is_dir(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring parent(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? std::wstring() : p.substr(0, k);
}

void make_dirs(const std::wstring& p) {
    if (p.empty() || is_dir(p)) return;
    make_dirs(parent(p));
    CreateDirectoryW(p.c_str(), nullptr);
}

void remove_tree(const std::wstring& dir);

bool write_file(const std::wstring& path, const void* data, size_t size) {
    make_dirs(parent(path));
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    bool ok = true;
    while (ok && size > 0) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size, 1 << 24)), w = 0;
        ok = WriteFile(h, p, chunk, &w, nullptr) && w == chunk;
        p += chunk;
        size -= chunk;
    }
    CloseHandle(h);
    return ok;
}

std::string read_text(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return std::string();
    std::string s;
    char buf[65536];
    DWORD r;
    while (ReadFile(h, buf, sizeof buf, &r, nullptr) && r > 0) s.append(buf, r);
    CloseHandle(h);
    return s;
}

// A read-only memory-mapped file.
class Mapped {
public:
    bool open(const std::wstring& path) {
        file_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file_ == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER sz;
        if (!GetFileSizeEx(file_, &sz) || sz.QuadPart == 0) return false;
        size_ = static_cast<size_t>(sz.QuadPart);
        map_ = CreateFileMappingW(file_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!map_) return false;
        data_ = static_cast<const uint8_t*>(MapViewOfFile(map_, FILE_MAP_READ, 0, 0, 0));
        return data_ != nullptr;
    }
    ~Mapped() {
        if (data_) UnmapViewOfFile(data_);
        if (map_) CloseHandle(map_);
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
    HANDLE file_ = INVALID_HANDLE_VALUE;
    HANDLE map_ = nullptr;
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

std::wstring home() {
    PWSTR p = nullptr;
    std::wstring h;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) h = p;
    CoTaskMemFree(p);
    return h + L"\\RNS510FirmwareHost";
}

// ---- settings (launcher.ini: key=value, UTF-8) ----

std::map<std::string, std::string> read_ini(const std::wstring& path) {
    std::map<std::string, std::string> kv;
    std::string text = read_text(path);
    size_t k = 0;
    while (k < text.size()) {
        size_t e = text.find('\n', k);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(k, e - k);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t eq = line.find('=');
        if (eq != std::string::npos) kv[line.substr(0, eq)] = line.substr(eq + 1);
        k = e + 1;
    }
    return kv;
}

void write_ini(const std::wstring& path, const std::map<std::string, std::string>& kv) {
    std::string text;
    for (const auto& e : kv) text += e.first + "=" + e.second + "\n";
    write_file(path, text.data(), text.size());
}

std::wstring choose_file(const wchar_t* title, const wchar_t* filter) {
    wchar_t buf[MAX_PATH * 4] = L"";
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof ofn;
    ofn.lpstrFilter = filter;
    ofn.lpstrFile = buf;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.lpstrTitle = title;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    return GetOpenFileNameW(&ofn) ? std::wstring(buf) : std::wstring();
}

const wchar_t* kFirmwareFilter =
    L"Firmware update disc (*.iso;*.nrg;A_HDD.FRG)\0*.iso;*.nrg;*.frg\0All files\0*.*\0";
const wchar_t* kMapsFilter = L"Map disc (*.iso;*.nrg;files.cfg)\0*.iso;*.nrg;files.cfg\0All files\0*.*\0";

// ---- the HMI image of a firmware disc ----

bool ends_with_ci(const std::wstring& s, const wchar_t* tail) {
    size_t n = wcslen(tail);
    return s.size() >= n && _wcsicmp(s.c_str() + s.size() - n, tail) == 0;
}

// A firmware disc's HMI image (A_HDD.FRG), mapped for as long as the object lives.
struct Hmi {
    Mapped file;
    nav::Disc disc;
    const uint8_t* data = nullptr;
    size_t size = 0;
    std::vector<frg::Entry> entries;

    bool open(const std::wstring& path, std::string& error) {
        if (ends_with_ci(path, L".frg")) {
            if (!file.open(path)) {
                error = "can't read " + utf8(path);
                return false;
            }
            data = file.data();
            size = file.size();
        } else {
            if (!disc.open(utf8(path), error, nullptr)) return false;
            for (int n = 1; n <= 9 && !data; n++) {
                nav::Bytes b = disc.file("APPS/SILVER_" + std::to_string(n) + "/RNSMIDEC/PROG/A_HDD.FRG");
                if (b) {
                    data = b.data;
                    size = b.size;
                }
            }
            if (!data) {
                error = "no HMI image (APPS/SILVER_1/RNSMIDEC/PROG/A_HDD.FRG) on " + utf8(path);
                return false;
            }
        }
        return frg::read(data, size, entries, error);
    }

    // An id for this image: FNV-1a over its size, first MiB and last 64 KiB.
    std::string id() const {
        uint64_t h = 1469598103934665603ull;
        auto mix = [&h](const uint8_t* p, size_t n) {
            for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
        };
        uint64_t s = size;
        mix(reinterpret_cast<const uint8_t*>(&s), sizeof s);
        mix(data, std::min<size_t>(size, 1 << 20));
        size_t tail = std::min<size_t>(size, 1 << 16);
        mix(data + size - tail, tail);
        char buf[17];
        snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(h));
        return buf;
    }

    bool extract(const frg::Entry& e, const std::wstring& root) const {
        std::wstring path = root + L"\\" + wide(e.path);
        for (wchar_t& c : path)
            if (c == L'/') c = L'\\';
        if (!e.path.empty() && e.path.back() == '/') {
            make_dirs(path.substr(0, path.size() - 1));
            return true;
        }
        return write_file(path, data + e.offset, static_cast<size_t>(e.size));
    }
};

// ---- the program's own files (appended to the exe) ----

uint64_t le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

// The folder holding the unpacked runtime, agent, navserver and sandbox files.
std::wstring unpack_app(const std::wstring& root) {
    wchar_t self[MAX_PATH * 4];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 4);
    Mapped exe;
    if (!exe.open(self) || exe.size() < 24 || std::memcmp(exe.data() + exe.size() - 8, kMagic, 8) != 0)
        fail("this rns510host.exe carries no program files (build it with native/package.py)");
    const uint8_t* end = exe.data() + exe.size() - 24;
    uint64_t start = le64(end), hash = le64(end + 8);
    char id[17];
    snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(hash));
    // always the same folder: Windows' firewall remembers its answer per program path, so
    // java.exe and navserver.exe keep theirs from version to version
    std::wstring dir = root + L"\\app", stamp = dir + L"\\version.id";
    std::string have = read_text(stamp);
    if (is_dir(dir) && have == id) return dir;
    say("unpacking the program files to %s", utf8(dir).c_str());
    g_progress.step(L"Unpacking the program (first start only)...");
    std::wstring tmp = root + L"\\app.part";
    remove_tree(tmp);
    make_dirs(tmp);
    const uint8_t* p = exe.data() + start;
    std::vector<uint8_t> out;
    while (p < end) {
        unsigned len = p[0] | (p[1] << 8);
        std::string name(reinterpret_cast<const char*>(p + 2), len);
        p += 2 + len;
        uint64_t size = le64(p), csize = le64(p + 8);
        p += 16;
        if (p + csize > end) fail("the program files in rns510host.exe are damaged");
        out.resize(static_cast<size_t>(size));
        z_stream z{};
        inflateInit(&z);
        z.next_in = const_cast<Bytef*>(p);
        z.avail_in = static_cast<uInt>(csize);
        z.next_out = out.data();
        z.avail_out = static_cast<uInt>(size);
        int r = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        if (r != Z_STREAM_END || z.total_out != size) fail("the program files in rns510host.exe are damaged");
        std::wstring path = tmp + L"\\" + wide(name);
        for (wchar_t& c : path)
            if (c == L'/') c = L'\\';
        if (!write_file(path, out.data(), out.size())) fail("can't write " + utf8(path));
        p += csize;
    }
    if (!write_file(tmp + L"\\version.id", id, strlen(id))) fail("can't write " + utf8(tmp));
    // the earlier version out, this one in (one launcher runs at a time)
    remove_tree(dir);
    if (!MoveFileW(tmp.c_str(), dir.c_str())) fail("can't create " + utf8(dir));
    return dir;
}

void remove_tree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName, p = dir + L"\\" + n;
            if (n == L"." || n == L"..") continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                remove_tree(p);
            else
                DeleteFileW(p.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

// Copy a folder tree (the host's sandbox files) over another.
void copy_tree(const std::wstring& from, const std::wstring& to) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((from + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    make_dirs(to);
    do {
        std::wstring n = fd.cFileName;
        if (n == L"." || n == L"..") continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            copy_tree(from + L"\\" + n, to + L"\\" + n);
        else
            CopyFileW((from + L"\\" + n).c_str(), (to + L"\\" + n).c_str(), FALSE);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ---- the sandbox drive ----

// The drive letter already standing for `folder` (an earlier run that didn't end), else a free one.
wchar_t drive_for(const std::wstring& folder, bool& mapped) {
    DWORD used = GetLogicalDrives();
    wchar_t target[MAX_PATH * 4];
    for (wchar_t c = L'D'; c <= L'Z'; c++) {
        wchar_t dev[3] = {c, L':', 0};
        if ((used & (1u << (c - L'A'))) && QueryDosDeviceW(dev, target, MAX_PATH * 4)) {
            std::wstring t = target;
            if (t.rfind(L"\\??\\", 0) == 0) t = t.substr(4);
            if (_wcsicmp(t.c_str(), folder.c_str()) == 0) {
                mapped = true;
                return c;
            }
        }
    }
    mapped = false;
    const wchar_t order[] = L"RSTUVWXYQPONMLKJIHGFE";
    for (const wchar_t* c = order; *c; c++)
        if (!(used & (1u << (*c - L'A')))) return *c;
    return 0;
}

// ---- processes ----

// One argument quoted the way the C runtime splits command lines.
std::wstring quote(const std::wstring& a) {
    if (!a.empty() && a.find_first_of(L" \t\"") == std::wstring::npos) return a;
    std::wstring q = L"\"";
    size_t slashes = 0;
    for (wchar_t c : a) {
        if (c == L'\\') {
            slashes++;
            continue;
        }
        q.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        slashes = 0;
        q += c;
    }
    q.append(slashes * 2, L'\\');
    return q + L"\"";
}

HANDLE g_job = nullptr;

// Start a program in the launcher's job (it ends with the launcher), output to `log`.
HANDLE start(const std::wstring& exe, const std::vector<std::wstring>& args, const std::wstring& cwd,
             const std::wstring& log, DWORD* pid = nullptr) {
    std::wstring cmd = quote(exe);
    for (const auto& a : args) cmd += L" " + quote(a);
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE out = CreateFileW(log.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &sa,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nullptr;
    si.hStdOutput = out;
    si.hStdError = out;
    PROCESS_INFORMATION pi{};
    std::vector<wchar_t> line(cmd.begin(), cmd.end());
    line.push_back(0);
    BOOL ok = CreateProcessW(exe.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                             nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
    if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
    if (!ok) fail("can't start " + utf8(exe));
    AssignProcessToJobObject(g_job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (pid) *pid = pi.dwProcessId;
    return pi.hProcess;
}

void write_pid(const std::wstring& path, DWORD pid) {
    std::string s = std::to_string(pid) + "\n";
    write_file(path, s.data(), s.size());
}

std::string tail(const std::string& s, size_t n) { return s.size() > n ? s.substr(s.size() - n) : s; }

struct Options {
    std::wstring firmware, maps, mixer, sandbox, log, java, check;
    bool choose = false, check_disc = false;
    bool maps_chosen = false;   // the map disc given (--maps) or chosen this time, not just remembered
};

Options parse(int argc, wchar_t** argv) {
    Options o;
    for (int i = 1; i < argc; i++) {
        std::wstring a = argv[i];
        auto value = [&](std::wstring& v) {
            if (i + 1 >= argc) fail("missing value after " + utf8(a));
            v = argv[++i];
        };
        if (a == L"--firmware") value(o.firmware);
        else if (a == L"--maps") value(o.maps);
        else if (a == L"--mixer") value(o.mixer);
        else if (a == L"--sandbox") value(o.sandbox);
        else if (a == L"--log") value(o.log);
        else if (a == L"--java") value(o.java);
        else if (a == L"--choose") o.choose = true;
        else if (a == L"--no-dialogs") g_dialogs = false;
        else if (a == L"--check-disc") {
            o.check_disc = true;
            if (i + 1 < argc && std::wstring(argv[i + 1]).rfind(L"--", 0) != 0) o.check = argv[++i];
        } else
            fail("unknown argument " + utf8(a) +
                 "\n\nrns510host [--firmware <disc>] [--maps <disc> | --maps - (none)] [--mixer <older firmware disc>] "
                 "[--sandbox <folder>] [--log <file>] [--choose] [--no-dialogs] [--java <java.exe>]"
                 "\nrns510host --check-disc [<map disc>] [--firmware <disc>] [--no-dialogs]");
    }
    return o;
}

// The unit's voice prompts (the navigation's spoken guidance), from the map disc as a map
// update installs them: speech/SpeechRes.xml names per language a zip in speech/parts whose
// entries are paths under the unit's /tffs0 (data/speech/uvo/<lang>/.../vsi.img and the
// speech synthesiser's data). Unpacked once per sandbox (speech.id records the disc).
bool unzip_into(const nav::Bytes& z, const std::wstring& root, int& files) {
    auto u16 = [&](size_t i) { return static_cast<uint32_t>(z.data[i] | (z.data[i + 1] << 8)); };
    auto u32 = [&](size_t i) { return u16(i) | (u16(i + 2) << 16); };
    if (z.size < 22) return false;
    size_t eocd = z.size - 22;
    while (eocd > 0 && u32(eocd) != 0x06054b50) eocd--;
    if (u32(eocd) != 0x06054b50) return false;
    uint32_t count = u16(eocd + 10), cd = u32(eocd + 16);
    size_t p = cd;
    for (uint32_t k = 0; k < count && p + 46 <= z.size && u32(p) == 0x02014b50; k++) {
        uint32_t method = u16(p + 10), csize = u32(p + 20), usize = u32(p + 24);
        uint32_t nlen = u16(p + 28), xlen = u16(p + 30), clen = u16(p + 32), local = u32(p + 42);
        std::string name(reinterpret_cast<const char*>(z.data + p + 46), nlen);
        p += 46 + nlen + xlen + clen;
        if (name.empty() || name.back() == '/' || name.find("..") != std::string::npos) continue;
        if (local + 30 > z.size || u32(local) != 0x04034b50) return false;
        size_t data = local + 30 + u16(local + 26) + u16(local + 28);
        if (data + csize > z.size) return false;
        std::vector<uint8_t> out(usize);
        if (method == 0) {
            memcpy(out.data(), z.data + data, usize);
        } else if (method == 8) {
            z_stream s{};
            if (inflateInit2(&s, -15) != Z_OK) return false;
            s.next_in = const_cast<Bytef*>(z.data + data);
            s.avail_in = csize;
            s.next_out = out.data();
            s.avail_out = usize;
            int r = inflate(&s, Z_FINISH);
            inflateEnd(&s);
            if (r != Z_STREAM_END) return false;
        } else {
            continue;
        }
        std::wstring path = root + L"\\" + wide(name);
        for (wchar_t& c : path) if (c == L'/') c = L'\\';
        if (!write_file(path, out.data(), out.size())) return false;
        files++;
    }
    return true;
}

void install_voices(const std::wstring& maps, const std::wstring& sandbox) {
    std::wstring marker = sandbox + L"\\tffs0\\data\\speech\\speech.id";
    std::string id = utf8(maps) + " " + read_text(maps + L"\\navdb.id") + "\n";   // a new map on the hard disk counts
    if (read_text(marker) == id) return;
    nav::Disc disc;
    std::string error;
    if (!disc.open(utf8(maps), error, nullptr)) {
        say("voice prompts: map disc: %s", error.c_str());
        return;
    }
    nav::Bytes xml = disc.file("speech/SpeechRes.xml");
    if (!xml) {
        say("voice prompts: none on the map disc");
        return;
    }
    g_progress.step(L"Installing the voice prompts from the map disc (once)...");
    std::string x(reinterpret_cast<const char*>(xml.data), xml.size);
    std::vector<std::string> parts;
    for (size_t k = 0; (k = x.find("file=\"", k)) != std::string::npos;) {
        k += 6;
        size_t e = x.find('"', k);
        std::string f = x.substr(k, e - k);
        if (std::find(parts.begin(), parts.end(), f) == parts.end()) parts.push_back(f);
    }
    int files = 0;
    for (const std::string& f : parts) {
        nav::Bytes z = disc.file("speech/" + f);
        if (!z || !unzip_into(z, sandbox + L"\\tffs0", files)) say("voice prompts: can't unpack %s", f.c_str());
    }
    say("voice prompts: %zu parts, %d files", parts.size(), files);
    write_file(marker, id.data(), id.size());
}

std::wstring full(const std::wstring& p) {
    if (p.empty()) return p;
    wchar_t buf[MAX_PATH * 4];
    DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH * 4, buf, nullptr);
    std::wstring f = n ? std::wstring(buf, n) : p;
    while (f.size() > 3 && (f.back() == L'\\' || f.back() == L'/')) f.pop_back();
    return f;
}

}  // namespace

// After navserver's start: the map disc checks it failed (its log's "disc check: FAIL" lines),
// all of them, in a report window while the start goes on. Nothing when the checks are off.
void show_disc_failures(const std::string& nav_log, const std::wstring& maps) {
    std::string failed;
    const std::string tag = "disc check: FAIL  ";
    for (size_t k = nav_log.find(tag); k != std::string::npos; k = nav_log.find(tag, k + 1)) {
        size_t e = nav_log.find('\n', k);
        std::string item = nav_log.substr(k + tag.size(), e == std::string::npos ? std::string::npos : e - k - tag.size());
        while (!item.empty() && item.back() == '\r') item.pop_back();
        failed += "- " + item + "\n";
    }
    if (failed.empty()) return;
    say("map disc refused by the unit's checks:\n%s", failed.c_str());
    std::string body = "Map disc: " + utf8(maps) + "\n\nFailed checks:\n" + failed +
                       "\nThe firmware will ask for the navigation DVD, as the unit does.\n"
                       "To use the disc anyway: Media > Check the map disc as the unit does (off), then start again.";
    ReportWindow::show(L"This map disc fails the unit's checks. The unit would refuse it (\"Please insert navigation DVD.\").",
                       wide(body), false);
}

// --check-disc: the unit's checks of a map disc, shown (or printed); 0 when the unit would use it.
// The firmware's own database library is taken from its sandbox when the firmware (--firmware,
// else the last one) has been started before.
int check_disc_only(Options& o, const std::wstring& root) {
    if (o.check.empty() && g_dialogs) o.check = choose_file(L"Choose the map disc to check (ISO, or files.cfg in its folder)", kMapsFilter);
    if (o.check.empty()) {
        if (!g_dialogs) fail("no map disc given (--check-disc <disc>)");
        return 2;
    }
    o.check = full(o.check);
    if (ends_with_ci(o.check, L"files.cfg")) o.check = parent(o.check);
    auto settings = read_ini(root + L"\\launcher.ini");
    if (o.firmware.empty() && settings.count("firmware") && exists(wide(settings["firmware"]))) o.firmware = wide(settings["firmware"]);
    std::wstring lib;
    if (!o.sandbox.empty()) {
        lib = full(o.sandbox) + L"\\tffs0\\lib\\Arriba";
    } else if (!o.firmware.empty()) {
        Hmi hmi;
        std::string error;
        if (hmi.open(full(o.firmware), error)) lib = root + L"\\firmware\\" + wide(hmi.id()) + L"\\tffs0\\lib\\Arriba";
    }
    if (!lib.empty() && !exists(lib)) lib.clear();
    nav::Disc disc;
    std::string error;
    if (!disc.open(utf8(o.check), error, nullptr)) fail("can't read " + utf8(o.check) + ": " + error);
    nav::DiscCheck c = nav::check_disc(disc, utf8(lib));
    std::string text = utf8(o.check) + "\n\n" + c.report();
    say("%s", text.c_str());   // the log, and the console when there is one
    ReportWindow::show(c.accepted ? L"The unit would use this map disc." : L"The unit would refuse this map disc (\"Please insert navigation DVD.\").",
                       wide(text), true);
    return c.accepted ? 0 : 1;
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    Options o = parse(argc, argv);
    std::wstring root = home();
    make_dirs(root);
    g_log = CreateFileW((root + L"\\launcher.log").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);

    if (o.check_disc) return check_disc_only(o, root);

    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\RNS510FirmwareHost");
    if (GetLastError() == ERROR_ALREADY_EXISTS) fail("RNS510 Firmware Host is already running.");

    // the discs: arguments, else the last ones, else asked for
    std::wstring ini = root + L"\\launcher.ini";
    auto settings = read_ini(ini);
    auto pick = [&](std::wstring& v, const char* key, const wchar_t* title, const wchar_t* filter) {
        if (v.empty() && !o.choose && settings.count(key) && exists(wide(settings[key]))) v = wide(settings[key]);
        if (v.empty() && g_dialogs) v = choose_file(title, filter);
        if (v.empty()) {
            if (!g_dialogs) fail(std::string("no ") + key + " disc given (--" + key + ")");
            ExitProcess(0);
        }
        v = full(v);
        if (!exists(v)) fail("not found: " + utf8(v));
        settings[key] = utf8(v);
    };
    pick(o.firmware, "firmware", L"Choose the firmware update disc (ISO, or its A_HDD.FRG)", kFirmwareFilter);
    // The map disc in the drive at start-up: optional, as on the unit, which starts without one
    // (navigation then runs from the map on its hard disk, or asks for the navigation DVD).
    // Cancel = the drive empty, kept as "-" until --choose asks again.
    if (o.maps == L"-") {
        o.maps.clear();
        settings["maps"] = "-";
        o.maps_chosen = true;
    } else if (!o.maps.empty()) {
        o.maps_chosen = true;
        o.maps = full(o.maps);
        if (!exists(o.maps)) fail("not found: " + utf8(o.maps));
        settings["maps"] = utf8(o.maps);
    } else if (!o.choose && settings.count("maps") && (settings["maps"] == "-" || exists(wide(settings["maps"])))) {
        if (settings["maps"] != "-") o.maps = wide(settings["maps"]);
    } else if (g_dialogs) {
        o.maps = choose_file(L"Choose the map disc in the drive (ISO, or files.cfg in its folder); Cancel: no disc", kMapsFilter);
        if (!o.maps.empty()) o.maps = full(o.maps);
        o.maps_chosen = true;
        settings["maps"] = o.maps.empty() ? "-" : utf8(o.maps);
    }
    if (ends_with_ci(o.maps, L"files.cfg")) o.maps = parent(o.maps);
    if (!o.mixer.empty()) settings["mixer"] = utf8(full(o.mixer));
    write_ini(ini, settings);

    g_progress.show();
    g_progress.step(L"Preparing...");
    std::wstring app = unpack_app(root);

    Hmi hmi;
    std::string error;
    if (!hmi.open(o.firmware, error)) fail(error);
    std::string id = hmi.id();
    std::wstring sandbox = o.sandbox.empty() ? root + L"\\firmware\\" + wide(id) : full(o.sandbox);
    say("firmware %s: %zu files, sandbox %s", utf8(o.firmware).c_str(), hmi.entries.size(), utf8(sandbox).c_str());

    // the unit's flash: written from the HMI image once, then the firmware's own
    std::wstring marker = sandbox + L"\\firmware.id";
    std::string have = read_text(marker);
    while (!have.empty() && (have.back() == '\n' || have.back() == '\r')) have.pop_back();
    if (have != id) {
        say("writing the unit's flash from the HMI image");
        g_progress.step(L"Writing the unit's flash from the firmware disc (once per firmware)...");
        for (const auto& e : hmi.entries)
            if (!hmi.extract(e, sandbox)) fail("can't write " + e.path + " in " + utf8(sandbox));
        std::string s = id + "\n";
        write_file(marker, s.data(), s.size());
    }

    // the navigation's voice prompts: from the map navigation runs from (the hard disk's, else the disc)
    {
        std::wstring hdd = sandbox + L"\\hdd\\navdb";
        if (exists(hdd + L"\\files.cfg") && exists(hdd + L"\\navdb.id")) install_voices(hdd, sandbox);
        else if (!o.maps.empty()) install_voices(o.maps, sandbox);
    }

    // the multimedia layer's mixer and scheduler files, from an older firmware's image
    std::wstring data = sandbox + L"\\tffs0\\data";
    if (!exists(data + L"\\vdo.mmx.mix.xml")) {
        if (o.mixer.empty() && settings.count("mixer") && !o.choose) o.mixer = wide(settings["mixer"]);
        if (o.mixer == L"none") o.mixer.clear();
        else if (o.mixer.empty() && g_dialogs) {
            int r = MessageBoxW(nullptr,
                                L"This firmware doesn't carry the sound mixer files (firmware after 2680 doesn't).\n\n"
                                L"Take them from an older firmware update disc (900 to 2680)? Without them the "
                                L"firmware runs without its sound settings.",
                                kTitle, MB_YESNO | MB_ICONQUESTION);
            if (r == IDYES) o.mixer = choose_file(L"Choose an older firmware update disc (900 to 2680)", kFirmwareFilter);
            settings["mixer"] = o.mixer.empty() ? "none" : utf8(full(o.mixer));
            write_ini(ini, settings);
        }
        if (!o.mixer.empty()) {
            g_progress.step(L"Taking the sound mixer files from the older firmware...");
            Hmi older;
            if (!older.open(full(o.mixer), error)) fail(error);
            int found = 0;
            for (const auto& e : older.entries)
                for (const char* n : kMixerFiles)
                    if (e.path == std::string("tffs0/data/") + n) found += older.extract(e, sandbox) ? 1 : 0;
            say("mixer files from %s: %d", utf8(o.mixer).c_str(), found);
            if (found == 0) say("warning: %s has no mixer files", utf8(o.mixer).c_str());
        }
    }

    // the drive the firmware sees as the unit's root
    bool mapped = false;
    wchar_t letter = drive_for(sandbox, mapped);
    if (!letter) fail("no free drive letter for the sandbox");
    std::wstring drive = std::wstring(1, letter) + L":";
    g_sandbox = sandbox;
    if (!mapped) {
        if (!DefineDosDeviceW(0, drive.c_str(), sandbox.c_str())) fail("can't map " + utf8(drive));
        // only a mapping made here is removed again (one found standing for the sandbox --
        // subst, or a run that didn't end -- stays)
        g_drive = drive;
    }
    std::wstring R = drive + L"\\";
    say("sandbox drive %s", utf8(drive).c_str());

    // the host's files: agent, native stubs list, policy (for this drive letter)
    copy_tree(app + L"\\sandbox", sandbox);
    CopyFileW((app + L"\\fwstub.jar").c_str(), (sandbox + L"\\fwstub.jar").c_str(), FALSE);
    std::string policy = read_text(app + L"\\sandbox\\sandbox.policy");
    std::string grant = "file:/" + utf8(drive) + "/";
    for (size_t k = 0; (k = policy.find("file:/R:/", k)) != std::string::npos; k += grant.size())
        policy.replace(k, 9, grant);
    write_file(sandbox + L"\\sandbox.policy", policy.data(), policy.size());
    make_dirs(sandbox + L"\\tmp");
    // the firmware's console output stays on stdout (the image hands it to the unit's native
    // logger, which the host stubs out): vdo.bsl.svc.log.redirect = false in system.properties
    // (it overrides -D options)
    std::wstring props = data + L"\\system.properties";
    std::string sp = read_text(props), key = "vdo.bsl.svc.log.redirect";
    size_t at = sp.find("\n" + key);
    if (at != std::string::npos) {
        size_t end = sp.find('\n', at + 1);
        if (end == std::string::npos) end = sp.size();
        if (sp[end - 1] == '\r') end--;
        std::string line = "\n" + key + " = false";
        if (sp.compare(at, end - at, line) != 0) {
            sp.replace(at, end - at, line);
            write_file(props, sp.data(), sp.size());
        }
    }

    std::wstring java = !o.java.empty() ? o.java : app + L"\\runtime\\bin\\java.exe";
    if (!exists(java)) fail("no Java runtime at " + utf8(java));
    g_job = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim{};
    lim.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(g_job, JobObjectExtendedLimitInformation, &lim, sizeof lim);
    write_pid(sandbox + L"\\launcher.pid", GetCurrentProcessId());

    // the protocol table and the AHA control list, from the firmware's jars
    g_progress.step(L"Reading the firmware's navigation interface...");
    HANDLE setup = start(java,
                         {L"--add-exports", L"java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED", L"--add-exports",
                          L"java.base/jdk.internal.org.objectweb.asm.tree=ALL-UNNAMED", L"-cp", R + L"fwstub.jar",
                          L"fwstub.Setup", R + L"tffs0", R + L"navproto.txt", R + L"tffs0\\data\\AHA_controls.csv"},
                         R, sandbox + L"\\setup.log");
    WaitForSingleObject(setup, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(setup, &code);
    CloseHandle(setup);
    if (code != 0) fail("fwstub.Setup failed:\n" + tail(read_text(sandbox + L"\\setup.log"), 1500));

    // navserver on the map disc
    g_progress.step(L"Starting the navigation engine...");
    DWORD nav_pid = 0;
    std::wstring nav_log = sandbox + L"\\navserver.log";
    DeleteFileW(nav_log.c_str());
    HANDLE nav = start(app + L"\\navserver.exe",
                       {R + L"navserver.log", R + L"navproto.txt", o.maps.empty() ? std::wstring(L"-") : o.maps, L"--map-config",
                        R + L"tffs0\\data\\map\\mapconfig_day.xml", L"--firmware-lib", R + L"tffs0\\lib\\Arriba",
                        L"--settings", R + L"host.properties", L"--hdd", R + L"hdd\\navdb"},
                       app, sandbox + L"\\navserver.out", &nav_pid);
    write_pid(sandbox + L"\\navserver.pid", nav_pid);
    for (int i = 0;; i++) {
        if (read_text(nav_log).find("listening on 127.0.0.1:4710") != std::string::npos) break;
        if (WaitForSingleObject(nav, 100) == WAIT_OBJECT_0 || i > 600)
            fail("navserver didn't start:\n" + tail(read_text(nav_log), 1500));
    }
    if (!o.maps.empty()) show_disc_failures(read_text(nav_log), o.maps);

    // the unit's file players (MP3/WMA), for the firmware's FilePlayer through the host
    DWORD media_pid = 0;
    std::wstring media_log = sandbox + L"\\mediaserver.log";
    DeleteFileW(media_log.c_str());
    HANDLE media = start(app + L"\\mediaserver.exe", {R + L"mediaserver.log", L"4720"}, app,
                         sandbox + L"\\mediaserver.out", &media_pid);
    write_pid(sandbox + L"\\mediaserver.pid", media_pid);

    // the car's phone box on the PC's Bluetooth (fwstub.Phone)
    DWORD phone_pid = 0;
    DeleteFileW((sandbox + L"\\phoneserver.log").c_str());
    HANDLE phone = start(app + L"\\phoneserver.exe", {R + L"phoneserver.log", L"4740"}, app,
                         sandbox + L"\\phoneserver.out", &phone_pid);
    write_pid(sandbox + L"\\phoneserver.pid", phone_pid);

    // the firmware's Java application, as the unit starts it (R:\ = the unit's root)
    std::wstring cp;
    for (const char* j : kClassPath)
        if (exists(sandbox + L"\\" + wide(j))) cp += (cp.empty() ? L"" : L";") + R + wide(j);
    auto env = [](const wchar_t* name) {
        wchar_t buf[4096];
        DWORD n = GetEnvironmentVariableW(name, buf, 4096);
        return n && n < 4096 ? std::wstring(buf, n) : std::wstring();
    };
    std::wstring log = o.log.empty() ? sandbox + L"\\firmware.log" : full(o.log);
    DWORD jvm_pid = 0;
    HANDLE jvm = start(java,
                       {L"-Xmx1g", L"-Djava.security.manager=default", L"-Djava.security.policy==" + R + L"sandbox.policy",
                        L"--add-exports", L"java.base/jdk.internal.org.objectweb.asm=ALL-UNNAMED", L"--add-exports",
                        L"java.base/jdk.internal.org.objectweb.asm.commons=ALL-UNNAMED",
                        L"-javaagent:" + R + L"fwstub.jar=" + R + L"stubs.txt", L"-Dfwstub.logfile=" + R + L"fwstub.log",
                        L"-Dfwstub.sandbox=" + R, L"-Dfwstub.os.name=VxWorks", L"-Dfwstub.java.vendor=Wind River Systems, Inc.",
                        // the unit's platform for the OSGi framework: bundles that carry their
                        // native libraries (firmware up to 2680) pick the clause for it
                        L"-Dorg.osgi.framework.os.name=VxWorks", L"-Dorg.osgi.framework.processor=ppc",
                        L"-Dfwstub.trace=" + env(L"FWTRACE"),
                        L"-Dfwstub.context=" + env(L"FWCTX"), L"-Djava.io.tmpdir=" + R + L"tmp",
                        // the disc put in the drive at this start (- none): the agent's drive takes it,
                        // also when the hard disk holds a map (navserver uses it only when it has none)
                        L"-Dfwstub.startdisc=" + (o.maps_chosen ? (o.maps.empty() ? std::wstring(L"-") : o.maps) : std::wstring()),
                        L"-Djava.awt.headless=false", L"-Dsun.java2d.d3d=false", L"-cp", cp, L"vdo.rio.impl.fwk.Main"},
                       R + L"tffs0\\data", log, &jvm_pid);
    write_pid(sandbox + L"\\jvm.pid", jvm_pid);
    say("firmware started (log %s)", utf8(log).c_str());
    g_progress.step(L"Starting the firmware...");
    for (int i = 0; i < 1200 && !has_window(jvm_pid); i++)
        if (WaitForSingleObject(jvm, 100) == WAIT_OBJECT_0) break;
    g_progress.close();

    WaitForSingleObject(jvm, INFINITE);
    GetExitCodeProcess(jvm, &code);
    say("firmware exited (%lu)", code);
    TerminateProcess(nav, 0);
    TerminateProcess(media, 0);
    TerminateProcess(phone, 0);
    WaitForSingleObject(nav, 5000);
    WaitForSingleObject(media, 5000);
    WaitForSingleObject(phone, 5000);
    clean_up();
    ReleaseMutex(single);
    return static_cast<int>(code);
}
