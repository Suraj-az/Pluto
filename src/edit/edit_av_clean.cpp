// Pluto - Quick Edit audio cleanup: a measured profile of the background noise and the filters that take it away.
// The profile is part of the edit, so playback, "Listen here", drafts and exports all work from the same numbers.
#include "edit/edit_av.h"
#include <algorithm>
#include <cmath>
#include <complex>

namespace glimpse::edit::av {
namespace {
constexpr int kN = 2048;          // about 43 ms at 48 kHz
constexpr double kFloor = -160;

void Fft(std::vector<std::complex<double>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const auto step = std::polar(1., -2 * 3.14159265358979323846 / double(len));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w = 1;
            for (size_t k = 0; k < len / 2; ++k, w *= step) {
                auto u = a[i + k], v = a[i + k + len / 2] * w;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
            }
        }
    }
}

// The centres of afftdn's own 15 bands.
std::array<double, kNoiseBands> Centres() {
    std::array<double, kNoiseBands> c{};
    c[0] = 80;
    for (int i = 1; i < kNoiseBands; ++i) c[i] = std::round(1.5 * c[i - 1] + 5);
    return c;
}
} // namespace

double NoiseCutDb(int level) { return level == 1 ? 6 : level == 2 ? 12 : level == 3 ? 20 : 0; }

// Noise first, then the low cut (the profile was measured on the untouched sound).
std::wstring detail::CleanFilter(const Edits& e, int rate, bool playback) {
    if (rate <= 0) rate = 48000;
    std::wstring f;
    if (e.clean.level > 0 && e.clean.measured) {
        // One number for the whole spectrum plus an offset per band. Offsets reach 24 dB each way: bands far below the
        // loudest one keep the lowest value there is, which only means less is taken away.
        const auto& b = e.clean.bands;
        const double top = *std::max_element(b.begin(), b.end());
        const double low = std::max(*std::min_element(b.begin(), b.end()), top - 48), mid = (top + low) / 2;
        const double want = mid + 10 * std::log10(rate / 2.) + 4, nf = std::clamp(want, -80., -20.);
        std::wstring offsets;
        for (double v : b) offsets += (offsets.empty() ? L"" : L"|") + Fmt(std::clamp(v - mid + want - nf, -24., 24.), 0);
        // The filter answers two steps of 1/80 s late. Left alone, the sound would lag behind the picture and lose its end.
        const int late = rate / 80 * 2;
        f = Format(L"aformat=sample_rates=%d", rate);
        if (!playback) f += Format(L",apad=pad_len=%d", late);
        f += L",afftdn=nr=" + Fmt(NoiseCutDb(e.clean.level), 0) + L":nf=" + Fmt(nf, 1) + L":nt=c:bn=" + offsets;
        f += playback ? L",asetpts=PTS-" + Fmt(double(late) / rate, 6) + L"/TB" : Format(L",atrim=start_sample=%d,asetpts=PTS-STARTPTS", late);
    }
    if (e.clean.rumble) f += std::wstring(f.empty() ? L"" : L",") + L"highpass=f=80";
    return f;
}

bool MeasureNoise(const Source& s, double start, double seconds, Job& job, NoiseCut& out, std::wstring& err) {
    const int ch = std::clamp(s.channels, 1, 32), rate = 48000;
    seconds = std::clamp(seconds, .1, 5.);
    std::vector<char> raw;
    const size_t most = size_t(seconds * rate + rate) * ch * 4;
    auto result = RunProcess(FfmpegExe(), {L"-nostdin", L"-v", L"error", L"-ss", Fmt(start, 6), L"-t", Fmt(seconds, 6), L"-i", s.path, L"-map", L"0:a:0",
                                           L"-vn", L"-sn", L"-ac", std::to_wstring(ch), L"-ar", std::to_wstring(rate), L"-f", L"f32le", L"pipe:1"},
        [&](const char* d, size_t n) { if (raw.size() + n > most) return false; raw.insert(raw.end(), d, d + n); return true; },
        [&] { return job.Cancelled(); }, true);
    if (job.Cancelled()) return false;
    const size_t frames = raw.size() / 4 / ch;
    if (!result.Ok() || frames < size_t(kN) * 3 / 2) { err = L"Could not read enough sound to measure the noise."; return false; }
    const float* p = reinterpret_cast<const float*>(raw.data());
    std::array<double, kNoiseBands> bands;
    bands.fill(kFloor);
    const auto centres = Centres();
    double loudest = 0, windowPower = 0;
    std::vector<double> window(kN);
    for (int i = 0; i < kN; ++i) { window[i] = .5 - .5 * std::cos(2 * 3.14159265358979323846 * i / kN); windowPower += window[i] * window[i]; }
    for (int c = 0; c < ch; ++c) {   // the noisiest channel counts
        std::vector<double> power(kN / 2 + 1);
        double sum = 0;
        int blocks = 0;
        for (size_t i = 0; i < frames; ++i) { double v = p[i * ch + c]; if (!std::isfinite(v)) v = 0; sum += v * v; }
        loudest = std::max(loudest, sum / double(frames));
        for (size_t at = 0; at + kN <= frames; at += kN / 2, ++blocks) {
            std::vector<std::complex<double>> a(kN);
            for (int i = 0; i < kN; ++i) { double v = p[(at + i) * ch + c]; a[i] = (std::isfinite(v) ? v : 0) * window[i]; }
            Fft(a);
            for (int k = 0; k <= kN / 2; ++k) power[k] += std::norm(a[k]);
        }
        for (int b = 0; b < kNoiseBands; ++b) {
            double total = 0;
            int n = 0;
            const int near_ = std::clamp(int(std::lround(centres[b] * kN / rate)), 1, kN / 2);
            for (int k = 1; k <= kN / 2; ++k) {
                double f = double(k) * rate / kN;
                if (k == near_ || (f >= centres[b] / 1.22 && f < centres[b] * 1.22)) { total += power[k]; ++n; }
            }
            double density = 2 * total / std::max(1, n) / std::max(1, blocks) / windowPower / rate;
            bands[b] = std::max(bands[b], 10 * std::log10(density + 1e-16));
        }
    }
    out.measured = true;
    out.from = start;
    out.span = double(frames) / rate;
    out.rms = 10 * std::log10(loudest + 1e-16);
    for (int b = 0; b < kNoiseBands; ++b) out.bands[b] = std::round(bands[b] * 10) / 10;
    return true;
}
} // namespace glimpse::edit::av
