// Pluto media module - music analysis. See media_analysis.h for what is measured and how.
#include "media_analysis.h"
#include "media_probe.h"
#include "media_proc.h"
#include "media_pcm.h"
#include "core/registry.h"
#include "core/deps.h"
#include <algorithm>
#include <cstring>
#include <numeric>
#include <thread>

namespace glimpse::media {

namespace {

constexpr double kPi = 3.14159265358979323846;

// ===================================================================================== real FFT (power spectrum)
// n-point real FFT through an n/2-point complex radix-2 FFT. Power() fills n/2 + 1 bins with |X[k]|^2.
class RealFft {
public:
    explicit RealFft(int n) : n_(n), h_(n / 2) {
        int bits = 0;
        while ((1 << bits) < h_) ++bits;
        rev_.resize(h_);
        for (int i = 0; i < h_; ++i) {
            int r = 0;
            for (int b = 0; b < bits; ++b) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
            rev_[i] = r;
        }
        twr_.resize(h_ / 2 + 1); twi_.resize(h_ / 2 + 1);
        for (int j = 0; j <= h_ / 2; ++j) { twr_[j] = (float)std::cos(-2 * kPi * j / h_); twi_[j] = (float)std::sin(-2 * kPi * j / h_); }
        pr_.resize(h_ + 1); pi_.resize(h_ + 1);
        for (int k = 0; k <= h_; ++k) { pr_[k] = (float)std::cos(-2 * kPi * k / n_); pi_[k] = (float)std::sin(-2 * kPi * k / n_); }
        re_.resize(h_); im_.resize(h_);
    }
    int Size() const { return n_; }
    void Power(const float* in, float* out) {
        for (int i = 0; i < h_; ++i) { re_[rev_[i]] = in[2 * i]; im_[rev_[i]] = in[2 * i + 1]; }
        for (int len = 2; len <= h_; len <<= 1) {
            int half = len >> 1, step = h_ / len;
            for (int i = 0; i < h_; i += len) {
                for (int j = 0; j < half; ++j) {
                    float wr = twr_[j * step], wi = twi_[j * step];
                    int a = i + j, b = a + half;
                    float vr = re_[b] * wr - im_[b] * wi, vi = re_[b] * wi + im_[b] * wr;
                    re_[b] = re_[a] - vr; im_[b] = im_[a] - vi;
                    re_[a] += vr; im_[a] += vi;
                }
            }
        }
        for (int k = 0; k <= h_; ++k) {
            int a = k % h_, b = (h_ - k) % h_;
            float zr = re_[a], zi = im_[a], cr = re_[b], ci = -im_[b];   // Z[k], conj(Z[h-k])
            float er = 0.5f * (zr + cr), ei = 0.5f * (zi + ci);
            float dr = zr - cr, di = zi - ci;                              // O = (Z - conj) * (-i/2)
            float orr = 0.5f * di, oi = -0.5f * dr;
            float xr = er + pr_[k] * orr - pi_[k] * oi, xi = ei + pr_[k] * oi + pi_[k] * orr;
            out[k] = xr * xr + xi * xi;
        }
    }

private:
    int n_, h_;
    std::vector<int> rev_;
    std::vector<float> twr_, twi_, pr_, pi_, re_, im_;
};

std::vector<float> Hann(int n) {
    std::vector<float> w(n);
    for (int i = 0; i < n; ++i) w[i] = float(0.5 - 0.5 * std::cos(2 * kPi * i / n));
    return w;
}

// Krumhansl-Kessler key profiles (probe-tone ratings), tonic first.
const double kMajor[12] = {6.35, 2.23, 3.48, 2.33, 4.38, 4.09, 2.52, 5.19, 2.39, 3.66, 2.29, 2.88};
const double kMinor[12] = {6.33, 2.68, 3.52, 5.38, 2.60, 3.53, 2.54, 4.75, 3.98, 2.69, 3.34, 3.17};

double Pearson(const double* a, const double* b, int n) {
    double ma = 0, mb = 0;
    for (int i = 0; i < n; ++i) { ma += a[i]; mb += b[i]; }
    ma /= n; mb /= n;
    double sab = 0, saa = 0, sbb = 0;
    for (int i = 0; i < n; ++i) { sab += (a[i] - ma) * (b[i] - mb); saa += (a[i] - ma) * (a[i] - ma); sbb += (b[i] - mb) * (b[i] - mb); }
    return saa > 0 && sbb > 0 ? sab / std::sqrt(saa * sbb) : 0;
}

int Ctz32(uint32_t v) {
    int n = 0;
    while (!(v & 1u) && n < 32) { v >>= 1; ++n; }
    return n;
}

std::wstring W(const std::string& s) { return Utf8ToWide(s.c_str()); }

std::wstring Group(uint64_t v) {
    std::wstring s = std::to_wstring(v), out;
    int n = 0;
    for (auto it = s.rbegin(); it != s.rend(); ++it) {
        if (n && n % 3 == 0) out.insert(out.begin(), L',');
        out.insert(out.begin(), *it);
        ++n;
    }
    return out;
}

double Db(double lin) { return lin > 0 ? 20 * std::log10(lin) : -INFINITY; }

std::wstring DbText(double lin) {
    double d = Db(lin);
    if (!std::isfinite(d)) return L"−∞ dBFS";
    return Format(L"%.1f dBFS", d);
}

} // namespace

// ===================================================================================== the analyser
struct AudioAnalyzer::Impl {
    int rate = 0, ch = 1;
    uint64_t keyFrames = 0;          // frames in the key / tempo window
    uint64_t fed = 0;                // frames fed so far
    bool musicDone = false;

    // ---- whole-file statistics
    double sum[2] = {0, 0}, sumSq[2] = {0, 0}, peak[2] = {0, 0};
    double sLR = 0;
    double maxDiff = 0;
    bool prevClip[2] = {false, false};
    uint64_t clipped = 0, overs = 0;
    float flatV[2] = {0, 0};         // value of the current run of identical samples
    int flatRun[2] = {0, 0};
    float maxAbs[2] = {0, 0};
    uint64_t flatTops[2] = {0, 0};   // runs of >= 3 identical samples at maxAbs (reset when a higher peak comes)
    int64_t firstLoud = -1, lastLoud = -1;
    uint32_t bitMask = 0;
    bool nonInteger = false;

    // ---- key / tempo window: decimated mono (~11 kHz)
    int D = 1;                       // decimation factor
    double fsD = 0;                  // decimated rate
    std::vector<float> fir;          // anti-alias low-pass (odd length), symmetric
    std::vector<float> firHist;      // 2 * taps (double write: the newest taps are contiguous)
    int firPos = 0, firPhase = 0;
    std::vector<float> dec;          // decimated samples not yet consumed by both frame series
    uint64_t decBase = 0;            // absolute index of dec[0]
    uint64_t decTotal = 0;

    // onset strength (tempo)
    static constexpr int kOdfN = 512, kOdfHop = 128;
    std::unique_ptr<RealFft> odfFft;
    std::vector<float> odfWin, odfBuf, odfPow, odfPrev;
    uint64_t odfNext = 0;            // absolute start of the next ODF frame
    std::vector<float> odf;          // one value per frame
    int odfBins = 0;

    // pitch (key, tuning)
    int keyN = 8192, keyHop = 2048;
    std::unique_ptr<RealFft> keyFft;
    std::vector<float> keyWin, keyBuf, keyPow;
    uint64_t keyNext = 0;
    double hist[120] = {};           // pitch class histogram, 10 cent bins (bin 0 = C at A4 = 440 Hz)
    double tunC = 0, tunS = 0, tunW = 0;
    int keyFramesUsed = 0;

    // long-term spectrum at the source rate (cut-off)
    int cutN = 4096, cutHop = 11025;
    std::unique_ptr<RealFft> cutFft;
    std::vector<float> cutWin, cutRing, cutBuf, cutPow;
    std::vector<double> cutSum;
    int cutRingPos = 0, cutCount = 0;
    uint64_t cutSince = 0;
    double cutResultHz = 0;
    bool cutFull = false, cutBroadband = false;

