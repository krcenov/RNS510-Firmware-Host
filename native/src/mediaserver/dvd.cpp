// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The unit's disc drive players, played by libVLC:
//   the DVD player, MOST function block DVDVideoPlayer (0x34, instance 0x10), as the firmware's
//   DVD source (vdo.mm.cp2.dvd.audvid, through the shadow vdo.cp2.most.sdvdvideoplayer.
//   DVDVideoPlayerS) talks to it;
//   the CD player, AudioDiskPlayer (0x31), for the firmware's CD source (vdo.mm.cp2.dvd.cdda,
//   shadow vdo.p2.most.adp.AudioDiskPlayerS): an audio CD in a real drive (its table of
//   contents, the tracks played as cdda:///), or a folder of audio files standing in for one.
//
// libVLC is the user's own VLC (3.x), loaded at run time (libvlc.dll from its folder): it reads
// DVD images and discs alike (dvd:///<image or drive>), with menus, and decrypts CSS discs with
// the libdvdcss of VLC's Windows builds. None of it is part of this program.
//
// MOST messages: big-endian words (2 bytes) and longs (4 bytes), strings as a type byte
// (2 = UTF-8), the text and a 0. Op types: 0 Set, 1 Get, 2 SetGet, 3 Increment, 4 Decrement;
// replies 12 Status (or a method's Result), 15 Error.
#include "dvd.h"

#define NOMINMAX
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <winioctl.h>
#include <ntddcdrm.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace dvd {
namespace {

std::function<void(const std::string&)> g_send;
std::function<void(const char*)> g_log;

void log(const std::string& s) {
    if (g_log) g_log((s + "\n").c_str());
}

// ---- libVLC 3 (C API; the declarations it needs, resolved with GetProcAddress)

struct libvlc_instance_t;
struct libvlc_media_t;
struct libvlc_media_player_t;
struct title_desc {
    int64_t duration;
    char* name;
    unsigned flags;   // 1 = menu
};
struct chapter_desc {
    int64_t offset, duration;
    char* name;
};
struct track_desc {
    int id;
    char* name;
    track_desc* next;
};

struct Vlc {
    HMODULE dll = nullptr;
    libvlc_instance_t* (*new_)(int, const char* const*) = nullptr;
    libvlc_media_t* (*media_new_location)(libvlc_instance_t*, const char*) = nullptr;
    libvlc_media_t* (*media_new_path)(libvlc_instance_t*, const char*) = nullptr;
    void (*media_add_option)(libvlc_media_t*, const char*) = nullptr;
    void (*media_release)(libvlc_media_t*) = nullptr;
    libvlc_media_player_t* (*player_new_from_media)(libvlc_media_t*) = nullptr;
    void (*player_release)(libvlc_media_player_t*) = nullptr;
    void (*set_hwnd)(libvlc_media_player_t*, void*) = nullptr;
    int (*play)(libvlc_media_player_t*) = nullptr;
    void (*set_pause)(libvlc_media_player_t*, int) = nullptr;
    void (*stop)(libvlc_media_player_t*) = nullptr;
    int64_t (*get_time)(libvlc_media_player_t*) = nullptr;
    void (*set_time)(libvlc_media_player_t*, int64_t) = nullptr;
    int64_t (*get_length)(libvlc_media_player_t*) = nullptr;
    int (*get_title)(libvlc_media_player_t*) = nullptr;
    void (*set_title)(libvlc_media_player_t*, int) = nullptr;
    int (*get_chapter)(libvlc_media_player_t*) = nullptr;
    void (*set_chapter)(libvlc_media_player_t*, int) = nullptr;
    void (*next_chapter)(libvlc_media_player_t*) = nullptr;
    void (*previous_chapter)(libvlc_media_player_t*) = nullptr;
    int (*get_state)(libvlc_media_player_t*) = nullptr;
    int (*set_rate)(libvlc_media_player_t*, float) = nullptr;
    void (*navigate)(libvlc_media_player_t*, unsigned) = nullptr;
    int (*audio_set_volume)(libvlc_media_player_t*, int) = nullptr;
    int (*full_titles)(libvlc_media_player_t*, title_desc***) = nullptr;
    void (*titles_release)(title_desc**, unsigned) = nullptr;
    int (*full_chapters)(libvlc_media_player_t*, int, chapter_desc***) = nullptr;
    void (*chapters_release)(chapter_desc**, unsigned) = nullptr;
    track_desc* (*audio_tracks)(libvlc_media_player_t*) = nullptr;
    int (*audio_get_track)(libvlc_media_player_t*) = nullptr;
    int (*audio_set_track)(libvlc_media_player_t*, int) = nullptr;
    track_desc* (*spu_tracks)(libvlc_media_player_t*) = nullptr;
    int (*get_spu)(libvlc_media_player_t*) = nullptr;
    int (*set_spu)(libvlc_media_player_t*, int) = nullptr;
    void (*tracks_release)(track_desc*) = nullptr;
    void (*video_set_mouse_input)(libvlc_media_player_t*, unsigned) = nullptr;
    void (*video_set_key_input)(libvlc_media_player_t*, unsigned) = nullptr;
    libvlc_instance_t* inst = nullptr;

    template <typename F>
    bool get(F& f, const char* name) {
        f = reinterpret_cast<F>(GetProcAddress(dll, name));
        if (!f) log(std::string("libVLC: no ") + name);
        return f != nullptr;
    }

    // VLC's folder: the registry's InstallDir, else the default one
    static std::wstring folder() {
        wchar_t buf[MAX_PATH];
        DWORD n = sizeof buf;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\VideoLAN\\VLC", L"InstallDir", RRF_RT_REG_SZ, nullptr, buf, &n) == ERROR_SUCCESS)
            return buf;
        return L"C:\\Program Files\\VideoLAN\\VLC";
    }

