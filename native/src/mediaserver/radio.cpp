// Copyright (c) 2026 Kristiyan (krcenov) - RNS510 Firmware Host, https://github.com/krcenov/RNS510-Firmware-Host
// Licensed under the PolyForm Noncommercial License 1.0.0 (see LICENSE).
//
// The simulated stations' sound: a few seconds of a tone pattern synthesised per station and
// looped on a wave-out stream until the tuner's source stops or another station is tuned.
#include "radio.h"

#define NOMINMAX
#include <windows.h>
#include <mmsystem.h>

#include <cmath>
#include <cstdint>
#include <mutex>
#include <sstream>
#include <vector>

namespace radio {
namespace {

constexpr int kRate = 22050;
constexpr double kPi = 3.14159265358979323846;

std::mutex g_mutex;
HWAVEOUT g_out = nullptr;
WAVEHDR g_hdr = {};
std::vector<int16_t> g_pcm;
int g_volume = 60;
int g_pattern = -1;

double note(int semitones_from_a4) { return 440.0 * std::pow(2.0, semitones_from_a4 / 12.0); }

// Adds a tone (some partials for a softer sound, an attack and a release) at t0 for len seconds.
void tone(std::vector<double>& buf, double t0, double len, double hz, double amp, bool square = false) {
    int a = static_cast<int>(t0 * kRate), n = static_cast<int>(len * kRate);
    for (int i = 0; i < n && a + i < static_cast<int>(buf.size()); i++) {
        double t = static_cast<double>(i) / kRate;
        double env = std::min(1.0, t / 0.02) * std::min(1.0, (len - t) / 0.08);
        double v = square ? (std::sin(2 * kPi * hz * t) > 0 ? 0.6 : -0.6)
                          : std::sin(2 * kPi * hz * t) + 0.3 * std::sin(4 * kPi * hz * t) + 0.1 * std::sin(6 * kPi * hz * t);
        buf[a + i] += amp * env * v;
    }
}

// The loop of a pattern: 0..5 the FM stations, 6..8 the AM ones (narrower, with a little noise).
std::vector<int16_t> pattern(int p) {
    double secs = 4.0;
    std::vector<double> b(static_cast<size_t>(secs * kRate), 0.0);
    switch (p) {
        case 0: {   // C major arpeggio
            int ns[] = {3, 7, 10, 15, 10, 7, 3, -2};
            for (int i = 0; i < 8; i++) tone(b, i * 0.5, 0.48, note(ns[i]), 0.25);
            break;
        }
        case 1:     // a steady 440 Hz with a slow tremolo
            for (size_t i = 0; i < b.size(); i++) {
                double t = static_cast<double>(i) / kRate;
                b[i] = 0.25 * (0.75 + 0.25 * std::sin(2 * kPi * 1.0 * t)) * std::sin(2 * kPi * 440 * t);
            }
            break;
        case 2:     // two tones, back and forth
            for (int i = 0; i < 8; i++) tone(b, i * 0.5, 0.45, i % 2 ? 659.25 : 523.25, 0.25);
            break;
        case 3: {   // chords: C, A minor, F, G
            int ch[4][3] = {{3, 7, 10}, {0, 3, 7}, {-4, 0, 3}, {-2, 2, 5}};
            for (int c = 0; c < 4; c++)
                for (int k = 0; k < 3; k++) tone(b, c * 1.0, 0.98, note(ch[c][k]), 0.12);
            break;
        }
        case 4: {   // a fast A minor arpeggio
            int ns[] = {0, 3, 7, 12, 7, 3};
            for (int i = 0; i < 24; i++) tone(b, i * (secs / 24), secs / 24 - 0.01, note(ns[i % 6]), 0.22);
            break;
        }
        case 5:     // a low, soft drone
            tone(b, 0, secs, 110.0, 0.18);
            tone(b, 0, secs, 164.81, 0.12);
            break;
        default: {  // AM: a square-ish tone with a little hiss
            double hz = p == 6 ? 329.63 : p == 7 ? 392.0 : 261.63;
            for (int i = 0; i < 4; i++) tone(b, i * 1.0, 0.7, hz, 0.15, true);
            uint32_t r = 12345;
            for (double& v : b) { r = r * 1664525u + 1013904223u; v += 0.02 * ((r >> 16) / 32768.0 - 1.0); }
            break;
        }
    }
    std::vector<int16_t> out(b.size());
    for (size_t i = 0; i < b.size(); i++) out[i] = static_cast<int16_t>(std::max(-1.0, std::min(1.0, b[i])) * 30000);
    return out;
}

void stop_locked() {
    if (!g_out) return;
    waveOutReset(g_out);
    waveOutUnprepareHeader(g_out, &g_hdr, sizeof g_hdr);
    waveOutClose(g_out);
    g_out = nullptr;
    g_pattern = -1;
}

void set_volume_locked() {
    if (!g_out) return;
    DWORD v = static_cast<DWORD>(g_volume * 0xFFFF / 100);
    waveOutSetVolume(g_out, v | (v << 16));
}

void play_locked(int p) {
    if (p == g_pattern && g_out) return;
    stop_locked();
    g_pcm = pattern(p);
    WAVEFORMATEX f = {};
    f.wFormatTag = WAVE_FORMAT_PCM;
    f.nChannels = 1;
    f.nSamplesPerSec = kRate;
    f.wBitsPerSample = 16;
    f.nBlockAlign = 2;
    f.nAvgBytesPerSec = kRate * 2;
    if (waveOutOpen(&g_out, WAVE_MAPPER, &f, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        g_out = nullptr;
        return;
    }
    g_hdr = {};
    g_hdr.lpData = reinterpret_cast<LPSTR>(g_pcm.data());
    g_hdr.dwBufferLength = static_cast<DWORD>(g_pcm.size() * 2);
    g_hdr.dwFlags = WHDR_BEGINLOOP | WHDR_ENDLOOP;
    g_hdr.dwLoops = 0xFFFFFFFF;
    waveOutPrepareHeader(g_out, &g_hdr, sizeof g_hdr);
    set_volume_locked();
    waveOutWrite(g_out, &g_hdr, sizeof g_hdr);
    g_pattern = p;
}

}  // namespace

bool command(const std::string& line) {
    std::istringstream in(line);
    std::string verb, arg;
    in >> verb >> arg;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (verb == "radio") {
        if (arg == "off") stop_locked();
        else play_locked(std::atoi(arg.c_str()));
        return true;
    }
    if (verb == "radiovolume") {
        g_volume = std::max(0, std::min(100, std::atoi(arg.c_str())));
        set_volume_locked();
        return true;
    }
    return false;
}

}  // namespace radio