    void Init(int r, int c, double keySeconds) {
        rate = r;
        ch = std::clamp(c, 1, 2);
        keyFrames = uint64_t(std::max(0.0, keySeconds) * r);
        D = std::max(1, (int)std::lround(r / 11025.0));
        fsD = double(r) / D;
        if (D > 1) {
            int taps = 16 * D + 1, M = taps / 2;
            double fc = 0.45 / D;
            fir.resize(taps);
            double s = 0;
            for (int n = 0; n < taps; ++n) {
                double x = n - M;
                double sinc = x == 0 ? 2 * fc : std::sin(2 * kPi * fc * x) / (kPi * x);
                double w = 0.42 - 0.5 * std::cos(2 * kPi * n / (taps - 1)) + 0.08 * std::cos(4 * kPi * n / (taps - 1));   // Blackman
                fir[n] = float(sinc * w);
                s += fir[n];
            }
            for (auto& v : fir) v = float(v / s);
            firHist.assign(size_t(taps) * 2, 0.f);
        }
        odfFft = std::make_unique<RealFft>(kOdfN);
        odfWin = Hann(kOdfN);
        odfBuf.resize(kOdfN); odfPow.resize(kOdfN / 2 + 1); odfPrev.assign(kOdfN / 2 + 1, 0.f);
        odfBins = std::min(kOdfN / 2, (int)(5000.0 / (fsD / kOdfN)));
        keyN = fsD < 6000 ? 4096 : fsD < 13000 ? 8192 : 16384;
        keyHop = keyN / 2;   // 50 % overlap: plenty for a 4-minute histogram, half the FFTs of 75 %
        keyFft = std::make_unique<RealFft>(keyN);
        keyWin = Hann(keyN);
        keyBuf.resize(keyN); keyPow.resize(keyN / 2 + 1);
        cutN = 4096;
        while (rate / double(cutN) > 12 && cutN < 32768) cutN *= 2;   // ~11 Hz bins at any rate
        cutHop = std::max(cutN, rate / 2);                              // two frames a second
        cutFft = std::make_unique<RealFft>(cutN);
        cutWin = Hann(cutN);
        cutRing.assign(cutN, 0.f); cutBuf.resize(cutN); cutPow.resize(cutN / 2 + 1); cutSum.assign(cutN / 2 + 1, 0.0);
    }

    // ---- per sample of the window: mono mix at the source rate
    void PushMono(float m) {
        // long-term spectrum
        cutRing[cutRingPos] = m;
        cutRingPos = (cutRingPos + 1) % cutN;
        if (++cutSince >= (uint64_t)cutHop && fed >= (uint64_t)cutN) { cutSince = 0; CutFrame(); }
        // decimation
        if (D == 1) { dec.push_back(m); ++decTotal; return; }
        int taps = (int)fir.size();
        firHist[firPos] = m;
        firHist[firPos + taps] = m;
        firPos = (firPos + 1) % taps;
        if (++firPhase < D) return;
        firPhase = 0;
        const float* hsrc = firHist.data() + firPos;
        float acc = 0;
        for (int j = 0; j < taps; ++j) acc += fir[j] * hsrc[j];
        dec.push_back(acc);
        ++decTotal;
    }

    void CutFrame() {
        double e = 0;
        for (int i = 0; i < cutN; ++i) {
            float v = cutRing[(cutRingPos + i) % cutN];
            cutBuf[i] = v * cutWin[i];
            e += double(v) * v;
        }
        if (e / cutN < 1e-9) return;   // silence says nothing about the spectrum
        cutFft->Power(cutBuf.data(), cutPow.data());
        for (int k = 0; k <= cutN / 2; ++k) cutSum[k] += cutPow[k];
        ++cutCount;
    }

    // Consume complete ODF / key frames from dec.
    void Frames() {
        while (odfNext + kOdfN <= decTotal) { OdfFrame(dec.data() + (odfNext - decBase)); odfNext += kOdfHop; }
        while (keyNext + (uint64_t)keyN <= decTotal) { KeyFrame(dec.data() + (keyNext - decBase)); keyNext += keyHop; }
        uint64_t keep = std::min(odfNext, keyNext);
        if (keep > decBase + 65536) {
            size_t drop = size_t(keep - decBase);
            dec.erase(dec.begin(), dec.begin() + drop);
            decBase += drop;
        }
    }

    void OdfFrame(const float* x) {
        for (int i = 0; i < kOdfN; ++i) odfBuf[i] = x[i] * odfWin[i];
        odfFft->Power(odfBuf.data(), odfPow.data());
        // Log-compressed spectral flux: the sum of the increases of every bin (onsets of notes and drums).
        const float norm = 2.f / (kOdfN / 2.f);
        float flux = 0;
        for (int k = 1; k < odfBins; ++k) {
            float l = std::log1p(1000.f * std::sqrt(odfPow[k]) * norm);
            float d = l - odfPrev[k];
            if (d > 0) flux += d;
            odfPrev[k] = l;
        }
        odf.push_back(flux);
    }

    void KeyFrame(const float* x) {
        double e = 0;
        for (int i = 0; i < keyN; ++i) { keyBuf[i] = x[i] * keyWin[i]; e += double(x[i]) * x[i]; }
        if (e / keyN < 1e-7) return;   // below ~ -70 dBFS: nothing tonal to learn
        keyFft->Power(keyBuf.data(), keyPow.data());
        const double binHz = fsD / keyN;
        int kLo = std::max(2, (int)(55 / binHz)), kHi = std::min(keyN / 2 - 2, (int)(std::min(2600.0, fsD * 0.45) / binHz));
        float mx = 0;
        for (int k = kLo; k <= kHi; ++k) mx = std::max(mx, keyPow[k]);
        if (mx <= 0) return;
        const float thr = mx * 1e-4f;   // peaks within 40 dB of the frame's strongest
        struct Pk { double f, a; };
        Pk peaks[160];
        int np = 0;
        double ampSum = 0;
        for (int k = kLo; k <= kHi && np < 160; ++k) {
            float p = keyPow[k];
            if (p < thr || p <= keyPow[k - 1] || p < keyPow[k + 1]) continue;
            // Quadratic interpolation on the log spectrum (a Hann peak is close to a parabola there).
            double a = std::log(keyPow[k - 1] + 1e-30), b = std::log(p + 1e-30), c = std::log(keyPow[k + 1] + 1e-30);
            double den = a - 2 * b + c;
            double off = den < 0 ? 0.5 * (a - c) / den : 0;
            off = std::clamp(off, -0.5, 0.5);
            double amp = std::sqrt(std::exp(b - 0.25 * (a - c) * off));
            peaks[np++] = {(k + off) * binHz, amp};
            ampSum += amp;
        }
        if (np == 0 || ampSum <= 0) return;
        ++keyFramesUsed;
        for (int i = 0; i < np; ++i) {
            double f = peaks[i].f, w = peaks[i].a / ampSum;   // every frame counts the same, loud or quiet
            double midi = 69 + 12 * std::log2(f / 440.0);
            if (f >= 80 && f <= 2500) {
                double dev = midi - std::round(midi);
                tunC += w * std::cos(2 * kPi * dev);
                tunS += w * std::sin(2 * kPi * dev);
                tunW += w;
            }
            if (f >= 60 && f <= 2100) {
                double pc = std::fmod(midi, 12.0);
                if (pc < 0) pc += 12;
                int bin = (int)std::floor(pc * 10 + 0.5) % 120;
                hist[bin] += w;
            }
        }
    }

    void Feed(const float* x, size_t frames) {
        bool window = !musicDone && fed < keyFrames;
        for (size_t i = 0; i < frames; ++i) {
            const float* f = x + i * ch;
            bool loud = false;
            for (int c = 0; c < ch; ++c) {
                float v = f[c];
                float a = std::fabs(v);
                sum[c] += v;
                sumSq[c] += double(v) * v;
                if (a > peak[c]) peak[c] = a;
                if (a > 0.001f) loud = true;
                // clipping: full-scale samples in runs of two or more
                bool clip = a >= 0.99996f;
                if (clip && prevClip[c]) clipped += 1;
                else if (clip && i + 1 < frames && std::fabs(x[(i + 1) * ch + c]) >= 0.99996f) clipped += 1;
                prevClip[c] = clip;
                if (a > 1.0001f) ++overs;
                // flat tops: >= 3 identical samples at the highest level seen so far (clipped below full scale)
                if (v == flatV[c]) {
                    if (++flatRun[c] == 3 && a >= maxAbs[c] && a > 0.01f) ++flatTops[c];
                } else {
                    flatV[c] = v;
                    flatRun[c] = 1;
                }
                if (a > maxAbs[c]) { maxAbs[c] = a; flatTops[c] = 0; }
                // bit depth: the lowest bit any sample uses (on the 32-bit integer scale)
                if (!nonInteger && a < 1.f) {
                    double s = double(v) * 2147483648.0;
                    int64_t r = (int64_t)s;   // truncation: one instruction (nearbyint is a library call)
                    if ((double)r != s) nonInteger = true;
                    else bitMask |= (uint32_t)(r < 0 ? -r : r);
                }
            }
            if (ch == 2) {
                sLR += double(f[0]) * f[1];
                double d = std::fabs(double(f[0]) - f[1]);
                if (d > maxDiff) maxDiff = d;
            }
            if (loud) {
                if (firstLoud < 0) firstLoud = int64_t(fed);
                lastLoud = int64_t(fed);
            }
            if (window && fed < keyFrames) PushMono(ch == 2 ? 0.5f * (f[0] + f[1]) : f[0]);
            ++fed;
        }
        if (window) Frames();
    }