    bool load() {
        if (inst) return true;
        if (!dll) {
            std::wstring dir = folder();
            SetDllDirectoryW(dir.c_str());   // libvlccore.dll beside it; plugins found from libvlc's folder
            dll = LoadLibraryW((dir + L"\\libvlc.dll").c_str());
            SetDllDirectoryW(nullptr);
            if (!dll) {
                log("libVLC: VLC not found (install VLC 3 for DVD playback)");
                return false;
            }
        }
        bool ok = get(new_, "libvlc_new") && get(media_new_location, "libvlc_media_new_location") &&
                  get(media_new_path, "libvlc_media_new_path") && get(media_add_option, "libvlc_media_add_option") &&
                  get(media_release, "libvlc_media_release") &&
                  get(player_new_from_media, "libvlc_media_player_new_from_media") &&
                  get(player_release, "libvlc_media_player_release") && get(set_hwnd, "libvlc_media_player_set_hwnd") &&
                  get(play, "libvlc_media_player_play") && get(set_pause, "libvlc_media_player_set_pause") &&
                  get(stop, "libvlc_media_player_stop") && get(get_time, "libvlc_media_player_get_time") &&
                  get(set_time, "libvlc_media_player_set_time") && get(get_length, "libvlc_media_player_get_length") &&
                  get(get_title, "libvlc_media_player_get_title") && get(set_title, "libvlc_media_player_set_title") &&
                  get(get_chapter, "libvlc_media_player_get_chapter") && get(set_chapter, "libvlc_media_player_set_chapter") &&
                  get(next_chapter, "libvlc_media_player_next_chapter") &&
                  get(previous_chapter, "libvlc_media_player_previous_chapter") &&
                  get(get_state, "libvlc_media_player_get_state") && get(set_rate, "libvlc_media_player_set_rate") &&
                  get(navigate, "libvlc_media_player_navigate") && get(audio_set_volume, "libvlc_audio_set_volume") &&
                  get(full_titles, "libvlc_media_player_get_full_title_descriptions") &&
                  get(titles_release, "libvlc_title_descriptions_release") &&
                  get(full_chapters, "libvlc_media_player_get_full_chapter_descriptions") &&
                  get(chapters_release, "libvlc_chapter_descriptions_release") &&
                  get(audio_tracks, "libvlc_audio_get_track_description") && get(audio_get_track, "libvlc_audio_get_track") &&
                  get(audio_set_track, "libvlc_audio_set_track") && get(spu_tracks, "libvlc_video_get_spu_description") &&
                  get(get_spu, "libvlc_video_get_spu") && get(set_spu, "libvlc_video_set_spu") &&
                  get(tracks_release, "libvlc_track_description_list_release") &&
                  get(video_set_mouse_input, "libvlc_video_set_mouse_input") &&
                  get(video_set_key_input, "libvlc_video_set_key_input");
        if (!ok) return false;
        const char* args[] = {"--no-video-title-show", "--no-osd", "--quiet", "--no-snapshot-preview"};
        inst = new_(4, args);
        if (!inst) log("libVLC: libvlc_new failed");
        return inst != nullptr;
    }
} g_vlc;

// the unit's audio crossbar: the drive's DVD and CD audio connected to the loudspeakers (muted if not)
int g_dvd_heard = 1, g_cd_heard = 1;

// ---- the video layer: a window under the firmware's screen window, over the video's
// rectangle (the screen's colour key makes the firmware's video area transparent)

HWND g_screen = nullptr, g_video = nullptr, g_backdrop = nullptr;   // the backdrop: black under all of the screen
int g_vx = 0, g_vy = 0, g_vw = 800, g_vh = 480;
bool g_video_on = false;      // the firmware's video input started (videoInStart)
bool g_layer_on = false;      // and its video layer visible (Layer.setVisible)

LRESULT CALLBACK video_proc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_ERASEBKGND) {
        RECT r;
        GetClientRect(h, &r);
        FillRect(reinterpret_cast<HDC>(w), &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
        return 1;
    }
    return DefWindowProcW(h, msg, w, l);
}

BOOL CALLBACK find_screen_proc(HWND h, LPARAM l) {
    wchar_t cls[64];
    if (!IsWindowVisible(h) || !GetClassNameW(h, cls, 64) || wcscmp(cls, L"SunAwtWindow") != 0) return TRUE;
    RECT r;
    GetClientRect(h, &r);
    if (r.right - r.left == 800 && r.bottom - r.top == 480) {
        *reinterpret_cast<HWND*>(l) = h;
        return FALSE;
    }
    return TRUE;
}

HWND video_window() {
    if (g_video) return g_video;
    WNDCLASSW wc{};
    wc.lpfnWndProc = video_proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"RNS510VideoLayer";
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    RegisterClassW(&wc);
    g_video = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT, wc.lpszClassName, L"RNS510 video",
                              WS_POPUP, 0, 0, 800, 480, nullptr, nullptr, wc.hInstance, nullptr);
    // the video plane is black where the picture isn't (letterbox bars)
    g_backdrop = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT, wc.lpszClassName, L"RNS510 video plane",
                                 WS_POPUP, 0, 0, 800, 480, nullptr, nullptr, wc.hInstance, nullptr);
    return g_video;
}

