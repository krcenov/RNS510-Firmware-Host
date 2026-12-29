// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// phoneserver: the car's phone box (VW's hands-free kit, UHV Premium) on the PC's Bluetooth. The
// host's emulation of the box (fwstub.Phone, BAP Telephone and Phonebook on MOST) talks to it over
// 127.0.0.1 in text lines; it connects to the user's phone as a hands-free kit:
//
//   the hands-free profile (HFP, its hands-free side, AT commands on RFCOMM to the phone's audio
//     gateway): the network (registration, signal, operator), the calls (+CLCC; the indicators
//     and +CLIP where the phone has no call list) and dialling, answering, hanging up, holding,
//     DTMF. The call's sound stays on the phone (Windows gives programs no SCO audio link);
//   the phonebook profile (PBAP, OBEX on RFCOMM to the phone's phonebook server): the contacts
//     and the call lists (missed, received, dialled), read once connected; the phone asks
//     whether to allow it.
//
//   to the server     hello                     the local radio and the phone's state
//                     devices [search]          the known (paired) devices; with search, the ones in range too
//                     connect <address>         the phone to use (paired first if it isn't), kept connected
//                     disconnect
//                     dial <number> | answer | hangup | hold | resume | dtmf <digits> | phonebook
//   from the server   local <address>
//                     device <address> <paired 0/1> <class>\t<name> ... devices end
//                     phone connected <address>\t<name> | phone connecting <address> | phone disconnected
//                     network <registered 0/1> <signal 0..5>\t<operator>
//                     call <index 0..6> <state>\t<number>\t<name>   (BAP call states: 0 idle, 1 ringing,
//                                                                 2 active, 3 dialling, 4 held)
//                     contacts loading | contact <name>\t<number>,<type>... | contacts loaded
//                     history clear | history <missed|received|dialled>\t<name>\t<number>\t<yyyymmddhhmmss> | history end
//                     error <text>
#define NOMINMAX
#define _CRT_SECURE_NO_WARNINGS
#include <winsock2.h>
#include <ws2tcpip.h>
#include <ws2bth.h>
#include <windows.h>
#include <bluetoothapis.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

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

// ---- the host's connection

std::mutex g_client_mutex;
SOCKET g_client = INVALID_SOCKET;

void tell(const std::string& line) {
    std::lock_guard<std::mutex> lock(g_client_mutex);
    if (g_client == INVALID_SOCKET) return;
    std::string l = line + "\n";
    send(g_client, l.data(), static_cast<int>(l.size()), 0);
}

std::string utf8(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

std::string clean(std::string s) {   // no tabs or line ends in a field
    for (char& c : s)
        if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    return s;
}

// ---- Bluetooth addresses, services

std::string addr_text(BTH_ADDR a) {
    char b[32];
    snprintf(b, sizeof b, "%02X:%02X:%02X:%02X:%02X:%02X", static_cast<int>((a >> 40) & 0xFF), static_cast<int>((a >> 32) & 0xFF),
             static_cast<int>((a >> 24) & 0xFF), static_cast<int>((a >> 16) & 0xFF), static_cast<int>((a >> 8) & 0xFF),
             static_cast<int>(a & 0xFF));
    return b;
}

bool parse_addr(const std::string& s, BTH_ADDR* out) {
    unsigned v[6];
    if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) != 6) return false;
    BTH_ADDR a = 0;
    for (unsigned x : v) a = (a << 8) | (x & 0xFF);
    *out = a;
    return true;
}