    // ---------------------------------------------------------------- tempo
    void Tempo(MusicInfo& m) {
        const double frate = fsD / kOdfHop;
        const int M = (int)odf.size();
        if (M < frate * 8) return;   // under 8 s: no tempo
        // Detrend: subtract the local mean (+-0.5 s), keep the positive part.
        int Wd = std::max(1, (int)std::lround(frate * 0.5));
        std::vector<double> pre(M + 1, 0.0);
        for (int i = 0; i < M; ++i) pre[i + 1] = pre[i] + odf[i];
        std::vector<float> e(M);
        for (int i = 0; i < M; ++i) {
            int a = std::max(0, i - Wd), b = std::min(M, i + Wd + 1);
            double mean = (pre[b] - pre[a]) / (b - a);
            e[i] = float(std::max(0.0, odf[i] - mean));
        }
        int Lmax = std::min(M / 2, (int)std::ceil(frate * 14));
        std::vector<double> r(Lmax + 1, 0.0);
        for (int L = 0; L <= Lmax; ++L) {
            double s = 0;
            const float* a = e.data();
            const float* b = e.data() + L;
            int n = M - L;
            for (int i = 0; i < n; ++i) s += double(a[i]) * b[i];
            r[L] = s / n;
        }
        if (r[0] <= 0) return;
        for (int L = Lmax; L >= 0; --L) r[L] /= r[0];
        // Catmull-Rom interpolation of r at a fractional lag.
        auto R = [&](double x) -> double {
            if (x < 1 || x > Lmax - 2) return 0;
            int i = (int)x;
            double t = x - i, p0 = r[i - 1], p1 = r[i], p2 = r[i + 1], p3 = r[i + 2];
            return p1 + 0.5 * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
        };
        // Comb score over the first four beat multiples.
        struct C { double bpm, s; };
        std::vector<C> comb;
        for (double b = 60; b <= 200.001; b += 0.25) {
            double T = 60 * frate / b;
            if (4 * T > Lmax - 2) { comb.push_back({b, 0}); continue; }
            double s = 0;
            for (int k = 1; k <= 4; ++k) s += R(k * T);
            comb.push_back({b, s / 4});
        }
        double smax = 0, smean = 0;
        int nIn = 0;
        for (auto& c : comb) {
            smean += c.s;
            if (c.bpm >= 70 && c.bpm <= 190) { smax = std::max(smax, c.s); ++nIn; }
        }
        smean /= std::max<size_t>(1, comb.size());
        if (smax <= 0 || !nIn) return;
        // The fastest strong local maximum between 70 and 190 BPM (a click at 174 is equally periodic at 87).
        double pick = 0, pickS = 0;
        for (size_t i = 1; i + 1 < comb.size(); ++i) {
            const C& c = comb[i];
            if (c.bpm < 70 || c.bpm > 190) continue;
            if (c.s < comb[i - 1].s || c.s < comb[i + 1].s) continue;
            if (c.s >= 0.9 * smax && c.bpm > pick) { pick = c.bpm; pickS = c.s; }
        }
        if (pick <= 0) return;
        // Refine: autocorrelation peaks at up to 16 beat multiples, least squares through the origin.
        double T = 60 * frate / pick;
        double num = 0, den = 0;
        for (int k = 1; k <= 16; ++k) {
            double c = k * T;
            int lo = (int)std::floor(c) - 2, hi = (int)std::ceil(c) + 2;
            if (lo < 1 || hi >= Lmax) break;
            int best = lo;
            for (int L = lo; L <= hi; ++L) if (r[L] > r[best]) best = L;
            if (best <= lo || best >= hi || r[best] <= 0) continue;   // no peak inside the window
            double a = r[best - 1], b = r[best], cc = r[best + 1];
            double d = a - 2 * b + cc;
            double off = d < 0 ? 0.5 * (a - cc) / d : 0;
            double Lk = best + std::clamp(off, -0.5, 0.5);
            double w = b;
            num += w * k * Lk;
            den += w * k * k;
            T = num / den;   // progressive: later multiples are searched around the refined period
        }
        double bpm = 60 * frate / T;
        // Confidence: how far the comb peak stands above the average comb level.
        double conf = std::clamp((pickS - smean) / std::max(1e-6, 1 - smean) * 1.6, 0.0, 1.0);
        m.bpmConfidence = conf;
        m.bpm = conf >= 0.3 ? bpm : 0;   // chord pads changing every 2 s score ~0.23: no beat to speak of
    }

    // ---------------------------------------------------------------- key + tuning
    void Key(MusicInfo& m) {
        if (keyFramesUsed < 4 || tunW <= 0) return;
        double cents = std::atan2(tunS, tunC) / (2 * kPi) * 100;
        double chroma[12] = {};
        double shift = cents / 100;
        for (int b = 0; b < 120; ++b) {
            double v = b / 10.0 - shift;
            int pc = ((int)std::floor(v + 0.5) % 12 + 12) % 12;
            chroma[pc] += hist[b];
        }
        double total = 0, cmax = 0;
        for (double c : chroma) { total += c; cmax = std::max(cmax, c); }
        if (total <= 0) return;
        // Tonal at all? Noise and clicks spread over every pitch class (max close to the mean): no tuning, no key.
        m.tonality = cmax / (total / 12);
        if (m.tonality < 1.45) return;   // noise ~1.2, a drum pattern ~1.4, a scale ~1.6, chords > 3
        m.tuningCents = cents;
        m.a4Hz = 440.0 * std::pow(2.0, cents / 1200);
        // A key needs at least three pitch classes that matter (a lone tone or a fifth has none).
        int strong = 0;
        for (double c : chroma) strong += c >= 0.2 * cmax;
        if (strong < 3) return;
        double best = -2, second = -2;
        int bestR = -1, secondR = -1;
        bool bestMin = false, secondMin = false;
        for (int mode = 0; mode < 2; ++mode) {
            const double* prof = mode ? kMinor : kMajor;
            for (int root = 0; root < 12; ++root) {
                double rot[12];
                for (int i = 0; i < 12; ++i) rot[i] = chroma[(root + i) % 12];
                double rr = Pearson(rot, prof, 12);
                if (rr > best) { second = best; secondR = bestR; secondMin = bestMin; best = rr; bestR = root; bestMin = mode == 1; }
                else if (rr > second) { second = rr; secondR = root; secondMin = mode == 1; }
            }
        }
        if (bestR < 0 || best < 0.3) return;
        m.keyRoot = bestR;
        m.minor = bestMin;
        m.altRoot = secondR;
        m.altMinor = secondMin;
        m.keyConfidence = std::clamp(best, 0.0, 1.0) * std::clamp(0.5 + (best - second) * 5, 0.0, 1.0);
    }

