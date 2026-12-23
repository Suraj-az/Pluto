// Pluto media module - pro metadata (ffprobe) and audio analysis (waveform + EBU R128 loudness via ffmpeg).
//
// Both run on worker threads and never delay playback: the previewer starts them after the first frame and
// shows whatever has arrived (host.InfoChanged() / a card repaint when more comes in).
#pragma once
#include "core/previewer.h"
#include "media_analysis.h"
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::media {

class ChildProc;

// Display names from FFmpeg codec ids (media_previewer.cpp): "ProRes 422 HQ", "PCM 24-bit", "AAC" ...
std::wstring VideoCodecName(const std::string& codec, const std::string& profile, bool still = false);
std::wstring AudioCodecName(const std::string& codec);

// ---- timecode (SMPTE, drop-frame aware)
struct Timecode {
    bool valid = false;
    int base = 0;              // nominal frames per second: 24, 25, 30, 48, 50, 60 ...
    bool drop = false;         // drop-frame (29.97 / 59.94, written with ';')
    long long start = 0;       // start frame count (from the TC string)
    std::wstring text;         // as stored: "01:00:59;28"
};
// "01:00:59;28" -> frame count. base = nominal rate (30 for 29.97).
bool ParseTimecode(const std::string& s, int base, bool drop, long long& frames);
std::wstring FramesToTimecode(long long frames, int base, bool drop);

// ---- ffprobe results, already formatted for the info panel
struct ProbeResult {
    bool ok = false;
    std::wstring error;                    // why there is no data (ffprobe missing / failed)
    std::vector<InfoSection> sections;     // General, Video, Color, Timecode, Audio
    Timecode tc;
    double fps = 0;                        // exact r_frame_rate of the first video stream
    bool vfr = false;
    std::wstring reel;
    std::string audioCodec;                // the first audio stream's codec (empty = no sound)
    double duration = 0;                   // seconds, 0 = the file doesn't say
};
// Blocking: runs ffprobe (and a second, first-frame-only pass for HDR side data when needed). Worker thread.
// cancel: polled; kills ffprobe when it returns true.
std::shared_ptr<ProbeResult> RunProbe(const std::wstring& path, const std::function<bool()>& cancel);
// Advanced, lazy: packets of the first video stream over the first 60 s -> GOP length, keyframe interval,
// bitrate mode. Blocking (worker), no decoding.
InfoSection RunPacketProbe(const std::wstring& path, const std::function<bool()>& cancel);

// ---- audio analysis
struct AudioAnalysis {
    // Peaks from the start of the track, bucketSec each. The length a file states can be missing or wrong (recordings,
    // streams saved to disk), so when the buckets run out, pairs are merged and every bucket covers twice the time.
    static constexpr int kBuckets = 1600;
    std::mutex mx;
    std::vector<float> peaks;              // 0..1 max |sample| per bucket (filled progressively)
    double bucketSec = 0;                  // under mx
    double seconds = 0;                    // length of the sound that was decoded, set before waveDone
    int filled = 0;                        // buckets done
    // 2.6 spectrogram: kSpecCols columns of specColSec each (merged like the peaks, then specRev counts up), kSpecRows log-spaced bands from kSpecLoHz to the
    // Nyquist frequency (row 0 = lowest), 0..255 = -96..0 dBFS. Filled progressively, under mx.
    static constexpr int kSpecCols = 1024, kSpecRows = 192;
    static constexpr double kSpecLoHz = 30;
    std::vector<uint8_t> spec;
    int specFilled = 0;
    double specColSec = 0;
    int specRev = 0;
    int rate = 0;                          // sample rate analysed (the bands' top is rate / 2)
    double duration = 0;
    std::atomic<bool> waveDone{false}, loudDone{false}, failed{false}, stop{false};
    double lufs = NAN, truePeak = NAN, lra = NAN;
    // 2.2 music analysis (media_analysis.h): key / tempo / tuning after the first ~4 minutes (musicDone), the signal
    // statistics at the end of the track (statsDone). Written once before the flag is set; read after it.
    std::atomic<bool> musicDone{false}, statsDone{false};
    MusicInfo music;
    SignalStats stats;
    std::shared_ptr<ChildProc> proc;       // for Stop()
    void Stop();
};
// Starts a thread (media_analysis.cpp): ffmpeg decodes the first audio stream once, to float PCM at the source rate
// for the peaks and the music analysis. notify() is called (any thread, throttled) when there is something new.
// duration: what the file says, 0 = unknown.
void StartAudioAnalysis(const std::shared_ptr<AudioAnalysis>& a, const std::wstring& path, double duration,
                        std::function<void()> notify);
// The loudness (EBU R128 with true peak), once the peaks are done: measuring it takes several times as long as the
// peaks, so a long recording must not wait for it to show its waveform.
void StartLoudness(const std::shared_ptr<AudioAnalysis>& a, const std::wstring& path, std::function<void()> notify);

} // namespace glimpse::media