GUID service(unsigned short uuid16) {   // a 16-bit service class on the Bluetooth base UUID
    GUID g = {0x00000000, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
    g.Data1 = uuid16;
    return g;
}

const unsigned short kHandsfreeGateway = 0x111F, kPhonebookServer = 0x112F;

std::string local_address() {
    BLUETOOTH_FIND_RADIO_PARAMS p = {sizeof p};
    HANDLE radio = nullptr;
    HBLUETOOTH_RADIO_FIND f = BluetoothFindFirstRadio(&p, &radio);
    if (!f) return "";
    BLUETOOTH_RADIO_INFO info = {sizeof info};
    std::string a;
    if (BluetoothGetRadioInfo(radio, &info) == ERROR_SUCCESS) a = addr_text(info.address.ullLong);
    CloseHandle(radio);
    BluetoothFindRadioClose(f);
    return a;
}

bool device_info(BTH_ADDR a, BLUETOOTH_DEVICE_INFO* d) {
    *d = {};
    d->dwSize = sizeof *d;
    d->Address.ullLong = a;
    return BluetoothGetDeviceInfo(nullptr, d) == ERROR_SUCCESS;
}

void list_devices(bool search) {
    BLUETOOTH_DEVICE_SEARCH_PARAMS p = {sizeof p};
    p.fReturnAuthenticated = TRUE;
    p.fReturnRemembered = TRUE;
    p.fReturnConnected = TRUE;
    p.fReturnUnknown = search;
    p.fIssueInquiry = search;
    p.cTimeoutMultiplier = search ? 6 : 0;   // 6 x 1.28 s
    BLUETOOTH_DEVICE_INFO d = {sizeof d};
    HBLUETOOTH_DEVICE_FIND f = BluetoothFindFirstDevice(&p, &d);
    int n = 0;
    if (f) {
        do {
            char head[96];
            snprintf(head, sizeof head, "device %s %d %lu", addr_text(d.Address.ullLong).c_str(), d.fAuthenticated ? 1 : 0,
                     static_cast<unsigned long>(d.ulClassofDevice));
            tell(std::string(head) + "\t" + clean(utf8(d.szName)));
            n++;
            d = {};
            d.dwSize = sizeof d;
        } while (BluetoothFindNextDevice(f, &d));
        BluetoothFindDeviceClose(f);
    }
    logf("devices: %d%s\n", n, search ? " (searched)" : "");
    tell("devices end");
}

/** Pairs with the device (Windows asks the user to confirm the code). */
bool pair(BTH_ADDR a) {
    BLUETOOTH_DEVICE_INFO d;
    if (device_info(a, &d) && d.fAuthenticated) return true;
    logf("pairing with %s\n", addr_text(a).c_str());
    DWORD r = BluetoothAuthenticateDeviceEx(nullptr, nullptr, &d, nullptr, MITMProtectionRequiredGeneralBonding);
    logf("pairing: %lu\n", static_cast<unsigned long>(r));
    return r == ERROR_SUCCESS || r == ERROR_NO_MORE_ITEMS;
}

SOCKET rfcomm(BTH_ADDR a, unsigned short uuid16) {
    SOCKET s = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
    if (s == INVALID_SOCKET) return s;
    SOCKADDR_BTH sa = {};
    sa.addressFamily = AF_BTH;
    sa.btAddr = a;
    sa.serviceClassId = service(uuid16);
    sa.port = 0;   // found through the phone's service records
    if (connect(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
        logf("rfcomm %04x on %s: error %d\n", uuid16, addr_text(a).c_str(), WSAGetLastError());
        closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

// ---- the phone's state

std::mutex g_state_mutex;
std::map<std::string, std::string> g_names;   // the phonebook's numbers (their last 9 digits) -> names

std::string digits(const std::string& n) {
    std::string d;
    for (char c : n)
        if (c >= '0' && c <= '9') d += c;
    return d.size() > 9 ? d.substr(d.size() - 9) : d;
}

std::string name_of(const std::string& number) {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    auto it = g_names.find(digits(number));
    return it == g_names.end() ? "" : it->second;
}

// ---- the phonebook profile (OBEX)

bool recv_all(SOCKET s, unsigned char* p, int n) {
    while (n > 0) {
        int r = recv(s, reinterpret_cast<char*>(p), n, 0);
        if (r <= 0) return false;
        p += r;
        n -= r;
    }
    return true;
}

/** An OBEX packet: its code and the headers after the packet's fixed part (skip bytes). */
bool obex_packet(SOCKET s, unsigned char* code, std::vector<unsigned char>* rest) {
    unsigned char h[3];
    if (!recv_all(s, h, 3)) return false;
    *code = h[0];
    int len = (h[1] << 8) | h[2];
    rest->assign(len > 3 ? len - 3 : 0, 0);
    return rest->empty() || recv_all(s, rest->data(), static_cast<int>(rest->size()));
}

void put16(std::vector<unsigned char>& b, int v) {
    b.push_back(static_cast<unsigned char>(v >> 8));
    b.push_back(static_cast<unsigned char>(v));
}

bool obex_send(SOCKET s, std::vector<unsigned char> p) {
    p[1] = static_cast<unsigned char>(p.size() >> 8);
    p[2] = static_cast<unsigned char>(p.size());
    return send(s, reinterpret_cast<const char*>(p.data()), static_cast<int>(p.size()), 0) == static_cast<int>(p.size());
}

/** Walks OBEX headers: calls f(id, data) for each; returns false if malformed. */
template <class F>
void obex_headers(const std::vector<unsigned char>& b, size_t at, F f) {
    while (at < b.size()) {
        unsigned char id = b[at];
        size_t n;
        switch (id >> 6) {
            case 0: case 1:   // unicode / byte sequence: a length (with the id and length)
                if (at + 3 > b.size()) return;
                n = (b[at + 1] << 8) | b[at + 2];
                if (n < 3 || at + n > b.size()) return;
                f(id, std::vector<unsigned char>(b.begin() + at + 3, b.begin() + at + n));
                at += n;
                break;
            case 2: at += 2; break;   // a byte
            default:                  // four bytes
                if (at + 5 > b.size()) return;
                f(id, std::vector<unsigned char>(b.begin() + at + 1, b.begin() + at + 5));
                at += 5;
                break;
        }
    }
}

struct Obex {
    SOCKET s = INVALID_SOCKET;
    unsigned char conn[4] = {0, 0, 0, 0};
    bool has_conn = false;

    bool open(BTH_ADDR a) {
        s = rfcomm(a, kPhonebookServer);
        if (s == INVALID_SOCKET) return false;
        DWORD to = 60000;   // the phone may ask its user first
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof to);
        static const unsigned char target[16] = {0x79, 0x61, 0x35, 0xf0, 0xf0, 0xc5, 0x11, 0xd8,
                                                 0x09, 0x66, 0x08, 0x00, 0x20, 0x0c, 0x9a, 0x66};
        std::vector<unsigned char> p = {0x80, 0, 0, 0x10, 0x00};
        put16(p, 0x2000);                              // the largest packet we take
        p.push_back(0x46);                             // Target: the phonebook access service
        put16(p, 3 + 16);
        p.insert(p.end(), target, target + 16);
        if (!obex_send(s, p)) return false;
        unsigned char code;
        std::vector<unsigned char> rest;
        if (!obex_packet(s, &code, &rest) || code != 0xA0) {
            logf("pbap: connect refused (%02x)\n", code);
            return false;
        }
        obex_headers(rest, 4, [&](unsigned char id, const std::vector<unsigned char>& d) {
            if (id == 0xCB && d.size() == 4) {
                memcpy(conn, d.data(), 4);
                has_conn = true;
            }
        });
        return true;
    }

    /** GET of a phonebook object (telecom/pb.vcf, ...): its body. */
    bool get(const std::string& name, std::string* body) {
        std::vector<unsigned char> p = {0x83, 0, 0};
        if (has_conn) {
            p.push_back(0xCB);
            p.insert(p.end(), conn, conn + 4);
        }
        p.push_back(0x01);                             // Name, UTF-16BE with its 0
        put16(p, static_cast<int>(3 + 2 * (name.size() + 1)));
        for (char c : name) {
            p.push_back(0);
            p.push_back(static_cast<unsigned char>(c));
        }
        p.push_back(0);
        p.push_back(0);
        const char* type = "x-bt/phonebook";
        p.push_back(0x42);                             // Type
        put16(p, static_cast<int>(3 + strlen(type) + 1));
        p.insert(p.end(), type, type + strlen(type) + 1);
        // application parameters: vCard 2.1, all entries, only version, names, numbers, call times
        unsigned long long props = (1ull << 0) | (1ull << 1) | (1ull << 2) | (1ull << 7) | (1ull << 28);
        std::vector<unsigned char> ap = {0x07, 1, 0x00, 0x04, 2, 0xFF, 0xFF, 0x06, 8};
        for (int i = 7; i >= 0; i--) ap.push_back(static_cast<unsigned char>(props >> (8 * i)));
        p.push_back(0x4C);
        put16(p, static_cast<int>(3 + ap.size()));
        p.insert(p.end(), ap.begin(), ap.end());
        body->clear();
        while (true) {
            if (!obex_send(s, p)) return false;
            unsigned char code;
            std::vector<unsigned char> rest;
            if (!obex_packet(s, &code, &rest)) return false;
            obex_headers(rest, 0, [&](unsigned char id, const std::vector<unsigned char>& d) {
                if (id == 0x48 || id == 0x49) body->append(d.begin(), d.end());
            });
            if (code == 0xA0) return true;
            if (code != 0x90) {
                logf("pbap: %s refused (%02x)\n", name.c_str(), code);
                return false;
            }
            p = {0x83, 0, 0};                          // continue
            if (has_conn) {
                p.push_back(0xCB);
                p.insert(p.end(), conn, conn + 4);
            }
        }
    }

    void close() {
        if (s == INVALID_SOCKET) return;
        std::vector<unsigned char> p = {0x81, 0, 0};
        if (has_conn) {
            p.push_back(0xCB);
            p.insert(p.end(), conn, conn + 4);
        }
        obex_send(s, p);
        closesocket(s);
        s = INVALID_SOCKET;
    }
};

std::string quoted_printable(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '=' && i + 2 < s.size() + 0 && isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16));
            i += 2;
        } else {
            out += s[i];
        }
    }
    return out;
}