    // ---------------------------------------------------------------- frequency cut-off
    void Cutoff() {
        if (cutCount < 4 || rate < 32000) return;
        const int K = cutN / 2;
        const double binHz = double(rate) / cutN, nyq = rate / 2.0;
        std::vector<double> db(K + 1), sm(K + 1);
        for (int k = 0; k <= K; ++k) db[k] = 10 * std::log10(cutSum[k] / cutCount + 1e-20);
        int Wb = std::max(1, (int)std::lround(150 / binHz));
        {
            std::vector<double> pre(K + 2, 0.0);
            for (int k = 0; k <= K; ++k) pre[k + 1] = pre[k] + cutSum[k] / cutCount;
            for (int k = 0; k <= K; ++k) {
                int a = std::max(0, k - Wb), b = std::min(K, k + Wb);
                sm[k] = 10 * std::log10((pre[b + 1] - pre[a]) / (b - a + 1) + 1e-20);
            }
        }
        auto bin = [&](double hz) { return std::clamp((int)std::lround(hz / binHz), 0, K); };
        auto meanDb = [&](double f0, double f1) {
            int a = bin(f0), b = bin(f1);
            double s = 0;
            for (int k = a; k <= b; ++k) s += cutSum[k] / cutCount;
            return 10 * std::log10(s / std::max(1, b - a + 1) + 1e-20);
        };
        double ref = meanDb(1000, 4000);
        // Highest steep edge: the level 250 Hz below it at least 25 dB over everything up to 1.5 kHz above it.
        double edge = 0, below = 0, above = 0;
        for (int k = bin(nyq - 400); k >= bin(4000); --k) {
            double f = k * binHz;
            double a = sm[bin(f - 250)];
            double b = -1e9;
            for (int j = bin(f + 250); j <= bin(std::min(nyq - 100, f + 1500)); ++j) b = std::max(b, sm[j]);
            if (a - b >= 25 && a >= ref - 60) { edge = f; below = a; above = b; break; }
        }
        if (edge > 0) {
            // The edge itself: the highest bin within +-500 Hz still within 6 dB of the level below.
            double fc = edge;
            for (int k = bin(edge + 500); k >= bin(edge - 500); --k)
                if (sm[k] >= below - 6) { fc = k * binHz; break; }
            // Broadband below the edge (music / noise, not a few sine tones): most bins well above the floor above it.
            int a = bin(fc - 3000), b = bin(fc - 300), n = 0, hi = 0;
            for (int k = a; k <= b; ++k) { ++n; if (db[k] > above + 20) ++hi; }
            cutBroadband = n > 0 && hi >= 0.7 * n;
            if (fc < nyq - 1500) cutResultHz = fc;
        }
        cutFull = cutResultHz == 0 && meanDb(nyq - 2000, nyq - 500) > ref - 70;
    }
};

AudioAnalyzer::AudioAnalyzer(int rate, int channels, double keySeconds) : d_(std::make_unique<Impl>()) {
    d_->Init(rate, channels, keySeconds);
}
AudioAnalyzer::~AudioAnalyzer() = default;

void AudioAnalyzer::Feed(const float* x, size_t frames) {
    double t0 = NowMs();
    d_->Feed(x, frames);
    cpuMs_ += NowMs() - t0;
}

bool AudioAnalyzer::MusicWindowDone() const { return d_->fed >= d_->keyFrames; }

void AudioAnalyzer::FinishMusic(MusicInfo& m) {
    double t0 = NowMs();
    Impl& d = *d_;
    if (!d.musicDone) {
        d.musicDone = true;
        d.Frames();
        m = MusicInfo{};
        m.seconds = double(std::min(d.fed, d.keyFrames)) / std::max(1, d.rate);
        d.Tempo(m);
        d.Key(m);
        d.Cutoff();
        m.valid = true;
        // The window's buffers are not needed any more.
        d.dec.clear(); d.dec.shrink_to_fit();
        d.odf.clear(); d.odf.shrink_to_fit();
        d.cutSum.clear(); d.cutSum.shrink_to_fit();
        d.cutRing.clear(); d.cutRing.shrink_to_fit();
    }
    cpuMs_ += NowMs() - t0;
}

void AudioAnalyzer::FinishStats(SignalStats& s) {
    Impl& d = *d_;
    int keepCh = s.sourceChannels;
    std::string codec = s.codec;
    int srcBits = s.sourceBits;
    bool srcFloat = s.sourceFloat, lossless = s.lossless;
    s = SignalStats{};
    s.sourceChannels = keepCh;
    s.codec = codec;
    s.sourceBits = srcBits;
    s.sourceFloat = srcFloat;
    s.lossless = lossless;
    s.valid = d.fed > 0;
    s.rate = d.rate;
    s.channels = d.ch;
    s.frames = d.fed;
    s.seconds = double(d.fed) / std::max(1, d.rate);
    double n = double(std::max<uint64_t>(1, d.fed));
    double sq = 0;
    for (int c = 0; c < d.ch; ++c) {
        s.peak[c] = d.peak[c];
        s.rms[c] = std::sqrt(d.sumSq[c] / n);
        s.dc[c] = d.sum[c] / n;
        s.peakAll = std::max(s.peakAll, d.peak[c]);
        sq += d.sumSq[c];
    }
    s.rmsAll = std::sqrt(sq / (n * d.ch));
    s.clipped = d.clipped;
    s.overs = d.overs;
    // Flat tops only mean "clipped below full scale" when the peak is not full scale itself (that is counted above).
    float topAbs = std::max(d.maxAbs[0], d.ch == 2 ? d.maxAbs[1] : 0.f);
    s.flatTops = topAbs < 0.99996f ? d.flatTops[0] + (d.ch == 2 ? d.flatTops[1] : 0) : 0;
    if (d.ch == 2) {
        double ll = d.sumSq[0], rr = d.sumSq[1], lr = d.sLR;
        s.identical = d.maxDiff == 0 && d.fed > 0;
        if (ll > 0 && rr > 0) s.correlation = lr / std::sqrt(ll * rr);
        double ss = (ll + rr - 2 * lr) / 4, mm = (ll + rr + 2 * lr) / 4;
        if (mm > 0) s.width = std::sqrt(std::max(0.0, ss) / mm);
        else if (ss > 0) s.width = INFINITY;   // L = -R: the mid (mono sum) is silent
        if (ll > 0 && rr < ll * 1e-6) s.silentChannel = 1;
        else if (rr > 0 && ll < rr * 1e-6) s.silentChannel = 0;
    }
    s.allSilent = d.firstLoud < 0;
    if (!s.allSilent) {
        s.silenceStart = double(d.firstLoud) / d.rate;
        s.silenceEnd = double(int64_t(d.fed) - 1 - d.lastLoud) / d.rate;
    }
    s.cutoffHz = d.cutResultHz;
    s.fullBand = d.cutFull;
    s.lossySuspect = s.lossless && d.cutResultHz > 0 && d.cutResultHz <= 19500 && d.cutBroadband;
    if (d.nonInteger) s.effectiveBits = 32;
    else if (d.bitMask) s.effectiveBits = 32 - Ctz32(d.bitMask);
    // A downmix (more than two channels in the file) mixes the samples: the bits used say nothing then.
    if (s.sourceChannels > 2) s.effectiveBits = 0;
}

// ===================================================================================== names
namespace {
const wchar_t* kMajorNames[12] = {L"C", L"D♭", L"D", L"E♭", L"E", L"F", L"F♯", L"G", L"A♭", L"A", L"B♭", L"B"};
const wchar_t* kMinorNames[12] = {L"C", L"C♯", L"D", L"E♭", L"E", L"F", L"F♯", L"G", L"G♯", L"A", L"B♭", L"B"};
int OpenKeyNumber(int root, bool minor) {
    int rel = minor ? (root + 3) % 12 : root;   // the relative major shares the number
    return (rel * 7) % 12 + 1;                  // C = 1, G = 2, D = 3 ... (circle of fifths)
}
} // namespace

std::wstring KeyName(int root, bool minor) {
    if (root < 0 || root > 11) return {};
    return std::wstring(minor ? kMinorNames[root] : kMajorNames[root]) + (minor ? L" minor" : L" major");
}

std::wstring CamelotCode(int root, bool minor) {
    if (root < 0 || root > 11) return {};
    int ok = OpenKeyNumber(root, minor);
    return Format(L"%d%c", (ok - 1 + 7) % 12 + 1, minor ? L'A' : L'B');
}

std::wstring OpenKeyCode(int root, bool minor) {
    if (root < 0 || root > 11) return {};
    return Format(L"%d%c", OpenKeyNumber(root, minor), minor ? L'm' : L'd');
}

std::wstring KeyText(const MusicInfo& m) {
    if (m.keyRoot < 0) return {};
    return KeyName(m.keyRoot, m.minor) + L" · " + CamelotCode(m.keyRoot, m.minor) + L" · " + OpenKeyCode(m.keyRoot, m.minor);
}

std::wstring BpmText(double bpm) {
    if (bpm <= 0) return {};
    if (std::fabs(bpm - std::round(bpm)) < 0.06) return Format(L"%.0f BPM", std::round(bpm));
    return Format(L"%.1f BPM", bpm);
}

std::wstring KeyBpmLine(const MusicInfo& m) {
    std::wstring s;
    if (m.keyRoot >= 0) s = KeyName(m.keyRoot, m.minor) + L" · " + CamelotCode(m.keyRoot, m.minor);
    if (m.bpm > 0) s += (s.empty() ? L"" : L"  ·  ") + BpmText(m.bpm);
    return s;
}

// ===================================================================================== ffmpeg's input line
void ParseSourceLine(const std::string& err, SignalStats& s) {
    size_t in = err.find("Input #0");
    if (in == std::string::npos) return;
    size_t a = err.find("Audio: ", in);
    if (a == std::string::npos) return;
    size_t eol = err.find_first_of("\r\n", a);
    std::string line = err.substr(a + 7, eol == std::string::npos ? std::string::npos : eol - a - 7);
    size_t ce = line.find_first_of(" ,");
    s.codec = line.substr(0, ce);
    // fields after the codec: "44100 Hz", "stereo" / "2 channels" / "5.1(side)", "s32 (24 bit)", "1411 kb/s"
    std::vector<std::string> f;
    size_t p = line.find(", ");
    while (p != std::string::npos) {
        size_t q = line.find(", ", p + 2);
        f.push_back(line.substr(p + 2, q == std::string::npos ? std::string::npos : q - p - 2));
        p = q;
    }
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i].find(" Hz") == std::string::npos || i + 2 >= f.size() + 1) continue;
        if (i + 1 < f.size()) {
            const std::string& c = f[i + 1];
            if (c.rfind("mono", 0) == 0) s.sourceChannels = 1;
            else if (c.rfind("stereo", 0) == 0) s.sourceChannels = 2;
            else if (c.find(" channels") != std::string::npos) s.sourceChannels = atoi(c.c_str());
            else if (c.rfind("quad", 0) == 0) s.sourceChannels = 4;
            else if (isdigit((unsigned char)c[0]) && c.size() >= 3 && c[1] == '.') s.sourceChannels = (c[0] - '0') + (c[2] - '0');
        }
        if (i + 2 < f.size()) {
            const std::string& sf = f[i + 2];
            size_t b = sf.find(" bit)");
            if (b != std::string::npos) {
                size_t o = sf.rfind('(', b);
                if (o != std::string::npos) s.sourceBits = atoi(sf.c_str() + o + 1);
            }
            if (!s.sourceBits) {
                if (sf.rfind("s16", 0) == 0) s.sourceBits = 16;
                else if (sf.rfind("s32", 0) == 0) s.sourceBits = 32;
                else if (sf.rfind("s64", 0) == 0) s.sourceBits = 64;
                else if (sf.rfind("u8", 0) == 0) s.sourceBits = 8;
                else if (sf.rfind("flt", 0) == 0) { s.sourceBits = 32; s.sourceFloat = true; }
                else if (sf.rfind("dbl", 0) == 0) { s.sourceBits = 64; s.sourceFloat = true; }
            }
        }
        break;
    }
    const std::string& c = s.codec;
    s.lossless = c.rfind("pcm_", 0) == 0 || c == "flac" || c == "alac" || c == "wavpack" || c == "ape" || c == "tta" ||
                 c == "truehd" || c == "mlp" || c == "mp4als" || c == "shorten" || c == "wmalossless" || c == "tak";
    if (c.rfind("pcm_f", 0) == 0) s.sourceFloat = true;
    if (!s.lossless) { s.sourceBits = 0; s.sourceFloat = false; }   // a lossy decoder's output format says nothing
}

