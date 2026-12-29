// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// mediaserver: the unit's file players (the native side of vdo.mm.devices.fileplayer.FilePlayer:
// MP3 and WMA from the SD card, the disc and the hard disk) on Windows Media Foundation. The host
// (fwstub.Playback) talks to it over 127.0.0.1 in text lines:
//
//   to the server     open <id> <ms> <path>   the file to play (UTF-8), from <ms> (-1: the start)
//                     play <id> | pause <id> | stop <id> | close <id>
//                     seek <id> <ms>          the position
//                     mode <id> <mode> <speed> 0 play, 1/3 forward, 2/4 backward (FilePlayer.MODE_*)
//                     volume <id> <0..100>
//                     beep sine <Hz> <ms> | beep chime <curve> <ms> | beepstop   (beep.h)
//                     radio <pattern> | radio off | radiovolume <0..100>   (radio.h)
//                     uvo ... | uvostop | uvovolume   (voice.h)   most ... | dvd ...   (dvd.h)
//   from the server   opened <id> <ms>        the file is set; its length
//                     error <id> <hresult>    it can't be played
//                     playing <id> | paused <id> | stopped <id> | seeked <id> | mode <id>
//                     pos <id> <ms>           the position while playing (twice a second)
//                     end <id>                the end of the file
//
// MFPlay players deliver their events through the creating thread's message queue, so one
// thread owns every player and runs the message loop; the connection's thread hands it the
// commands.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <mfapi.h>
#include <mfplay.h>

#include "beep.h"
#include "radio.h"
#include "dvd.h"
#include "voice.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

namespace {

FILE* g_log = stderr;
std::mutex g_log_mutex;

void logf(const char* fmt, ...) {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(g_log, "%02d:%02d:%02d.%03d ", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    va_list a;
    va_start(a, fmt);
    vfprintf(g_log, fmt, a);
    va_end(a);
    fflush(g_log);
}

// the host's connection: events go out on it
SOCKET g_client = INVALID_SOCKET;
std::mutex g_client_mutex;

void send_event(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_client_mutex);
    if (g_client == INVALID_SOCKET) return;
    std::string l = line + "\n";
    send(g_client, l.data(), static_cast<int>(l.size()), 0);
    if (line.compare(0, 4, "pos ") != 0) logf("-> %s\n", line.c_str());
}

std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

const LONGLONG kMs = 10000;   // 100 ns units per millisecond

struct Player;
std::map<int, Player*> g_players;   // the player thread's

// one firmware player (FilePlayer handle) = one MFPlay player
struct Player : IMFPMediaPlayerCallback {
    int id;
    IMFPMediaPlayer* mp = nullptr;
    LONG refs = 1;
    LONGLONG start_ms = -1;     // where to start the file being opened
    bool playing = false;
    int mode = 0, speed = 0;    // FilePlayer play mode (backward search is stepped by the timer)
    LONGLONG last_pos = -1;
    float volume = 1.0f;        // kept: a player takes it only with a file set