// show the video under the screen at its rectangle (screen pixels), or hide it
void place_video() {
    HWND v = video_window();
    if (!g_video_on || !g_layer_on) {
        ShowWindow(v, SW_HIDE);
        ShowWindow(g_backdrop, SW_HIDE);
        return;
    }
    if (!g_screen || !IsWindow(g_screen) || !IsWindowVisible(g_screen)) {
        g_screen = nullptr;
        EnumWindows(find_screen_proc, reinterpret_cast<LPARAM>(&g_screen));
    }
    if (!g_screen) return;
    // the screen's colour key (magenta) transparent, as navserver's map layer makes it
    LONG_PTR ex = GetWindowLongPtrW(g_screen, GWL_EXSTYLE);
    if (!(ex & WS_EX_LAYERED)) {
        SetWindowLongPtrW(g_screen, GWL_EXSTYLE, ex | WS_EX_LAYERED);
        SetLayeredWindowAttributes(g_screen, RGB(255, 0, 255), 255, LWA_COLORKEY);
    }
    SetWindowLongPtrW(v, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(GetWindow(g_screen, GW_OWNER)));
    POINT o{0, 0};
    ClientToScreen(g_screen, &o);
    SetWindowPos(v, g_screen, o.x + g_vx, o.y + g_vy, g_vw, g_vh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    SetWindowLongPtrW(g_backdrop, GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(GetWindow(g_screen, GW_OWNER)));
    SetWindowPos(g_backdrop, v, o.x, o.y, 800, 480, SWP_NOACTIVATE | SWP_SHOWWINDOW);
}

// ---- MOST message helpers

struct Out {
    std::vector<uint8_t> b;
    Out& byte(int v) { b.push_back(static_cast<uint8_t>(v)); return *this; }
    Out& word(int v) { byte(v >> 8); return byte(v); }
    Out& lng(int64_t v) {
        uint32_t u = static_cast<uint32_t>(v);
        return byte(u >> 24).byte(u >> 16).byte(u >> 8).byte(u);
    }
    Out& str(const std::string& s) {   // UTF-8
        byte(2);
        for (char c : s) byte(static_cast<uint8_t>(c));
        return byte(0);
    }
};

int word_at(const std::vector<uint8_t>& d, size_t i) { return i + 1 < d.size() ? (d[i] << 8) | d[i + 1] : 0; }
int64_t long_at(const std::vector<uint8_t>& d, size_t i) {
    return i + 3 < d.size() ? (int64_t(d[i]) << 24) | (d[i + 1] << 16) | (d[i + 2] << 8) | d[i + 3] : 0;
}

void reply(int fkt, int op, const Out& o) {
    std::string hex;
    char h[3];
    for (uint8_t c : o.b) {
        snprintf(h, sizeof h, "%02x", c);
        hex += h;
    }
    if (g_send) g_send("most " + std::to_string(fkt) + " " + std::to_string(op) + " " + hex);
}

const int OP_STATUS = 12;
const int NOTIFICATION = 1, SOURCE_ACTIVITY = 259, DECK_STATUS = 512, TIME_POSITION = 513, TITLE_POSITION = 517, CHAPTER_POSITION = 518,
          VIDEO_INTERACTION = 593, MEDIA_INFO = 1043, DECK_EVENT = 1072, MEDIA_EVENT = 1073, FAST_FW_SPEED = 1111,
          FAST_BW_SPEED = 1112, AVAILABLE_TITLES = 1121, AVAILABLE_CHAPTERS = 1122, AUDIO_STREAM_NUMBER = 1280,
          SUBTITLE_STREAM_NUMBER = 1282, MENUE_LANGUAGE = 1284, TIME_INFORMATION = 1555, SCREEN_FORMAT = 304,
          VIDEO_NORM = 306, NEXT_ITEM_TO_PLAY = 3840, MENU_SHOW = 3841, NO_VIDEO_STREAM = 3842;

// the DVD player's deck status values (DeckStatus): 0 play, 1 stop, 2 pause, 5 fast forward,
// 6 fast backward, 35 the firmware's "pre-stop" (stopped, the position kept)
const int DECK_PLAY = 0, DECK_STOP = 1, DECK_PAUSE = 2, DECK_FF = 5, DECK_FR = 6, DECK_PRESTOP = 35;

// ---- the player

struct Player {
    std::string disc;                        // the image or drive; "" = no disc
    libvlc_media_player_t* mp = nullptr;
    std::vector<int> titles;                 // DVD title n (1..) -> libVLC title index
    std::map<int, std::vector<int64_t>> chapter_offsets;   // per libVLC title: chapter starts (ms)
    int deck = DECK_STOP;                    // as reported
    int search = 0;                          // fast search: +n forward, -n backward
    int last_title = -1, last_chapter = -1, last_deck = -1;
    int64_t last_second = -1;
    int volume = 50;
    int menu_language = 0;
    bool prepared = false;                   // the disc's titles read (started muted, then paused)

    bool open() {
        if (mp) return true;
        if (disc.empty() || !g_vlc.load()) return false;
        std::string mrl = "dvd:///" + disc;
        for (char& c : mrl) if (c == '\\') c = '/';
        libvlc_media_t* m = g_vlc.media_new_location(g_vlc.inst, mrl.c_str());
        if (!m) return false;
        mp = g_vlc.player_new_from_media(m);
        g_vlc.media_release(m);
        if (!mp) return false;
        g_vlc.set_hwnd(mp, video_window());
        g_vlc.video_set_mouse_input(mp, 0);
        g_vlc.video_set_key_input(mp, 0);
        g_vlc.audio_set_volume(mp, g_dvd_heard ? volume : 0);
        log("DVD: opened " + mrl);
        return true;
    }

    void close() {
        if (mp) {
            g_vlc.stop(mp);
            g_vlc.player_release(mp);
            mp = nullptr;
        }
        titles.clear();
        chapter_offsets.clear();
        prepared = false;
        deck = DECK_STOP;
        search = 0;
        last_title = last_chapter = last_deck = -1;
        last_second = -1;
    }

    int state() const { return mp ? g_vlc.get_state(mp) : 0; }   // 3 playing, 4 paused, 5 stopped, 6 ended

    // the disc's titles (not menus) once libVLC has read them
    void read_titles() {
        if (!mp || !titles.empty()) return;
        title_desc** t = nullptr;
        int n = g_vlc.full_titles(mp, &t);
        if (n <= 0) return;
        for (int i = 0; i < n; i++)
            if (!(t[i]->flags & 1)) titles.push_back(i);
        g_vlc.titles_release(t, n);
        log("DVD: " + std::to_string(titles.size()) + " titles");
    }

    std::vector<int64_t>& chapters(int vlc_title) {
        auto it = chapter_offsets.find(vlc_title);
        if (it != chapter_offsets.end() && !it->second.empty()) return it->second;
        std::vector<int64_t>& v = chapter_offsets[vlc_title];
        chapter_desc** c = nullptr;
        int n = mp ? g_vlc.full_chapters(mp, vlc_title, &c) : -1;
        for (int i = 0; i < n; i++) v.push_back(c[i]->offset);
        if (n > 0) g_vlc.chapters_release(c, n);
        return v;
    }

    int dvd_title() const {   // the DVD title playing (1..), 0 in a menu
        if (!mp) return 0;
        int t = g_vlc.get_title(mp);
        for (size_t i = 0; i < titles.size(); i++)
            if (titles[i] == t) return static_cast<int>(i) + 1;
        return 0;
    }

    int dvd_chapter() const { return mp ? g_vlc.get_chapter(mp) + 1 : 0; }

    // title elapsed / total, chapter elapsed / total, ms
    void times(int64_t& te, int64_t& tt, int64_t& ce, int64_t& ct) {
        te = mp ? std::max<int64_t>(0, g_vlc.get_time(mp)) : 0;
        tt = mp ? std::max<int64_t>(0, g_vlc.get_length(mp)) : 0;
        ce = te;
        ct = tt;
        if (!mp) return;
        std::vector<int64_t>& c = chapters(g_vlc.get_title(mp));
        int ch = g_vlc.get_chapter(mp);
        if (ch >= 0 && ch < static_cast<int>(c.size())) {
            int64_t start = c[ch], end = ch + 1 < static_cast<int>(c.size()) ? c[ch + 1] : tt;
            ce = std::max<int64_t>(0, te - start);
            ct = std::max<int64_t>(0, end - start);
        }
    }

    // ---- statuses

    void deck_status() { reply(DECK_STATUS, OP_STATUS, Out().byte(deck)); }
    void deck_event() { reply(DECK_EVENT, OP_STATUS, Out().byte(0)); }   // normal operation
    void media_event() { reply(MEDIA_EVENT, OP_STATUS, Out().byte(0)); }
    void title_position() { reply(TITLE_POSITION, OP_STATUS, Out().word(dvd_title())); }
    void chapter_position() { reply(CHAPTER_POSITION, OP_STATUS, Out().word(dvd_chapter())); }
    void available_titles() { reply(AVAILABLE_TITLES, OP_STATUS, Out().word(static_cast<int>(titles.size()))); }
    void available_chapters(int t) {
        int n = t >= 1 && t <= static_cast<int>(titles.size()) ? static_cast<int>(chapters(titles[t - 1]).size()) : 0;
        reply(AVAILABLE_CHAPTERS, OP_STATUS, Out().word(n).word(t));
    }
    void time_information() {
        int64_t te, tt, ce, ct;
        times(te, tt, ce, ct);
        reply(TIME_INFORMATION, OP_STATUS, Out().byte(0).byte(0).lng(te).lng(tt).lng(ce).lng(ct));
    }
    void time_position() {
        int64_t te, tt, ce, ct;
        times(te, tt, ce, ct);
        reply(TIME_POSITION, OP_STATUS, Out().byte(0).byte(0).lng(te).lng(ce).lng(te));
    }
    void stream(int fkt, int n) { reply(fkt, OP_STATUS, Out().word(n)); }
    int audio_stream() {   // the audio stream playing, 1.. (0: none)
        if (!mp) return 0;
        int cur = g_vlc.audio_get_track(mp), n = 0, idx = 0;
        track_desc* head = g_vlc.audio_tracks(mp);
        for (track_desc* t = head; t; t = t->next)
            if (t->id >= 0 && (++n, t->id == cur)) idx = n;
        if (head) g_vlc.tracks_release(head);
        return idx;
    }

    void all_statuses() {
        if (disc.empty()) return;
        deck_event();
        media_event();
        deck_status();
        available_titles();
        title_position();
        chapter_position();
        time_information();
        reply(SCREEN_FORMAT, OP_STATUS, Out().byte(2));   // 16:9
        reply(VIDEO_NORM, OP_STATUS, Out().byte(19));     // PAL
        reply(MENUE_LANGUAGE, OP_STATUS, Out().word(menu_language));
        reply(MENU_SHOW, OP_STATUS, Out().byte(dvd_title() == 0 && mp ? 1 : 0));
        reply(NO_VIDEO_STREAM, OP_STATUS, Out().byte(0));
    }

    void status_of(int fkt, const std::vector<uint8_t>& d) {
        switch (fkt) {
            case DECK_STATUS: deck_status(); break;
            case DECK_EVENT: if (!disc.empty()) deck_event(); break;
            case MEDIA_EVENT: media_event(); break;
            case TITLE_POSITION: title_position(); break;
            case CHAPTER_POSITION: chapter_position(); break;
            case AVAILABLE_TITLES: available_titles(); break;
            case AVAILABLE_CHAPTERS: available_chapters(word_at(d, 0)); break;
            case TIME_INFORMATION: time_information(); break;
            case TIME_POSITION: time_position(); break;
            case AUDIO_STREAM_NUMBER: stream(AUDIO_STREAM_NUMBER, audio_stream()); break;
            case SUBTITLE_STREAM_NUMBER: stream(SUBTITLE_STREAM_NUMBER, mp ? std::max(0, g_vlc.get_spu(mp)) : 0); break;
            case MENUE_LANGUAGE: reply(MENUE_LANGUAGE, OP_STATUS, Out().word(menu_language)); break;
            case SCREEN_FORMAT: reply(SCREEN_FORMAT, OP_STATUS, Out().byte(2)); break;
            case VIDEO_NORM: reply(VIDEO_NORM, OP_STATUS, Out().byte(19)); break;
            case MENU_SHOW: reply(MENU_SHOW, OP_STATUS, Out().byte(dvd_title() == 0 && mp ? 1 : 0)); break;
            case NO_VIDEO_STREAM: reply(NO_VIDEO_STREAM, OP_STATUS, Out().byte(0)); break;
            default: break;
        }
    }

    // ---- commands

    void set_deck(int v) {
        switch (v) {
            case DECK_PLAY:
                search = 0;
                if (open()) {
                    g_vlc.set_rate(mp, 1.0f);
                    if (state() == 4) g_vlc.set_pause(mp, 0);
                    else if (state() != 3) g_vlc.play(mp);
                }
                deck = DECK_PLAY;
                break;
            case DECK_PAUSE:
            case DECK_PRESTOP:
                if (mp) g_vlc.set_pause(mp, 1);
                deck = v == DECK_PAUSE ? DECK_PAUSE : DECK_STOP;
                break;
            case DECK_STOP:
                if (mp) g_vlc.stop(mp);
                deck = DECK_STOP;
                break;
            case DECK_FF:
                search = 4;
                if (mp) g_vlc.set_rate(mp, 4.0f);
                deck = DECK_FF;
                break;
            case DECK_FR:
                search = -4;
                deck = DECK_FR;
                break;
            default:
                log("DVD: deck status " + std::to_string(v) + " not handled");
                break;
        }
        deck_status();
    }

    void play_title(int t, int chapter) {
        if (!open()) return;
        if (state() != 3 && state() != 4) g_vlc.play(mp);
        read_titles();
        if (t >= 1 && t <= static_cast<int>(titles.size())) g_vlc.set_title(mp, titles[t - 1]);
        if (chapter >= 1) g_vlc.set_chapter(mp, chapter - 1);
        deck = DECK_PLAY;
    }

    void interact(int action) {
        if (!mp) return;
        switch (action) {
            case 0: case 1: case 13: g_vlc.set_title(mp, 0); break;   // title, root, chapter menu: the disc's menu
            case 2: g_vlc.navigate(mp, 0); break;                     // enter
            case 3: g_vlc.navigate(mp, 1); break;                     // up
            case 4: g_vlc.navigate(mp, 2); break;                     // down
            case 6: g_vlc.navigate(mp, 3); break;                     // left
            case 5: g_vlc.navigate(mp, 4); break;                     // right
            case 7: g_vlc.navigate(mp, 5); break;                     // return: the popup menu
            default: log("DVD: video interaction " + std::to_string(action) + " not handled"); break;
        }
    }

    void handle(int fkt, int op, const std::vector<uint8_t>& d) {
        if (fkt == NOTIFICATION) {
            if (op != 0 || d.empty()) return;
            if (d[0] == 0) {
                all_statuses();                           // SetAll
            } else if (d[0] == 1) {                       // SetFunction: the listed functions
                for (size_t i = 3; i + 1 < d.size(); i += 2) status_of(word_at(d, i), {});
            }
            return;
        }
        if (op == 1) {   // Get
            status_of(fkt, d);
            return;
        }
        switch (fkt) {
            case SOURCE_ACTIVITY: {
                // the firmware switches its data source (the player's output) on (2): it plays;
                // pause (1): paused; off (0): stopped, the position kept. Confirmed with the result.
                int activity = d.size() > 1 ? d[1] : 0;
                if (activity == 2 && deck != DECK_PLAY) set_deck(DECK_PLAY);
                else if (activity == 1 && deck == DECK_PLAY) set_deck(DECK_PAUSE);
                else if (activity == 0 && deck != DECK_STOP) set_deck(DECK_PRESTOP);
                reply(SOURCE_ACTIVITY, OP_STATUS, Out().byte(d.size() > 0 ? d[0] : 1).byte(activity));
                break;
            }
            case DECK_STATUS:
                if (!d.empty()) set_deck(d[0]);
                break;
            case TITLE_POSITION:
                if (op == 3 || op == 4) play_title(std::max(1, dvd_title() + (op == 3 ? 1 : -1)), 1);
                else play_title(word_at(d, 0), 1);
                title_position();
                break;
            case CHAPTER_POSITION:
                if (mp && op == 3) g_vlc.next_chapter(mp);
                else if (mp && op == 4) g_vlc.previous_chapter(mp);
                else if (mp) g_vlc.set_chapter(mp, word_at(d, 0) - 1);
                chapter_position();
                break;
            case TIME_POSITION:
                if (mp && d.size() >= 6) {
                    // position 0: disk, chapter and title times; 1 disk, 2 chapter, 3 title time
                    int64_t ms = d[0] == 0 && d.size() >= 14 ? long_at(d, 10) : long_at(d, 2);
                    if (d[0] == 2) {
                        int64_t te, tt, ce, ct;
                        times(te, tt, ce, ct);
                        ms += te - ce;
                    }
                    g_vlc.set_time(mp, ms);
                }
                time_position();
                break;
            case VIDEO_INTERACTION:
                if (!d.empty()) interact(d[0]);
                reply(VIDEO_INTERACTION, OP_STATUS, Out());   // the result
                break;
            case AUDIO_STREAM_NUMBER: {
                int want = word_at(d, 0), n = 0;
                if (mp) {
                    track_desc* head = g_vlc.audio_tracks(mp);
                    for (track_desc* t = head; t; t = t->next)
                        if (t->id >= 0 && ++n == want) g_vlc.audio_set_track(mp, t->id);
                    if (head) g_vlc.tracks_release(head);
                }
                stream(AUDIO_STREAM_NUMBER, want);
                break;
            }
            case SUBTITLE_STREAM_NUMBER: {
                int want = word_at(d, 0), n = 0;
                if (mp) {
                    track_desc* head = g_vlc.spu_tracks(mp);
                    if (want == 0) g_vlc.set_spu(mp, -1);
                    for (track_desc* t = head; t; t = t->next)
                        if (t->id >= 0 && ++n == want) g_vlc.set_spu(mp, t->id);
                    if (head) g_vlc.tracks_release(head);
                }
                stream(SUBTITLE_STREAM_NUMBER, want);
                break;
            }
            case MENUE_LANGUAGE:
                menu_language = word_at(d, 0);
                reply(MENUE_LANGUAGE, OP_STATUS, Out().word(menu_language));
                break;
            case FAST_FW_SPEED:
            case FAST_BW_SPEED:
                reply(fkt, OP_STATUS, Out().byte(d.empty() ? 4 : d[0]));
                break;
            case NEXT_ITEM_TO_PLAY:
                // [0, 0, ItemInfo: title word, chapter word]: the title (and chapter) to play
                if (d.size() >= 6) play_title(word_at(d, 2), word_at(d, 4));
                break;
            default:
                log("DVD: fkt " + std::to_string(fkt) + " op " + std::to_string(op) + " not handled");
                break;
        }
    }

    // twice a second: changes of the deck, title, chapter, and the time each second
    // a disc just put in: started muted until libVLC has read its titles, then paused at the start
    void prepare() {
        if (!open()) return;
        g_vlc.audio_set_volume(mp, 0);
        g_vlc.play(mp);
    }

    void tick() {
        if (!mp) return;
        read_titles();
        int st = state();
        if (!prepared) {
            if (st == 3 && !titles.empty()) {
                prepared = true;
                if (deck != DECK_PLAY) {
                    g_vlc.set_pause(mp, 1);
                    g_vlc.set_time(mp, 0);
                }
                g_vlc.audio_set_volume(mp, g_dvd_heard ? volume : 0);
                available_titles();
                title_position();
                chapter_position();
                time_information();
            }
            return;
        }
        if (search < 0 && st == 3) {   // backward search: stepped back
            int64_t t = g_vlc.get_time(mp) + 500LL * search * 2;
            g_vlc.set_time(mp, std::max<int64_t>(0, t));
        }
        if (st == 6 && deck != DECK_STOP) {   // the disc's end
            deck = DECK_STOP;
            reply(MEDIA_EVENT, OP_STATUS, Out().byte(2));
        }
        if (deck != last_deck) {
            last_deck = deck;
            deck_status();
        }
        int t = dvd_title(), c = dvd_chapter();
        if (t != last_title) {
            last_title = t;
            title_position();
            reply(MENU_SHOW, OP_STATUS, Out().byte(t == 0 ? 1 : 0));
            last_chapter = -1;   // a title's chapter follows its title (the firmware's title event needs it)
        }
        if (c != last_chapter) {
            last_chapter = c;
            chapter_position();
        }
        int64_t s = g_vlc.get_time(mp) / 1000;
        if (s != last_second && st == 3) {
            last_second = s;
            time_information();
        }
    }
} g_player;

// ---- the other video inputs (TV, AUX, the rear-view camera): a picture the host chose, a video
// file or the PC's webcam (dshow://), played looping into the video layer while the firmware
// shows that input. TV and AUX come with their sound (heard at the drive's volume while the unit's
// crossbar connects the tuner's audio); the camera has none. The DVD drive's input is the DVD
// player's.

struct VideoInput {
    std::string mrl;
    libvlc_media_player_t* mp = nullptr;
    bool sound = false;

    void stop() {
        if (mp) {
            g_vlc.stop(mp);
            g_vlc.player_release(mp);
            mp = nullptr;
        }
        mrl.clear();
    }

    void loudness(int volume) {
        if (mp) g_vlc.audio_set_volume(mp, sound ? volume : 0);
    }

    void show(const std::string& what, bool heard, int volume) {
        sound = heard;
        if (what == mrl && mp) { loudness(volume); return; }
        stop();
        if (what.empty() || what == "-" || !g_vlc.load()) return;
        libvlc_media_t* m = what.find("://") != std::string::npos ? g_vlc.media_new_location(g_vlc.inst, what.c_str())
                                                                   : g_vlc.media_new_path(g_vlc.inst, what.c_str());
        if (!m) return;
        g_vlc.media_add_option(m, ":input-repeat=65535");
        if (what.rfind("dshow://", 0) == 0) g_vlc.media_add_option(m, ":no-audio");   // the camera
        mp = g_vlc.player_new_from_media(m);
        g_vlc.media_release(m);
        if (!mp) return;
        g_vlc.set_hwnd(mp, video_window());
        g_vlc.video_set_mouse_input(mp, 0);
        g_vlc.video_set_key_input(mp, 0);
        loudness(volume);
        g_vlc.play(mp);
        mrl = what;
        log("video input: " + what + (sound ? " (with sound)" : ""));
    }
} g_input;

// ---- the CD player

void cdreply(int fkt, int op, const Out& o) {
    std::string hex;
    char h[3];
    for (uint8_t c : o.b) {
        snprintf(h, sizeof h, "%02x", c);
        hex += h;
    }
    if (g_send) g_send("cdmost " + std::to_string(fkt) + " " + std::to_string(op) + " " + hex);
}

const int TRACK_POSITION = 514, RANDOM = 1104, SCAN = 1105, REPEAT = 1106, NEXT_TRACK = 1107, SINGLE_TRACK_MODE = 1112,
          MEDIA_INFO_DETAIL = 1299, AUDIO_DISK_INFO_DETAIL = 1312;
const int MEDIA_NORMAL = 0, MEDIA_END = 2;

std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}
std::string narrow(const std::wstring& w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

struct CdTrack {
    std::string title, path;   // path: the file (a folder's track); empty: the drive's track
    int number = 0;            // the disc's track number
    int64_t begin = 0, length = 0;   // ms
};

// an audio file's length (Media Foundation's source: its presentation's duration), ms
int64_t file_length(const std::string& path) {
    IMFSourceResolver* res = nullptr;
    IUnknown* src = nullptr;
    IMFMediaSource* ms = nullptr;
    IMFPresentationDescriptor* pd = nullptr;
    MF_OBJECT_TYPE type = MF_OBJECT_INVALID;
    UINT64 d = 0;
    if (SUCCEEDED(MFCreateSourceResolver(&res)) &&
        SUCCEEDED(res->CreateObjectFromURL(wide(path).c_str(), MF_RESOLUTION_MEDIASOURCE, nullptr, &type, &src)) &&
        SUCCEEDED(src->QueryInterface(IID_PPV_ARGS(&ms))) && SUCCEEDED(ms->CreatePresentationDescriptor(&pd)))
        pd->GetUINT64(MF_PD_DURATION, &d);
    if (pd) pd->Release();
    if (ms) { ms->Shutdown(); ms->Release(); }
    if (src) src->Release();
    if (res) res->Release();
    return static_cast<int64_t>(d / 10000);
}

// a real drive's audio tracks from its table of contents (data tracks left out)
bool read_toc(const std::string& drive, std::vector<CdTrack>& out) {
    std::wstring dev = L"\\\\.\\" + wide(drive.substr(0, 2));
    HANDLE h = CreateFileW(dev.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CDROM_TOC toc{};
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_CDROM_READ_TOC, nullptr, 0, &toc, sizeof toc, &got, nullptr);
    CloseHandle(h);
    if (!ok) return false;
    auto ms = [](const TRACK_DATA& t) { return (int64_t(t.Address[1]) * 60 + t.Address[2]) * 1000 + t.Address[3] * 1000 / 75; };
    int n = toc.LastTrack - toc.FirstTrack + 1;
    for (int i = 0; i < n && i < MAXIMUM_NUMBER_TRACKS - 1; i++) {
        const TRACK_DATA& t = toc.TrackData[i];
        if (t.Control & 4) continue;   // data
        CdTrack k;
        k.number = t.TrackNumber;
        k.begin = ms(t);
        k.length = ms(toc.TrackData[i + 1]) - k.begin;
        k.title = "Track " + std::to_string(k.number);
        out.push_back(k);
    }
    return !out.empty();
}

// a folder's audio files, in name order, as tracks one after the other
bool read_folder(const std::string& folder, std::vector<CdTrack>& out) {
    static const wchar_t* const kExt[] = {L".mp3", L".wav", L".wma", L".flac", L".m4a", L".aac", L".ogg", L".opus"};
    std::vector<std::wstring> names;
    WIN32_FIND_DATAW f;
    HANDLE h = FindFirstFileW((wide(folder) + L"\\*").c_str(), &f);
    if (h == INVALID_HANDLE_VALUE) return false;
    do {
        if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::wstring n = f.cFileName;
        size_t dot = n.rfind(L'.');
        if (dot == std::wstring::npos) continue;
        std::wstring e = n.substr(dot);
        for (wchar_t& c : e) c = towlower(c);
        for (const wchar_t* k : kExt)
            if (e == k) { names.push_back(n); break; }
    } while (FindNextFileW(h, &f));
    FindClose(h);
    std::sort(names.begin(), names.end(), [](const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) < 0; });
    int64_t at = 2000;   // as on a disc: the first track two seconds in
    for (const std::wstring& n : names) {
        CdTrack k;
        k.path = folder + (folder.back() == '\\' ? "" : "\\") + narrow(n);
        k.number = static_cast<int>(out.size()) + 1;
        k.title = narrow(n.substr(0, n.rfind(L'.')));
        k.begin = at;
        k.length = std::max<int64_t>(1000, file_length(k.path));
        at += k.length;
        out.push_back(k);
        if (out.size() == 99) break;
    }
    return !out.empty();
}