void ParseLoudness(const std::string& err, double& lufs, double& lra, double& truePeak) {
    size_t s = err.rfind("Summary:");
    auto num = [&](const char* key) -> double {
        if (s == std::string::npos) return (double)NAN;
        size_t k = err.find(key, s);
        if (k == std::string::npos) return (double)NAN;
        const char* c = err.c_str() + k + strlen(key);
        char* end = nullptr;
        double d = strtod(c, &end);
        if (end == c) {
            while (*c == ' ') ++c;
            if (_strnicmp(c, "-inf", 4) == 0) return -(double)INFINITY;
            return (double)NAN;
        }
        return d;
    };
    lufs = num("I:");
    lra = num("LRA:");
    truePeak = num("Peak:");
}

// ===================================================================================== the decode
bool ReadFloatWav(const std::function<size_t(uint8_t*, size_t)>& read, const std::atomic<bool>& stop, PcmPipe& pipe) {
    std::vector<uint8_t> buf;
    buf.reserve(1 << 18);
    std::vector<uint8_t> chunk(1 << 18);
    size_t pos = 0;
    int channels = 0, rate = 0;
    bool inData = false, stopped = false;
    // RIFF parsing: "RIFF" size "WAVE", then chunks until "data" (sizes of a streamed WAV are placeholders).
    for (;;) {
        size_t got = read(chunk.data(), chunk.size());
        if (got == 0 || stop) break;
        buf.insert(buf.end(), chunk.begin(), chunk.begin() + got);
        if (!inData) {
            for (;;) {
                if (pos == 0) {
                    if (buf.size() < 12) break;
                    if (memcmp(buf.data(), "RIFF", 4) != 0 || memcmp(buf.data() + 8, "WAVE", 4) != 0) { stopped = true; break; }
                    pos = 12;
                }
                if (buf.size() < pos + 8) break;
                const uint8_t* h = buf.data() + pos;
                uint32_t sz = uint32_t(h[4]) | (uint32_t(h[5]) << 8) | (uint32_t(h[6]) << 16) | (uint32_t(h[7]) << 24);
                if (memcmp(h, "data", 4) == 0) {
                    pos += 8;
                    inData = true;
                    break;
                }
                if (buf.size() < pos + 8 + sz) break;
                if (memcmp(h, "fmt ", 4) == 0 && sz >= 16) {
                    // Both decoders emit packed little-endian IEEE floats.
                    if (h[22] != 32 || h[23] != 0 || !((h[8] == 3 && h[9] == 0) ||
                        (h[8] == 0xfe && h[9] == 0xff && sz >= 40 && h[32] == 3 && h[33] == 0))) return false;
                    channels = h[10] | (h[11] << 8);
                    rate = int(uint32_t(h[12]) | (uint32_t(h[13]) << 8) | (uint32_t(h[14]) << 16) | (uint32_t(h[15]) << 24));
                }
                pos += 8 + sz + (sz & 1);
            }
            if (stopped) break;
            if (!inData) {
                if (buf.size() > 65536) return false;
                continue;
            }
            if (channels < 1 || channels > 2 || rate <= 0 || rate > 768000) { stopped = true; break; }
            pipe.gotHeader = true;
            if (pipe.onFormat) pipe.onFormat(rate, channels);
            buf.erase(buf.begin(), buf.begin() + pos);
            pos = 0;
        }
        size_t frameBytes = size_t(4) * channels;
        size_t frames = buf.size() / frameBytes;
        if (frames) {
            if (pipe.onAudio && !pipe.onAudio(reinterpret_cast<const float*>(buf.data()), frames)) { stopped = true; break; }
            buf.erase(buf.begin(), buf.begin() + frames * frameBytes);
        }
    }
    return !stopped && !stop && inData && buf.empty();
}

namespace {
bool RunPcmOnce(const std::wstring& path, bool loudness, bool firstPair, double maxSeconds, const std::shared_ptr<ChildProc>& p,
                const std::atomic<bool>& stop, PcmPipe& pipe) {
    std::wstring ff = FindTool(L"ffmpeg.exe");
    if (ff.empty() || !p) return false;
    // One decode: the first audio track as 32-bit float at its own rate (mono or stereo; more channels are downmixed)
    // in a WAV stream on stdout, and - in the same run - ebur128 (its summary comes on stderr).
    std::vector<std::wstring> args = {L"-hide_banner", L"-nostats", L"-nostdin", L"-v", L"info"};
    if (maxSeconds > 0) { args.push_back(L"-t"); args.push_back(Format(L"%.3f", maxSeconds)); }
    args.push_back(L"-i");
    args.push_back(path);
    if (loudness) {
        args.insert(args.end(), {L"-filter_complex",
                                 L"[0:a:0]asplit=2[a][l];[a]aformat=sample_fmts=flt:channel_layouts=mono|stereo[ao];"
                                 L"[l]ebur128=peak=true:framelog=verbose[lo]",
                                 L"-map", L"[ao]", L"-map_metadata", L"-1", L"-c:a", L"pcm_f32le", L"-f", L"wav", L"-",
                                 L"-map", L"[lo]", L"-f", L"null", L"NUL"});
    } else {
        args.insert(args.end(), {L"-filter_complex",
                                 firstPair ? L"[0:a:0]pan=stereo|c0=c0|c1=c1,aformat=sample_fmts=flt[ao]"
                                           : L"[0:a:0]aformat=sample_fmts=flt:channel_layouts=mono|stereo[ao]",
                                 L"-map", L"[ao]", L"-map_metadata", L"-1", L"-c:a", L"pcm_f32le", L"-f", L"wav", L"-"});
    }
    if (stop || !p->Start(ff, args, false, true)) return false;
    std::thread errThread([&] { pipe.err = p->ReadAllErr(); });
    const bool ok = ReadFloatWav([&](uint8_t* dst, size_t bytes) { return p->ReadSome(dst, bytes); }, stop, pipe);
    if (!ok || stop) p->Kill();
    errThread.join();
    p->Wait(5000);
    return ok || !pipe.gotHeader;   // no header can still retry with the first channel pair
}
} // namespace