    explicit Player(int i) : id(i) {}

    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFPMediaPlayerCallback)) {
            *ppv = static_cast<IMFPMediaPlayerCallback*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
    STDMETHODIMP_(ULONG) Release() override {
        LONG n = InterlockedDecrement(&refs);
        if (n == 0) delete this;
        return n;
    }

    std::string tag() const { return " " + std::to_string(id); }

    bool create() {
        HRESULT hr = MFPCreateMediaPlayer(nullptr, FALSE, MFP_OPTION_NONE, this, nullptr, &mp);
        if (FAILED(hr)) logf("player %d: MFPCreateMediaPlayer failed 0x%08lx\n", id, hr);
        return SUCCEEDED(hr);
    }

    void open(LONGLONG from_ms, const std::string& path) {
        playing = false;
        mode = 0;
        start_ms = from_ms;
        last_pos = -1;
        mp->ClearMediaItem();
        HRESULT hr = mp->CreateMediaItemFromURL(wide(path).c_str(), FALSE, 0, nullptr);
        if (FAILED(hr)) send_event("error" + tag() + " " + std::to_string(hr));
    }

    void seek(LONGLONG ms) {
        PROPVARIANT v;
        PropVariantInit(&v);
        v.vt = VT_I8;
        v.hVal.QuadPart = ms * kMs;
        HRESULT hr = mp->SetPosition(MFP_POSITIONTYPE_100NS, &v);
        if (FAILED(hr)) logf("player %d: seek to %lld failed 0x%08lx\n", id, ms, hr);
    }

    LONGLONG position() {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (FAILED(mp->GetPosition(MFP_POSITIONTYPE_100NS, &v))) return -1;
        LONGLONG ms = v.hVal.QuadPart / kMs;
        PropVariantClear(&v);
        return ms;
    }

    LONGLONG duration() {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (FAILED(mp->GetDuration(MFP_POSITIONTYPE_100NS, &v))) return -1;
        LONGLONG ms = static_cast<LONGLONG>(v.uhVal.QuadPart / kMs);
        PropVariantClear(&v);
        return ms;
    }

    void set_mode(int m, int s) {
        mode = m;
        speed = s;
        // forward search plays faster; backward search is stepped back by the timer
        float rate = (m == 1 || m == 3) ? (s > 1 ? static_cast<float>(s) : 4.0f) : 1.0f;
        mp->SetRate(rate);
        send_event("mode" + tag());
    }

    // twice a second: the position while playing, and the backward search's steps
    void tick() {
        if (!playing) return;
        LONGLONG ms = position();
        if (ms < 0) return;
        if (mode == 2 || mode == 4) {
            LONGLONG back = ms - 500LL * (speed > 1 ? speed : 4);
            if (back <= 0) {
                back = 0;
                set_mode(0, 0);
            }
            seek(back);
            ms = back;
        }
        if (ms / 1000 != last_pos / 1000 || last_pos < 0) send_event("pos" + tag() + " " + std::to_string(ms));
        last_pos = ms;
    }

    void STDMETHODCALLTYPE OnMediaPlayerEvent(MFP_EVENT_HEADER* e) override {
        switch (e->eEventType) {
            case MFP_EVENT_TYPE_MEDIAITEM_CREATED: {
                if (FAILED(e->hrEvent)) {
                    send_event("error" + tag() + " " + std::to_string(e->hrEvent));
                    break;
                }
                IMFPMediaItem* item = MFP_GET_MEDIAITEM_CREATED_EVENT(e)->pMediaItem;
                HRESULT hr = mp->SetMediaItem(item);
                if (FAILED(hr)) send_event("error" + tag() + " " + std::to_string(hr));
                break;
            }
            case MFP_EVENT_TYPE_MEDIAITEM_SET:
                if (FAILED(e->hrEvent)) {
                    send_event("error" + tag() + " " + std::to_string(e->hrEvent));
                    break;
                }
                if (start_ms > 0) seek(start_ms);
                mp->SetVolume(volume);
                send_event("opened" + tag() + " " + std::to_string(duration()));
                break;
            case MFP_EVENT_TYPE_PLAY:
                playing = SUCCEEDED(e->hrEvent);
                send_event((playing ? "playing" : "error") + tag() + (playing ? "" : " " + std::to_string(e->hrEvent)));
                break;
            case MFP_EVENT_TYPE_PAUSE:
                playing = false;
                send_event("paused" + tag());
                break;
            case MFP_EVENT_TYPE_STOP:
                playing = false;
                send_event("stopped" + tag());
                break;
            case MFP_EVENT_TYPE_POSITION_SET:
                send_event("seeked" + tag());
                break;
            case MFP_EVENT_TYPE_PLAYBACK_ENDED:
                playing = false;
                send_event("end" + tag());
                break;
            case MFP_EVENT_TYPE_ERROR:
                logf("player %d: error 0x%08lx\n", id, e->hrEvent);
                break;
            default:
                break;
        }
    }

    void close() {
        if (mp) {
            mp->Shutdown();
            mp->Release();
            mp = nullptr;
        }
    }
};

Player* player(int id) {
    auto it = g_players.find(id);
    if (it != g_players.end()) return it->second;
    Player* p = new Player(id);
    if (!p->create()) {
        p->Release();
        return nullptr;
    }
    g_players[id] = p;
    return p;
}

void close_all() {
    for (auto& kv : g_players) {
        kv.second->close();
        kv.second->Release();
    }
    g_players.clear();
}

// commands from the connection to the player thread
std::deque<std::string> g_commands;
std::mutex g_commands_mutex;
DWORD g_player_thread = 0;
const UINT WM_COMMANDS = WM_APP + 1, WM_CLOSE_ALL = WM_APP + 2;