struct CdPlayer {
    std::string disc;                 // the drive (D:\) or folder; "" = no audio CD
    bool drive = false;
    std::vector<CdTrack> tracks;
    libvlc_media_player_t* mp = nullptr;
    int cur = 1;                      // the track (its number)
    int deck = DECK_STOP;
    int next = 0;                     // the next track to play (0: the following one)
    int single = 0, repeat = 0, random = 0, scan = 0;
    int volume = 50;
    int search = 0;
    int last_track = -1, last_deck = -1;
    int64_t last_second = -1;

    int first() const { return tracks.empty() ? 0 : tracks.front().number; }
    int last() const { return tracks.empty() ? 0 : tracks.back().number; }
    const CdTrack* track(int n) const {
        for (const CdTrack& k : tracks) if (k.number == n) return &k;
        return nullptr;
    }
    int64_t play_time() const { return tracks.empty() ? 0 : tracks.back().begin + tracks.back().length - tracks.front().begin; }
    int64_t disk_id() const {   // the disc's identity: its tracks' layout
        int64_t id = static_cast<int64_t>(tracks.size());
        for (const CdTrack& k : tracks) id = id * 31 + k.length;
        return id & 0x7FFFFFFF;
    }

    bool load(const std::string& path) {
        close();
        tracks.clear();
        disc = path;
        drive = path.size() <= 3 && path.size() >= 2 && path[1] == ':';
        bool ok = drive ? read_toc(path, tracks) : read_folder(path, tracks);
        if (!ok) {
            log("CD: no audio tracks in " + path);
            disc.clear();
            return false;
        }
        cur = first();
        log("CD: " + path + ": " + std::to_string(tracks.size()) + " tracks, " + std::to_string(play_time() / 1000) + " s");
        return true;
    }