bool RunPcmPipe(const std::wstring& path, bool loudness, double maxSeconds, const std::shared_ptr<ChildProc>& p,
                const std::atomic<bool>& stop, PcmPipe& pipe) {
    if (!RunPcmOnce(path, loudness, false, maxSeconds, p, stop, pipe)) return false;
    // No downmix exists for some channel layouts (nine unnamed channels of a recorder): take the first two as they are.
    if (!pipe.gotHeader && !stop) {
        pipe.err.clear();
        return RunPcmOnce(path, false, true, maxSeconds, p, stop, pipe);
    }
    return true;
}

// ===================================================================================== spectrogram
// Mono mix -> 2048-point Hann frames taken from a ring of the latest samples every hop (about kFramesPerCol per column,
// so the FFT count is the same for any length: a long track is sampled, a short one overlaps), each column averages
// its frames' power folded into log-spaced bands. A column too short for a frame of its own repeats the previous one.
class SpecBuilder {
public:
    static constexpr int kN = 2048, kFramesPerCol = 12;
    SpecBuilder(int rate, double duration)
        : rate_(rate), fft_(kN), win_(kN), frame_(kN), ring_(kN), pow_(kN / 2 + 1), acc_(AudioAnalysis::kSpecRows), last_(AudioAnalysis::kSpecRows) {
        for (int i = 0; i < kN; ++i) win_[size_t(i)] = float(0.5 - 0.5 * std::cos(2 * kPi * i / (kN - 1)));
        perCol_ = std::max(1.0, (duration > 0 ? duration * 1.01 : 10.24) * rate / AudioAnalysis::kSpecCols);
        hop_ = std::max<long long>(64, (long long)(perCol_ / kFramesPerCol));
        nextAt_ = hop_;   // the ring starts as silence, so the first columns get frames too
        // Band edges in FFT bins: kSpecRows log steps from kSpecLoHz to Nyquist.
        double lo = AudioAnalysis::kSpecLoHz, hi = rate / 2.0, binHz = double(rate) / kN;
        edge_.resize(AudioAnalysis::kSpecRows + 1);
        for (int r = 0; r <= AudioAnalysis::kSpecRows; ++r) edge_[size_t(r)] = lo * std::pow(hi / lo, double(r) / AudioAnalysis::kSpecRows) / binHz;
        // Full-scale sine through the Hann window: (sum(w) / 2)^2.
        double sw = 0;
        for (float w : win_) sw += w;
        ref_ = (sw / 2) * (sw / 2);
    }
    // One mono sample. Returns a finished column index (>= 0) when one is complete, else -1.
    int Push(float v, uint8_t* colOut) {
        ring_[size_t(pos_ % kN)] = v;
        ++pos_;
        if (pos_ >= nextAt_) {
            size_t start = size_t(pos_ % kN);   // oldest sample
            for (int i = 0; i < kN; ++i) frame_[size_t(i)] = ring_[(start + size_t(i)) % kN];
            Analyse();
            nextAt_ += hop_;
        }
        int c = int(pos_ / perCol_);
        if (c != col_) {
            int done = col_;
            Emit(colOut);
            col_ = c;
            return done;
        }
        return -1;
    }
    int Column() const { return col_; }
    double ColumnSeconds() const { return perCol_ / rate_; }
    // The sound is longer than the columns: from now on each covers twice the time (the caller merged the old ones).
    void Halve() { perCol_ *= 2; hop_ *= 2; col_ /= 2; }
    void Emit(uint8_t* out) {
        for (int r = 0; r < AudioAnalysis::kSpecRows; ++r) {
            if (!frames_) { out[r] = last_[size_t(r)]; continue; }
            double p = acc_[size_t(r)] / frames_;
            double db = p > 0 ? 10 * std::log10(p / ref_) : -200;
            out[r] = last_[size_t(r)] = uint8_t(std::clamp((db + 96) / 96 * 255, 0.0, 255.0));
        }
        std::fill(acc_.begin(), acc_.end(), 0.0);
        frames_ = 0;
    }

private:
    void Analyse() {
        for (int i = 0; i < kN; ++i) frame_[size_t(i)] *= win_[size_t(i)];
        fft_.Power(frame_.data(), pow_.data());
        // Each band: the strongest bin it covers (a narrow band below one bin takes the nearest bin).
        for (int r = 0; r < AudioAnalysis::kSpecRows; ++r) {
            int a = int(edge_[size_t(r)]), b = int(edge_[size_t(r) + 1]);
            a = std::clamp(a, 0, kN / 2); b = std::clamp(std::max(a, b), 0, kN / 2);
            float m = 0;
            for (int k = a; k <= b; ++k) m = std::max(m, pow_[size_t(k)]);
            acc_[size_t(r)] += m;
        }
        ++frames_;
    }
    int rate_;
    RealFft fft_;
    std::vector<float> win_, frame_, ring_, pow_;
    std::vector<double> acc_, edge_;
    std::vector<uint8_t> last_;
    double perCol_ = 1, ref_ = 1;
    long long hop_ = kN, pos_ = 0, nextAt_ = 0;
    int frames_ = 0, col_ = 0;
};

