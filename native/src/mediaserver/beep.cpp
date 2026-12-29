// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The beep generator. The firmware asks for a sine tone (its frequency set before) or a chime
// (a curve number) of a length. The unit's configuration names the chime curves:
//   1 confirmation, 2 fasten seat belt, 3 key in ignition, 4 cruise control inactive,
//   5 front alert, 6 sine wave 750 Hz, 7 and 8 click tests, 9 click (the touch click), 10 chime
// The sounds are made here (the real ones are in the amplifier's DSP), as 16-bit mono PCM in a
// WAV image played with PlaySound; a new beep cuts the one before off, as on the unit.
#include "beep.h"

#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <vector>

namespace beep {
namespace {

constexpr int kRate = 44100;
constexpr double kPi = 3.14159265358979323846;
int g_volume = 60;
std::vector<uint8_t> g_wav[2];   // the one playing and the next (PlaySound reads it while playing)
int g_cur = 0;

// a tone of `ms` with a soft attack and release (no clicks at the edges), added to `pcm`
void tone(std::vector<double>& pcm, double at_ms, double ms, double hz, double amp, double decay_per_s = 0) {
    size_t a = static_cast<size_t>(at_ms * kRate / 1000), n = static_cast<size_t>(ms * kRate / 1000);
    if (pcm.size() < a + n) pcm.resize(a + n, 0.0);
    size_t edge = std::min<size_t>(n / 4, kRate / 200);   // 5 ms
    for (size_t i = 0; i < n; ++i) {
        double t = static_cast<double>(i) / kRate;
        double env = decay_per_s > 0 ? std::exp(-decay_per_s * t) : 1.0;
        if (edge && i < edge) env *= static_cast<double>(i) / edge;
        if (edge && n - i < edge) env *= static_cast<double>(n - i) / edge;
        pcm[a + i] += amp * env * std::sin(2 * kPi * hz * t);
    }
}

// a click: a short damped burst
void click(std::vector<double>& pcm, double hz, double ms) {
    tone(pcm, 0, ms, hz, 0.9, 900);
    tone(pcm, 0, ms, hz * 2.7, 0.3, 1600);
}

std::vector<double> chime(int curve, int ms) {
    std::vector<double> p;
    double len = std::max(30, ms);
    switch (curve) {
        case 1: tone(p, 0, std::min(len, 120.0), 1000, 0.6); break;                     // confirmation
        case 2:                                                                          // fasten seat belt
            for (int k = 0; k < 3; ++k) tone(p, k * len / 3, len / 3 * 0.8, 760, 0.6, 6);
            break;
        case 3:                                                                          // key in ignition
            for (double t = 0; t + 60 <= len; t += 120) tone(p, t, 60, 1600, 0.5);
            break;
        case 4:                                                                          // cruise control off
            tone(p, 0, len / 2, 880, 0.55);
            tone(p, len / 2, len / 2, 660, 0.55);
            break;
        case 5:                                                                          // front alert
            for (double t = 0; t + 50 <= len; t += 90) tone(p, t, 50, 2000, 0.6);
            break;
        case 6: tone(p, 0, len, 750, 0.6); break;                                       // 750 Hz
        case 7: click(p, 1800, std::min(len, 40.0)); break;
        case 8: click(p, 2600, std::min(len, 40.0)); break;
        case 9: click(p, 2200, std::min(len, 30.0)); break;                             // the touch click
        default:                                                                         // chime: ding-dong
            tone(p, 0, len * 0.6, 659, 0.55, 5);
            tone(p, len * 0.35, len * 0.65, 523, 0.55, 5);
            break;
    }
    return p;
}

void play(const std::vector<double>& pcm) {
    if (pcm.empty()) return;
    std::vector<uint8_t>& w = g_wav[g_cur ^= 1];
    uint32_t data = static_cast<uint32_t>(pcm.size() * 2);
    w.assign(44 + data, 0);
    auto u32 = [&](size_t at, uint32_t v) { std::memcpy(&w[at], &v, 4); };
    auto u16 = [&](size_t at, uint16_t v) { std::memcpy(&w[at], &v, 2); };
    std::memcpy(&w[0], "RIFF", 4);
    u32(4, 36 + data);
    std::memcpy(&w[8], "WAVEfmt ", 8);
    u32(16, 16);
    u16(20, 1);              // PCM
    u16(22, 1);              // mono
    u32(24, kRate);
    u32(28, kRate * 2);
    u16(32, 2);
    u16(34, 16);
    std::memcpy(&w[36], "data", 4);
    u32(40, data);
    double gain = g_volume / 100.0;
    for (size_t i = 0; i < pcm.size(); ++i) {
        double v = std::max(-1.0, std::min(1.0, pcm[i] * gain));
        int16_t s = static_cast<int16_t>(std::lround(v * 32767));
        std::memcpy(&w[44 + i * 2], &s, 2);
    }
    PlaySoundA(reinterpret_cast<LPCSTR>(w.data()), nullptr, SND_MEMORY | SND_ASYNC | SND_NODEFAULT);
}

}  // namespace

bool command(const std::string& line) {
    std::istringstream in(line);
    std::string verb, kind;
    in >> verb;
    if (verb == "beep") {
        int a = 0, ms = 0;
        in >> kind >> a >> ms;
        if (kind == "sine") {
            std::vector<double> p;
            tone(p, 0, std::max(20, ms), std::max(20, std::min(a, 20000)), 0.6);
            play(p);
        } else {
            play(chime(a, ms));
        }
        return true;
    }
    if (verb == "beepstop") {
        PlaySoundA(nullptr, nullptr, 0);
        return true;
    }
    if (verb == "beepvolume") {
        in >> g_volume;
        g_volume = std::max(0, std::min(100, g_volume));
        return true;
    }
    return false;
}

}  // namespace beep