    void close() {
        if (mp) {
            g_vlc.stop(mp);
            g_vlc.player_release(mp);
            mp = nullptr;
        }
        deck = DECK_STOP;
        search = 0;
        last_track = last_deck = -1;
        last_second = -1;
    }

    // track n from its start (or at ms in it), playing unless paused is wanted
    bool start(int n, int64_t at = 0, bool play = true) {
        const CdTrack* k = track(n);
        if (!k || !g_vlc.load()) return false;
        if (mp) {
            g_vlc.stop(mp);
            g_vlc.player_release(mp);
            mp = nullptr;
        }
        libvlc_media_t* m = nullptr;
        if (k->path.empty()) {
            std::string mrl = "cdda:///" + disc.substr(0, 2) + "/";
            m = g_vlc.media_new_location(g_vlc.inst, mrl.c_str());
            if (m) g_vlc.media_add_option(m, (":cdda-track=" + std::to_string(k->number)).c_str());
        } else {
            m = g_vlc.media_new_path(g_vlc.inst, k->path.c_str());
        }
        if (!m) return false;
        mp = g_vlc.player_new_from_media(m);
        g_vlc.media_release(m);
        if (!mp) return false;
        g_vlc.audio_set_volume(mp, g_cd_heard ? volume : 0);
        cur = n;
        g_vlc.play(mp);
        if (at > 0) g_vlc.set_time(mp, at);
        if (!play) g_vlc.set_pause(mp, 1);
        return true;
    }