// ===================================================================================== the preview's worker
void StartAudioAnalysis(const std::shared_ptr<AudioAnalysis>& a, const std::wstring& path, double duration, std::function<void()> notify) {
    a->duration = duration;
    a->peaks.assign(AudioAnalysis::kBuckets, 0.f);
    a->spec.assign(size_t(AudioAnalysis::kSpecCols) * AudioAnalysis::kSpecRows, 0);
    std::thread([a, path, notify] {
        // Background work like ffmpeg itself: never competes with the apps the user works in.
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadDescription(GetCurrentThread(), L"pluto-audio-analysis");
        double t0 = NowMs();
        auto fail = [&] {
            a->failed = true;
            a->waveDone = a->loudDone = true;
            a->musicDone = a->statsDone = true;
            if (notify) notify();
        };
        // The isolated viewer can't launch a helper. Never ask the broker
        // to parse an untrusted file on its behalf.
        const bool local = PreviewIsolated() || FindTool(L"ffmpeg.exe").empty();
        auto p = local ? nullptr : std::make_shared<ChildProc>();
        {
            std::lock_guard<std::mutex> lk(a->mx);
            a->proc = p;
        }
        std::unique_ptr<AudioAnalyzer> an;
        std::unique_ptr<SpecBuilder> spec;
        uint8_t specCol[AudioAnalysis::kSpecRows];
        double perBucket = 1;
        long long sample = 0;
        float cur = 0;
        int bucket = 0, channels = 1, rateHz = 0;
        double lastNotify = 0;
        PcmPipe pipe;
        pipe.onFormat = [&](int rate, int ch) {
            channels = ch;
            rateHz = rate;
            an = std::make_unique<AudioAnalyzer>(rate, ch);
            perBucket = std::max(1.0, (a->duration > 0 ? a->duration * 1.01 : 16.0) * rate / AudioAnalysis::kBuckets);
            spec = std::make_unique<SpecBuilder>(rate, a->duration);
            std::lock_guard<std::mutex> lk(a->mx);
            a->rate = rate;
            a->bucketSec = perBucket / rate;
            a->specColSec = spec->ColumnSeconds();
        };
        // (A hundredth more than the file says: tracks often run a few milliseconds over.)
        // Out of buckets / columns: merge pairs (max of two peaks, mean of two spectra).
        auto mergePeaks = [&] {
            constexpr int H = AudioAnalysis::kBuckets / 2;
            std::lock_guard<std::mutex> lk(a->mx);
            for (int i = 0; i < H; ++i) a->peaks[i] = std::max(a->peaks[2 * i], a->peaks[2 * i + 1]);
            std::fill(a->peaks.begin() + H, a->peaks.end(), 0.f);
            perBucket *= 2;
            bucket = H;
            a->filled = H;
            a->bucketSec = perBucket / rateHz;
        };
        auto mergeSpec = [&] {
            constexpr int H = AudioAnalysis::kSpecCols / 2;
            constexpr size_t RR = AudioAnalysis::kSpecRows;
            std::lock_guard<std::mutex> lk(a->mx);
            for (size_t c = 0; c < size_t(H); ++c)
                for (size_t r = 0; r < RR; ++r) a->spec[c * RR + r] = uint8_t((a->spec[2 * c * RR + r] + a->spec[(2 * c + 1) * RR + r] + 1) / 2);
            std::fill(a->spec.begin() + size_t(H) * RR, a->spec.end(), uint8_t(0));
            spec->Halve();
            a->specFilled = H;
            a->specColSec = spec->ColumnSeconds();
            ++a->specRev;
        };
        pipe.onAudio = [&](const float* x, size_t frames) {
            if (a->stop) return false;
            // Peaks for the waveform: max |sample| of either channel per bucket.
            for (size_t i = 0; i < frames; ++i) {
                float v = std::fabs(x[i * channels]);
                if (channels == 2) v = std::max(v, std::fabs(x[i * channels + 1]));
                float mono = channels == 2 ? 0.5f * (x[i * channels] + x[i * channels + 1]) : x[i * channels];
                int col = spec->Push(mono, specCol);
                if (col >= 0 && col < AudioAnalysis::kSpecCols) {
                    std::lock_guard<std::mutex> lk(a->mx);
                    memcpy(&a->spec[size_t(col) * AudioAnalysis::kSpecRows], specCol, sizeof specCol);
                    a->specFilled = col + 1;
                }
                if (spec->Column() >= AudioAnalysis::kSpecCols) mergeSpec();
                if (v > cur) cur = v;
                ++sample;
                int b = (int)(sample / perBucket);
                if (b != bucket) {
                    if (bucket < AudioAnalysis::kBuckets) {
                        std::lock_guard<std::mutex> lk(a->mx);
                        a->peaks[bucket] = std::min(1.f, cur);
                        a->filled = bucket + 1;
                    }
                    bucket = b;
                    cur = 0;
                    if (bucket >= AudioAnalysis::kBuckets) mergePeaks();
                }
            }
            bool wasDone = an->MusicWindowDone();
            an->Feed(x, frames);
            if (!wasDone && an->MusicWindowDone()) {
                // Key / tempo window complete: publish it now (the card shows it), the stats keep counting.
                MusicInfo m;
                an->FinishMusic(m);
                {
                    std::lock_guard<std::mutex> lk(a->mx);
                    a->music = m;
                }
                a->musicDone = true;
                if (notify) notify();
            }
            double now = NowMs();
            if (notify && now - lastNotify > 120) { lastNotify = now; notify(); }
            return true;
        };
        bool decoded = !local && RunPcmPipe(path, false, 0, p, a->stop, pipe);
        // Retry only before receiving PCM. Never append a second decode
        // to an incomplete track or mix two sample rates.
        if (!pipe.gotHeader && !a->stop) {
            decoded = DecodePlayerAudio(path, a->stop, pipe);
            if (decoded) {
                pipe.err.clear();
                if (local) a->loudDone = true;
            }
        }
        if (!decoded || !pipe.gotHeader || sample == 0) {
            if (!a->stop) {
                size_t cut = pipe.err.find_last_not_of("\r\n ");
                size_t from = cut == std::string::npos ? cut : pipe.err.find_last_of('\n', cut);
                Log(L"media: the sound can't be drawn: %s", W(cut == std::string::npos ? std::string() : pipe.err.substr(from == std::string::npos ? 0 : from + 1, 300)).c_str());
                fail();
            }
            return;
        }
        {
            std::lock_guard<std::mutex> lk(a->mx);
            if (bucket < AudioAnalysis::kBuckets) a->peaks[bucket] = std::max(a->peaks[bucket], std::min(1.f, cur));
            a->filled = std::min(bucket + 1, AudioAnalysis::kBuckets);
            a->seconds = double(sample) / rateHz;
            if (spec) {
                int col = spec->Column();
                spec->Emit(specCol);
                if (col < AudioAnalysis::kSpecCols) memcpy(&a->spec[size_t(col) * AudioAnalysis::kSpecRows], specCol, sizeof specCol);
                a->specFilled = std::min(col + 1, AudioAnalysis::kSpecCols);
            }
        }
        a->waveDone = true;
        if (notify && !a->stop) notify();
        if (a->stop) return;
        // A track shorter than the window: finish the music part now.
        if (!a->musicDone) {
            MusicInfo m;
            an->FinishMusic(m);
            std::lock_guard<std::mutex> lk(a->mx);
            a->music = m;
        }
        a->musicDone = true;
        SignalStats st;
        ParseSourceLine(pipe.err, st);
        an->FinishStats(st);
        {
            std::lock_guard<std::mutex> lk(a->mx);
            a->stats = st;
        }
        a->statsDone = true;
        const MusicInfo& m = a->music;
        Log(L"media: audio analysis %.0f ms (analyser %.0f ms for %.0f s): key %s (%.0f%%), %s (%.0f%%), "
            L"tuning %+.1f cents; %s %d ch %d Hz, bits %d of %d, cut-off %.0f Hz%s",
            NowMs() - t0, an->CpuMs(), st.seconds, KeyText(m).c_str(), m.keyConfidence * 100,
            BpmText(m.bpm).c_str(), m.bpmConfidence * 100, m.tuningCents, W(st.codec).c_str(), st.sourceChannels, st.rate,
            st.effectiveBits, st.sourceBits, st.cutoffHz, st.lossySuspect ? L" (lossy source?)" : L"");
        if (notify) notify();
    }).detach();
}

void StartLoudness(const std::shared_ptr<AudioAnalysis>& a, const std::wstring& path, std::function<void()> notify) {
    std::thread([a, path, notify] {
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        SetThreadDescription(GetCurrentThread(), L"pluto-loudness");
        double t0 = NowMs();
        std::string err;
        // As it is; for channel layouts the filter doesn't know, the first two channels.
        for (const wchar_t* graph : {L"[0:a:0]ebur128=peak=true:framelog=verbose[lo]", L"[0:a:0]pan=stereo|c0=c0|c1=c1,ebur128=peak=true:framelog=verbose[lo]"}) {
            auto p = std::make_shared<ChildProc>();
            {
                std::lock_guard<std::mutex> lk(a->mx);
                a->proc = p;
            }
            if (a->stop || !p->Start(FindTool(L"ffmpeg.exe"), {L"-hide_banner", L"-nostats", L"-nostdin", L"-v", L"info", L"-i", path, L"-filter_complex", graph,
                                                              L"-map", L"[lo]", L"-f", L"null", L"NUL"}, false, true)) break;
            if (a->stop) p->Kill();   // Stop() may have looked before Start had a process to end
            err = p->ReadAllErr();
            p->Wait(5000);
            if (a->stop) return;
            if (err.rfind("Summary:") != std::string::npos) break;
        }
        double lufs, lra, tp;
        ParseLoudness(err, lufs, lra, tp);
        {
            std::lock_guard<std::mutex> lk(a->mx);
            a->lufs = lufs;
            a->lra = lra;
            a->truePeak = tp;
        }
        a->loudDone = true;
        Log(L"media: loudness %.0f ms: %.1f LUFS, %.1f dBTP, LRA %.1f LU", NowMs() - t0, lufs, tp, lra);
        if (notify) notify();
    }).detach();
}

