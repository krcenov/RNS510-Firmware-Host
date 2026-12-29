// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The navigation's voice output (the native side of vdo.viva.synthesis.uvo.UVOPlayer): the
// firmware composes an announcement from recorded prompts of a voice image (vsi.img: written
// forms, each a sample at an offset, coded Philips MPEG-4 CELP wideband) and synthesised words,
// and hands the player a list:
//   filecontainer:<vsi.img path>#<offset>.<length>   a recorded prompt (the path left out:
//                                                    the previous image)
//   tts:<text> | tts_jsml:<text>                     words to synthesise
//   marker_open:/marker_close:/marker_empty:         markers
// No decoder for the prompts' codec is at hand, so the player says the same words: each
// prompt's written form from the image's table, the synthesised text as it is, spoken by
// Windows' speech synthesiser (SAPI) in a voice of the image's language where one is installed.
#include "voice.h"

#define NOMINMAX
#include <windows.h>
#include <sapi.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace voice {
namespace {

std::function<void(const std::string&)> g_send;
std::function<void(const char*)> g_log;

void log(const std::string& s) {
    if (g_log) g_log((s + "\n").c_str());
}

std::wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

// a voice image: its language and the written form of each sample offset
struct Vsi {
    std::string lang, country;
    std::map<uint32_t, std::string> forms;
};
std::map<std::string, Vsi> g_vsis;

const Vsi* vsi(const std::string& path) {
    auto it = g_vsis.find(path);
    if (it != g_vsis.end()) return &it->second;
    Vsi& v = g_vsis[path];
    std::ifstream in(wide(path), std::ios::binary);
    std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    size_t p = 0;
    auto str = [&]() {
        std::string s;
        while (p < b.size() && b[p]) s += static_cast<char>(b[p++]);
        p++;
        return s;
    };
    auto i32 = [&]() {
        uint32_t x = p + 3 < b.size() ? b[p] | (b[p + 1] << 8) | (b[p + 2] << 16) | (uint32_t(b[p + 3]) << 24) : 0;
        p += 4;
        return x;
    };
    if (b.size() < 8 || memcmp(b.data(), "vsii", 4) != 0) {
        log("voice: not a voice image: " + path);
        return &v;
    }
    p = 4;
    str();   // encoding
    str();   // name
    v.lang = std::string(b.begin() + p, b.begin() + p + 2);
    v.country = std::string(b.begin() + p + 2, b.begin() + p + 4);
    p += 4;
    str();   // the voice's name
    i32();   // gender
    i32();   // age
    str();   // audio format
    p += 3;  // reproduction mode, two flags
    uint32_t forms = i32(), spellings = i32(), exceptions = i32(), styles = i32();
    (void)spellings;
    (void)exceptions;
    for (uint32_t k = 0; k < styles; k++) str();
    for (uint32_t k = 0; k < forms && p < b.size(); k++) {
        str();                       // the sample's name
        std::string form = str();    // its written form
        uint32_t pos = i32();
        i32();                       // length
        v.forms[pos] = form;
    }
    log("voice: " + path + ": " + std::to_string(v.forms.size()) + " prompts, " + v.lang + "-" + v.country);
    return &v;
}

// a recorded prompt's written form ("tone_..." prompts are beeps: nothing to say)
std::string form_of(const Vsi* v, uint32_t pos) {
    auto it = v->forms.find(pos);
    if (it == v->forms.end() || it->second.compare(0, 5, "tone_") == 0) return "";
    return it->second;
}

LCID lcid(const std::string& lang, const std::string& country) {
    static const std::map<std::string, LCID> table = {
        {"deDE", 0x407}, {"enGB", 0x809}, {"enUS", 0x409}, {"frFR", 0x40C}, {"itIT", 0x410},
        {"esES", 0xC0A}, {"nlNL", 0x413}, {"ptPT", 0x816}, {"csCZ", 0x405}, {"plPL", 0x415}};
    auto it = table.find(lang + country);
    return it != table.end() ? it->second : 0;
}

ISpVoice* g_voice = nullptr;
LCID g_voice_lcid = 0xFFFF;
int g_volume = 80;

struct Request {
    int id = 0, token = 0;
    ULONG stream = 0;
};
std::vector<Request> g_speaking;

bool ensure_voice(LCID want) {
    if (!g_voice && FAILED(CoCreateInstance(CLSID_SpVoice, nullptr, CLSCTX_ALL, IID_ISpVoice, reinterpret_cast<void**>(&g_voice)))) {
        log("voice: no speech synthesiser (SAPI)");
        g_voice = nullptr;
        return false;
    }
    if (want != g_voice_lcid) {
        g_voice_lcid = want;
        wchar_t attr[32];
        swprintf(attr, 32, L"Language=%x", want);
        // the first installed voice of that language (SAPI's voice category, its tokens' attributes)
        ISpObjectToken* token = nullptr;
        ISpObjectTokenCategory* cat = nullptr;
        IEnumSpObjectTokens* tokens = nullptr;
        if (want && SUCCEEDED(CoCreateInstance(CLSID_SpObjectTokenCategory, nullptr, CLSCTX_ALL, IID_ISpObjectTokenCategory,
                                               reinterpret_cast<void**>(&cat))) &&
            SUCCEEDED(cat->SetId(SPCAT_VOICES, FALSE)) && SUCCEEDED(cat->EnumTokens(attr, nullptr, &tokens))) {
            ULONG got = 0;
            tokens->Next(1, &token, &got);
            if (!got) token = nullptr;
        }
        if (tokens) tokens->Release();
        if (cat) cat->Release();
        if (token) {
            g_voice->SetVoice(token);
            token->Release();
        } else if (want) {
            log("voice: no Windows voice for language " + std::to_string(want) + " (install one in Windows' speech settings); the default voice speaks");
        }
    }
    g_voice->SetVolume(static_cast<USHORT>(g_volume));
    return true;
}

std::string g_last_path;   // a prompt without a path: the image of the one before (in any list)

void speak(int id, int token, const std::vector<std::string>& items) {
    std::string text;
    const Vsi* v = nullptr;
    for (const std::string& it : items) {
        if (it.compare(0, 14, "filecontainer:") == 0) {
            std::string loc = it.substr(14);
            size_t hash = loc.rfind('#');
            if (hash == std::string::npos) continue;
            std::string path = loc.substr(0, hash);
            if (path.empty()) path = g_last_path;
            g_last_path = path;
            v = vsi(path);
            uint32_t pos = static_cast<uint32_t>(std::stoul(loc.substr(hash + 1)));
            std::string f = form_of(v, pos);
            if (!f.empty()) text += f + " ";
        } else if (it.compare(0, 4, "tts:") == 0) {
            text += it.substr(4) + " ";
        } else if (it.compare(0, 9, "tts_jsml:") == 0) {
            std::string s = it.substr(9), plain;   // the markup's text only
            bool tag = false;
            for (char c : s) {
                if (c == '<') tag = true;
                else if (c == '>') tag = false;
                else if (!tag) plain += c;
            }
            text += plain + " ";
        }
    }
    LCID want = v ? lcid(v->lang, v->country) : 0;
    if (text.empty() || !ensure_voice(want)) {
        g_send("uvoend " + std::to_string(id) + " " + std::to_string(token));
        return;
    }
    log("voice: \"" + text + "\"");
    Request r{id, token, 0};
    g_voice->Speak(wide(text).c_str(), SPF_ASYNC | SPF_IS_NOT_XML, &r.stream);
    g_speaking.push_back(r);
}

}  // namespace