struct Card {
    std::string name;
    std::vector<std::pair<std::string, int>> numbers;   // number, BAP type
    std::string when;                                   // yyyymmddhhmmss
};

/** vCards (2.1 or 3.0) -> names, numbers, call times. */
std::vector<Card> parse_vcards(const std::string& text) {
    std::vector<std::string> lines;
    std::string cur;
    for (size_t i = 0; i <= text.size(); i++) {
        char c = i < text.size() ? text[i] : '\n';
        if (c == '\r') continue;
        if (c == '\n') {
            bool fold = i + 1 < text.size() && (text[i + 1] == ' ' || text[i + 1] == '\t');
            bool soft = !cur.empty() && cur.back() == '=' && cur.find("QUOTED-PRINTABLE") != std::string::npos;
            if (fold) { i++; continue; }
            if (soft) { cur.pop_back(); continue; }
            lines.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    std::vector<Card> cards;
    Card c;
    std::string n_name;
    for (const std::string& l : lines) {
        size_t colon = l.find(':');
        if (colon == std::string::npos) continue;
        std::string key = l.substr(0, colon), value = l.substr(colon + 1);
        std::string upper = key;
        for (char& ch : upper) ch = static_cast<char>(toupper(static_cast<unsigned char>(ch)));
        if (upper.find("QUOTED-PRINTABLE") != std::string::npos) value = quoted_printable(value);
        std::string field = upper.substr(0, upper.find(';'));
        if (field == "BEGIN") {
            c = Card();
            n_name.clear();
        } else if (field == "FN") {
            c.name = value;
        } else if (field == "N") {
            std::vector<std::string> parts;
            size_t at = 0;
            while (true) {
                size_t semi = value.find(';', at);
                parts.push_back(value.substr(at, semi == std::string::npos ? std::string::npos : semi - at));
                if (semi == std::string::npos) break;
                at = semi + 1;
            }
            std::string given = parts.size() > 1 ? parts[1] : "", family = parts[0];
            n_name = given.empty() ? family : family.empty() ? given : given + " " + family;
        } else if (field == "TEL") {
            int type = 0;
            if (upper.find("CELL") != std::string::npos) type = 2;
            else if (upper.find("WORK") != std::string::npos) type = 3;
            else if (upper.find("HOME") != std::string::npos) type = 1;
            std::string num;
            for (char ch : value)
                if ((ch >= '0' && ch <= '9') || ch == '+' || ch == '*' || ch == '#') num += ch;
            if (!num.empty()) c.numbers.push_back({num, type});
        } else if (field == "X-IRMC-CALL-DATETIME") {
            std::string d;
            for (char ch : value)
                if (ch >= '0' && ch <= '9') d += ch;
            if (d.size() >= 14) c.when = d.substr(0, 14);
        } else if (field == "END") {
            if (c.name.empty()) c.name = n_name;
            cards.push_back(c);
        }
    }
    return cards;
}

std::atomic<bool> g_book_busy{false};

/** Reads the contacts (unless history_only) and the call lists over PBAP. */
void read_phonebook(BTH_ADDR a, bool history_only = false) {
    if (g_book_busy.exchange(true)) return;
    Obex o;
    if (!o.open(a)) {
        logf("pbap: no phonebook access\n");
        tell("error phonebook: the phone gives no access to its contacts");
        g_book_busy = false;
        return;
    }
    std::string body;
    if (!history_only) {
        tell("contacts loading");
        int n = 0;
        if (o.get("telecom/pb.vcf", &body)) {
            std::vector<Card> cards = parse_vcards(body);
            std::map<std::string, std::string> names;
            for (size_t i = 0; i < cards.size(); i++) {
                const Card& c = cards[i];
                if (i == 0 && c.name.empty()) continue;   // the owner's card
                if (c.numbers.empty() || c.name.empty()) continue;
                std::string line = "contact\t" + clean(c.name);
                for (auto& num : c.numbers) {
                    line += "\t" + num.first + "," + std::to_string(num.second);
                    names[digits(num.first)] = c.name;
                }
                tell(line);
                n++;
            }
            std::lock_guard<std::mutex> lock(g_state_mutex);
            g_names = names;
        }
        tell("contacts loaded");
        logf("pbap: %d contacts\n", n);
    }
    tell("history clear");
    const char* lists[][2] = {{"telecom/mch.vcf", "missed"}, {"telecom/ich.vcf", "received"}, {"telecom/och.vcf", "dialled"}};
    for (auto& l : lists) {
        if (!o.get(l[0], &body)) continue;
        std::vector<Card> cards = parse_vcards(body);
        int k = 0;
        for (const Card& c : cards) {
            if (c.numbers.empty() || k >= 20) continue;
            std::string name = c.name.empty() ? name_of(c.numbers[0].first) : c.name;
            tell(std::string("history\t") + l[1] + "\t" + clean(name) + "\t" + c.numbers[0].first + "\t" + c.when);
            k++;
        }
        logf("pbap: %s: %d\n", l[1], k);
    }
    tell("history end");
    o.close();
    g_book_busy = false;
}

// ---- the hands-free profile

struct Hfp {
    SOCKET s = INVALID_SOCKET;
    BTH_ADDR addr = 0;
    std::string buf;
    std::vector<std::string> ind_names;             // the phone's indicators, in its order
    std::map<std::string, int> ind;                  // their values
    unsigned ag_features = 0;
    bool clcc_due = false;
    std::string clip_number, clip_name;              // the ringing call's caller
    std::string operator_name;
    int reported[7] = {0, 0, 0, 0, 0, 0, 0};
    int had[7] = {0, 0, 0, 0, 0, 0, 0};              // the calls at the last look (to see the last one end)

    bool write(const std::string& cmd) {
        logf("hfp > %s\n", cmd.c_str());
        std::string l = cmd + "\r";
        return send(s, l.data(), static_cast<int>(l.size()), 0) == static_cast<int>(l.size());
    }

    /** Reads one line (false: the link is gone; empty: none within the timeout). */
    bool line(std::string* out, int timeout_ms) {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            size_t nl;
            while ((nl = buf.find_first_of("\r\n")) != std::string::npos) {
                std::string l = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                if (!l.empty()) {
                    *out = l;
                    return true;
                }
            }
            auto left = std::chrono::duration_cast<std::chrono::milliseconds>(end - std::chrono::steady_clock::now()).count();
            if (left <= 0) {
                out->clear();
                return true;
            }
            fd_set r;
            FD_ZERO(&r);
            FD_SET(s, &r);
            timeval tv = {static_cast<long>(left / 1000), static_cast<long>((left % 1000) * 1000)};
            int k = select(0, &r, nullptr, nullptr, &tv);
            if (k < 0) return false;
            if (k == 0) continue;
            char chunk[1024];
            int n = recv(s, chunk, sizeof chunk, 0);
            if (n <= 0) return false;
            buf.append(chunk, n);
        }
    }

    /** Sends a command and reads up to its OK / ERROR (other lines are the phone's events). */
    bool at(const std::string& cmd, int timeout_ms = 5000) {
        if (!write(cmd)) return false;
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < end) {
            std::string l;
            if (!line(&l, 500)) return false;
            if (l.empty()) continue;
            logf("hfp < %s\n", l.c_str());
            if (l == "OK") return true;
            if (l == "ERROR" || l.rfind("+CME ERROR", 0) == 0) return true;
            event(l);
        }
        return true;
    }

    static std::vector<std::string> quoted(const std::string& l) {
        std::vector<std::string> q;
        size_t at = 0;
        while ((at = l.find('"', at)) != std::string::npos) {
            size_t e = l.find('"', at + 1);
            if (e == std::string::npos) break;
            q.push_back(l.substr(at + 1, e - at - 1));
            at = e + 1;
        }
        return q;
    }

    static std::vector<std::string> fields(const std::string& l) {
        std::vector<std::string> f;
        size_t colon = l.find(':');
        std::string v = colon == std::string::npos ? l : l.substr(colon + 1);
        std::string cur;
        bool in_q = false;
        for (char c : v) {
            if (c == '"') in_q = !in_q;
            if (c == ',' && !in_q) {
                f.push_back(cur);
                cur.clear();
            } else if (c != ' ' || in_q) {
                cur += c;
            }
        }
        f.push_back(cur);
        for (auto& x : f)
            if (x.size() >= 2 && x.front() == '"' && x.back() == '"') x = x.substr(1, x.size() - 2);
        return f;
    }

    void network() {
        int sig = ind.count("signal") ? ind["signal"] : 0;
        char b[64];
        snprintf(b, sizeof b, "network %d %d", ind.count("service") && ind["service"] ? 1 : 0, std::min(5, std::max(0, sig)));
        tell(std::string(b) + "\t" + clean(operator_name));
    }

    void event(const std::string& l) {
        if (l.rfind("+BRSF:", 0) == 0) {
            ag_features = static_cast<unsigned>(atoi(l.c_str() + 6));
        } else if (l.rfind("+CIND:", 0) == 0) {
            if (l.find('(') != std::string::npos) {     // the test answer: the names
                ind_names.clear();
                for (auto& q : quoted(l)) ind_names.push_back(q);
            } else {
                std::vector<std::string> f = fields(l);
                for (size_t i = 0; i < f.size() && i < ind_names.size(); i++) ind[ind_names[i]] = atoi(f[i].c_str());
                network();
                clcc_due = true;
            }
        } else if (l.rfind("+CIEV:", 0) == 0) {
            std::vector<std::string> f = fields(l);
            if (f.size() >= 2) {
                size_t i = static_cast<size_t>(atoi(f[0].c_str()));
                if (i >= 1 && i <= ind_names.size()) {
                    const std::string& n = ind_names[i - 1];
                    ind[n] = atoi(f[1].c_str());
                    if (n == "service" || n == "signal" || n == "roam") network();
                    if (n == "service" && ind[n]) write("AT+COPS?");
                    if (n == "call" || n == "callsetup" || n == "callheld" || n == "call_setup") clcc_due = true;
                }
            }
        } else if (l.rfind("+COPS:", 0) == 0) {
            std::vector<std::string> q = quoted(l);
            operator_name = q.empty() ? "" : q[0];
            network();
        } else if (l.rfind("+CLIP:", 0) == 0 || l.rfind("+CCWA:", 0) == 0) {
            std::vector<std::string> f = fields(l);
            clip_number = f.empty() ? "" : f[0];
            clip_name = f.size() > 4 ? f[4] : "";
            clcc_due = true;
        } else if (l == "RING") {
            clcc_due = true;
        }
    }

    void report(int i, int state, const std::string& number, const std::string& name) {
        reported[i] = state;
        std::string nm = name.empty() ? name_of(number) : name;
        tell("call " + std::to_string(i) + " " + std::to_string(state) + "\t" + clean(number) + "\t" + clean(nm));
    }

    /** The calls: the phone's list (+CLCC) if it has one, else what its indicators say. */
    void calls() {
        clcc_due = false;
        int now[7] = {0, 0, 0, 0, 0, 0, 0};
        std::string nums[7];
        if (ag_features & 0x40) {   // enhanced call status (+CLCC)
            if (!write("AT+CLCC")) return;
            auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < end) {
                std::string l;
                if (!line(&l, 500)) return;
                if (l.empty()) continue;
                logf("hfp < %s\n", l.c_str());
                if (l == "OK" || l == "ERROR") break;
                if (l.rfind("+CLCC:", 0) != 0) {
                    event(l);
                    continue;
                }
                std::vector<std::string> f = fields(l);
                if (f.size() < 5) continue;
                int idx = atoi(f[0].c_str()) - 1, st = atoi(f[2].c_str());
                if (idx < 0 || idx > 6) continue;
                static const int kState[] = {2, 4, 3, 3, 1, 1};   // active, held, dialling, alerting, incoming, waiting
                now[idx] = st >= 0 && st <= 5 ? kState[st] : 0;
                nums[idx] = f.size() > 5 ? f[5] : "";
            }
        } else {
            int call = ind["call"], setup = ind.count("callsetup") ? ind["callsetup"] : ind["call_setup"], held = ind["callheld"];
            if (setup == 1) { now[0] = 1; nums[0] = clip_number; }
            else if (setup >= 2) now[0] = 3;
            else if (call) now[0] = held == 2 ? 4 : 2;
            if (call && setup == 1) { now[0] = 2; now[1] = 1; nums[1] = clip_number; }
            if (now[0] && nums[0].empty()) nums[0] = clip_number;
        }
        for (int i = 0; i < 7; i++) {
            if (now[i] == reported[i] && now[i] == 0) continue;
            std::string name = !nums[i].empty() && nums[i] == clip_number ? clip_name : "";
            report(i, now[i], nums[i], name);
        }
        bool any = false, was = false;
        for (int i = 0; i < 7; i++) { any = any || now[i]; was = was || had[i]; had[i] = now[i]; }
        if (!any) { clip_number.clear(); clip_name.clear(); }
        if (was && !any) {   // the last call ended: the phone has logged it, read the call lists again
            BTH_ADDR a = addr;
            std::thread([a] { std::this_thread::sleep_for(std::chrono::seconds(2)); read_phonebook(a, true); }).detach();
        }
    }

    /** The service level connection: features, indicators, events on, caller ids, the operator. */
    bool connect_slc() {
        if (!at("AT+BRSF=" + std::to_string(2 | 4 | 32 | 64))) return false;   // 3-way, caller id, call status, call control
        if (!at("AT+CIND=?") || !at("AT+CIND?") || !at("AT+CMER=3,0,0,1")) return false;
        if (ag_features & 1) at("AT+CHLD=?");
        at("AT+CLIP=1");
        at("AT+CCWA=1");
        at("AT+CMEE=1");
        at("AT+COPS=3,0");
        at("AT+COPS?");
        return true;
    }
};