    int state() const { return mp ? g_vlc.get_state(mp) : 0; }
    int64_t track_ms() const { return mp ? std::max<int64_t>(0, g_vlc.get_time(mp)) : 0; }
    int64_t disk_ms() const {
        const CdTrack* k = track(cur);
        return (k ? k->begin : 0) + track_ms();
    }

    // ---- statuses
    void deck_status() { cdreply(DECK_STATUS, OP_STATUS, Out().byte(deck)); }
    void track_position() { cdreply(TRACK_POSITION, OP_STATUS, Out().word(disc.empty() ? 0 : cur)); }
    void time_position() { cdreply(TIME_POSITION, OP_STATUS, Out().byte(0).byte(0).lng(disk_ms()).lng(track_ms())); }
    void next_track() { cdreply(NEXT_TRACK, OP_STATUS, Out().byte(0).byte(0).word(next).byte(0).byte(0)); }
    void media_info() {
        Out o;
        o.byte(0).byte(0);
        if (!disc.empty()) o.str("Audio CD").byte(1).byte(1).word(first()).word(last()).lng(play_time());
        cdreply(MEDIA_INFO, OP_STATUS, o);
    }
    void media_info_detail() {
        Out o;
        o.byte(0).byte(0);
        if (!disc.empty())
            o.str("Audio CD").byte(1).byte(1).word(first()).word(last()).lng(play_time()).lng(disk_id()).str("").str("");
        cdreply(MEDIA_INFO_DETAIL, OP_STATUS, o);
    }
    void audio_disk_info_detail() {
        Out o;
        o.byte(0).byte(0);
        for (const CdTrack& k : tracks) o.str(k.title).lng(k.length).word(k.number).str("").lng(k.begin);
        cdreply(AUDIO_DISK_INFO_DETAIL, OP_STATUS, o);
    }