void init(std::function<void(const std::string&)> send, std::function<void(const char*)> logf) {
    g_send = std::move(send);
    g_log = std::move(logf);
}

bool command(const std::string& line) {
    std::istringstream in(line);
    std::string verb;
    in >> verb;
    if (verb == "uvo") {   // uvo <id> <token> <item>\x1f<item>...
        int id = 0, token = 0;
        in >> id >> token;
        std::string rest;
        std::getline(in, rest);
        if (!rest.empty() && rest[0] == ' ') rest.erase(0, 1);
        std::vector<std::string> items;
        size_t s = 0, e;
        while (!rest.empty() && (e = rest.find('\x1f', s)) != std::string::npos) {
            items.push_back(rest.substr(s, e - s));
            s = e + 1;
        }
        if (s < rest.size()) items.push_back(rest.substr(s));
        speak(id, token, items);
        return true;
    }
    if (verb == "uvostop") {
        if (g_voice) g_voice->Speak(nullptr, SPF_PURGEBEFORESPEAK, nullptr);
        for (const Request& r : g_speaking) g_send("uvoend " + std::to_string(r.id) + " " + std::to_string(r.token));
        g_speaking.clear();
        return true;
    }
    if (verb == "uvovolume") {
        in >> g_volume;
        if (g_voice) g_voice->SetVolume(static_cast<USHORT>(g_volume));
        return true;
    }
    return false;
}

void tick() {
    if (!g_voice || g_speaking.empty()) return;
    SPVOICESTATUS st{};
    if (FAILED(g_voice->GetStatus(&st, nullptr))) return;
    // finished: every request whose stream number is below the one speaking, or all when done
    for (auto it = g_speaking.begin(); it != g_speaking.end();) {
        bool done = st.dwRunningState == SPRS_DONE || it->stream < st.ulCurrentStream;
        if (done) {
            g_send("uvoend " + std::to_string(it->id) + " " + std::to_string(it->token));
            it = g_speaking.erase(it);
        } else {
            ++it;
        }
    }
}

void shutdown() {
    if (g_voice) {
        g_voice->Release();
        g_voice = nullptr;
    }
}

}  // namespace voice