std::mutex g_cmd_mutex;
std::deque<std::string> g_cmds;                  // the host's call commands, for the link's thread
std::atomic<BTH_ADDR> g_want{0};                 // the phone to keep connected (0: none)
std::atomic<unsigned> g_generation{0};           // a new connect / disconnect ends the link's loop
std::condition_variable g_wake;
std::mutex g_wake_mutex;

std::string pop_cmd() {
    std::lock_guard<std::mutex> lock(g_cmd_mutex);
    if (g_cmds.empty()) return "";
    std::string c = g_cmds.front();
    g_cmds.pop_front();
    return c;
}

std::atomic<bool> g_connected{false};
std::string g_phone_line = "phone disconnected";

void phone_state(const std::string& l) {
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_phone_line = l;
    }
    tell(l);
}

/** The link to the wanted phone: connect, serve, and connect again if it's lost. */
void link_thread() {
    while (true) {
        BTH_ADDR a = g_want;
        unsigned gen = g_generation;
        if (!a) {
            std::unique_lock<std::mutex> lock(g_wake_mutex);
            g_wake.wait_for(lock, std::chrono::seconds(5), [&] { return g_generation != gen; });
            continue;
        }
        BLUETOOTH_DEVICE_INFO d;
        std::string name = device_info(a, &d) ? clean(utf8(d.szName)) : addr_text(a);
        if (!device_info(a, &d) || !d.fAuthenticated) {
            if (!pair(a)) {
                tell("error pairing with " + name + " failed");
                std::unique_lock<std::mutex> lock(g_wake_mutex);
                g_wake.wait_for(lock, std::chrono::seconds(30), [&] { return g_generation != gen; });
                continue;
            }
        }
        phone_state("phone connecting " + addr_text(a));
        Hfp h;
        h.addr = a;
        h.s = rfcomm(a, kHandsfreeGateway);
        if (h.s == INVALID_SOCKET || !h.connect_slc()) {
            if (h.s != INVALID_SOCKET) closesocket(h.s);
            phone_state("phone disconnected");
            std::unique_lock<std::mutex> lock(g_wake_mutex);
            g_wake.wait_for(lock, std::chrono::seconds(15), [&] { return g_generation != gen; });
            continue;
        }
        logf("hfp: connected to %s (%s), phone features %u\n", name.c_str(), addr_text(a).c_str(), h.ag_features);
        g_connected = true;
        phone_state("phone connected " + addr_text(a) + "\t" + name);
        h.network();
        h.calls();
        std::thread([a] { read_phonebook(a); }).detach();
        bool alive = true;
        while (alive && g_generation == gen) {
            std::string l;
            alive = h.line(&l, 200);
            if (alive && !l.empty()) {
                logf("hfp < %s\n", l.c_str());
                h.event(l);
            }
            for (std::string c; alive && !(c = pop_cmd()).empty();) {
                if (c.rfind("dial ", 0) == 0) alive = h.at("ATD" + c.substr(5) + ";");
                else if (c == "answer") alive = h.at("ATA");
                else if (c == "hangup") alive = h.at("AT+CHUP");
                else if (c == "hold") alive = h.at("AT+CHLD=2");
                else if (c == "resume") alive = h.at("AT+CHLD=2");
                else if (c.rfind("dtmf ", 0) == 0)
                    for (char k : c.substr(5)) alive = alive && h.at(std::string("AT+VTS=") + k);
                else if (c == "phonebook") std::thread([a] { read_phonebook(a); }).detach();
                h.clcc_due = true;
            }
            if (alive && h.clcc_due) h.calls();
        }
        closesocket(h.s);
        g_connected = false;
        for (int i = 0; i < 7; i++)
            if (h.reported[i]) h.report(i, 0, "", "");
        phone_state("phone disconnected");
        logf("hfp: link to %s ended\n", name.c_str());
        if (g_generation == gen) std::this_thread::sleep_for(std::chrono::seconds(3));
    }
}

