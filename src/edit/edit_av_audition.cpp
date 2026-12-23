// On-demand stereo monitor for a clip or a mixed passage. The worker owns the decoder,
// the small PCM buffer and its playback device until playback ends or is cancelled.
#include "edit/edit_av.h"
#include <mmsystem.h>
#include <algorithm>
#include <cmath>

#pragma comment(lib, "winmm.lib")

namespace glimpse::edit::av {
namespace {
constexpr DWORD kRate = 48000;
constexpr DWORD kBytesPerFrame = 4;
constexpr size_t kLimit = 5 * kRate * kBytesPerFrame;

bool PlaySample(std::vector<char>& pcm, bool loop, Job& job, std::wstring& err) {
    HANDLE done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!done) { err = L"Could not start audio playback"; return false; }
    HWAVEOUT device{};
    WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, kRate, kRate * kBytesPerFrame, kBytesPerFrame, 16, 0};
    MMRESULT status = waveOutOpen(&device, WAVE_MAPPER, &fmt, reinterpret_cast<DWORD_PTR>(done), 0, CALLBACK_EVENT);
    if (status == MMSYSERR_NOERROR) {
        WAVEHDR header{};
        header.lpData = pcm.data();
        header.dwBufferLength = static_cast<DWORD>(pcm.size());
        status = waveOutPrepareHeader(device, &header, sizeof header);
        if (status == MMSYSERR_NOERROR) {
            do {
                if (job.Cancelled()) break;
                status = waveOutWrite(device, &header, sizeof header);
                const auto start = GetTickCount64();
                while (status == MMSYSERR_NOERROR && !(header.dwFlags & WHDR_DONE) && !job.Cancelled()) {
                    if (WaitForSingleObject(done, 30) == WAIT_FAILED || GetTickCount64() - start > 8000)
                        status = MMSYSERR_ERROR;
                }
            } while (loop && status == MMSYSERR_NOERROR && !job.Cancelled());
            waveOutReset(device);
            waveOutUnprepareHeader(device, &header, sizeof header);
        }
        waveOutClose(device);
    }
    CloseHandle(done);
    if (status != MMSYSERR_NOERROR) err = L"Could not play the sample on the default audio device";
    return status == MMSYSERR_NOERROR && !job.Cancelled();
}
} // namespace

static bool ClipSample(const Source& s, const Edits& e, const Audition& sample,
                       Job& job, std::vector<char>& pcm, std::wstring& err) {
    if (e.clips.size() != 1 || !s.hasAudio || e.mute || e.tr.HasAudible() || !(e.speed > 0) ||
        !std::isfinite(sample.start) || !std::isfinite(sample.end)) {
        err = L"Listen here needs one unmuted source range"; return false;
    }
    const auto& clip = e.clips.front();
    if (clip.gap || clip.mute || clip.speed != 1 || clip.fadeIn || clip.fadeOut || clip.volDb) {
        err = L"Use a single clip without separate clip effects."; return false;
    }
    const double base = e.multi ? 0 : clip.in;
    const double length = clip.out - clip.in;
    if (!(length > 0) || !std::isfinite(length)) { err = L"Empty audio range"; return false; }
    const double speed = sample.original ? 1 : e.speed;
    const double offset = std::clamp(sample.start - base, 0., length);
    const double finish = std::min({length, sample.end - base, offset + 5 * speed});
    if (!(finish > offset)) { err = L"Choose a passage inside the cut."; return false; }
    const double seek = clip.reverse ? clip.out - finish : clip.in + offset;
    const double seconds = (finish - offset) / speed;
    // Read just the chosen source span. Reverse is bounded to the same window.
    // Both the bleep gate and tone phase use project time. After tempo conversion
    // the end fade must stay at the actual end, not the end of this sample.
    // The noise filter needs a moment of sound to settle: it starts a little earlier, as it would in the whole file.
    const bool clean = !sample.original && e.clean.On() && !clip.reverse;
    const double lead = clean ? std::min(seek, .5) : 0;
    std::wstring chain = L"asetpts=PTS-STARTPTS";
    auto add = [&](const std::wstring& filter) { if (!filter.empty()) chain += L"," + filter; };
    if (clean) { add(detail::CleanFilter(e, s.srate)); add(L"atrim=start=" + Fmt(lead, 8) + L",asetpts=PTS-STARTPTS"); }
    if (!sample.original) {
        if (clip.reverse) add(L"aresample=48000,aformat=channel_layouts=stereo,areverse");
        if (!e.bleeps.empty()) {
            add(L"asetpts=PTS-STARTPTS+" + Fmt(offset, 8) + L"/TB");
            add(detail::BleepFilter(e));
            add(L"asetpts=PTS-STARTPTS");
        }
        Edits middle = e;
        middle.bleeps.clear();
        if (clean) middle.clean = {};
        middle.fadeIn = middle.fadeOut = 0;
        add(detail::AudioChainOf(s, middle, Settings{}, length / speed));
        if (e.fadeIn || e.fadeOut) {
            add(L"asetpts=PTS-STARTPTS+" + Fmt(offset / speed, 8) + L"/TB");
            if (e.fadeIn > 0) add(L"afade=t=in:st=0:d=" + Fmt(e.fadeIn, 3));
            if (e.fadeOut > 0) add(L"afade=t=out:st=" + Fmt(std::max(0., length / speed - e.fadeOut), 3) + L":d=" + Fmt(e.fadeOut, 3));
            add(L"asetpts=PTS-STARTPTS");
        }
    }
    std::vector<std::wstring> args{L"-nostdin", L"-v", L"error", L"-ss", Fmt(seek - lead, 8),
        L"-t", Fmt(finish - offset + lead, 8), L"-i", s.path, L"-map", L"0:a:0", L"-vn", L"-sn",
        L"-af", chain, L"-t", Fmt(seconds, 8), L"-ac", L"2", L"-ar", L"48000", L"-f", L"s16le", L"pipe:1"};
    return detail::DecodeSample(args, job, pcm, err);
}

