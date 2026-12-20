// Animation handoff. Inspect container flags before asking for packet times.
// WIC often reports APNG and animated WebP as one picture.
#pragma once
#include "edit/edit_av.h"
#include <fstream>
#include <cmath>
#include <charconv>

namespace glimpse::edit::anim {
struct Info {
    bool animated = false, variable = false;
    unsigned frames = 0;
    double duration = 0;
    std::vector<double> starts;
    std::wstring Summary() const {
        if (!duration) return frames > 1 ? Format(L"%u frames · Timing unavailable", frames) : L"Animation · Timing unavailable";
        return Format(L"%u frames · ", frames) + av::Fmt(duration, 3) +
               (variable ? L" s · Variable delays" : L" s · Equal delays");
    }
};
inline bool Candidate(const std::wstring& ext) {
    return ext == L"gif" || ext == L"png" || ext == L"apng" || ext == L"webp";
}
inline bool Flagged(const std::wstring& path, const std::wstring& ext, unsigned frames) {
    if (ext == L"gif") return frames != 1;
    if (ext == L"apng" || frames > 1) return true;
    std::ifstream file(path.c_str(), std::ios::binary);
    unsigned char b[24]{};
    if (ext == L"webp")
        return file.read((char*)b, 21) && !memcmp(b + 12, "VP8X", 4) && (b[20] & 2);
    file.seekg(8);
    for (int i = 0; i < 512 && file.read((char*)b, 8); ++i) {
        if (!memcmp(b+4,"acTL",4)) return true;
        if (!memcmp(b+4,"IDAT",4) || !memcmp(b+4,"IEND",4)) return false;
        uint32_t size = uint32_t(b[0]) << 24 | uint32_t(b[1]) << 16 | uint32_t(b[2]) << 8 | b[3];
        file.seekg(std::streamoff(size) + 4, std::ios::cur);
    }
    // An inconclusive header must never authorize replacing an animation.
    return true;
}

inline Info Inspect(const std::wstring& path, const std::wstring& ext, unsigned frames,
                    const std::function<bool()>& cancel) {
    if (!Candidate(ext) || !Flagged(path, ext, frames)) return {};
    Info result{true, false, frames};
    auto tool = av::FfprobeExe();
    if (tool.empty()) return result;
    std::string packets;
    auto started = GetTickCount64();
    auto r = av::RunProcess(tool, {L"-v",L"error",L"-select_streams",L"v:0",L"-show_entries",
        L"packet=duration_time",L"-of",L"csv=p=0",path}, [&](const char* p, size_t n) {
            packets.append(p, n);
            return packets.size() <= 2*1024*1024;
        }, [&] { return cancel() || GetTickCount64()-started > 8000; });
    if (!r.Ok()) return result;
    Info measured{true};
    double first = 0;
    for (size_t i = 0; i < packets.size();) {
        size_t end = packets.find_first_of("\r\n", i);
        const char* last = packets.data() + std::min(end, packets.size());
        double d = 0;
        auto parsed = std::from_chars(packets.data()+i, last, d);
        if (parsed.ec != std::errc{} || parsed.ptr != last || !(d > 0 && d <= 65535) || cancel()) return result;
        if (!measured.frames++) first = d;
        measured.variable |= std::abs(first-d) > .00001;
        measured.starts.push_back(measured.duration);
        measured.duration += d;
        i = packets.find_first_not_of("\r\n", end);
    }
    if (measured.frames < 2 || measured.frames < frames) return result;
    return measured;
}
// APNG's demuxer can report the last timestamp while showing frame zero
// after a seek. A bounded, intra-only preview preserves the packet clock.
// The file belongs to the player core until mpv has released it.
struct Preview {
    std::wstring path;
    ~Preview() { if (!path.empty()) DeleteFileW(path.c_str()); }
    bool Prepare(const av::Source& s, const std::function<bool()>& cancel) {
        GUID id{};
        wchar_t name[48]{};
        if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, 48)) return false;
        path = av::TempDir() + L"\\apng-" + name + L".mkv";
        auto begin = GetTickCount64();
        constexpr DWORD limit = 64u << 20;
        auto r = av::RunProcess(av::FfmpegExe(), {L"-nostdin",L"-v",L"error",L"-n",L"-threads",L"2",L"-i",s.path,
            L"-an",L"-vf",L"scale=w='min(960,iw)':h='min(960,ih)':force_original_aspect_ratio=decrease",
            L"-fps_mode",L"passthrough",L"-enc_time_base",L"1:1000",L"-c:v",L"ffv1",L"-g",L"1",
            L"-pix_fmt",L"bgra",L"-threads",L"2",L"-fs",std::to_wstring(limit),path}, nullptr,
            [&] { return cancel() || GetTickCount64()-begin > 15000; });
        WIN32_FILE_ATTRIBUTE_DATA a{};
        return r.Ok() && GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &a) &&
            !a.nFileSizeHigh && a.nFileSizeLow && a.nFileSizeLow < limit;
    }
};
} // namespace glimpse::edit::anim