    void all_statuses() {
        if (disc.empty()) return;
        cdreply(DECK_EVENT, OP_STATUS, Out().byte(0));
        cdreply(MEDIA_EVENT, OP_STATUS, Out().byte(MEDIA_NORMAL));
        deck_status();
        media_info();
        media_info_detail();
        track_position();
        time_position();
        next_track();
        cdreply(SINGLE_TRACK_MODE, OP_STATUS, Out().byte(single));
        cdreply(REPEAT, OP_STATUS, Out().byte(repeat));
        cdreply(RANDOM, OP_STATUS, Out().byte(random));
        cdreply(SCAN, OP_STATUS, Out().byte(scan));
    }

    void status_of(int fkt) {
        switch (fkt) {
            case DECK_STATUS: deck_status(); break;
            case DECK_EVENT: if (!disc.empty()) cdreply(DECK_EVENT, OP_STATUS, Out().byte(0)); break;
            case MEDIA_EVENT: cdreply(MEDIA_EVENT, OP_STATUS, Out().byte(MEDIA_NORMAL)); break;
            case TRACK_POSITION: track_position(); break;
            case TIME_POSITION: time_position(); break;
            case NEXT_TRACK: next_track(); break;
            case MEDIA_INFO: media_info(); break;
            case MEDIA_INFO_DETAIL: media_info_detail(); break;
            case AUDIO_DISK_INFO_DETAIL: audio_disk_info_detail(); break;
            case SINGLE_TRACK_MODE: cdreply(SINGLE_TRACK_MODE, OP_STATUS, Out().byte(single)); break;
            case REPEAT: cdreply(REPEAT, OP_STATUS, Out().byte(repeat)); break;
            case RANDOM: cdreply(RANDOM, OP_STATUS, Out().byte(random)); break;
            case SCAN: cdreply(SCAN, OP_STATUS, Out().byte(scan)); break;
            default: break;
        }
    }

    // ---- commands
    void set_deck(int v) {
        switch (v) {
            case DECK_PLAY:
                search = 0;
                if (mp && state() == 4) g_vlc.set_pause(mp, 0);
                else if (!mp || state() != 3) start(cur);
                if (mp) g_vlc.set_rate(mp, 1.0f);
                deck = DECK_PLAY;
                break;
            case DECK_PAUSE:
            case DECK_PRESTOP:
                if (mp) g_vlc.set_pause(mp, 1);
                deck = v == DECK_PAUSE ? DECK_PAUSE : DECK_STOP;
                break;
            case DECK_STOP:
                if (mp) { g_vlc.stop(mp); g_vlc.player_release(mp); mp = nullptr; }
                deck = DECK_STOP;
                break;
            case DECK_FF:
                search = 4;
                if (mp) g_vlc.set_rate(mp, 4.0f);
                deck = DECK_FF;
                break;
            case DECK_FR:
                search = -4;
                deck = DECK_FR;
                break;
            case 50: go(cur + 1); break;   // next title
            case 51: go(cur - 1); break;   // previous title
            default: log("CD: deck status " + std::to_string(v) + " not handled"); break;
        }
        deck_status();
    }

    void go(int n) {
        if (n < first()) n = first();
        if (n > last()) n = last();
        bool play = deck == DECK_PLAY || deck == DECK_FF || deck == DECK_FR;
        start(n, 0, play);
        if (!play) deck = DECK_PAUSE;
        track_position();
    }

    void seek_disk(int64_t ms) {
        for (const CdTrack& k : tracks)
            if (ms >= k.begin && ms < k.begin + k.length) {
                if (k.number != cur || !mp) start(k.number, ms - k.begin, deck == DECK_PLAY);
                else g_vlc.set_time(mp, ms - k.begin);
                return;
            }
    }

    void handle(int fkt, int op, const std::vector<uint8_t>& d) {
        if (fkt == NOTIFICATION) {
            if (op != 0 || d.empty()) return;
            if (d[0] == 0) all_statuses();
            else if (d[0] == 1)
                for (size_t i = 3; i + 1 < d.size(); i += 2) status_of(word_at(d, i));
            return;
        }
        if (op == 1) {
            status_of(fkt);
            return;
        }
        switch (fkt) {
            case SOURCE_ACTIVITY: {
                int activity = d.size() > 1 ? d[1] : 0;
                if (activity == 2 && deck != DECK_PLAY) set_deck(DECK_PLAY);
                else if (activity == 1 && deck == DECK_PLAY) set_deck(DECK_PAUSE);
                else if (activity == 0 && deck != DECK_STOP) set_deck(DECK_PRESTOP);
                cdreply(SOURCE_ACTIVITY, OP_STATUS, Out().byte(d.size() > 0 ? d[0] : 1).byte(activity));
                break;
            }
            case DECK_STATUS:
                if (!d.empty()) set_deck(d[0]);
                break;
            case TRACK_POSITION:
                if (op == 3) go(cur + std::max(1, d.empty() ? 1 : static_cast<int>(d[0])));
                else if (op == 4) go(cur - std::max(1, d.empty() ? 1 : static_cast<int>(d[0])));
                else go(word_at(d, 0));
                break;
            case TIME_POSITION: {
                int pos = d.empty() ? 0 : d[0];
                if (op == 3 || op == 4) {   // steps of a second
                    int64_t step = (d.size() > 2 ? d[2] : 1) * 1000LL * (op == 3 ? 1 : -1);
                    seek_disk(std::max<int64_t>(first() ? track(first())->begin : 0, disk_ms() + step));
                } else if (pos == 1) {
                    seek_disk(long_at(d, 2));
                } else if (mp) {
                    g_vlc.set_time(mp, long_at(d, 2));
                }
                time_position();
                break;
            }
            case NEXT_TRACK:
                next = word_at(d, 2);
                next_track();
                break;
            case SINGLE_TRACK_MODE:
                single = d.empty() ? 0 : d[0];
                cdreply(SINGLE_TRACK_MODE, OP_STATUS, Out().byte(single));
                break;
            case REPEAT: case RANDOM: case SCAN: {
                int v = d.empty() ? 0 : d[0];
                (fkt == REPEAT ? repeat : fkt == RANDOM ? random : scan) = v;
                cdreply(fkt, OP_STATUS, Out().byte(v));
                break;
            }
            default:
                log("CD: fkt " + std::to_string(fkt) + " op " + std::to_string(op) + " not handled");
                break;
        }
    }