bool detail::DecodeSample(const std::vector<std::wstring>& args, Job& job, std::vector<char>& pcm, std::wstring& err) {
    if (job.Cancelled()) return false;
    pcm.reserve(kLimit);
    bool exceeded = false;
    auto start = GetTickCount64();
    auto result = RunProcess(FfmpegExe(), args, [&](const char* data, size_t n) {
        if (n > kLimit - pcm.size()) { exceeded = true; return false; }
        pcm.insert(pcm.end(), data, data + n);
        return true;
    }, [&] { return job.Cancelled() || GetTickCount64() - start > 20000; }, true);
    if (job.Cancelled()) return false;
    if (!result.Ok() || exceeded || pcm.empty() || pcm.size() % kBytesPerFrame) {
        err = result.cancelled ? L"Audio audition timed out" : L"Could not decode the audio sample";
        return false;
    }
    return true;
}

bool AuditionAudio(const Sources& sources, const Settings& settings, bool mixed, const Edits& e,
                   const Audition& sample, const std::wstring& testCapture, Job& job, std::wstring& err) {
    if (sources.empty() || e.clips.empty() || job.Cancelled()) return false;
    std::vector<char> pcm;
    if (mixed) {
        if (!detail::MixSample(sources, e, settings, sample, job, pcm, err)) return false;
    } else {
        auto i = e.clips.front().src;
        if (i < 0 || (size_t)i >= sources.size() || !ClipSample(sources[i], e, sample, job, pcm, err)) return false;
    }
    if (job.Cancelled()) return false;
    if (testCapture.empty()) {
        if (!sample.silentTest) return PlaySample(pcm, sample.loop, job, err);
        // Never send an automated UI session to a real audio device.
        if (sample.loop) while (!job.Cancelled()) Sleep(20);
        return !job.Cancelled();
    }
    // Scripted test sink: the exact bytes that would be handed to the device.
    HANDLE file = CreateFileW(testCapture.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) { err = L"Could not create the test capture"; return false; }
    DWORD written = 0;
    bool ok = WriteFile(file, pcm.data(), static_cast<DWORD>(pcm.size()), &written, nullptr) && written == pcm.size();
    CloseHandle(file);
    if (!ok) { DeleteFileW(testCapture.c_str()); err = L"Incomplete test capture"; }
    return ok;
}
} // namespace glimpse::edit::av