// ===================================================================================== one call
AudioReport AnalyzeAudioFile(const std::wstring& path, const AnalyzeOptions& opt, const std::function<bool()>& cancel) {
    AudioReport rep;
    double t0 = NowMs();
    if (FindTool(L"ffmpeg.exe").empty()) { rep.error = MissingDepText(Dep::Ffmpeg); return rep; }
    auto p = std::make_shared<ChildProc>();
    std::atomic<bool> stop{false};
    std::unique_ptr<AudioAnalyzer> an;
    PcmPipe pipe;
    pipe.onFormat = [&](int rate, int ch) { an = std::make_unique<AudioAnalyzer>(rate, ch); };
    pipe.onAudio = [&](const float* x, size_t frames) {
        if (cancel && cancel()) { stop = true; return false; }
        an->Feed(x, frames);
        return true;
    };
    bool ran = RunPcmPipe(path, opt.loudness, opt.maxSeconds, p, stop, pipe);
    if (stop) { rep.error = L"Cancelled"; return rep; }
    if (!ran || !pipe.gotHeader || !an) { rep.error = L"No sound could be decoded from this file"; return rep; }
    an->FinishMusic(rep.music);
    ParseSourceLine(pipe.err, rep.stats);
    an->FinishStats(rep.stats);
    if (opt.loudness) ParseLoudness(pipe.err, rep.lufs, rep.lra, rep.truePeak);
    rep.cpuMs = an->CpuMs();
    rep.decodeMs = NowMs() - t0;
    rep.ok = true;
    return rep;
}

// ===================================================================================== info panel
void AddMusicInfo(const MusicInfo* m, const SignalStats* s, bool musicFile, double lufs, double truePeak, bool measuring,
                  std::vector<InfoSection>& out) {
    // ---- Music: key, tempo, tuning (normal for music files, advanced for the sound of a video)
    InfoSection ms{musicFile ? L"Music" : L"Music (sound track)", {}, !musicFile};
    InfoSection ma{L"Music analysis", {}, true};
    if (m && m->valid) {
        std::wstring key = KeyText(*m);
        if (key.empty()) ms.rows.push_back({L"Key", L"No clear key"});
        else ms.rows.push_back({L"Key", key + (m->keyConfidence < 0.35 ? L"  (uncertain)" : L"")});
        if (m->bpm > 0) ms.rows.push_back({L"Tempo", BpmText(m->bpm) + (m->bpmConfidence < 0.35 ? L"  (uncertain)" : L"")});
        else ms.rows.push_back({L"Tempo", L"No steady beat"});
        if (!std::isnan(m->a4Hz)) ms.rows.push_back({L"Tuning", Format(L"A4 = %.1f Hz (%+.0f cents)", m->a4Hz, std::round(m->tuningCents) + 0.0)});
        if (m->bpm > 0) {
            ma.rows.push_back({L"Tempo confidence", Format(L"%.0f %%", m->bpmConfidence * 100)});
            ma.rows.push_back({L"Half / double", BpmText(m->bpm / 2) + L" / " + BpmText(m->bpm * 2)});
        }
        if (m->keyRoot >= 0) {
            ma.rows.push_back({L"Key confidence", Format(L"%.0f %%", m->keyConfidence * 100)});
            if (m->altRoot >= 0)
                ma.rows.push_back({L"Next likely key", KeyName(m->altRoot, m->altMinor) + L" · " + CamelotCode(m->altRoot, m->altMinor) + L" · " +
                                                         OpenKeyCode(m->altRoot, m->altMinor)});
        }
        ma.rows.push_back({L"Analysed", s && s->valid && s->seconds <= m->seconds + 0.5 ? L"The whole track"
                                                                                         : L"The first " + FormatDuration(m->seconds)});
    } else if (measuring) {
        ms.rows.push_back({L"Key", L"Measuring…"});
        ms.rows.push_back({L"Tempo", L"Measuring…"});
    }
    if (!ms.rows.empty()) out.push_back(std::move(ms));
    if (!ma.rows.empty()) out.push_back(std::move(ma));

    // ---- Signal (always advanced)
    if (!s || !s->valid) {
        if (measuring) out.push_back({L"Signal", {{L"Levels", L"Measuring…"}}, true});
        return;
    }
    InfoSection sg{L"Signal", {}, true};
    std::wstring pk = DbText(s->peakAll);
    if (s->channels == 2) pk += Format(L"  (L %.1f, R %.1f)", Db(s->peak[0]), Db(s->peak[1]));
    sg.rows.push_back({L"Sample peak", pk});
    sg.rows.push_back({L"RMS level", DbText(s->rmsAll)});
    {
        std::wstring dr;
        if (!std::isnan(lufs) && !std::isnan(truePeak) && std::isfinite(lufs)) dr = Format(L"PLR %.1f dB", truePeak - lufs);
        if (s->rmsAll > 0 && s->peakAll > 0) dr += (dr.empty() ? L"" : L" · ") + Format(L"crest %.1f dB", Db(s->peakAll) - Db(s->rmsAll));
        if (!dr.empty()) sg.rows.push_back({L"Dynamic range", dr});
    }
    if (s->channels == 2) {
        std::wstring st;
        if (s->identical) st = L"Mono (left and right are identical)";
        else if (s->silentChannel == 0) st = L"Only the right channel carries sound";
        else if (s->silentChannel == 1) st = L"Only the left channel carries sound";
        else if (!std::isnan(s->correlation) && std::isinf(s->width)) st = Format(L"Correlation %+.2f · out of phase (silent in mono)", s->correlation);
        else if (!std::isnan(s->correlation)) {
            st = Format(L"Correlation %+.2f · width %.0f %%", s->correlation, s->width * 100);
            if (s->correlation < -0.2) st += L" (out of phase)";
        }
        if (!st.empty()) sg.rows.push_back({L"Stereo", st});
    } else {
        sg.rows.push_back({L"Stereo", L"Mono"});
    }
    {
        double total = double(s->frames) * s->channels;
        std::wstring cl;
        if (s->clipped) cl = Group(s->clipped) + Format(L" samples (%.3f %%)", total > 0 ? 100.0 * s->clipped / total : 0);
        else if (s->flatTops >= 10) cl = Format(L"Flat tops at %.1f dBFS (%s)", Db(s->peakAll), Group(s->flatTops).c_str());
        else cl = L"None";
        if (s->overs) cl += L" · " + Group(s->overs) + L" over full scale";
        sg.rows.push_back({L"Clipping", cl});
    }
    {
        double dcMax = std::max(std::fabs(s->dc[0]), s->channels == 2 ? std::fabs(s->dc[1]) : 0.0);
        std::wstring dc;
        if (dcMax < 0.0005) dc = L"None";
        else if (s->channels == 2) dc = Format(L"L %+.2f %%, R %+.2f %% (%.0f dBFS)", s->dc[0] * 100, s->dc[1] * 100, Db(dcMax));
        else dc = Format(L"%+.2f %% (%.0f dBFS)", s->dc[0] * 100, Db(dcMax));
        sg.rows.push_back({L"DC offset", dc});
    }
    if (s->allSilent) sg.rows.push_back({L"Silence", L"The whole track (below −60 dBFS)"});
    else if (s->silenceStart >= 0.05 || s->silenceEnd >= 0.05)
        sg.rows.push_back({L"Silence", Format(L"%.2f s at the start · %.2f s at the end", s->silenceStart, s->silenceEnd)});
    else sg.rows.push_back({L"Silence", L"None at the start or end"});
    if (s->rate >= 32000) {
        std::wstring fc;
        if (s->cutoffHz > 0) {
            fc = Format(L"%.1f kHz", s->cutoffHz / 1000);
            if (s->lossySuspect) fc += L" · looks like a lossy source";
            else if (!s->lossless) fc += L" (the encoder's low-pass)";
        } else if (s->fullBand) {
            fc = Format(L"None (content up to %.1f kHz)", s->rate / 2000.0);
        } else {
            fc = L"None found";
        }
        sg.rows.push_back({L"Frequency cut-off", fc});
    }
    if (s->lossless && s->effectiveBits > 0) {
        std::wstring b;
        if (s->sourceFloat) {
            b = s->effectiveBits >= 32 ? L"Full float precision" : Format(L"%d bits (in %d-bit float)", s->effectiveBits, s->sourceBits);
        } else if (s->sourceBits > 0 && s->effectiveBits < s->sourceBits) {
            b = Format(L"%d of %d bits (the rest are zero)", s->effectiveBits, s->sourceBits);
        } else {
            b = Format(L"%d bits", std::min(s->effectiveBits, s->sourceBits > 0 ? s->sourceBits : 32));
        }
        sg.rows.push_back({L"Bit depth used", b});
    }
    out.push_back(std::move(sg));
}

} // namespace glimpse::media