void command(const std::string& line) {
    if (radio::command(line)) {   // the simulated radio stations
        logf("<- %s\n", line.c_str());
        return;
    }
    if (beep::command(line)) {   // the amplifier's beeps
        logf("<- %s\n", line.c_str());
        return;
    }
    if (voice::command(line)) {   // the navigation's voice output
        logf("<- %s\n", line.c_str());
        return;
    }
    if (dvd::command(line)) {   // the DVD player and the video layer
        logf("<- %s\n", line.c_str());
        return;
    }
    std::istringstream in(line);
    std::string verb;
    int id = 0;
    in >> verb >> id;
    if (verb != "pos") logf("<- %s\n", line.c_str());
    Player* p = player(id);
    if (!p) {
        send_event("error " + std::to_string(id) + " -1");
        return;
    }
    if (verb == "open") {
        long long from = -1;
        in >> from;
        std::string path;
        std::getline(in, path);
        if (!path.empty() && path[0] == ' ') path.erase(0, 1);
        p->open(from, path);
    } else if (verb == "play") {
        p->mp->Play();
    } else if (verb == "pause") {
        p->mp->Pause();
    } else if (verb == "stop") {
        p->mp->Stop();
    } else if (verb == "seek") {
        long long ms = 0;
        in >> ms;
        p->seek(ms);
    } else if (verb == "mode") {
        int m = 0, s = 0;
        in >> m >> s;
        p->set_mode(m, s);
    } else if (verb == "volume") {
        int v = 100;
        in >> v;
        p->volume = static_cast<float>(v) / 100.0f;
        p->mp->SetVolume(p->volume);
    } else if (verb == "close") {
        p->close();
        g_players.erase(id);
        p->Release();
    } else {
        logf("unknown command: %s\n", line.c_str());
    }
}

void player_thread() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    MFStartup(MF_VERSION);
    MSG m;
    PeekMessageW(&m, nullptr, WM_USER, WM_USER, PM_NOREMOVE);   // the thread's queue
    SetTimer(nullptr, 0, 250, nullptr);
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (m.hwnd == nullptr && m.message == WM_COMMANDS) {
            std::deque<std::string> todo;
            {
                std::lock_guard<std::mutex> lock(g_commands_mutex);
                todo.swap(g_commands);
            }
            for (const std::string& c : todo) command(c);
        } else if (m.hwnd == nullptr && m.message == WM_CLOSE_ALL) {
            close_all();
        } else if (m.hwnd == nullptr && m.message == WM_TIMER) {
            for (auto& kv : g_players) kv.second->tick();
            dvd::tick();
            voice::tick();
        } else {
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
    }
    close_all();
    dvd::shutdown();
    voice::shutdown();
    MFShutdown();
    CoUninitialize();
}

void serve(SOCKET c) {
    {
        std::lock_guard<std::mutex> lock(g_client_mutex);
        g_client = c;
    }
    logf("host connected\n");
    std::string buf;
    char chunk[4096];
    while (true) {
        int n = recv(c, chunk, sizeof chunk, 0);
        if (n <= 0) break;
        buf.append(chunk, n);
        size_t nl;
        bool any = false;
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::lock_guard<std::mutex> lock(g_commands_mutex);
            g_commands.push_back(line);
            any = true;
        }
        if (any) PostThreadMessageW(g_player_thread, WM_COMMANDS, 0, 0);
    }
    {
        std::lock_guard<std::mutex> lock(g_client_mutex);
        g_client = INVALID_SOCKET;
    }
    PostThreadMessageW(g_player_thread, WM_CLOSE_ALL, 0, 0);   // the host is gone: silence
    closesocket(c);
    logf("host disconnected\n");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: mediaserver <log file> <port>\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "a");
    if (f) g_log = f;
    int port = atoi(argv[2]);
    dvd::init(send_event, [](const char* s) { logf("%s", s); });
    voice::init(send_event, [](const char* s) { logf("%s", s); });
    std::thread players(player_thread);
    g_player_thread = GetThreadId(players.native_handle());
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE;   // one server per port: a second one fails instead of sharing it
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&yes), sizeof yes);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(static_cast<u_short>(port));
    inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);   // this machine only
    if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(s, 1) != 0) {
        logf("cannot listen on 127.0.0.1:%d (error %d)\n", port, WSAGetLastError());
        return 1;
    }
    logf("listening on 127.0.0.1:%d\n", port);
    while (true) {
        SOCKET c = accept(s, nullptr, nullptr);
        if (c == INVALID_SOCKET) break;
        serve(c);   // one host at a time
    }
    WSACleanup();
    return 0;
}