    // a track's end: the next one (the one asked for, or the following), or the disc's end
    void track_ended() {
        if (single) {
            cdreply(MEDIA_EVENT, OP_STATUS, Out().byte(MEDIA_END));
            deck = DECK_STOP;
            return;
        }
        int n = next > 0 ? next : cur + 1;
        next = 0;
        if (repeat == 1) n = cur;
        if (n > last()) {
            if (repeat == 2) n = first();
            else {
                deck = DECK_STOP;
                cdreply(MEDIA_EVENT, OP_STATUS, Out().byte(MEDIA_END));
                if (mp) { g_vlc.player_release(mp); mp = nullptr; }
                cur = first();
                return;
            }
        }
        start(n);
        next_track();
    }

    void tick() {
        if (disc.empty()) return;
        int st = state();
        if (search < 0 && st == 3) g_vlc.set_time(mp, std::max<int64_t>(0, g_vlc.get_time(mp) - 4000));
        if (st == 6 && deck != DECK_STOP) track_ended();
        if (deck != last_deck) { last_deck = deck; deck_status(); }
        if (cur != last_track) { last_track = cur; track_position(); }
        int64_t s = track_ms() / 1000;
        if (s != last_second && st == 3) { last_second = s; time_position(); }
    }
} g_cd;

}  // namespace

void init(std::function<void(const std::string&)> send, std::function<void(const char*)> logf) {
    g_send = std::move(send);
    g_log = std::move(logf);
}

bool command(const std::string& line) {
    std::istringstream in(line);
    std::string verb;
    in >> verb;
    if (verb == "dvd") {
        std::string path;
        std::getline(in, path);
        if (!path.empty() && path[0] == ' ') path.erase(0, 1);
        bool had = !g_player.disc.empty();
        g_player.close();
        g_player.disc = path == "-" ? "" : path;
        if (had && g_player.disc.empty()) {   // the disc out: stopped, the disc not available
            g_player.deck_status();
            reply(MEDIA_EVENT, OP_STATUS, Out().byte(6));
            g_video_on = false;
            place_video();
        }
        log("DVD: disc " + (g_player.disc.empty() ? std::string("none") : g_player.disc));
        if (!g_player.disc.empty()) {
            g_player.deck_event();   // a disc in: normal operation
            g_player.prepare();
        }
        return true;
    }
    if (verb == "most") {
        int fkt = 0, op = 0;
        std::string hex;
        in >> fkt >> op >> hex;
        std::vector<uint8_t> d;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) d.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
        g_player.handle(fkt, op, d);
        return true;
    }
    if (verb == "video") {   // video show <x> <y> <w> <h> | video hide | video layer <0|1>
        std::string what;
        in >> what;
        if (what == "layer") {
            int on = 0;
            in >> on;
            g_layer_on = on != 0;
        } else if (what == "show") {
            in >> g_vx >> g_vy >> g_vw >> g_vh;
            if (g_vw <= 0 || g_vh <= 0) {   // no aperture given: the whole screen
                g_vx = g_vy = 0;
                g_vw = 800;
                g_vh = 480;
            }
            g_video_on = true;
        } else {
            g_video_on = false;
        }
        place_video();
        return true;
    }
    if (verb == "cd") {   // cd <drive or folder> | cd -: the audio CD in the drive, or none
        std::string path;
        std::getline(in, path);
        if (!path.empty() && path[0] == ' ') path.erase(0, 1);
        bool had = !g_cd.disc.empty();
        if (path == "-") {
            g_cd.close();
            g_cd.disc.clear();
            g_cd.tracks.clear();
            if (had) {
                g_cd.deck_status();
                cdreply(MEDIA_EVENT, OP_STATUS, Out().byte(6));   // the disc gone
            }
            log("CD: none");
        } else if (g_cd.load(path)) {
            cdreply(DECK_EVENT, OP_STATUS, Out().byte(0));
            g_cd.media_info_detail();
        }
        return true;
    }
    if (verb == "inputs") {   // inputs <dvd 0|1> <cd 0|1>: the unit's crossbar connects the drive's audio or not
        in >> g_dvd_heard >> g_cd_heard;
        if (g_player.mp && g_player.prepared) g_vlc.audio_set_volume(g_player.mp, g_dvd_heard ? g_player.volume : 0);
        if (g_cd.mp) g_vlc.audio_set_volume(g_cd.mp, g_cd_heard ? g_cd.volume : 0);
        return true;
    }
    if (verb == "videoinput") {   // videoinput <sound 0|1> <file or MRL> | videoinput 0 -
        int heard = 0;
        std::string what;
        in >> heard;
        std::getline(in, what);
        if (!what.empty() && what[0] == ' ') what.erase(0, 1);
        g_input.show(what, heard != 0, g_cd.volume);
        return true;
    }
    if (verb == "cdmost") {
        int fkt = 0, op = 0;
        std::string hex;
        in >> fkt >> op >> hex;
        std::vector<uint8_t> d;
        for (size_t i = 0; i + 1 < hex.size(); i += 2) d.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
        g_cd.handle(fkt, op, d);
        return true;
    }
    if (verb == "dvdvolume") {
        in >> g_cd.volume;
        if (g_cd.mp) g_vlc.audio_set_volume(g_cd.mp, g_cd_heard ? g_cd.volume : 0);
        g_player.volume = g_cd.volume;   // the drive's players: the same volume
        if (g_player.mp && g_player.prepared) g_vlc.audio_set_volume(g_player.mp, g_dvd_heard ? g_player.volume : 0);
        g_input.loudness(g_cd.volume);
        return true;
    }
    return false;
}

void tick() {
    g_player.tick();
    g_cd.tick();
    if (g_video_on && g_layer_on) place_video();   // follows the screen window
}

void shutdown() {
    g_player.close();
    g_cd.close();
    g_input.stop();
}

}  // namespace dvd
