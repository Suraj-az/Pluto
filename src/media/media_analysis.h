// Pluto media module - music analysis: tempo, key, tuning and signal statistics of a sound track.
//
// Everything works on the float PCM the audio analysis worker already decodes for the waveform and the loudness (one
// ffmpeg run per file, see StartAudioAnalysis in media_probe.h): AudioAnalyzer is fed the interleaved samples as they
// arrive, at the source's own sample rate (no resampling: the bit depth and frequency cut-off checks need the samples
// as they are stored).
//   - Key, tempo, tuning and the frequency cut-off look at the first kKeySeconds (~4 min) only and are ready then.
//   - Peak / RMS / clipping / DC / silence / stereo / effective bit depth are counted over the whole file (cheap).
// Methods (kept simple and fast; ~0.1 s of CPU per minute of audio):
//   - Tempo: spectral-flux onset curve (11 kHz mono, 512-point frames every 128 samples), autocorrelation, a comb over
//     the first four beat multiples picks the tempo (fastest strong one between 70 and 190 BPM), then a least-squares fit
//     of the autocorrelation peaks at up to 16 beat multiples gives it to ~0.05 BPM.
//   - Key: spectral peaks of 8192-point frames folded into a 120-bin pitch-class histogram (10 cent bins), re-centred on
//     the measured tuning, correlated with the Krumhansl-Kessler major / minor profiles (Krumhansl-Schmuckler).
//   - Tuning: circular mean of the peaks' deviation from equal temperament at A4 = 440 Hz.
//   - Cut-off: long-term spectrum (4096-point frames at the source rate); a steep drop with broadband content below it.
// AnalyzeAudioFile is the one-call API (Explorer "Show key and BPM", --analyze): decodes a file with ffmpeg and returns it all.
#pragma once
#include "core/previewer.h"
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::media {

constexpr double kKeySeconds = 240;   // key / tempo / tuning / cut-off: the first 4 minutes are plenty

struct MusicInfo {
    bool valid = false;            // the key / tempo window was analysed (enough sound in it)
    double seconds = 0;            // audio analysed for key and tempo
    // tempo
    double bpm = 0;                // 0 = no steady beat found
    double bpmConfidence = 0;      // 0..1
    // key
    int keyRoot = -1;              // pitch class, 0 = C ... 11 = B; -1 = no clear key
    bool minor = false;
    double keyConfidence = 0;      // 0..1
    int altRoot = -1;              // runner-up (often the relative major / minor)
    bool altMinor = false;
    // tuning
    double tuningCents = NAN;      // A4 relative to 440 Hz, -50..+50 cents
    double a4Hz = NAN;
    double tonality = 0;           // strongest pitch class / the mean (1 = flat like noise; tuning and key need >= 1.45)
};

struct SignalStats {
    bool valid = false;
    int rate = 0, channels = 0;    // as analysed (stereo for multichannel sources: ffmpeg's downmix)
    int sourceChannels = 0;        // of the file's track (ffmpeg's input line), 0 = unknown
    std::string codec;             // ffmpeg decoder of the track: "flac", "pcm_s24le", "mp3" ...
    int sourceBits = 0;            // stored bits per sample (lossless / PCM), 0 = unknown or lossy
    bool sourceFloat = false;      // stored as floating point
    bool lossless = false;         // PCM or a lossless codec
    uint64_t frames = 0;           // sample frames counted
    double seconds = 0;
    // levels (linear, full scale = 1; per channel, [0] = left / mono)
    double peak[2] = {0, 0}, rms[2] = {0, 0}, dc[2] = {0, 0};
    double peakAll = 0, rmsAll = 0;
    uint64_t clipped = 0;          // samples in runs of >= 2 at full scale
    uint64_t overs = 0;            // float samples beyond full scale
    uint64_t flatTops = 0;         // runs of >= 3 identical samples at the file's peak (clipped at a lower level)
    // stereo
    double correlation = NAN;      // -1..1 (L vs R), NAN for mono
    double width = NAN;            // side / mid RMS ratio (0 = mono, 1 = wide / uncorrelated, > 1 = out of phase)
    bool identical = false;        // L == R everywhere (mono in a stereo file)
    int silentChannel = -1;        // 0 / 1: that channel carries (almost) nothing
    // silence
    double silenceStart = 0, silenceEnd = 0;   // seconds below -60 dBFS at the start / end
    bool allSilent = false;
    // frequency content (first kKeySeconds)
    double cutoffHz = 0;           // a steep high-frequency cut-off, 0 = none found
    bool fullBand = false;         // content reaches close to the Nyquist limit
    bool lossySuspect = false;     // lossless file with an encoder-like cut-off
    // bit depth actually used: 0 unknown (lossy / silent), else 1..32; 32 with sourceFloat = real float data
    int effectiveBits = 0;
};

// Streaming analyser. Feed it interleaved float frames (1 or 2 channels) in order.
class AudioAnalyzer {
public:
    AudioAnalyzer(int rate, int channels, double keySeconds = kKeySeconds);
    ~AudioAnalyzer();
    AudioAnalyzer(const AudioAnalyzer&) = delete;
    AudioAnalyzer& operator=(const AudioAnalyzer&) = delete;

    void Feed(const float* interleaved, size_t frames);
    // The key / tempo window is complete (call FinishMusic once then; the stats keep counting).
    bool MusicWindowDone() const;
    void FinishMusic(MusicInfo& out);              // key, tempo, tuning (+ the cut-off into the stats)
    void FinishStats(SignalStats& out);            // everything counted over the whole file
    double CpuMs() const { return cpuMs_; }       // time spent in Feed / Finish (diagnostics)

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
    double cpuMs_ = 0;
};

// ---- names
std::wstring KeyName(int root, bool minor);       // "A minor", "E♭ major"
std::wstring CamelotCode(int root, bool minor);   // "8A"
std::wstring OpenKeyCode(int root, bool minor);   // "1m"
std::wstring KeyText(const MusicInfo& m);         // "A minor · 8A · 1m", "" when unknown
std::wstring BpmText(double bpm);                 // "128 BPM", "127.6 BPM"
std::wstring KeyBpmLine(const MusicInfo& m);      // "A minor · 8A  ·  128 BPM" (audio card), "" when nothing is known

// ---- ffmpeg stderr: the decoded track's codec / bits / channels ("Stream #0:0: Audio: flac, 44100 Hz, stereo, s32 (24 bit)")
void ParseSourceLine(const std::string& ffmpegStderr, SignalStats& s);

// ---- info panel sections. music: the file is music (an audio file): Key / Tempo / Tuning go to a normal "Music"
// section; otherwise (a video's sound) everything is advanced. stats / music may be null (not there yet).
// lufs / truePeak: EBU R128 values (NAN = unknown) for the peak-to-loudness ratio.
void AddMusicInfo(const MusicInfo* music, const SignalStats* stats, bool musicFile, double lufs, double truePeak,
                  bool measuring, std::vector<InfoSection>& out);

// ---- one call (any thread; blocking, below-normal priority). Decodes up to maxSeconds (0 = the whole file) and analyses it.
struct AudioReport {
    bool ok = false;
    std::wstring error;
    MusicInfo music;
    SignalStats stats;
    double lufs = NAN, truePeak = NAN, lra = NAN;   // only with loudness = true
    double decodeMs = 0, cpuMs = 0;                  // wall time, analyser CPU time
};
struct AnalyzeOptions {
    double maxSeconds = 0;     // stop decoding after this much audio (key / tempo need kKeySeconds); 0 = all
    bool loudness = true;      // also run EBU R128 (ebur128) in the same decode
};
AudioReport AnalyzeAudioFile(const std::wstring& path, const AnalyzeOptions& opt, const std::function<bool()>& cancel);

// ---- the decode both share (media_analysis.cpp): ffmpeg -> WAV f32 on stdout (+ ebur128 summary on stderr).
class ChildProc;
struct PcmPipe {
    // Called once the WAV header arrived, then for every block of frames. Return false from onAudio to stop.
    std::function<void(int rate, int channels)> onFormat;
    std::function<bool(const float* interleaved, size_t frames)> onAudio;
    std::string err;           // ffmpeg's stderr (complete once Run returned)
    bool gotHeader = false;
};
// Runs to the end of the track (or maxSeconds, or until stop / Kill). false when ffmpeg is missing / failed to start.
bool RunPcmPipe(const std::wstring& path, bool loudness, double maxSeconds, const std::shared_ptr<ChildProc>& proc,
                const std::atomic<bool>& stop, PcmPipe& pipe);
// "Summary: ... I: -21.7 LUFS ... LRA: 0.0 LU ... Peak: -18.1 dBFS" of ebur128.
void ParseLoudness(const std::string& err, double& lufs, double& lra, double& truePeak);

} // namespace glimpse::media
