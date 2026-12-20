// Pluto - fuzzer for the Unreal package reader (src/unreal without the UI). Built by tools\unreal\fuzz.ps1 with
// AddressSanitizer: every out-of-bounds read is a crash. Mutates the test files (truncation, flipped bytes, interesting
// integers, cut / duplicated ranges) and runs everything the previewer runs on a file: package, thumbnail, texture source
// (payload + pixels), sound (payload + WAV). A watchdog ends the run if one file takes longer than 5 s (a hang).
//   unr_fuzz.exe <iterations per file> <seed> <file> [<file> ...]
#include "unreal/unr_package.h"
#include <windows.h>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <random>
#include <thread>

using namespace glimpse::unr;

static std::atomic<int64_t> g_started{0};
static std::atomic<bool> g_done{false};
static char g_current[600];

static double Now() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

static void RunAll(const std::vector<uint8_t>& d, int& stage) {
    auto src = MemorySource(d.data(), d.size());
    Package p;
    std::string err;
    stage = 0;
    if (!ReadPackage(*src, p, err)) return;
    stage |= 1;
    std::vector<uint8_t> bytes;
    int w, h;
    ReadThumbnail(*src, p, bytes, w, h);
    (void)p.PathOf(1); (void)p.PathOf(-1); (void)p.EngineText(); (void)p.MainClass(); (void)p.Tag("Dimensions");
    for (size_t i = 0; i < p.imports.size() && i < 60; ++i) (void)p.PathOf(-int32_t(i) - 1);
    int m = p.MainExport();
    if (m < 0) return;
    TextureInfo t;
    if (ReadTextureInfo(*src, p, m, t, err)) {
        stage |= 2;
        std::vector<uint8_t> data, px;
        std::string why;
        if (t.reason.empty() && LoadPayload(*src, t.payload, 64u << 20, data, why)) {
            stage |= 4;
            bool a;
            if (!t.png && !t.jpeg) RawToBgra(t, data, 256, 256, px, w, h, a);
        }
    }
    SoundInfo s;
    if (ReadSoundInfo(*src, p, m, s, err)) {
        std::vector<uint8_t> data;
        std::string why;
        if (LoadPayload(*src, s.payload, 64u << 20, data, why)) {
            stage |= 8;
            WavFacts f;
            ParseWav(data.data(), data.size(), f);
            SoundToWav(s, data, why);
        }
    }
}

int main(int argc, char** argv) {
    if (argc < 4) { printf("usage: unr_fuzz <iterations> <seed> <files...>\n"); return 2; }
    int iters = atoi(argv[1]);
    std::mt19937_64 rng(strtoull(argv[2], nullptr, 10));
    std::thread([] {
        while (!g_done) {
            Sleep(250);
            int64_t s = g_started.load();
            if (s && Now() - double(s) > 5000) {
                printf("HANG: one input took more than 5 s (%s)\n", g_current);
                fflush(stdout);
                TerminateProcess(GetCurrentProcess(), 3);
            }
        }
    }).detach();
    int64_t total = 0, parsed = 0, texRead = 0, payloads = 0, sounds = 0;
    double maxMs = 0, sumMs = 0;
    const int32_t interesting[] = {0, 1, -1, 2, 0x7FFFFFFF, int32_t(0x80000000), 0x10000, 0xFFFF, 1 << 20, 64, -8, -9, 1016, 1012};
    for (int fi = 3; fi < argc; ++fi) {
        std::ifstream in(argv[fi], std::ios::binary);
        std::vector<uint8_t> orig((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (orig.empty()) continue;
        double fileMax = 0;
        for (int it = 0; it < iters; ++it) {
            std::vector<uint8_t> d = orig;
            int kind = int(rng() % 7);
            auto pos = [&] { return d.empty() ? size_t(0) : size_t(rng() % d.size()); };
            // the header is where the structure is: aim most mutations at the first 4 KB
            auto hpos = [&] { size_t lim = std::min<size_t>(d.size(), (rng() & 1) ? 4096 : d.size()); return lim ? size_t(rng() % lim) : 0; };
            switch (kind) {
            case 0: d.resize(pos()); break;                                           // truncate
            case 1: for (int k = 0, n = 1 + int(rng() % 16); k < n && !d.empty(); ++k) d[hpos()] = uint8_t(rng()); break;
            case 2: for (int k = 0, n = 1 + int(rng() % 4); k < n && d.size() >= 4; ++k) {   // interesting ints
                        int32_t v = interesting[rng() % (sizeof interesting / 4)];
                        size_t at = hpos() & ~size_t(3);
                        if (at + 4 <= d.size()) memcpy(&d[at], &v, 4);
                    } break;
            case 3: if (d.size() > 8) { size_t a = pos(), n = std::min<size_t>(d.size() - a, rng() % 512); d.erase(d.begin() + ptrdiff_t(a), d.begin() + ptrdiff_t(a + n)); } break;
            case 4: if (d.size() > 8) { size_t a = pos(), n = std::min<size_t>(d.size() - a, rng() % 256); std::vector<uint8_t> c(d.begin() + ptrdiff_t(a), d.begin() + ptrdiff_t(a + n)); d.insert(d.begin() + ptrdiff_t(hpos()), c.begin(), c.end()); } break;
            case 5: for (size_t k = std::min<size_t>(d.size(), 24); k < d.size(); ++k) d[k] = uint8_t(rng()); break;   // valid start, random rest
            default: for (auto& b : d) if ((rng() & 1023) == 0) b = uint8_t(rng()); break;   // sprinkle everywhere
            }
            snprintf(g_current, sizeof g_current, "%s iteration %d kind %d", argv[fi], it, kind);
            double t0 = Now();
            g_started = int64_t(t0);
            int stage = 0;
            RunAll(d, stage);
            double ms = Now() - t0;
            g_started = 0;
            ++total;
            parsed += (stage & 1) != 0;
            texRead += (stage & 2) != 0;
            payloads += (stage & 4) != 0;
            sounds += (stage & 8) != 0;
            sumMs += ms;
            maxMs = std::max(maxMs, ms);
            fileMax = std::max(fileMax, ms);
        }
        // the unmodified file must still read
        int stage = 0;
        RunAll(orig, stage);
        printf("%-60s max %.1f ms, original: parsed %d, texture %d, texture payload %d, sound payload %d\n", argv[fi], fileMax, stage & 1, (stage >> 1) & 1, (stage >> 2) & 1, (stage >> 3) & 1);
    }
    g_done = true;
    printf("\n%lld inputs: %lld parsed, %lld texture infos, %lld texture payloads, %lld sound payloads; avg %.2f ms, max %.1f ms; no crash, no hang\n",
           (long long)total, (long long)parsed, (long long)texRead, (long long)payloads, (long long)sounds, sumMs / std::max<int64_t>(1, total), maxMs);
    return 0;
}