void command(const std::string& c) {
    logf("host: %s\n", c.c_str());
    if (c == "hello") {
        std::string local = local_address();
        tell("local " + (local.empty() ? std::string("-") : local));
        if (local.empty()) tell("error Bluetooth is off, or the PC has no Bluetooth radio");
        std::lock_guard<std::mutex> lock(g_state_mutex);
        tell(g_phone_line);
    } else if (c == "devices" || c == "devices search") {
        bool search = c != "devices";
        if (local_address().empty()) tell("error Bluetooth is off, or the PC has no Bluetooth radio");
        std::thread([search] { list_devices(search); }).detach();
    } else if (c.rfind("connect ", 0) == 0) {
        BTH_ADDR a;
        if (!parse_addr(c.substr(8), &a)) {
            tell("error bad address");
            return;
        }
        std::string local = local_address();
        tell("local " + (local.empty() ? std::string("-") : local));
        if (local.empty()) tell("error Bluetooth is off, or the PC has no Bluetooth radio");
        g_want = a;
        g_generation++;
        g_wake.notify_all();
    } else if (c == "disconnect") {
        g_want = 0;
        g_generation++;
        g_wake.notify_all();
    } else {
        std::lock_guard<std::mutex> lock(g_cmd_mutex);
        g_cmds.push_back(c);
    }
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
        while ((nl = buf.find('\n')) != std::string::npos) {
            std::string line = buf.substr(0, nl);
            buf.erase(0, nl + 1);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!line.empty()) command(line);
        }
    }
    {
        std::lock_guard<std::mutex> lock(g_client_mutex);
        g_client = INVALID_SOCKET;
    }
    closesocket(c);
    logf("host disconnected\n");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: phoneserver <log file> <port>\n");
        return 2;
    }
    FILE* f = fopen(argv[1], "a");
    if (f) g_log = f;
    int port = atoi(argv[2]);
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
    logf("local radio: %s\n", local_address().empty() ? "none" : local_address().c_str());
    std::thread(link_thread).detach();
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    BOOL yes = TRUE;   // one server per port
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
