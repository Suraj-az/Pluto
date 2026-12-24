// Pluto - Quick Edit video & audio editor: ffmpeg / ffprobe (bundled next to Pluto.exe).
//
// Every child process runs with CREATE_NO_WINDOW at BELOW_NORMAL priority inside its own kill-on-close Job
// object, so Cancel (TerminateJobObject) or closing the editor never leaves an ffmpeg.exe behind. Only the
// pipe handles are inherited (PROC_THREAD_ATTRIBUTE_HANDLE_LIST): several extractions run in parallel, and a
// stray inherited write end would keep another process's pipe open forever.
#include "core/deps.h"
#include "edit/edit_av.h"
#include "media/media_proc.h"
#include "core/sequence.h"
#include <algorithm>
#include <locale.h>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <thread>

namespace glimpse::edit::av {
using namespace detail;

// ================================================================================================ helpers
std::wstring Fmt(double v, int decimals) {
    static _locale_t c = _create_locale(LC_NUMERIC, "C");
    wchar_t buf[64];
    _swprintf_l(buf, 64, L"%.*f", c, decimals, v);
    return buf;
}

std::wstring TimeText(double s, bool cs) {
    if (!(s >= 0)) s = 0;
    long long total = (long long)std::floor(s * 100 + 0.5);
    long long h = total / 360000, m = (total / 6000) % 60, sec = (total / 100) % 60, c = total % 100;
    if (h > 0) return cs ? Format(L"%lld:%02lld:%02lld.%lld", h, m, sec, c / 10) : Format(L"%lld:%02lld:%02lld", h, m, sec);
    return cs ? Format(L"%lld:%02lld.%02lld", m, sec, c) : Format(L"%lld:%02lld", m, sec);
}

std::wstring TempDir() {
    wchar_t buf[MAX_PATH + 1];
    DWORD n = GetTempPathW(MAX_PATH, buf);
    std::wstring d = n ? std::wstring(buf, n) : L"C:\\Windows\\Temp\\";
    if (d.back() != L'\\') d += L'\\';
    d += L"Pluto";
    CreateDirectoryW(d.c_str(), nullptr);
    d += L"\\edit-av";
    CreateDirectoryW(d.c_str(), nullptr);
    return d;
}

void SweepTempDir() {
    const std::wstring dir = TempDir() + L"\\";
    std::map<DWORD, bool> dead;
    WIN32_FIND_DATAW fd, in;
    HANDLE h = FindFirstFileW((dir + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const wchar_t* dash = wcschr(fd.cFileName, L'-');
        wchar_t* end = nullptr;
        DWORD pid = dash && iswdigit(dash[1]) ? wcstoul(dash + 1, &end, 10) : 0;
        if (!pid || !end || *end != L'-') continue;
        auto [it, fresh] = dead.try_emplace(pid, false);
        if (fresh) {
            HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
            it->second = p ? WaitForSingleObject(p, 0) == WAIT_OBJECT_0 : GetLastError() == ERROR_INVALID_PARAMETER;
            if (p) CloseHandle(p);
        }
        if (!it->second) continue;
        const std::wstring path = dir + fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) { DeleteFileW(path.c_str()); continue; }
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
        HANDLE g = FindFirstFileW((path + L"\\*").c_str(), &in);   // text frames: files only, no folders inside
        if (g == INVALID_HANDLE_VALUE) continue;
        do { if (!(in.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((path + L"\\" + in.cFileName).c_str()); } while (FindNextFileW(g, &in));
        FindClose(g);
        RemoveDirectoryW(path.c_str());
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

static bool Exists(const std::wstring& p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; }
std::wstring FfmpegExe() { return FindTool(L"ffmpeg.exe"); }   // bundled, PATH or winget (core/deps.h)
std::wstring FfprobeExe() { return FindTool(L"ffprobe.exe"); }

static bool WriteUtf8(const std::wstring& path, const std::string& text) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    BOOL ok = WriteFile(f, text.data(), (DWORD)text.size(), &n, nullptr);
    CloseHandle(f);
    return ok && n == text.size();
}

// 'C:/dir/it'\''s.mp4' for ffmpeg's concat lists (forward slashes avoid any escaping question).
std::string detail::ConcatPath(const std::wstring& p) {
    std::string u = WideToUtf8(p), o = "'";
    for (char ch : u) {
        if (ch == '\\') o += '/';
        else if (ch == '\'') o += "'\\''";
        else o += ch;
    }
    return o + "'";
}

static std::wstring Lower(std::wstring s) { return ToLower(std::move(s)); }

// ================================================================================================ processes
static void AppendArg(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) cmd += L' ';
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) { cmd += a; return; }
    cmd += L'"';
    for (size_t i = 0;; ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') { ++i; ++bs; }
        if (i == a.size()) { cmd.append(bs * 2, L'\\'); break; }
        if (a[i] == L'"') { cmd.append(bs * 2 + 1, L'\\'); cmd += L'"'; }
        else { cmd.append(bs, L'\\'); cmd += a[i]; }
    }
    cmd += L'"';
}

ProcResult RunProcess(const std::wstring& exe, const std::vector<std::wstring>& args,
                      const std::function<bool(const char*, size_t)>& onOut, const std::function<bool()>& cancelled, bool urgent) {
    ProcResult r;
    if (exe.empty()) { r.errTail = "FFmpeg is missing - open Settings > Dependencies to install it"; return r; }
    if (std::find(args.begin(), args.end(), L"concat") == args.end())   // Pluto's own list of clips it has looked at one by one
        for (auto& a : args)
            if (a.size() > 2 && (a[1] == L':' || a[1] == L'\\') && media::NamesOtherFiles(a)) { r.errTail = "This file only lists other files"; return r; }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE outR = nullptr, outW = nullptr, errR = nullptr, errW = nullptr;
    if (!CreatePipe(&outR, &outW, &sa, 1 << 16)) return r;
    if (!CreatePipe(&errR, &errW, &sa, 1 << 14)) { CloseHandle(outR); CloseHandle(outW); return r; }
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    HANDLE inherit[3] = {outW, errW, nul};
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool attrOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                            (nul != INVALID_HANDLE_VALUE ? 3 : 2) * sizeof(HANDLE), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = nul != INVALID_HANDLE_VALUE ? nul : nullptr;
    si.StartupInfo.hStdOutput = outW;
    si.StartupInfo.hStdError = errW;
    si.lpAttributeList = attrOk ? attrs : nullptr;
    std::wstring cmd;
    AppendArg(cmd, exe);
    for (auto& a : args) AppendArg(cmd, a);
    PROCESS_INFORMATION pi{};
    DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | (urgent ? NORMAL_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS) | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0);
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD createErr = GetLastError();
    if (attrOk) DeleteProcThreadAttributeList(attrs);
    CloseHandle(outW);
    CloseHandle(errW);
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        CloseHandle(outR); CloseHandle(errR);
        Log(L"edit.av: could not start %s (error %lu)", exe.c_str(), createErr);
        r.errTail = "FFmpeg couldn't be started";
        return r;
    }
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
        li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, sizeof li);
        AssignProcessToJobObject(job, pi.hProcess);
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    r.started = true;

    std::atomic<bool> stopped{false};
    std::string err;
    std::thread te([&] {
        char buf[4096];
        DWORD n = 0;
        while (ReadFile(errR, buf, sizeof buf, &n, nullptr) && n) {
            err.append(buf, n);
            if (err.size() > 32768) err.erase(0, err.size() - 16384);
        }
    });
    std::thread to([&] {
        std::vector<char> buf(1 << 16);
        DWORD n = 0;
        while (ReadFile(outR, buf.data(), (DWORD)buf.size(), &n, nullptr) && n) {
            if (onOut && !onOut(buf.data(), n)) { stopped = true; break; }
        }
    });
    for (;;) {
        if (WaitForSingleObject(pi.hProcess, 30) == WAIT_OBJECT_0) break;
        bool cancel = cancelled && cancelled();
        if (cancel || stopped) {
            r.cancelled = cancel;
            if (job) TerminateJobObject(job, 1); else TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 5000);
            break;
        }
    }
    GetExitCodeProcess(pi.hProcess, &r.exitCode);
    if (stopped && !r.cancelled) r.exitCode = 0;   // the reader had everything it wanted
    to.join();
    te.join();
    if (job) CloseHandle(job);   // kills anything still in the job
    CloseHandle(pi.hProcess);
    CloseHandle(outR);
    CloseHandle(errR);
    r.errTail = std::move(err);
    return r;
}

std::wstring ReadableError(const std::string& tail) {
    std::vector<std::string> lines;
    size_t p = 0;
    while (p < tail.size()) {
        size_t e = tail.find('\n', p);
        if (e == std::string::npos) e = tail.size();
        std::string l = tail.substr(p, e - p);
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        if (!l.empty()) lines.push_back(l);
        p = e + 1;
    }
    // ffmpeg ends with generic lines ("Conversion failed!", "Error opening output files"): show the cause too.
    std::wstring out;
    int taken = 0;
    for (size_t i = lines.size(); i-- > 0 && taken < 2;) {
        std::wstring w = Utf8ToWide(lines[i].c_str());
        if (w.find(L"Conversion failed") != std::wstring::npos) continue;
        out = out.empty() ? w : w + L" - " + out;
        ++taken;
    }
    if (out.size() > 260) out = out.substr(0, 257) + L"…";
    return out.empty() ? L"ffmpeg failed" : out;
}

// What went wrong in plain words; ffmpeg's own lines go to the log.
std::wstring FfmpegProblem(const ProcResult& r) {
    if (!r.started) return Utf8ToWide(r.errTail.c_str());   // our own sentence
    Log(L"edit.av: ffmpeg: %s", ReadableError(r.errTail).c_str());
    static const struct { const char* seen; const wchar_t* text; } known[] = {
        {"No space left on device", L"the disk is full"},
        {"Permission denied", L"Windows doesn't allow writing there"},
        {"moov atom not found", L"the file is damaged or incomplete"},
        {"Invalid data found", L"the file is damaged or in a format Pluto can't read"},
        {"No such file or directory", L"a file it needs isn't there any more"},
        {"Cannot allocate memory", L"there isn't enough memory"},
    };
    for (auto& k : known) if (r.errTail.find(k.seen) != std::string::npos) return k.text;
    return L"FFmpeg couldn't finish. The details are in Pluto's log.";
}

// ================================================================================================ probing
static bool IntraOnlyCodec(const std::string& c) {
    static const char* k[] = {"prores", "dnxhd", "mjpeg", "png", "rawvideo", "utvideo", "huffyuv", "ffvhuff", "v210", "dpx",
                              "exr", "tiff", "cfhd", "hap", "jpeg2000", "r210", "v410", "qoi", "bmp", "targa"};
    for (auto* x : k) if (c == x) return true;
    return false;
}

static double ParseRate(const std::string& r) {
    size_t s = r.find('/');
    double n = atof(r.c_str());
    if (s == std::string::npos) return n;
    double d = atof(r.c_str() + s + 1);
    return d > 0 ? n / d : 0;
}

// key=value lines of -of flat for streams.stream.N.* and format.*
static void ParseFlat(const std::string& text, std::map<int, std::map<std::string, std::string>>& streams,
                      std::map<std::string, std::string>& format) {
    size_t p = 0;
    while (p < text.size()) {
        size_t e = text.find('\n', p);
        if (e == std::string::npos) e = text.size();
        std::string l = text.substr(p, e - p);
        p = e + 1;
        while (!l.empty() && (l.back() == '\r')) l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), v = l.substr(eq + 1);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        if (k.rfind("streams.stream.", 0) == 0) {
            const char* q = k.c_str() + 15;
            char* end = nullptr;
            long idx = strtol(q, &end, 10);
            if (end && *end == '.') streams[(int)idx][end + 1] = v;
        } else if (k.rfind("format.", 0) == 0) format[k.substr(7)] = v;
    }
}

static bool ProbeFile(const std::wstring& path, Source& s, std::wstring& err, const std::function<bool()>& cancelled) {
    std::string out;
    ProcResult r = RunProcess(FfprobeExe(),
        {L"-v", L"error", L"-hide_banner", L"-show_entries",
         L"format=duration,format_name,start_time:stream=index,start_time,sample_aspect_ratio,codec_type,codec_name,profile,width,height,r_frame_rate,avg_frame_rate,"
         L"color_transfer,color_primaries,pix_fmt,sample_rate,channels,bits_per_raw_sample,bits_per_sample,duration:stream_disposition=attached_pic:"
         L"stream_side_data=rotation:stream_tags=timecode:format_tags=timecode:chapter=id",
         L"-of", L"flat", path},
        [&](const char* d, size_t n) { out.append(d, n); return out.size() < (1 << 20); }, cancelled, true);
    if (!r.Ok()) { err = FfmpegProblem(r); return false; }
    std::map<int, std::map<std::string, std::string>> st;
    std::map<std::string, std::string> fm;
    ParseFlat(out, st, fm);
    s.timecode = !fm["tags.timecode"].empty();
    for (size_t p = 0; (p = out.find("chapters.chapter.", p)) != std::string::npos; p += 8) ++s.chapters;
    s.format = fm["format_name"];
    s.duration = atof(fm["duration"].c_str());
    s.start = atof(fm["start_time"].c_str());
    auto late = [&](std::map<std::string, std::string>& m) {
        const double d = atof(m["start_time"].c_str()) - s.start;
        return d > 0.01 && isdigit((unsigned char)m["start_time"].c_str()[0]) ? d : 0.0;
    };
    for (auto& [idx, m] : st) {
        const std::string& type = m["codec_type"];
        if (type == "audio") ++s.audioStreams;
        if (type == "video" && m["disposition.attached_pic"] != "1") ++s.videoStreams;
        else if (type == "video" && (m["codec_name"] == "mjpeg" || m["codec_name"] == "png")) s.cover = true;
        if (!m["tags.timecode"].empty() || m["codec_name"] == "tmcd") s.timecode = true;
        if (type == "video" && !s.hasVideo && m["disposition.attached_pic"] != "1") {
            s.hasVideo = true;
            s.vcodec = m["codec_name"];
            s.vprofile = m["profile"];
            s.pixfmt = m["pix_fmt"];
            const auto& px = s.pixfmt;
            s.alphaFormat = px.starts_with("yuva") || px.starts_with("gbrap") || px.starts_with("rgba") ||
                            px.starts_with("bgra") || px.starts_with("argb") || px.starts_with("abgr") ||
                            px == "ya8" || px.starts_with("ya16");
            s.hdrTransfer = m["color_transfer"] == "smpte2084" || m["color_transfer"] == "arib-std-b67";
            const auto& prim = m["color_primaries"];
            s.wideGamut = s.hdrTransfer || prim == "bt2020" || prim == "smpte431" || prim == "smpte432";
            s.width = atoi(m["width"].c_str());
            s.height = atoi(m["height"].c_str());
            s.vLate = late(m);
            int sarN = 0, sarD = 0;
            if (sscanf_s(m["sample_aspect_ratio"].c_str(), "%d:%d", &sarN, &sarD) == 2 && sarN > 0 && sarD > 0 && std::fabs(double(sarN) / sarD - 1) > 0.005) {
                const int shown = (int)std::lround(double(s.width) * sarN / sarD / 2) * 2;
                if (shown >= 16 && shown <= 16384) { s.width = shown; s.anamorphic = true; }
            }
            s.fps = ParseRate(m["avg_frame_rate"]);
            double rf = ParseRate(m["r_frame_rate"]);
            s.ratesDiffer = rf > 0 && s.fps > 0 && std::fabs(rf - s.fps) > s.fps * 0.001;
            if (!(s.fps > 0 && s.fps < 1000)) s.fps = rf;
            if (!(s.fps > 0 && s.fps < 1000)) s.fps = 25;
            int bits = atoi(m["bits_per_raw_sample"].c_str());
            if (bits <= 0) bits = s.pixfmt.find("10") != std::string::npos ? 10 : s.pixfmt.find("12") != std::string::npos ? 12 : 8;
            s.bits = bits;
            for (auto& [k, v] : m)
                if (k.find("side_data") != std::string::npos && k.size() >= 8 && k.compare(k.size() - 8, 8, "rotation") == 0)
                    s.rotation = atoi(v.c_str());
            int rot = ((s.rotation % 360) + 360) % 360;
            if (rot == 90 || rot == 270) std::swap(s.width, s.height);
            s.intraOnly = IntraOnlyCodec(s.vcodec);
            if (s.duration <= 0) s.duration = atof(m["duration"].c_str());
        } else if (type == "audio" && !s.hasAudio) {
            s.hasAudio = true;
            s.acodec = m["codec_name"];
            s.aLate = late(m);
            s.srate = atoi(m["sample_rate"].c_str());
            s.channels = atoi(m["channels"].c_str());
            int b = atoi(m["bits_per_raw_sample"].c_str());
            if (b <= 0) b = atoi(m["bits_per_sample"].c_str());
            s.abits = b > 16 ? 24 : 16;
            if (s.duration <= 0) s.duration = atof(m["duration"].c_str());
        } else if (type == "subtitle") s.hasSubs = true;
    }
    if (!s.hasVideo && !s.hasAudio) { err = L"no video or audio stream"; return false; }
    // A still picture (or a one-frame GIF): endless, the clip decides how long it shows.
    if (s.hasVideo && !s.hasAudio && (ItemFileKindIsImage(Lower(s.ext)) || s.format.find("_pipe") != std::string::npos ||
                                      (s.format == "gif" && s.duration < 0.11) || s.format == "image2")) {
        s.image = true;
        s.duration = 0;
        s.fps = 0;
        s.intraOnly = true;
    }
    return true;
}

bool ProbeSource(Source& s, std::wstring& err, const std::function<bool()>& cancelled) {
    if (s.ext != L"gseq") return ProbeFile(s.path, s, err, cancelled);
    int first = 0;
    return ProbeSequenceSource(s, err, cancelled, first);
}

bool ProbeSequenceSource(Source& s, std::wstring& err, const std::function<bool()>& cancelled, int& start) {
    s.seq = true;
    double fps = 24;
    if (!ReadSequenceList(s.path, s.seqFiles, fps, &start) || s.seqFiles.empty()) { err = L"not a Pluto sequence list"; return false; }
    s.seqFps = fps > 0 && fps <= 1000 ? fps : 24;
    start = std::clamp(start, 0, int(s.seqFiles.size() - 1));
    Source first;
    first.path = s.seqFiles[0];
    if (!ProbeFile(first.path, first, err, cancelled)) return false;
    s.hasVideo = true;
    s.vcodec = first.vcodec;
    s.pixfmt = first.pixfmt;
    s.width = first.width;
    s.height = first.height;
    s.bits = first.bits;
    s.alphaFormat = first.alphaFormat;
    s.hdrTransfer = first.hdrTransfer;
    s.fps = s.seqFps;
    s.intraOnly = true;
    s.duration = s.seqFiles.size() / s.seqFps;
    // Contiguous numbering -> an image2 pattern (fast, seekable); otherwise a concat list is used.
    auto split = [](const std::wstring& p, std::wstring& pre, std::wstring& digits, std::wstring& post) {
        size_t slash = p.find_last_of(L"\\/"), dot = p.find_last_of(L'.');
        if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) dot = p.size();
        size_t e = dot, b = e;
        while (b > 0 && iswdigit(p[b - 1]) && (slash == std::wstring::npos || b - 1 > slash)) --b;
        pre = p.substr(0, b); digits = p.substr(b, e - b); post = p.substr(e);
        return !digits.empty();
    };
    std::wstring pre0, d0, post0;
    if (split(s.seqFiles.front(), pre0, d0, post0)) {
        bool same = true, samePad = true;
        long long prev = -1, first = _wtoi64(d0.c_str());
        for (size_t i = 0; i < s.seqFiles.size() && same; ++i) {
            std::wstring pre, d, post;
            if (!split(s.seqFiles[i], pre, d, post) || _wcsicmp(pre.c_str(), pre0.c_str()) || _wcsicmp(post.c_str(), post0.c_str())) { same = false; break; }
            long long n = _wtoi64(d.c_str());
            if (prev >= 0 && (n <= prev || n - prev != 1)) {
                same = false;
                if (n > prev && n - prev > 1) {
                    s.firstGap = std::to_wstring(prev + 1);
                    if (n - prev > 2) s.firstGap += L"–" + std::to_wstring(n - 1);
                }
            }
            if (d.size() != d0.size()) samePad = false;
            prev = n;
        }
        if (same) {
            std::wstring esc;
            for (wchar_t ch : pre0) { esc += ch; if (ch == L'%') esc += L'%'; }
            bool padded = samePad && d0.size() > 1 && d0[0] == L'0';
            s.seqPattern = esc + (samePad && (padded || d0.size() > 1) ? Format(L"%%0%zud", d0.size()) : L"%d") + post0;
            s.seqFirst = first;
        }
    }
    return true;
}

bool ProbeKeyframes(const Source& s, Keyframes& out, const std::function<bool()>& cancelled) {
    out.clear();
    out.dts.clear();
    if (!s.hasVideo || s.seq) return false;
    std::string buf;
    std::vector<std::pair<double, double>> kf;   // shown, decoded
    auto parse = [&](bool final) {
        size_t p = 0;
        for (;;) {
            size_t e = buf.find('\n', p);
            if (e == std::string::npos) break;
            std::string l = buf.substr(p, e - p);
            p = e + 1;
            size_t c1 = l.find(',');
            if (c1 == std::string::npos) continue;
            // pts_time,dts_time,flags
            size_t c2 = l.find(',', c1 + 1);
            std::string pts = l.substr(0, c1), dts = c2 == std::string::npos ? "" : l.substr(c1 + 1, c2 - c1 - 1);
            std::string flags = c2 == std::string::npos ? l.substr(c1 + 1) : l.substr(c2 + 1);
            if (flags.empty() || flags[0] != 'K') continue;
            const std::string& t = pts != "N/A" && !pts.empty() ? pts : dts;
            if (t.empty() || t == "N/A") continue;
            const double at = atof(t.c_str()) - s.start;
            kf.push_back({at, dts.empty() || dts == "N/A" ? at : atof(dts.c_str()) - s.start});
        }
        buf.erase(0, p);
        (void)final;
    };
    ProcResult r = RunProcess(FfprobeExe(),
        {L"-v", L"error", L"-hide_banner", L"-select_streams", L"v:0", L"-show_entries", L"packet=pts_time,dts_time,flags",
         L"-of", L"csv=p=0", s.path},
        [&](const char* d, size_t n) { buf.append(d, n); parse(false); return true; }, cancelled, true);
    parse(true);
    if (!r.Ok()) return false;
    std::sort(kf.begin(), kf.end());
    kf.erase(std::unique(kf.begin(), kf.end()), kf.end());
    for (auto& [shown, decoded] : kf) { out.push_back(shown); out.dts.push_back(decoded); }
    return !out.empty();
}

// ================================================================================================ GPU encoders
static std::mutex g_gpuMx;
static GpuInfo g_gpu;

GpuInfo Gpu() { std::lock_guard<std::mutex> l(g_gpuMx); return g_gpu; }

void ProbeGpu(const std::function<bool()>& cancelled) {
    { std::lock_guard<std::mutex> l(g_gpuMx); if (g_gpu.probed) return; }
    std::string list;
    ProcResult r = RunProcess(FfmpegExe(), {L"-hide_banner", L"-encoders"},
                              [&](const char* d, size_t n) { list.append(d, n); return true; }, cancelled);
    if (r.cancelled) return;
    GpuInfo info;
    info.probed = true;
    // Listed != usable (the build has every vendor): a 0.2 s test encode proves the hardware + driver exist.
    struct { const char* v; const wchar_t* label; } vendors[] = {{"nvenc", L"NVIDIA NVENC"}, {"qsv", L"Intel Quick Sync"}, {"amf", L"AMD AMF"}};
    for (auto& v : vendors) {
        std::string name = std::string("h264_") + v.v;
        if (list.find(" " + name + " ") == std::string::npos) continue;
        ProcResult t = RunProcess(FfmpegExe(),
            {L"-hide_banner", L"-loglevel", L"error", L"-nostdin", L"-f", L"lavfi", L"-i", L"color=c=black:s=320x240:r=25:d=0.2",
             L"-c:v", Utf8ToWide(name.c_str()), L"-f", L"null", L"-"},
            nullptr, cancelled);
        if (t.cancelled) return;
        if (t.Ok()) { info.vendor = v.v; info.label = v.label; break; }
    }
    Log(L"edit.av: GPU encoder: %s", info.vendor.empty() ? L"none" : info.label.c_str());
    std::lock_guard<std::mutex> l(g_gpuMx);
    g_gpu = info;
}

// ================================================================================================ edits
const std::vector<Aspect>& Aspects() {
    static const std::vector<Aspect> a = {{L"Original", 0, 0}, {L"Free", -1, -1}, {L"16:9", 16, 9}, {L"9:16", 9, 16},
                                          {L"1:1", 1, 1}, {L"4:5", 4, 5}, {L"4:3", 4, 3}, {L"21:9", 21, 9}};
    return a;
}

const std::vector<ResizePreset>& ResizePresets() {
    static const std::vector<ResizePreset> r = {{L"Original", 0}, {L"4K (2160p)", 2160}, {L"1440p", 1440}, {L"1080p", 1080},
                                                {L"720p", 720}, {L"480p", 480}, {L"Custom", -1}};
    return r;
}

bool Clip::operator==(const Clip& o) const {
    return gap == o.gap && id == o.id && src == o.src && in == o.in && out == o.out && speed == o.speed && volDb == o.volDb && mute == o.mute &&
           fit == o.fit && rot == o.rot && fadeIn == o.fadeIn && fadeOut == o.fadeOut && tin == o.tin && reverse == o.reverse &&
           look == o.look && kb == o.kb;
}

int Edits::ClipAt(double t) const {
    double s = 0;
    for (size_t i = 0; i < clips.size(); ++i) {
        double l = clips[i].Len();
        if (t < s + l - 1e-9) return (int)i;
        s += l;
    }
    return clips.empty() || (multi && t >= s && SeqLen() > s) ? -1 : (int)clips.size() - 1;
}

bool Edits::operator==(const Edits& o) const {
    return minEnd == o.minEnd && clips == o.clips && nextClip == o.nextClip && multi == o.multi && seq == o.seq && aspect == o.aspect && crop.left == o.crop.left && crop.top == o.crop.top &&
           crop.right == o.crop.right && crop.bottom == o.crop.bottom && rot == o.rot && flipH == o.flipH && flipV == o.flipV &&
           resize == o.resize && customW == o.customW && customH == o.customH && keepAspect == o.keepAspect &&
           speed == o.speed && mute == o.mute && volumeDb == o.volumeDb && fadeIn == o.fadeIn && fadeOut == o.fadeOut &&
           normalize == o.normalize && precise == o.precise && fps == o.fps && tr == o.tr && markers == o.markers && duckDb == o.duckDb &&
           loudI == o.loudI && channels == o.channels && bleeps == o.bleeps && bleepSound == o.bleepSound && clean == o.clean;
}

// EBU R128 allows -1 dBTP; podcast specs (-16 LUFS) usually ask for -1.5.
double LoudTP(double lufs) { return std::fabs(lufs + 16) < 0.5 ? -1.5 : -1.0; }

void RotatedSize(const Source& s, const Edits& e, int& w, int& h) {
    w = std::max(2, s.width);
    h = std::max(2, s.height);
    if (e.rot % 180) std::swap(w, h);
}

static int Even(double v) { return std::max(2, int(std::floor(v / 2.0)) * 2); }

PixRect CropPixels(const Source& s, const Edits& e) {
    int W, H;
    RotatedSize(s, e, W, H);
    PixRect r{0, 0, W, H};
    if (!e.Cropped()) return r;
    r.x = std::clamp(int(std::lround(e.crop.left * W)), 0, W - 2);
    r.y = std::clamp(int(std::lround(e.crop.top * H)), 0, H - 2);
    r.w = std::min(Even((e.crop.right - e.crop.left) * W), (W - r.x) / 2 * 2);
    r.h = std::min(Even((e.crop.bottom - e.crop.top) * H), (H - r.y) / 2 * 2);
    r.w = std::max(r.w, 2); r.h = std::max(r.h, 2);
    return r;
}

void OutputSize(const Source& s, const Edits& e, int& w, int& h) {
    PixRect c = CropPixels(s, e);
    w = c.w; h = c.h;
    const auto& rp = ResizePresets();
    int p = e.resize >= 0 && e.resize < (int)rp.size() ? rp[e.resize].shortSide : 0;
    if (p > 0) {
        if (c.w >= c.h) { h = p; w = Even(double(p) * c.w / c.h + 1); }
        else { w = p; h = Even(double(p) * c.h / c.w + 1); }
    } else if (p < 0 && e.customW > 0) {
        w = Even(e.customW);
        h = e.keepAspect || e.customH <= 0 ? Even(double(w) * c.h / c.w + 1) : Even(e.customH);
    }
}

double SnapToKeyframe(const std::vector<double>& kf, double t) {
    if (kf.empty()) return t;
    auto it = std::upper_bound(kf.begin(), kf.end(), t + 1e-3);
    if (it == kf.begin()) return std::min(t, kf.front());
    return *(it - 1);
}

// Stream copy: touching pieces of the same source are one piece (a split that was not cut), then every piece starts at
// the keyframe at or before its in point.
static std::vector<Clip> CopyPieces(const Edits& e, const KeyframeSets& kf, bool snap) {
    std::vector<Clip> v;
    for (auto& c : e.clips) {
        if (!v.empty() && v.back().src == c.src && std::fabs(v.back().out - c.in) < 1e-6) { v.back().out = c.out; continue; }
        v.push_back(c);
    }
    if (snap)
        for (auto& c : v)
            if (c.src >= 0 && c.src < (int)kf.size()) c.in = std::max(0.0, SnapToKeyframe(kf[c.src], c.in));
    return v;
}

static bool Broadcast(const Source& s) { return s.format.find("mpegts") != std::string::npos || s.format == "mpeg"; }

// One piece in a concat list. The list counts in the file's own time stamps.
std::string detail::ConcatPiece(const Source& s, const Clip& c, const Keyframes* kf) {
    double in = c.in;
    // Broadcast files open at the packet decoded at that time: a moment after the key frame's would lose its whole group.
    if (kf && Broadcast(s))
        for (size_t i = 0; i < kf->dts.size(); ++i)
            if (std::fabs((*kf)[i] - c.in) < 1e-6) { in = kf->dts[i] + 0.0005; break; }
    std::string r = "file " + ConcatPath(s.path) + "\n";
    if (in > 0.0005) r += "inpoint " + WideToUtf8(Fmt(in + s.start, 6)) + "\n";
    return r + "outpoint " + WideToUtf8(Fmt(c.out + s.start, 6)) + "\n";
}

double OutputDuration(const Edits& e, bool copyMode, const KeyframeSets& kf) {
    double d = 0;
    if (copyMode) { for (auto& c : CopyPieces(e, kf, true)) d += c.out - c.in; return d; }
    if (e.multi) d = e.SeqLen();
    else for (auto& c : e.clips) d += c.out - c.in;
    return d / (e.speed > 0 ? e.speed : 1);
}

// ================================================================================================ export plan
std::wstring Muxer(const std::wstring& ext) {
    static const std::map<std::wstring, std::wstring> m = {
        {L"mp4", L"mp4"}, {L"m4v", L"mp4"}, {L"mov", L"mov"}, {L"mkv", L"matroska"}, {L"webm", L"webm"}, {L"gif", L"gif"},
        {L"mp3", L"mp3"}, {L"wav", L"wav"}, {L"m4a", L"ipod"}, {L"aac", L"adts"}, {L"flac", L"flac"}, {L"ogg", L"ogg"},
        {L"oga", L"ogg"}, {L"opus", L"opus"}, {L"aif", L"aiff"}, {L"aiff", L"aiff"}, {L"wma", L"asf"}, {L"wmv", L"asf"},
        {L"avi", L"avi"}, {L"ts", L"mpegts"}, {L"m2ts", L"mpegts"}, {L"mts", L"mpegts"}, {L"mpg", L"mpeg"}, {L"mpeg", L"mpeg"},
        {L"flv", L"flv"}, {L"3gp", L"3gp"}, {L"png", L"image2"}, {L"jpg", L"image2"}, {L"webp", L"webp"}, {L"apng", L"apng"},
        // more "same as the original" containers (kOddVideo in edit_av.cpp)
        {L"m2t", L"mpegts"}, {L"mpe", L"mpeg"}, {L"vob", L"vob"}, {L"f4v", L"f4v"}, {L"3g2", L"3g2"}, {L"asf", L"asf"},
        {L"mxf", L"mxf"}, {L"ogv", L"ogg"}, {L"dv", L"dv"}, {L"divx", L"avi"}, {L"xvid", L"avi"}, {L"nut", L"nut"}};
    auto it = m.find(Lower(ext));
    return it == m.end() ? L"" : it->second;
}

std::wstring detail::Family(const std::wstring& ext) {
    std::wstring e = Lower(ext);
    if (e == L"m4v") return L"mp4";
    if (e == L"m2ts" || e == L"mts") return L"ts";
    if (e == L"mpeg") return L"mpg";
    if (e == L"oga") return L"ogg";
    if (e == L"aif") return L"aiff";
    return e;
}

static int ProResProfileOf(const std::string& p) {
    std::string l;
    for (char c : p) l += (char)tolower((unsigned char)c);
    if (l.find("proxy") != std::string::npos) return 0;
    if (l == "lt") return 1;
    if (l.find("xq") != std::string::npos) return 5;
    if (l.find("4444") != std::string::npos) return 4;
    if (l == "hq") return 3;
    return 2;
}

struct VSel { std::string codec; int prores = -1; };
static VSel ResolveV(const Source& s, const Target& t) {
    switch (t.v) {
    case Target::VH264: return {"h264"};
    case Target::VH265: return {"hevc"};
    case Target::VProRes: return {"prores", 2};
    case Target::VProResHQ: return {"prores", 3};
    case Target::VVP9: return {"vp9"};
    case Target::VGif: return {"gif"};
    case Target::VAV1: return {"av1enc"};
    case Target::VProRes4444: return {"prores", 4};
    case Target::VWebP: return {"webp"};
    case Target::VApng: return {"apng"};
    case Target::VPngSeq: case Target::VPngFrame: return {"png"};
    case Target::VJpgSeq: return {"mjpeg"};
    case Target::VProResProxy: return {"prores", 0};
    case Target::VDnxhrHq: return {"dnxhr"};
    case Target::VKeep: return {s.vcodec, s.vcodec == "prores" ? ProResProfileOf(s.vprofile) : -1};
    default: return {};
    }
}

static std::string ResolveA(const Source& s, const Target& t) {
    switch (t.a) {
    case Target::AAac: return "aac";
    case Target::AMp3: return "mp3";
    case Target::APcm: return s.abits > 16 ? "pcm_s24le" : "pcm_s16le";
    case Target::APcmBe: return "pcm_s16be";
    case Target::AFlac: return "flac";
    case Target::AVorbis: return "vorbis";
    case Target::AOpus: return "opus";
    case Target::AWma: return "wmav2";
    case Target::AKeep: return s.acodec;
    default: return {};
    }
}

static bool VideoCopyOk(const Source& s, const Target& t, const VSel& v) {
    if (v.codec != s.vcodec) return false;
    if (v.codec == "prores" && ProResProfileOf(s.vprofile) != v.prores) return false;
    std::wstring tf = Family(t.ext), sf = Family(s.ext);
    if (tf == sf) return true;
    if ((tf == L"mp4" || tf == L"mov" || tf == L"mkv") && (v.codec == "h264" || v.codec == "hevc")) return true;
    // (only "keep the codec" targets get here with these: remux to MP4, MKV keep)
    if ((tf == L"mp4" || tf == L"mkv") && (v.codec == "av1" || v.codec == "mpeg4" || v.codec == "vp9")) return true;
    if ((tf == L"mov" || tf == L"mkv") && v.codec == "prores") return true;
    return false;
}

static bool AudioCopyOk(const Source& s, const Target& t, const std::string& a) {
    bool match = a == s.acodec || (t.a == Target::APcm && (s.acodec == "pcm_s16le" || s.acodec == "pcm_s24le"));
    if (!match) return false;
    if (!t.Video()) return true;   // audio-only containers are chosen by codec
    std::wstring tf = Family(t.ext), sf = Family(s.ext);
    if (tf == sf || tf == L"mkv") return true;
    if ((tf == L"mp4" || tf == L"mov") && (s.acodec == "aac" || s.acodec == "mp3" || s.acodec == "alac" || s.acodec == "ac3")) return true;
    if (tf == L"mp4" && (s.acodec == "eac3" || s.acodec == "opus")) return true;
    if (tf == L"mov" && s.acodec.rfind("pcm_", 0) == 0) return true;
    return false;
}

CopyInfo CopyStatus(const Sources& ss, const Edits& e, const Target& t) {
    if (ss.empty()) return {};
    if (e.multi) return SequenceCopyStatus(ss, e, t);
    const Source& s = ss[0];
    CopyInfo c;
    std::vector<std::wstring> why;
    if (e.precise) why.push_back(L"Precise is on");
    if (s.seq) why.push_back(L"image sequence");
    if (t.Video() && s.hasVideo && !s.seq) {
        VSel v = ResolveV(s, t);
        bool trk = e.tr.HasVisual() || e.tr.HasAudible();   // the composite is rendered: no stream copy
        bool vEdits = e.VideoEdits() || trk;
        if (vEdits) {
            std::vector<std::wstring> w;
            if (e.Cropped()) w.push_back(L"crop");
            if (e.resize) w.push_back(L"resize");
            if (e.rot || e.flipH || e.flipV) w.push_back(L"rotate / flip");
            if (e.speed != 1) w.push_back(L"speed");
            if (e.fadeIn > 0 || e.fadeOut > 0) w.push_back(L"fades");
            if (trk) w.push_back(L"extra tracks");
            std::wstring j;
            for (auto& x : w) j += (j.empty() ? L"" : L", ") + x;
            why.push_back(j);
        } else if (!VideoCopyOk(s, t, v)) why.push_back(L"different codec / format");
        c.video = !e.precise && !vEdits && VideoCopyOk(s, t, v);
    }
    bool needAudio = t.Audio() && s.hasAudio && !e.mute;
    if (needAudio) {
        std::string a = ResolveA(s, t);
        bool aEdits = e.AudioEdits();
        c.audio = !e.precise && !s.seq && !aEdits && AudioCopyOk(s, t, a);
        if (!t.Video() && !c.audio && !e.precise) why.push_back(aEdits ? L"audio edits" : L"different codec");
    }
    if (t.Video() && s.hasVideo) c.lossless = c.video && (c.audio || !needAudio);
    else c.lossless = needAudio && c.audio;
    for (auto& x : why) c.why += (c.why.empty() ? L"" : L"; ") + x;
    return c;
}

bool SourcesConcatCompatible(const Source& a, const Source& b) {
    if (a.seq || b.seq || a.image || b.image) return false;
    if (a.hasVideo != b.hasVideo || a.hasAudio != b.hasAudio) return false;
    if (Family(a.ext) != Family(b.ext)) return false;
    if (a.hasVideo && (a.vcodec != b.vcodec || a.vprofile != b.vprofile || a.pixfmt != b.pixfmt || a.width != b.width ||
                       a.height != b.height || a.rotation != b.rotation || std::fabs(a.fps - b.fps) > 0.01))
        return false;
    if (a.hasAudio && (a.acodec != b.acodec || a.srate != b.srate || a.channels != b.channels)) return false;
    return true;
}

// Sequence mode: one concat-demuxer stream copy when every clip can be copied as it is.
CopyInfo SequenceCopyStatus(const Sources& ss, const Edits& e, const Target& t) {
    CopyInfo c;
    if (e.clips.empty() || ss.empty()) return c;
    std::vector<std::wstring> why;
    const Source& s0 = ss[std::clamp(e.clips[0].src, 0, (int)ss.size() - 1)];
    if (e.precise) why.push_back(L"Precise is on");
    bool same = true, effects = false, stills = false, anyV = false, anyA = false, allA = true;
    int W = 0, H = 0;
    double F = 0;
    SequenceFormat(ss, e, W, H, F);
    for (auto& cl : e.clips) {
        const Source& s = ss[std::clamp(cl.src, 0, (int)ss.size() - 1)];
        if (s.seq || s.image) stills = true;
        if (!SourcesConcatCompatible(s0, s)) same = false;
        if (cl.Effects() || cl.fit > 0) effects = true;
        anyV |= s.hasVideo;
        anyA |= s.hasAudio && !cl.mute;
        allA &= s.hasAudio;
    }
    bool frameDiffers = anyV && (s0.width != W || s0.height != H || std::fabs(s0.fps - F) > 0.01);
    if (stills) why.push_back(L"pictures / image sequences");
    else if (!same) why.push_back(L"clips differ in format");
    if (e.AnyTransition() || !e.around.empty()) why.push_back(L"transitions");
    if (effects) why.push_back(L"clip settings");
    if (frameDiffers) why.push_back(L"sequence size / rate");
    bool extended = e.SeqLen() > e.MainEnd() + 1e-6;
    if (extended) why.push_back(L"extended project end");
    bool seqOk = !extended && same && !stills && !e.AnyTransition() && !effects && !frameDiffers;
    if (t.Video() && anyV) {
        VSel v = ResolveV(s0, t);
        bool trk = e.tr.HasVisual() || e.tr.HasAudible();
        bool vEdits = e.VideoEdits() || trk;
        if (vEdits) {
            std::vector<std::wstring> w;
            if (e.Cropped()) w.push_back(L"crop");
            if (e.resize) w.push_back(L"resize");
            if (e.rot || e.flipH || e.flipV) w.push_back(L"rotate / flip");
            if (e.speed != 1) w.push_back(L"speed");
            if (e.fadeIn > 0 || e.fadeOut > 0) w.push_back(L"fades");
            if (trk) w.push_back(L"extra tracks");
            std::wstring j;
            for (auto& x : w) j += (j.empty() ? L"" : L", ") + x;
            why.push_back(j);
        } else if (!VideoCopyOk(s0, t, v)) why.push_back(L"different codec / format");
        c.video = !e.precise && seqOk && !vEdits && VideoCopyOk(s0, t, v);
    }
    bool needAudio = t.Audio() && anyA && !e.mute;
    if (needAudio) {
        std::string a = ResolveA(s0, t);
        c.audio = !e.precise && seqOk && allA && !e.AudioEdits() && AudioCopyOk(s0, t, a);
        if (!t.Video() && !c.audio && !e.precise) why.push_back(e.AudioEdits() ? L"audio edits" : !allA ? L"clips without sound" : L"different codec");
    }
    if (t.Video() && anyV) c.lossless = c.video && (c.audio || !needAudio);
    else c.lossless = needAudio && c.audio;
    for (auto& x : why) if (!x.empty()) c.why += (c.why.empty() ? L"" : L"; ") + x;
    return c;
}

void detail::AddAll(std::vector<std::wstring>& a, std::initializer_list<std::wstring> l) { for (auto& x : l) a.push_back(x); }

static std::wstring SpeedName(int i, const wchar_t* a, const wchar_t* b, const wchar_t* c) { return i <= 0 ? a : i == 1 ? b : c; }

// Video encoder arguments + the pixel format to convert to (appended to the filter chain).
bool detail::VideoEncoder(const Source& s, const Target& t, const Settings& st, bool allowGpu, std::vector<std::wstring>& a,
                         std::wstring& pix, bool& usesGpu, std::wstring& err) {
    VSel v = ResolveV(s, t);
    int q = std::clamp(st.quality, 0, 100);
    int crf = (int)std::lround(36 - q * 0.21);
    int qv = (int)std::lround(2 + (100 - q) * 0.12);
    std::wstring fam = Family(t.ext);
    GpuInfo g = Gpu();
    const bool xo = st.xo;
    const int cs = xo ? std::clamp(st.codecSpeed, 0, 2) : 0;
    const bool kbps = xo && st.targetKbps > 0;
    const std::wstring br = std::to_wstring(st.targetKbps) + L"k";
    std::string c = v.codec;
    bool tenBitWanted = xo && st.tenBit;
    if (c == "av1" || c.empty()) c = fam == L"webm" ? "vp9" : "h264";
    if (c == "h264" || c == "hevc") {
        bool hevc = c == "hevc";
        bool tenBit = hevc ? (tenBitWanted || s.bits > 8) : tenBitWanted;
        bool gpu = st.gpu && allowGpu && !g.vendor.empty() && !(tenBit && !hevc);   // GPU H.264 has no 10-bit
        if (gpu) {
            usesGpu = true;
            std::wstring enc = Utf8ToWide(((hevc ? "hevc_" : "h264_") + g.vendor).c_str());
            AddAll(a, {L"-c:v", enc});
            int cq = crf + (hevc ? 4 : 2);
            if (g.vendor == "nvenc") {
                if (kbps) AddAll(a, {L"-preset", L"p4", L"-rc", L"vbr", L"-b:v", br});
                else AddAll(a, {L"-preset", L"p4", L"-rc", L"vbr", L"-cq", std::to_wstring(cq), L"-b:v", L"0"});
            } else if (g.vendor == "qsv") {
                if (kbps) AddAll(a, {L"-b:v", br, L"-preset", L"faster"});
                else AddAll(a, {L"-global_quality", std::to_wstring(cq), L"-preset", L"faster"});
            } else {
                if (kbps) AddAll(a, {L"-rc", L"vbr_peak", L"-b:v", br, L"-quality", L"speed"});
                else AddAll(a, {L"-rc", L"cqp", L"-qp_i", std::to_wstring(cq), L"-qp_p", std::to_wstring(cq + 2), L"-quality", L"speed"});
            }
            pix = tenBit ? L"p010le" : (g.vendor == "qsv" ? L"nv12" : L"yuv420p");
        } else if (hevc) {
            AddAll(a, {L"-c:v", L"libx265", L"-preset", SpeedName(cs, L"fast", L"medium", L"slow"), L"-x265-params", L"log-level=error"});
            if (kbps) AddAll(a, {L"-b:v", br}); else AddAll(a, {L"-crf", std::to_wstring(crf + 4)});
            pix = tenBit ? L"yuv420p10le" : L"yuv420p";
        } else {
            AddAll(a, {L"-c:v", L"libx264", L"-preset", SpeedName(cs, L"veryfast", L"fast", L"slow")});
            if (kbps) AddAll(a, {L"-b:v", br, L"-maxrate", std::to_wstring(st.targetKbps * 3 / 2) + L"k", L"-bufsize", std::to_wstring(st.targetKbps * 2) + L"k"});
            else AddAll(a, {L"-crf", std::to_wstring(crf)});
            pix = tenBit ? L"yuv420p10le" : L"yuv420p";
        }
        if (hevc && (fam == L"mp4" || fam == L"mov")) AddAll(a, {L"-tag:v", L"hvc1"});
        return true;
    }
    if (c == "av1enc") {
        bool svt = HasEncoder("libsvtav1"), aom = HasEncoder("libaom-av1");
        int acrf = (int)std::lround(50 - q * 0.3);
        if (svt) {
            AddAll(a, {L"-c:v", L"libsvtav1", L"-preset", SpeedName(cs, L"10", L"8", L"5")});
            if (kbps) AddAll(a, {L"-b:v", br}); else AddAll(a, {L"-crf", std::to_wstring(acrf)});
        } else if (aom) {
            AddAll(a, {L"-c:v", L"libaom-av1", L"-cpu-used", SpeedName(cs, L"8", L"6", L"4"), L"-row-mt", L"1", L"-tiles", L"2x2"});
            if (kbps) AddAll(a, {L"-b:v", br}); else AddAll(a, {L"-crf", std::to_wstring(acrf), L"-b:v", L"0"});
        } else { err = L"this FFmpeg has no AV1 encoder"; return false; }
        pix = tenBitWanted ? L"yuv420p10le" : L"yuv420p";
        return true;
    }
    if (c == "dnxhr") {   // DNxHR HQ: 8-bit 4:2:2 at any size (the DNxHD profiles only take a few broadcast sizes)
        AddAll(a, {L"-c:v", L"dnxhd", L"-profile:v", L"dnxhr_hq"});
        pix = L"yuv422p";
        return true;
    }
    if (c == "prores") {
        int p = v.prores >= 0 ? v.prores : 2;
        AddAll(a, {L"-c:v", L"prores_ks", L"-profile:v", std::to_wstring(p), L"-vendor", L"apl0"});
        pix = p >= 4 ? L"yuva444p10le" : L"yuv422p10le";
        return true;
    }
    if (c == "vp9") {
        AddAll(a, {L"-c:v", L"libvpx-vp9"});
        if (kbps) AddAll(a, {L"-b:v", br}); else AddAll(a, {L"-crf", std::to_wstring((int)std::lround(48 - q * 0.25)), L"-b:v", L"0"});
        AddAll(a, {L"-deadline", L"good", L"-cpu-used", xo ? SpeedName(cs, L"5", L"4", L"2") : std::wstring(L"4"), L"-row-mt", L"1"});
        if (tenBitWanted) AddAll(a, {L"-profile:v", L"2"});
        pix = tenBitWanted ? L"yuv420p10le" : L"yuv420p";
        return true;
    }
    if (c == "vp8") { AddAll(a, {L"-c:v", L"libvpx", L"-crf", std::to_wstring((int)std::lround(40 - q * 0.3)), L"-b:v", L"20M"}); pix = L"yuv420p"; return true; }
    if (c == "gif") { AddAll(a, {L"-c:v", L"gif", L"-loop", st.loop ? L"0" : L"-1"}); return true; }
    if (c == "webp") {
        AddAll(a, {L"-c:v", L"libwebp_anim", L"-lossless", L"0", L"-q:v", std::to_wstring(q), L"-compression_level", L"4", L"-loop", st.loop ? L"0" : L"1"});
        return true;
    }
    if (c == "apng") { AddAll(a, {L"-c:v", L"apng", L"-plays", st.loop ? L"0" : L"1", L"-pred", L"mixed"}); return true; }
    if (c == "png") { AddAll(a, {L"-c:v", L"png", L"-compression_level", L"6"}); return true; }
    if (c == "mpeg2video") { AddAll(a, {L"-c:v", L"mpeg2video", L"-q:v", std::to_wstring(qv)}); pix = L"yuv420p"; return true; }
    if (c == "mpeg4") {
        AddAll(a, {L"-c:v", L"mpeg4", L"-q:v", std::to_wstring(qv)});
        if (fam == L"avi") AddAll(a, {L"-vtag", L"xvid"});
        pix = L"yuv420p";
        return true;
    }
    if (c == "wmv1" || c == "wmv2" || c == "wmv3" || c == "vc1") { AddAll(a, {L"-c:v", L"wmv2", L"-q:v", std::to_wstring(qv)}); pix = L"yuv420p"; return true; }
    if (c == "mjpeg") { AddAll(a, {L"-c:v", L"mjpeg", L"-q:v", std::to_wstring(qv)}); pix = L"yuvj420p"; return true; }
    // Anything else (qtrle, dnxhd, png, ffv1 ...): H.264 where the container takes it.
    if (fam == L"mov" || fam == L"mp4" || fam == L"mkv" || fam == L"avi" || fam == L"ts" || fam == L"flv" || fam == L"3gp") {
        AddAll(a, {L"-c:v", L"libx264", L"-preset", L"veryfast", L"-crf", std::to_wstring(crf)});
        pix = L"yuv420p";
        return true;
    }
    err = L"can't re-encode " + Utf8ToWide(c.c_str()) + L" video into ." + t.ext + L" - choose MP4 or MOV";
    return false;
}

void detail::AudioEncoder(const Source& s, const Target& t, const Settings& st, std::vector<std::wstring>& a) {
    std::string c = ResolveA(s, t);
    if (t.a == Target::APcm && st.pcmBits > 0) c = st.pcmBits > 16 ? "pcm_s24le" : "pcm_s16le";
    // Opus only runs at 48 kHz (and below), MP3 stops at 48 kHz: other rates would make ffmpeg fail.
    if (st.sampleRate > 0 && !(c == "opus" && st.sampleRate != 48000) && !(c == "mp3" && st.sampleRate > 48000))
        AddAll(a, {L"-ar", std::to_wstring(st.sampleRate)});
    int q = std::clamp(st.quality, 0, 100);
    int kb = st.xo ? st.audioKbps : 0;
    std::wstring aacBr = std::to_wstring(kb > 0 ? kb : q >= 85 ? 256 : q >= 60 ? 192 : q >= 35 ? 160 : 128) + L"k";
    if (c == "aac") AddAll(a, {L"-c:a", L"aac", L"-b:a", aacBr});
    else if (c == "mp3") {
        if (kb > 0) AddAll(a, {L"-c:a", L"libmp3lame", L"-b:a", std::to_wstring(kb) + L"k"});
        else AddAll(a, {L"-c:a", L"libmp3lame", L"-q:a", std::to_wstring(std::clamp((int)std::lround((100 - q) / 11.0), 0, 9))});
    }
    else if (c == "pcm_s16le" || c == "pcm_s24le" || c == "pcm_s16be" || c == "pcm_s32le" || c == "pcm_u8" || c == "pcm_f32le")
        AddAll(a, {L"-c:a", c == "pcm_s16be" ? L"pcm_s16be" : (c == "pcm_s24le" || c == "pcm_s32le" || c == "pcm_f32le") ? L"pcm_s24le" : L"pcm_s16le"});
    else if (c == "pcm_s24be") AddAll(a, {L"-c:a", L"pcm_s24be"});
    else if (c == "flac") AddAll(a, {L"-c:a", L"flac"});
    else if (c == "vorbis") {
        if (kb > 0) AddAll(a, {L"-c:a", L"libvorbis", L"-b:a", std::to_wstring(kb) + L"k"});
        else AddAll(a, {L"-c:a", L"libvorbis", L"-q:a", std::to_wstring(std::clamp((int)std::lround(q / 10.0), 2, 9))});
    }
    else if (c == "opus") AddAll(a, {L"-c:a", L"libopus", L"-b:a", std::to_wstring(kb > 0 ? kb : q >= 80 ? 192 : q >= 50 ? 128 : 96) + L"k"});
    else if (c == "wmav1" || c == "wmav2" || c == "wmapro") AddAll(a, {L"-c:a", L"wmav2", L"-b:a", L"192k"});
    else if (c == "mp2") AddAll(a, {L"-c:a", L"mp2", L"-b:a", L"224k"});
    else if (c == "ac3") AddAll(a, {L"-c:a", L"ac3", L"-b:a", L"384k"});
    else if (c == "eac3") AddAll(a, {L"-c:a", L"eac3", L"-b:a", L"384k"});
    else if (c == "alac") AddAll(a, {L"-c:a", L"alac"});
    else AddAll(a, {L"-c:a", L"aac", L"-b:a", aacBr});
}

std::wstring detail::Join(const std::vector<std::wstring>& f) {
    std::wstring j;
    for (auto& x : f) j += (j.empty() ? L"" : L",") + x;
    return j;
}

std::wstring detail::RateText(double fps) {
    struct { double v; const wchar_t* t; } k[] = {{23.976, L"24000/1001"}, {29.97, L"30000/1001"}, {59.94, L"60000/1001"}, {119.88, L"120000/1001"}};
    for (auto& x : k) if (std::fabs(fps - x.v) < 0.006) return x.t;
    return Fmt(fps, 3);
}

// The picture size the export ends up with (after the edits' own crop / resize and the panel's resolution).
static void FinalSize(const Source& s, const Edits& e, const Settings& st, int& w, int& h) {
    OutputSize(s, e, w, h);
    if (st.xo && st.outW > 0 && st.outH > 0) { w = Even(st.outW); h = Even(st.outH); }
}

// The picture at the size it is shown at (the stored size, before the rotation the file asks for, isn't).
std::wstring detail::SquarePixels(const Source& s) { return Format(L"scale=%d:%d:flags=bicubic,setsar=1", s.width, s.height); }

// part 0: everything; 1: the geometry (rotate / flip / crop / resize); 2: speed, fades, final size, frame rate, pixel format.
static std::wstring VideoChain(const Source& s, const Edits& e, const Target& t, const Settings& st, double outDur,
                               const std::wstring& pix, bool withTime, bool& isGif, int part = 0) {
    std::vector<std::wstring> f, tail;
    if (part != 2 && s.anamorphic) f.push_back(SquarePixels(s));   // everything else counts in the size it is shown at
    switch (e.rot) {
    case 90: f.push_back(L"transpose=clock"); break;
    case 180: f.push_back(L"hflip,vflip"); break;
    case 270: f.push_back(L"transpose=cclock"); break;
    }
    if (e.flipH) f.push_back(L"hflip");
    if (e.flipV) f.push_back(L"vflip");
    PixRect c = CropPixels(s, e);
    int rw, rh;
    RotatedSize(s, e, rw, rh);
    if (e.Cropped()) f.push_back(Format(L"crop=%d:%d:%d:%d", c.w, c.h, c.x, c.y));
    int ow, oh;
    OutputSize(s, e, ow, oh);
    if (ow != c.w || oh != c.h) f.push_back(Format(L"scale=%d:%d:flags=lanczos,setsar=1", ow, oh));
    else if ((ow & 1) || (oh & 1) || (!e.Cropped() && ((rw & 1) || (rh & 1)))) f.push_back(L"crop=trunc(iw/2)*2:trunc(ih/2)*2");
    if (withTime) {
        if (e.speed != 1) tail.push_back(L"setpts=PTS/" + Fmt(e.speed, 4));
        if (e.fadeIn > 0) tail.push_back(L"fade=t=in:st=0:d=" + Fmt(e.fadeIn, 3));
        if (e.fadeOut > 0) tail.push_back(L"fade=t=out:st=" + Fmt(std::max(0.0, outDur - e.fadeOut), 3) + L":d=" + Fmt(e.fadeOut, 3));
    }
    isGif = t.v == Target::VGif;
    if (st.xo) {
        int W, H;
        FinalSize(s, e, st, W, H);
        if (W != ow || H != oh) {
            double ain = double(ow) / oh, aout = double(W) / H;
            if (st.fit == 2 || std::fabs(ain / aout - 1) < 0.01) tail.push_back(Format(L"scale=%d:%d:flags=lanczos,setsar=1", W, H));
            else if (st.fit == 1)
                tail.push_back(Format(L"scale=%d:%d:force_original_aspect_ratio=increase:force_divisible_by=2:flags=lanczos,crop=%d:%d,setsar=1", W, H, W, H));
            else
                tail.push_back(Format(L"scale=%d:%d:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=lanczos,"
                                      L"pad=%d:%d:(ow-iw)/2:(oh-ih)/2:color=black,setsar=1", W, H, W, H));
        }
        if (st.outFps > 0) tail.push_back(L"fps=" + RateText(st.outFps));
        if (!isGif && !pix.empty()) tail.push_back(L"format=" + pix);
    } else if (isGif) {
        int gw = st.gifWidth > 0 ? std::min(st.gifWidth, ow) : ow;
        tail.push_back(Format(L"fps=%d", std::clamp(st.gifFps, 1, 50)));
        if (gw != ow) tail.push_back(Format(L"scale=%d:-2:flags=lanczos", gw));
    } else if (!pix.empty()) tail.push_back(L"format=" + pix);
    if (part == 1) return Join(f);
    if (part == 2) return Join(tail);
    f.insert(f.end(), tail.begin(), tail.end());
    return Join(f);
}

// The bleeps as one aeval. The gate is inside the expression (sample exact); `enable` (a little wider) only lets the filter
// skip everything far from a bleep, which keeps a long file fast. `t` is the cut-together time: every chain starts at 0.
std::wstring detail::BleepFilter(const Edits& e, const std::vector<Clip>* pieces, bool playback) {
    if (e.bleeps.empty()) return {};
    // mpv plays on the source clock until promotion to a sequence. Export
    // collapses trimmed-out ranges, so only export remaps to piece time.
    std::vector<std::pair<double, double>> spans;
    if (playback) {
        for (const auto& b : e.bleeps) if (b.b > b.a) spans.emplace_back(b.a, b.b);
    } else spans = BleepSpans(e, pieces);
    if (spans.empty()) return {};
    std::wstring gate, en;
    for (auto& [a, b] : spans) {
        gate += std::wstring(gate.empty() ? L"" : L"+") + L"between(t," + Fmt(a, 4) + L"," + Fmt(b, 4) + L")";
        en += std::wstring(en.empty() ? L"" : L"+") + L"between(t," + Fmt(std::max(0.0, a - 0.1), 3) + L"," + Fmt(b + 0.1, 3) + L")";
    }
    std::wstring sound = e.bleepSound == kBleepSilence ? L"0" : L"0.316*sin(2*PI*1000*t)";   // 1 kHz at -10 dBFS
    return L"aeval=exprs='if(" + gate + L"," + sound + L",val(ch))':c=same:enable='" + en + L"'";
}

// loudnorm with the measured values when there are some (linear: one gain for the whole file, exactly on target), else
// its one-pass dynamic mode. Always followed by aresample: loudnorm works (and outputs) at 192 kHz.
static std::wstring LoudnormFilter(const Edits& e, const Settings& st, int srate) {
    double I = std::clamp(e.loudI, -40.0, -5.0), TP = LoudTP(I);
    std::wstring f = L"loudnorm=I=" + Fmt(I, 1) + L":TP=" + Fmt(TP, 1);
    const Settings::Loud& m = st.loud;
    if (st.loudMeasure) f += L":LRA=11:print_format=json";
    else if (m.ok) {
        // A target range below the measured one would switch loudnorm back to its dynamic mode.
        double lra = std::clamp(std::max(11.0, m.LRA + 1), 1.0, 50.0);
        f += L":LRA=" + Fmt(lra, 1) + L":measured_I=" + Fmt(m.I, 2) + L":measured_TP=" + Fmt(m.TP, 2) + L":measured_LRA=" + Fmt(m.LRA, 2) +
             L":measured_thresh=" + Fmt(m.thresh, 2) + L":offset=" + Fmt(m.offset, 2) + L":linear=true:print_format=none";
    } else f += L":LRA=11";
    int sr = st.sampleRate > 0 ? st.sampleRate : srate > 0 ? srate : 48000;
    return f + Format(L",aresample=%d", sr);
}

// part 0: everything; 1: before the mix (bleeps, the main clip's volume); 2: after it (speed, channels, loudness, fades).
// Order: noise and rumble -> bleeps (cut-together time) -> speed -> channels -> volume -> loudness -> fades (output time).
static std::wstring AudioChain(const Source& s, const Edits& e, const Settings& st, double outDur, int part = 0,
                               const std::vector<Clip>* pieces = nullptr) {
    std::vector<std::wstring> pre, post;
    // Never process the programme a second time after mixing. A bleep would
    // silence unrelated voices and music, and gain would hit the main twice.
    if (part != 2) {
        // Mixed and sequence graphs run at 48 kHz, a single file (and a list of copied pieces) at its own rate.
        if (auto cl = CleanFilter(e, part == 1 || (e.multi && !pieces) ? 48000 : s.srate); !cl.empty()) (part == 1 ? pre : post).push_back(cl);
        std::wstring bl = BleepFilter(e, pieces);
        if (!bl.empty()) (part == 1 ? pre : post).push_back(bl);
    }
    if (e.speed != 1) {
        double sp = e.speed;
        while (sp < 0.5) { post.push_back(L"atempo=0.5"); sp /= 0.5; }
        while (sp > 2.0) { post.push_back(L"atempo=2.0"); sp /= 2.0; }
        if (std::fabs(sp - 1) > 1e-6) post.push_back(L"atempo=" + Fmt(sp, 5));
    }
    if (e.channels == kChMono) post.push_back(L"aformat=channel_layouts=mono");
    else if (e.channels == kChStereo) post.push_back(L"aformat=channel_layouts=stereo");
    else if (e.channels == kChSwap) post.push_back(L"aformat=channel_layouts=stereo,pan=stereo|c0=c1|c1=c0");
    if (part != 2 && e.volumeDb != 0) (part == 1 ? pre : post).push_back(L"volume=" + Fmt(e.volumeDb, 2) + L"dB");
    if (e.normalize) post.push_back(LoudnormFilter(e, st, s.srate));
    if (e.fadeIn > 0) post.push_back(L"afade=t=in:st=0:d=" + Fmt(e.fadeIn, 3));
    if (e.fadeOut > 0) post.push_back(L"afade=t=out:st=" + Fmt(std::max(0.0, outDur - e.fadeOut), 3) + L":d=" + Fmt(e.fadeOut, 3));
    if (st.meterOutput) {
        // Pin the sample meter before loudnorm requests 192 kHz. Otherwise
        // auto-inserted resampling can turn the sample peak into a true peak.
        int rate = part == 2 ? 48000 : s.srate > 0 ? s.srate : 48000;
        post.push_back(Format(L"aformat=sample_fmts=dbl:sample_rates=%d,"
                               L"astats=measure_perchannel=none:measure_overall=Peak_level,"
                               L"loudnorm=I=-16:TP=-1.5:LRA=11:print_format=json",rate));
    }
    if (part == 1) return Join(pre);
    return Join(post);
}

std::wstring detail::AudioChainOf(const Source& s, const Edits& e, const Settings& st, double outDur, const std::vector<Clip>* pieces) {
    return AudioChain(s, e, st, outDur, 0, pieces);
}
bool detail::WriteTextFile(const std::wstring& path, const std::string& text) { return WriteUtf8(path, text); }

// Input arguments for one source range (sequence: image2 pattern or a concat list of the frames).
double detail::SeekLead(const std::wstring& path, double at) {
    const std::wstring e = Lower(ExtOf(path));
    for (const wchar_t* x : {L"ts", L"m2ts", L"mts", L"m2t", L"mpg", L"mpeg", L"mpe", L"vob"}) if (e == x) return std::clamp(at, 0.0, 12.0);
    return 0;
}
std::wstring detail::CutLead(double lead, bool audio, double end) {
    if (lead <= 0 && end <= 0) return L"";
    // (half a millisecond early: the frame at the cut must not fall to a rounded time stamp)
    const double early = audio ? 0 : 0.0005;
    return (audio ? L"atrim=start=" : L"trim=start=") + Fmt(std::max(0.0, lead - early), 6) + (end > 0 ? L":end=" + Fmt(end - early, 6) : L"") +
           (audio ? L",asetpts=PTS-" : L",setpts=PTS-") + Fmt(lead, 6) + L"/TB,";
}

double detail::SourceInput(const Source& s, double a, double d, std::vector<std::wstring>& args, std::string& listText,
                        const std::wstring& listPath, double fps) {
    const double lead = s.seq ? 0 : SeekLead(s.path, a);
    a -= lead;
    if (d > 0) d += lead;
    // (their time stamps are rounded: the frame that begins at the end isn't part of it)
    if (d > 0.01 && !s.seq && SeekLead(s.path, 1) > 0) d -= 0.0005;
    if (a > 0.0005) AddAll(args, {L"-ss", Fmt(a, 6)});
    if (d > 0) AddAll(args, {L"-t", Fmt(d, 6)});
    if (s.seq) {
        if (!s.seqPattern.empty()) {
            AddAll(args, {L"-f", L"image2", L"-framerate", Fmt(fps, 6), L"-start_number", std::to_wstring(s.seqFirst), L"-i", s.seqPattern});
        } else {
            if (listText.empty()) {
                listText = "ffconcat version 1.0\n";
                std::string dur = WideToUtf8(Fmt(1.0 / fps, 6));
                for (auto& f : s.seqFiles) listText += "file " + ConcatPath(f) + "\nduration " + dur + "\n";
            }
            AddAll(args, {L"-f", L"concat", L"-safe", L"0", L"-i", listPath});
        }
        return 0;
    }
    AddAll(args, {L"-i", s.path});
    return lead;
}

// ---- the part every export shares once the main picture / sound exist: extra tracks, geometry, time, size, mix
bool detail::AppendTail(const Source& s, const Edits& e, const Target& t, const Settings& st, bool allowGpu, const Tail& tl,
                        bool hasV, bool hasA, Plan& plan, std::wstring& g, std::vector<std::wstring>& enc, std::wstring& err) {
    auto& a = plan.args;
    const bool mainA = !tl.aIn.empty();
    const double cutTotal = tl.cutTotal;
    // ---- extra tracks: one input per piece of an item (the pieces are what is left after the cuts)
    struct Ov { Piece p; const TrackItem* it; const Track* tk; size_t input; };
    std::vector<Ov> vids, auds;
    size_t nin = tl.firstExtraInput;
    if (e.tr.Any()) {
        std::vector<size_t> order(e.tr.items.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](size_t x, size_t y) { return e.tr.items[x].track < e.tr.items[y].track; });
        for (size_t i : order) {
            const TrackItem& it = e.tr.items[i];
            if (it.track < 0 || it.track >= (int)e.tr.tracks.size()) continue;
            const Track& tk = e.tr.tracks[it.track];
            if (tk.off || it.IsText()) continue;   // text: one input per track, below
            bool audio = it.kind == ItemKind::Audio;
            if (audio ? !hasA : !hasV) continue;
            for (const Piece& p : ItemPieces(e, it, (int)i)) {
                if (it.kind == ItemKind::Image) AddAll(a, {L"-loop", L"1", L"-framerate", L"25", L"-t", Fmt(p.dur, 6), L"-i", it.path});
                else {
                    // A picture begins a second early: the frame that is showing at p.in can have begun before it.
                    const double lead = std::max(SeekLead(it.path, p.in), audio ? 0 : std::min(1.0, p.in));
                    if (p.in - lead > 0.0005) AddAll(a, {L"-ss", Fmt(p.in - lead, 6)});
                    AddAll(a, {L"-t", Fmt(p.dur + lead, 6), L"-i", it.path});
                }
                (audio ? auds : vids).push_back({p, &it, &tk, nin++});
            }
        }
    }
    // ---- text tracks: the frames RunExport rendered (a concat list of PNGs per track, transparent between the items)
    struct TextIn { size_t input; std::vector<TextFade> fades; };
    std::vector<TextIn> texts;
    if (hasV && !st.textDir.empty()) {
        for (size_t k = 0; k < e.tr.tracks.size(); ++k) {
            const Track& tk = e.tr.tracks[k];
            if (!tk.text || tk.off) continue;
            std::wstring list = st.textDir + Format(L"\\track%zu.txt", k);
            if (GetFileAttributesW(list.c_str()) == INVALID_FILE_ATTRIBUTES) continue;
            TextIn ti{nin++, {}};
            for (size_t i = 0; i < e.tr.items.size(); ++i) {
                const TrackItem& it = e.tr.items[i];
                if (it.track != (int)k || !it.IsText() || it.text.empty()) continue;
                for (const Piece& p : ItemPieces(e, it, (int)i)) {
                    const double whole = p.cutIn + p.dur + p.cutOut, from = p.out, to = p.out + p.dur;
                    if (it.fadeIn > p.cutIn) ti.fades.push_back({p.out - p.cutIn, std::min(it.fadeIn, whole), true, from, to});
                    if (it.fadeOut > p.cutOut) { double d = std::min(it.fadeOut, whole); ti.fades.push_back({to + p.cutOut - d, d, false, from, to}); }
                }
            }
            AddAll(a, {L"-f", L"concat", L"-safe", L"0", L"-i", list});
            texts.push_back(ti);
        }
    }
    // ---- ducking: the gain curve as one more input
    size_t duckInput = 0;
    int ducked = 0;
    if (hasA && !st.duckWav.empty())
        for (auto& o : auds) if (o.it->duck) ++ducked;
    if (ducked) { duckInput = nin++; AddAll(a, {L"-i", st.duckWav}); }
    std::wstring pix;
    bool gif = false;
    // Waveform video (audio files): the finished sound is split and one copy drawn as the picture.
    const bool waveV = t.wave && !hasV && hasA;
    const std::wstring aoutLbl = waveV ? L"[awall]" : L"[aout]";
    if (hasV && !VideoEncoder(s, t, st, allowGpu, enc, pix, plan.usesGpu, err)) return false;
    if (waveV) {
        std::wstring wpix;
        Settings ws = st;
        ws.gpu = false;   // a small, simple picture: the software encoder is quick and always there
        if (!VideoEncoder(s, t, ws, false, enc, wpix, plan.usesGpu, err)) return false;
    }
    if (hasA) AudioEncoder(s, t, st, enc);
    if (hasV) {
        int ow, oh;
        OutputSize(s, e, ow, oh);
        std::wstring geom = VideoChain(s, e, t, st, plan.outDuration, pix, true, gif, 1);
        std::wstring tail = VideoChain(s, e, t, st, plan.outDuration, pix, true, gif, 2);
        std::wstring cur = tl.vIn;
        if (!vids.empty() || !texts.empty()) {
            g += cur + (geom.empty() ? L"null" : geom) + L"[vg0];";
            cur = L"[vg0]";
            int k = 0;
            const double grid = s.fps > 0 ? s.fps : 25;
            for (auto& o : vids) {
                const TrackItem& it = *o.it;
                double op = std::clamp<double>(it.opacity * o.tk->level, 0.0, 1.0);
                const auto pixels = it.Pixels();
                int iw = pixels.Width(), ih = pixels.Height();
                std::wstring chain;
                if (it.kind == ItemKind::Image) chain = Format(L"[%zu:v:0]setpts=PTS-STARTPTS+%s/TB", o.input, Fmt(o.p.out, 4).c_str());
                else {
                    // On the film's own frames, each showing the row's frame of that moment like the preview does, and the last one
                    // stays until the row ends: a row with fewer frames a second would let the picture below through for a moment.
                    const double lead = std::max(SeekLead(it.path, o.p.in), std::min(1.0, o.p.in));
                    chain = Format(L"[%zu:v:0]settb=AVTB,setpts=PTS+(%s)/TB,fps=%s:round=up:start_time=%s,tpad=stop_mode=clone:stop_duration=0.5", o.input,
                                   Fmt(o.p.out - lead - 0.0003, 6).c_str(), RateText(grid).c_str(), Fmt(std::max(0.0, std::ceil(o.p.out * grid - 0.01) / grid), 6).c_str()) + L"," + kSquareLayer;
                }
                chain += pixels.Filters();
                std::wstring x, y;
                if (it.mode == 0) {
                    chain += Format(L",scale=%d:%d:force_original_aspect_ratio=increase:flags=bicubic,crop=%d:%d", ow, oh, ow, oh);
                    x = L"0"; y = L"0";
                } else if (it.mode == 1) {
                    chain += Format(L",scale=%d:%d:force_original_aspect_ratio=decrease:force_divisible_by=2:flags=bicubic", ow, oh);
                    x = L"(main_w-overlay_w)/2"; y = L"(main_h-overlay_h)/2";
                } else {
                    int wi = std::max(16, Even(it.pw * ow));
                    int hi = std::max(2, Even(double(wi) * ih / iw));
                    chain += Format(L",scale=%d:%d:flags=bicubic", wi, hi);
                    x = std::to_wstring((int)std::lround(it.px * ow));
                    y = std::to_wstring((int)std::lround(it.py * oh));
                }
                if (op < 0.999 || it.kind == ItemKind::Image)
                    chain += L",format=rgba" + (op < 0.999 ? L",colorchannelmixer=aa=" + Fmt(op, 3) : std::wstring());
                std::wstring lbl = Format(L"[ov%d]", k), nxt = Format(L"[vg%d]", k + 1);
                g += chain + lbl + L";";
                g += cur + lbl + L"overlay=x=" + x + L":y=" + y + L":eof_action=pass:enable='gte(t," + Fmt(o.p.out - 0.0005, 4) + L")*lt(t," +
                     Fmt(o.p.out + o.p.dur - 0.0005, 4) + L")'" + nxt + L";";
                cur = nxt;
                ++k;
            }
            // text over everything else, at the edited size (it is scaled with the picture by the final size)
            double tf = s.fps > 0 ? s.fps : 25;
            for (size_t ti = 0; ti < texts.size(); ++ti) {
                const TextIn& tx = texts[ti];
                std::wstring ch = Format(L"[%zu:v:0]", tx.input);
                if (tx.fades.empty()) ch += L"format=rgba";
                else {
                    ch += L"fps=" + RateText(tf) + L",format=rgba";
                    double later = 0;   // a fade that began before this part: everything is shifted to positive times for it
                    for (auto& f : tx.fades) later = std::max(later, std::ceil(-f.st));
                    if (later > 0) ch += L",setpts=PTS+" + Fmt(later, 0) + L"/TB";
                    for (auto f : tx.fades) {
                        f.st += later;
                        ch += Format(L",fade=t=%s:st=%s:d=%s:alpha=1:enable='between(t,%s,%s)'", f.in ? L"in" : L"out", Fmt(f.st, 4).c_str(),
                                     Fmt(std::max(0.01, f.d), 4).c_str(), Fmt(std::max(f.st, f.from + later) - 0.0005, 4).c_str(),
                                     Fmt(std::min(f.st + f.d, f.to + later) + 0.0005, 4).c_str());
                    }
                    if (later > 0) ch += L",setpts=PTS-" + Fmt(later, 0) + L"/TB";
                }
                std::wstring lbl = Format(L"[tx%zu]", ti), nxt = Format(L"[vt%zu]", ti);
                g += ch + lbl + L";";
                g += cur + lbl + L"overlay=x=0:y=0:eof_action=pass:format=auto" + nxt + L";";
                cur = nxt;
            }
            g += cur + (tail.empty() ? L"null" : tail);
        } else {
            std::wstring all = geom.empty() ? tail : (tail.empty() ? geom : geom + L"," + tail);
            g += cur + (all.empty() ? L"null" : all);
        }
        if (gif) {
            std::wstring dither = st.xo ? (st.gifDither == 0 ? L"none" : st.gifDither == 2 ? L"sierra2_4" : L"bayer:bayer_scale=5") : L"bayer:bayer_scale=5";
            int colors = st.xo ? std::clamp(st.gifColors, 8, 256) : 256;
            g += Format(L",split[s0][s1];[s0]palettegen=max_colors=%d:stats_mode=diff[pal];[s1][pal]paletteuse=dither=", colors) + dither +
                 L":diff_mode=rectangle[vout]";
        } else g += L"[vout]";
    }
    if (hasA) {
        if (!auds.empty()) {
            const std::wstring fmt = L"aformat=sample_fmts=fltp:sample_rates=48000:channel_layouts=stereo";
            if (hasV) g += L";";
            if (mainA) {
                std::wstring pre = AudioChain(s, e, st, plan.outDuration, 1);
                // The film's own sound may begin late or end early: silence, so the others keep their place and their end.
                g += tl.aIn + L"aresample=async=1:first_pts=0," + fmt + (pre.empty() ? L"" : L"," + pre) + L",apad[am];";
            } else g += Format(L"anullsrc=r=48000:cl=stereo:d=%s[am];", Fmt(cutTotal, 3).c_str());
            std::wstring mix = L"[am]";
            int k = 0, dk = 0;
            if (ducked) {
                g += Format(L"[%zu:a:0]", duckInput) + fmt + Format(L",asplit=%d", ducked);
                for (int i = 0; i < ducked; ++i) g += Format(L"[dg%d]", i);
                g += L";";
            }
            for (auto& o : auds) {
                const TrackItem& it = *o.it;
                double lin = std::pow(10.0, it.volDb / 20.0) * o.tk->level;
                // (silence where the file's own sound begins late: adelay counts from its first sample)
                std::wstring c = Format(L"[%zu:a:0]", o.input) + CutLead(SeekLead(it.path, o.p.in), true) + L"aresample=async=1:first_pts=0," + fmt;
                if (std::fabs(lin - 1) > 1e-4) c += L",volume=" + Fmt(lin, 4);
                const double ci = o.p.cutIn, whole = ci + o.p.dur + o.p.cutOut;
                const double fi = it.fadeIn > ci ? std::min(it.fadeIn, whole) : 0, fo = it.fadeOut > o.p.cutOut ? std::min(it.fadeOut, whole) : 0;
                if (ci > 0 && (fi > 0 || fo > 0)) c += L",asetpts=PTS+" + Fmt(ci, 6) + L"/TB";
                if (fi > 0) c += L",afade=t=in:st=0:d=" + Fmt(fi, 3);
                if (fo > 0) c += L",afade=t=out:st=" + Fmt(std::max(0.0, whole - fo), 3) + L":d=" + Fmt(fo, 3);
                if (ci > 0 && (fi > 0 || fo > 0)) c += L",asetpts=PTS-" + Fmt(ci, 6) + L"/TB";
                c += Format(L",adelay=%lld:all=1", (long long)std::llround(o.p.out * 1000.0));
                std::wstring lbl = Format(L"[ax%d]", k++);
                if (ducked && it.duck) {   // music under speech: times the gain curve (same axis, both start at 0)
                    std::wstring raw = Format(L"[axr%d]", k);
                    g += c + raw + L";" + raw + Format(L"[dg%d]amultiply", dk++) + lbl + L";";
                } else g += c + lbl + L";";
                mix += lbl;
            }
            g += mix + Format(L"amix=inputs=%d:duration=%s:normalize=0:dropout_transition=0,atrim=0:%s", (int)auds.size() + 1,
                              mainA ? L"first" : L"longest", Fmt(cutTotal, 4).c_str());
            std::wstring post = AudioChain(s, e, st, plan.outDuration, 2);
            g += (post.empty() ? L"" : L"," + post) + aoutLbl;
        } else {
            std::wstring ac = AudioChain(s, e, st, plan.outDuration);
            if (hasV) g += L";";
            g += tl.aIn + (ac.empty() ? L"anull" : ac) + aoutLbl;
        }
        if (waveV) g += L";" + WaveGraph(st, aoutLbl, 30);
    }
    return true;
}

// ---- pieces shared by both builders
bool detail::KeepsCover(const Sources& ss, const Edits& e, const Target& t, const Settings& st) {
    if (t.Video() || t.wave || st.metaStrip || e.clips.empty()) return false;
    const std::wstring mux = Muxer(t.ext);
    if (mux != L"mp3" && mux != L"ipod" && mux != L"flac" && mux != L"aiff") return false;
    for (auto& c : e.clips) if (c.gap || c.src != e.clips[0].src) return false;
    const int i = e.clips[0].src;
    return i >= 0 && i < (int)ss.size() && ss[i].cover && !ss[i].hasVideo;
}
void detail::CoverInput(const Source& s, size_t input, std::vector<std::wstring>& a, std::vector<std::wstring>& maps) {
    AddAll(a, {L"-i", s.path});
    AddAll(maps, {L"-map", Format(L"%zu:v:0", input), L"-c:v", L"copy", L"-disposition:v:0", L"attached_pic"});
}
void detail::MetadataArgs(const Settings& st, bool copyKeep, bool hasV, bool hasA, std::vector<std::wstring>& a) {
    if (st.metaStrip) {
        // Global and per-stream tags (location, camera, dates, encoder ...) are not copied; bitexact keeps ffmpeg's own
        // version strings out, the empty encoder tags drop the rest.
        AddAll(a, {L"-map_metadata", L"-1", L"-map_metadata:s", L"-1", L"-fflags", L"+bitexact", L"-metadata", L"encoder="});
        if (hasV) AddAll(a, {L"-flags:v", L"+bitexact", L"-metadata:s:v", L"encoder="});
        if (hasA) AddAll(a, {L"-flags:a", L"+bitexact", L"-metadata:s:a", L"encoder="});
    } else if (copyKeep) AddAll(a, {L"-map_metadata", L"0"});
    for (auto& [k, v] : st.meta)
        if (!k.empty() && !v.empty()) AddAll(a, {L"-metadata", k + L"=" + v});
}

static bool RemuxVideoOk(const std::string& c) { return c == "h264" || c == "hevc" || c == "av1" || c == "mpeg4" || c == "vp9"; }
static bool RemuxAudioOk(const std::string& c) { return c == "aac" || c == "mp3" || c == "alac" || c == "ac3" || c == "eac3" || c == "opus"; }

Target detail::RemuxTarget(const Sources& ss, const Edits& e, const Target& t) {
    Target r = t;
    if (!t.remux || ss.empty()) return r;
    const Source& s0 = ss[std::clamp(e.clips.empty() ? 0 : e.clips[0].src, 0, (int)ss.size() - 1)];
    r.v = s0.hasVideo && !s0.seq && !s0.image && RemuxVideoOk(s0.vcodec) ? Target::VKeep : Target::VH264;
    r.a = s0.hasAudio && RemuxAudioOk(s0.acodec) ? Target::AKeep : Target::AAac;
    // Several clips: only when they could be stream-copied together (else everything is encoded the same way).
    if (e.multi)
        for (auto& c : e.clips)
            if (c.src >= 0 && c.src < (int)ss.size() && !SourcesConcatCompatible(s0, ss[c.src])) { r.v = Target::VH264; r.a = Target::AAac; break; }
    return r;
}

std::wstring detail::WaveGraph(const Settings& st, const std::wstring& aIn, double fps) {
    int w = std::max(16, st.waveW) & ~1, h = std::max(16, st.waveH) & ~1;
    std::wstring r = RateText(fps);
    // cline = a filled, centred wave; sqrt scale shows quiet passages. The dark frame under it is the background.
    return aIn + L"asplit=2[aout][awv];[awv]" +
           Format(L"showwaves=s=%dx%d:mode=cline:rate=%s:colors=0x%06X:scale=sqrt:draw=full[wvf];", w, h, r.c_str(), st.waveColor & 0xFFFFFF) +
           Format(L"color=c=0x141414:s=%dx%d:r=%s[wbg];[wbg][wvf]overlay=format=auto:shortest=1,format=yuv420p[vout]", w, h, r.c_str());
}

// Settings that leave the streams as they are: a remux may stream-copy (any other Export panel run encodes).
bool PlainRemuxSettings(const Settings& st) {
    return st.outW == 0 && st.outH == 0 && st.outFps <= 0 && st.fitMB <= 0 && st.targetKbps <= 0 && st.sampleRate <= 0 && st.pcmBits <= 0;
}

bool BuildPlan(const Sources& ss, const Edits& eIn, const Target& tIn, const Settings& st, const KeyframeSets& kf,
               const std::wstring& outPath, const std::wstring& listPath, bool allowGpu, Plan& plan, std::wstring& err) {
    plan = Plan{};
    if (ss.empty()) { err = L"nothing to export"; return false; }
    if (eIn.multi) return BuildSequencePlan(ss, eIn, tIn, st, kf, outPath, listPath, allowGpu, plan, err);
    const Target t = RemuxTarget(ss, eIn, tIn);
    const Source& s = ss[0];
    Edits e = eIn;
    if (e.clips.empty()) { err = L"nothing left on the timeline"; return false; }
    const bool single = t.v == Target::VPngFrame;
    bool hasV = t.Video() && s.hasVideo;
    bool mainA = t.Audio() && s.hasAudio && !e.mute && !s.seq;
    bool trackA = t.Audio() && e.tr.HasAudible();
    bool hasA = mainA || trackA;
    const bool waveV = t.wave && !hasV && hasA;
    if (!hasV && !hasA) { err = t.Video() ? L"the file has no video" : L"there's no audio to export"; return false; }
    std::wstring mux = Muxer(t.ext);
    if (t.v == Target::VPngSeq || t.v == Target::VPngFrame || t.v == Target::VJpgSeq) mux = L"image2";
    if (mux.empty()) { err = L"can't write ." + t.ext + L" files"; return false; }
    plan.copy = CopyStatus(ss, e, t);
    if (single || t.wave || (st.xo && !(t.remux && PlainRemuxSettings(st)))) { plan.copy.video = plan.copy.audio = plan.copy.lossless = false; }
    double fps = e.fps > 0 ? e.fps : (s.seqFps > 0 ? s.seqFps : 24);
    auto& a = plan.args;
    AddAll(a, {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y", L"-progress", L"pipe:1", L"-nostats"});
    bool copyPipe = hasV ? plan.copy.video : plan.copy.audio;
    // Copied sound can only be cut between packets. These lose nothing when they are written again, so they are cut to the sample.
    if (copyPipe && !hasV && (e.clips.size() > 1 || e.clips[0].in > 0 || e.clips[0].out < s.duration - 1e-6))
        for (const char* c : {"pcm_s16le", "pcm_s24le", "pcm_s16be", "pcm_s24be", "flac"}) if (s.acodec == c) copyPipe = false;
    std::wstring fam = Family(t.ext);
    if (copyPipe) {
        bool snap = hasV && !s.intraOnly;
        std::vector<Clip> segs = CopyPieces(e, kf, snap);
        for (auto& g : segs) plan.outDuration += g.out - g.in;
        double from = segs[0].in;
        if (segs.size() == 1) {
            // ffmpeg looks a little before the asked time for files that are found by decoding time, which is one key frame
            // too early when it's asked for the key frame itself.
            if (snap && from > 0.0005 && !Broadcast(s) && s.format.find("mp4") == std::string::npos && !kf.empty()) {
                auto next = std::upper_bound(kf[0].begin(), kf[0].end(), from + 1e-3);
                from += next == kf[0].end() ? 0.14 : std::min(0.14, (*next - from) * 0.9);
            }
            if (from > 0.0005) AddAll(a, {L"-ss", Fmt(from, 6)});
            AddAll(a, {L"-i", s.path});
        } else {
            plan.listText = "ffconcat version 1.0\n";
            for (auto& g : segs)
                plan.listText += ConcatPiece(s, g, snap && !kf.empty() ? &kf[0] : nullptr);
            AddAll(a, {L"-f", L"concat", L"-safe", L"0", L"-i", listPath});
        }
        // (-t belongs to the output, so it has to come after the cover's input)
        std::vector<std::wstring> cover;
        if (KeepsCover(ss, e, t, st)) CoverInput(s, 1, a, cover);
        if (segs.size() == 1) AddAll(a, {L"-t", Fmt(segs[0].out - from, 6)});
        if (hasV) AddAll(a, {L"-map", L"0:v:0", L"-c:v", L"copy"});
        if (hasA) {
            AddAll(a, {L"-map", L"0:a:0?"});
            if (plan.copy.audio) AddAll(a, {L"-c:a", L"copy"});
            else {
                AudioEncoder(s, t, st, a);
                Edits ec = e;
                ec.clips = segs;   // the bleeps sit where the (keyframe-snapped) pieces put them
                std::wstring af = AudioChain(s, ec, st, plan.outDuration, 0, &segs);
                if (!af.empty()) AddAll(a, {L"-af", af});
            }
        }
        bool subs = hasV && s.hasSubs && fam == Family(s.ext) && !st.metaStrip;
        if (subs) AddAll(a, {L"-map", L"0:s?", L"-c:s", L"copy"});
        if (!hasA) a.push_back(L"-an");
        if (!hasV && cover.empty()) a.push_back(L"-vn");
        a.insert(a.end(), cover.begin(), cover.end());
        if (!subs) a.push_back(L"-sn");
        AddAll(a, {L"-dn", L"-avoid_negative_ts", L"make_zero"});
        if (segs.size() > 1 || st.metaStrip) AddAll(a, {L"-map_chapters", L"-1"});   // one piece: ffmpeg moves and cuts them with it
        MetadataArgs(st, true, hasV, hasA, a);
    } else {
        size_t n = e.clips.size();
        std::vector<double> leads, ends;
        bool sequential = s.vcodec == "webp_anim" || s.vcodec == "apng";
        for (auto& g : e.clips) {
            plan.outDuration += g.out - g.in;
            double from = sequential ? 0 : g.in;
            leads.push_back(SourceInput(s, from, g.out - from, a, plan.listText, listPath, fps));
            // ffmpeg counts -t from the first picture or sample it gets: where one begins late, the piece would end late as well.
            const bool late = (s.vLate > 0 || s.aLate > 0) && !s.seq && !sequential && g.out < s.duration - 1e-6;
            ends.push_back(late ? leads.back() + g.out - from : 0);
        }
        double cutTotal = plan.outDuration;   // length of the cut-together clip, before speed
        plan.outDuration /= (e.speed > 0 ? e.speed : 1);
        std::wstring g;
        std::wstring vIn = L"[0:v:0]", aIn = L"[0:a:0]";
        auto input = [&](size_t i) { return Format(L"[%zu:v:0]", i); };
        auto label = [&](size_t i) { return Format(L"[anim%zu]", i); };
        if (sequential && hasV) {
            for (size_t i = 0; i < n; ++i)
                g += input(i) + L"trim=start=" + Fmt(e.clips[i].in, 6) + L",setpts=PTS-STARTPTS" + label(i) + L";";
            vIn = label(0);
        }
        auto cut = [&](size_t i) { return leads[i] > 0 || ends[i] > 0; };
        auto sound = [&](size_t i) { return cut(i) ? Format(L"[snd%zu]", i) : Format(L"[%zu:a:0]", i); };
        for (size_t i = 0; i < n; ++i) {
            if (!cut(i)) continue;
            if (hasV) g += input(i) + CutLead(leads[i], false, ends[i]) + L"null" + label(i) + L";";
            if (mainA) g += Format(L"[%zu:a:0]", i) + CutLead(leads[i], true, ends[i]) + L"anull" + sound(i) + L";";
        }
        if (cut(0)) { vIn = label(0); aIn = sound(0); }
        if (n > 1) {
            for (size_t i = 0; i < n; ++i) {
                if (hasV) g += sequential || cut(i) ? label(i) : input(i);
                if (mainA) g += sound(i);
            }
            g += Format(L"concat=n=%zu:v=%d:a=%d", n, hasV ? 1 : 0, mainA ? 1 : 0);
            if (hasV) g += L"[vc]";
            if (mainA) g += L"[ac]";
            g += L";";
            vIn = L"[vc]";
            aIn = L"[ac]";
        }
        Tail tl{vIn, mainA ? aIn : L"", cutTotal, n};
        std::vector<std::wstring> enc;
        if (!AppendTail(s, e, t, st, allowGpu, tl, hasV, hasA, plan, g, enc, err)) return false;
        std::vector<std::wstring> cover;
        if (KeepsCover(ss, e, t, st)) CoverInput(s, std::count(a.begin(), a.end(), L"-i"), a, cover);
        AddAll(a, {L"-filter_complex", g});
        if (hasV || waveV) AddAll(a, {L"-map", L"[vout]"});
        if (hasA) AddAll(a, {L"-map", L"[aout]"});
        for (auto& x : enc) a.push_back(x);
        if (!hasA) a.push_back(L"-an");
        a.insert(a.end(), cover.begin(), cover.end());
        AddAll(a, {L"-sn", L"-dn"});
        // Chapters only fit a film that still runs from its beginning or to its end at its own speed.
        const bool whole = n == 1 && e.speed == 1 && leads[0] <= 0 && !s.seq && (s.duration <= 0 || e.clips[0].out > s.duration - 0.05);
        if (!whole || st.metaStrip) AddAll(a, {L"-map_chapters", L"-1"});
        // (the Export panel's runs keep ffmpeg's default: the first input's global tags)
        MetadataArgs(st, !s.seq && !st.xo, hasV || waveV, hasA, a);
        if (single) { AddAll(a, {L"-frames:v", L"1", L"-update", L"1"}); plan.outDuration = 0.5; }
        else if (hasV && mux == L"image2") AddAll(a, {L"-start_number", L"1"});
    }
    if (fam == L"mp4" || fam == L"mov" || fam == L"m4a" || fam == L"3gp") AddAll(a, {L"-movflags", L"+faststart"});
    AddAll(a, {L"-f", mux, outPath});
    return true;
}

std::vector<std::wstring> FrameArgs(const Source& s, const Edits& e, double t, const std::wstring& outPath) {
    std::vector<std::wstring> a;
    AddAll(a, {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-y"});
    std::string list;
    double lead = 0;
    double fps = e.fps > 0 ? e.fps : (s.seqFps > 0 ? s.seqFps : 24);
    if (s.seq && s.seqPattern.empty()) {
        // Non-contiguous sequence: the frame is simply that file.
        size_t i = std::min(s.seqFiles.size() - 1, (size_t)std::max(0.0, std::floor(t * fps + 1e-6)));
        AddAll(a, {L"-i", s.seqFiles[i]});
    } else if (s.vcodec == "webp_anim" || s.vcodec == "apng") {
        // Animated WebP needs its previous canvas. Seeking the compressed
        // input can return success with no frame. Decode up to the target.
        AddAll(a, {L"-i", s.path, L"-ss", Fmt(t, 6)});
    } else lead = SourceInput(s, t, 0, a, list, L"", fps);
    Target tg;
    tg.ext = L"png";
    tg.v = Target::VKeep;
    Settings st;
    bool gif = false;
    std::wstring vf = CutLead(lead, false) + VideoChain(s, e, tg, st, 0, L"", false, gif);
    if (!vf.empty() && vf.back() == L',') vf.pop_back();
    AddAll(a, {L"-map", L"0:v:0", L"-frames:v", L"1"});
    if (!vf.empty()) AddAll(a, {L"-vf", vf});
    AddAll(a, {L"-c:v", L"png", L"-update", L"1", L"-f", L"image2", outPath});
    return a;
}

// Two-pass encoders (fit in N MB): pass 1 writes the statistics only.
static bool TwoPassEncoder(const Target& t) { return t.v == Target::VH264 || t.v == Target::VVP9; }

// Everything an export needs besides the command line: reversed copies of clips, the ducking gain curve, the text frames.
// Owns the temporary files (deleted when it goes away).
struct ExportPrep {
    Sources ss;
    Edits e;
    Settings st;
    std::vector<std::wstring> temps;
    std::wstring textDir;
    ~ExportPrep() {
        for (auto& f : temps) DeleteFileW(f.c_str());
        if (!textDir.empty()) {
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileW((textDir + L"\\*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE) {
                do { if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((textDir + L"\\" + fd.cFileName).c_str()); } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            RemoveDirectoryW(textDir.c_str());
        }
    }
};

static bool Prepare(ExportPrep& p, const Target& t, Job& job, std::wstring& err) {
    static std::atomic<unsigned> counter{0};
    if (!MaterializeReverse(p.ss, p.e, job, p.temps, err)) return false;
    double cutTotal = 0;
    if (p.e.multi) cutTotal = p.e.SeqLen();
    else for (auto& c : p.e.clips) cutTotal += c.out - c.in;
    if (t.Audio() && p.e.tr.AnyDuck() && p.st.speech && !p.st.speech->empty()) {
        std::wstring w = TempDir() + Format(L"\\duck-%lu-%u.wav", GetCurrentProcessId(), counter.fetch_add(1));
        if (WriteDuckWav(p.e, *p.st.speech, cutTotal, w)) { p.st.duckWav = w; p.temps.push_back(w); }
        else Log(L"edit.av: couldn't write the ducking curve - music stays at its level");
    }
    if (t.Video() && p.e.tr.HasText()) {
        Source geo = GeoSource(p.ss, p.e);
        int ow, oh;
        OutputSize(geo, p.e, ow, oh);
        p.textDir = TempDir() + Format(L"\\text-%lu-%u", GetCurrentProcessId(), counter.fetch_add(1));
        CreateDirectoryW(p.textDir.c_str(), nullptr);
        job.Progress(0, L"Drawing the text…");
        std::vector<TextTrackInput> tin;
        ComPtr<IDWriteFactory> dw = p.st.dwrite;
        if (!dw) DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), reinterpret_cast<IUnknown**>(dw.GetAddressOf()));
        if (!dw || !RenderTextTracks(p.e, ow, oh, cutTotal, dw.Get(), p.textDir, tin, err, [&job] { return job.Cancelled(); })) {
            if (err.empty()) err = L"couldn't draw the text";
            return false;
        }
        p.st.textDir = p.textDir;
    }
    return true;
}

// ---- two-pass loudness: the measuring pass
static std::mutex g_loudMx;
struct LoudResult {
    Settings::Loud first;
    AudioLevels meter;
};
static std::map<std::wstring, LoudResult> g_loudCache;

// Cache entries include the file revision. A new recording saved at the
// same path must never inherit another recording's normalization gain.
static std::wstring AudioRevision(const Sources& sources, const Edits& edits, Job& job) {
    std::wstring result;
    std::set<std::wstring> checked;
    auto add = [&](const std::wstring& path) {
        if (job.Cancelled()) return false;
        if (!checked.insert(path).second) return true;
        auto file = ReadEditFileRevision(path);
        if (!file.Valid()) return false;
        result += Format(L"|%llu,%lld,%lld,%lld:",file.volume,file.size,file.written,file.changed);
        for (BYTE b : file.id) result += wchar_t(0x100 + b);
        return true;
    };
    for (const auto& s : sources) if (s.hasAudio && !add(s.path)) return {};
    // Audio layers are also allowed to refer directly to an external file.
    for (const auto& item : edits.tr.items)
        if (item.kind == ItemKind::Audio && !add(item.path)) return {};
    return result;
}

static bool LoudNumber(const std::string& t, const char* key, double& v) {
    auto p = t.rfind(std::string("\"") + key + "\"");
    if (p == t.npos || (p=t.find(':',p)) == t.npos || (p=t.find('"',p)) == t.npos) return false;
    char* end = nullptr;
    double value = strtod(t.c_str()+p+1,&end);
    if (end == t.c_str()+p+1 || *end != '"' || !std::isfinite(value)) return false;
    v = value;
    return true;
}

static bool ParseLoudJson(const std::string& t, Settings::Loud& m) {
    m = {};
    m.ok = LoudNumber(t,"input_i",m.I) && LoudNumber(t,"input_tp",m.TP) && LoudNumber(t,"input_lra",m.LRA) &&
           LoudNumber(t,"input_thresh",m.thresh) && LoudNumber(t,"target_offset",m.offset);
    return m.ok;
}
static bool ReadLevels(const std::string& t, AudioLevels& levels, double duration) {
    levels = {};
    levels.hasIntegrated = duration >= .4 && LoudNumber(t,"input_i",levels.integrated);
    levels.hasPeak = LoudNumber(t,"input_tp",levels.peak);
    levels.hasRange = duration >= 3 && levels.hasIntegrated && LoudNumber(t,"input_lra",levels.range);
    constexpr std::string_view prefix = "] Peak level dB: ";
    auto pos = t.rfind(prefix);
    if (pos != t.npos) {
        const char* start = t.c_str()+pos+prefix.size();
        char* end = nullptr;
        double peak = strtod(start,&end);
        if (end != start && std::isfinite(peak)) { levels.hasSample=true; levels.sample=peak; }
        else if (!levels.hasPeak && !levels.hasIntegrated && std::string_view(start).starts_with("-inf"))
            levels.silence = true;
    }
    return levels.hasIntegrated || levels.hasPeak || levels.hasSample || levels.silence;
}

// Same edit, same chain up to loudnorm, audio only, into the null muxer; loudnorm prints its statistics at the end.
static bool MeasurePrepared(const Sources& ss, const Edits& e, const Settings& stIn, const KeyframeSets& kf, Job& job, Settings::Loud& out,
                            std::wstring& err, AudioLevels* levels = nullptr, bool* gated = nullptr) {
    static std::atomic<unsigned> counter{0};
    Target ta;
    ta.ext = L"wav";
    ta.a = Target::APcm;
    Settings st = stIn;
    st.loudMeasure = !levels;
    st.meterOutput = levels != nullptr;
    if (!levels) st.loud = {};
    st.fitMB = 0; st.targetKbps = 0; st.audioKbps = 0;
    st.sampleRate = 0; st.pcmBits = 0;
    st.metaStrip = false; st.meta.clear();
    st.xo = true;
    std::wstring listPath = TempDir() + Format(L"\\loud-%lu-%u.txt", GetCurrentProcessId(), counter.fetch_add(1));
    Plan plan;
    if (!BuildPlan(ss, e, ta, st, kf, L"NUL", listPath, false, plan, err)) return false;
    auto& a = plan.args;
    if (a.size() < 4) { err = L"no sound to measure"; return false; }
    for (size_t i = 0; i + 1 < a.size(); ++i) if (a[i] == L"-loglevel") a[i + 1] = L"info";   // loudnorm prints at info
    a.resize(a.size() - 3);
    AddAll(a, {L"-f", L"null", L"NUL"});
    // The command without its temporary names is the key: the same sound measured again gives the same numbers.
    std::wstring key;
    for (auto& x : a) key += (x.rfind(listPath, 0) == 0 ? std::wstring(L"<list>") : x) + L"\x1f";
    key += Utf8ToWide(plan.listText.c_str());
    for (auto& [lp, lt] : plan.moreLists) key += Utf8ToWide(lt.c_str());
    auto revision = AudioRevision(ss,e,job);
    if (job.Cancelled()) return false;
    key += revision;
    bool cacheable = !revision.empty() && key.size() <= 32768;
    if (cacheable) {
        std::lock_guard<std::mutex> l(g_loudMx);
        auto it = g_loudCache.find(key);
        if (it != g_loudCache.end()) {
            if (levels) { *levels = it->second.meter; levels->reused = true; }
            else out = it->second.first;
            Log(L"edit.av: loudness reused");
            return true;
        }
    }
    if (!plan.listText.empty() && !WriteUtf8(listPath, plan.listText)) { err = L"couldn't write a temporary file"; return false; }
    for (auto& [lp, lt] : plan.moreLists) if (!WriteUtf8(lp,lt)) {
        DeleteFileW(listPath.c_str());
        for (auto& item : plan.moreLists) DeleteFileW(item.first.c_str());
        err = L"Couldn't prepare audio inputs.";
        return false;
    }
    double outDur = std::max(0.001, plan.outDuration), t0 = NowMs();
    std::string line;
    double outTime = 0;
    job.Progress(stIn.progBase, stIn.progPrefix + L"Measuring the loudness…");
    ProcResult r = RunProcess(FfmpegExe(), a, [&](const char* d, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            char ch = d[i];
            if (ch != '\n') { if (ch != '\r') line += ch; continue; }
            if (line.rfind("out_time_us=", 0) == 0 || line.rfind("out_time_ms=", 0) == 0) { long long us = _atoi64(line.c_str() + 12); if (us > 0) outTime = us / 1e6; }
            else if (line.rfind("progress=", 0) == 0)
                job.Progress(stIn.progBase + stIn.progSpan * float(std::clamp(outTime / outDur, 0.0, 1.0)) * 0.999f,
                             stIn.progPrefix + L"Measuring the loudness · " + TimeText(outTime, false) + L" of " + TimeText(outDur, false));
            line.clear();
        }
        return true;
    }, [&job] { return job.Cancelled(); });
    DeleteFileW(listPath.c_str());
    for (auto& [lp, lt] : plan.moreLists) DeleteFileW(lp.c_str());
    if (!r.Ok()) { err = r.cancelled ? L"cancelled" : FfmpegProblem(r); return false; }
    if (job.Cancelled()) return false;
    if (!revision.empty() && revision != AudioRevision(ss,e,job)) {
        err = L"The recording changed during measurement. Check the source and try again.";
        return false;
    }
    if (levels) {
        if (!ReadLevels(r.errTail,*levels,outDur)) { err = L"Audio levels unavailable."; return false; }
    } else {
        if (!ParseLoudJson(r.errTail, out)) {
            if (gated) *gated = r.errTail.find("\"input_i\"") != std::string::npos;
            err = L"no loudness numbers (silent?)";
            return false;
        }
        Log(L"edit.av: loudness measured in %.0f ms: I %.2f TP %.2f LRA %.2f thresh %.2f offset %.2f", NowMs() - t0,
            out.I,out.TP,out.LRA,out.thresh,out.offset);
    }
    if (cacheable) {
        std::lock_guard<std::mutex> l(g_loudMx);
        if (g_loudCache.size() >= 32) g_loudCache.clear();
        g_loudCache[key] = {out,levels ? *levels : AudioLevels{}};
    }
    return true;
}

// Decode through the same PCM plan as a WAV export. Seeking an input or slicing
// the edits here would restart fades, ducking, bleep phase and tempo filters.
// Seek the *output* instead. The decoder has a deadline and a hard PCM cap.
bool detail::MixSample(const Sources& sources, const Edits& edits, const Settings& settings,
                       const Audition& sample, Job& job, std::vector<char>& pcm, std::wstring& err) {
    if (sample.original || edits.normalize || !(edits.speed > 0) || edits.clips.empty() ||
        (!edits.multi && edits.clips.size() != 1) ||
        std::any_of(edits.clips.begin(), edits.clips.end(), [](const Clip& c) { return c.reverse; })) {
        err = L"Export this mix to hear all its effects."; return false;
    }
    const double base = edits.multi ? 0 : edits.clips.front().in;
    const double at = (sample.start - base) / edits.speed;
    const double duration = std::min(5., (sample.end - sample.start) / edits.speed);
    if (!(at >= 0 && duration > 0) || !std::isfinite(at) || !std::isfinite(sample.end)) {
        err = L"Select a passage inside the mix."; return false;
    }

    Target wav;
    wav.ext = L"wav";
    wav.a = Target::APcm;
    ExportPrep prep{sources, edits, settings};
    prep.st.xo = true;
    prep.st.sampleRate = 48000;
    prep.st.pcmBits = 16;
    if (!Prepare(prep, wav, job, err) || job.Cancelled()) return false;
    if (edits.tr.AnyDuck() && prep.st.duckWav.empty()) {
        err = L"Could not prepare ducking for this passage."; return false;
    }

    static std::atomic<unsigned> counter{0};
    auto list = TempDir() + Format(L"\\listen-%lu-%u.txt", GetCurrentProcessId(), counter.fetch_add(1));
    Plan plan;
    if (!BuildPlan(prep.ss, prep.e, wav, prep.st, {}, L"pipe:1", list, false, plan, err)) return false;
    auto& args = plan.args;
    // The progress stream shares stdout with the monitor. Never leak text to
    // the device if a future plan changes the output or progress convention.
    auto progress = std::find(args.begin(), args.end(), L"-progress");
    if (args.size() < 6 || args[args.size()-3] != L"-f" || args[args.size()-2] != L"wav" ||
        progress >= args.end()-4 || progress[1] != L"pipe:1") {
        err = L"Could not prepare a PCM sample."; return false;
    }
    args.erase(progress, progress + 2);
    args.resize(args.size() - 3);
    AddAll(args, {L"-ss", Fmt(at, 8), L"-t", Fmt(duration, 8), L"-ac", L"2", L"-f", L"s16le", L"pipe:1"});
    auto write = [&](const std::wstring& path, const std::string& text) {
        prep.temps.push_back(path);
        if (WriteUtf8(path, text)) return true;
        err = L"Could not prepare a temporary audio list."; return false;
    };
    if (!plan.listText.empty() && !write(list, plan.listText)) return false;
    for (auto& [path, text] : plan.moreLists) if (!write(path, text)) return false;
    return DecodeSample(args, job, pcm, err);
}

bool MeasureAudioEdit(const Sources& sources, const Edits& edits, const Settings& settings,
                      const KeyframeSets& kf, Job& job, AudioLevels& levels, std::wstring& err) {
    if (sources.empty() || edits.clips.empty() || (edits.mute && !edits.tr.HasAudible())) { err=L"No audible output."; return false; }
    Target ta;
    ta.ext = L"wav";
    ta.a = Target::APcm;
    ExportPrep prep{sources,edits,settings};
    if (!Prepare(prep,ta,job,err) || job.Cancelled()) return false;
    auto& st = prep.st;
    st.loud = {};
    if (prep.e.normalize) {
        // Follow RunExport's fallback to single-pass normalization for gated
        // input, but never publish an estimate if the source changed.
        std::wstring why;
        st.progSpan = .5f;
        bool gated = false;
        if (!MeasurePrepared(prep.ss,prep.e,st,kf,job,st.loud,why,nullptr,&gated) && !gated) {
            err=why; return false;
        }
        if (job.Cancelled()) return false;
        st.progBase = .5f;
    }
    Settings::Loud scratch;
    return MeasurePrepared(prep.ss,prep.e,st,kf,job,scratch,err,&levels);
}

bool RunExport(const Sources& ssIn, const Edits& eIn, const Target& t, const Settings& stIn, KeyframeSets kf,
               const std::wstring& outPath, Job& job, std::wstring& err, double* encodeSpeed) {
    auto cancelled = [&job] { return job.Cancelled(); };
    if (ssIn.empty()) { err = L"nothing to export"; return false; }
    ExportPrep prep{ssIn, eIn, stIn};
    // One picture is a short part at the playhead. It is cut out first: the text and reversed clips below are made for it only.
    if (t.v == Target::VPngFrame && !eIn.clips.empty()) { PinFormat(prep.ss, prep.e); prep.e = SliceFrame(prep.e, stIn.frameTime); }
    if (!Prepare(prep, t, job, err)) return false;
    if (job.Cancelled()) return false;
    const Sources& ss = prep.ss;
    const Edits& e = prep.e;
    Settings& st = prep.st;
    // Fit in N MB: the bit rate from the length (two passes where the encoder can).
    bool twoPass = false;
    std::wstring passLog;
    if (st.fitMB > 0 && t.Video()) {
        double dur = std::max(0.1, OutputDuration(e, false, kf));
        int ak = t.Audio() ? (st.audioKbps > 0 ? st.audioKbps : st.quality >= 85 ? 256 : st.quality >= 60 ? 192 : st.quality >= 35 ? 160 : 128) : 0;
        st.xo = true;
        st.targetKbps = FitBitrate(st.fitMB, dur, ak);
        st.audioKbps = ak;
        st.gpu = false;   // GPU encoders have no second pass
        twoPass = TwoPassEncoder(t);
        passLog = TempDir() + Format(L"\\pass-%lu-%llu", GetCurrentProcessId(), (unsigned long long)GetTickCount64());
        Log(L"edit.av: fit in %.1f MB over %.2f s -> video %d kbps + audio %d kbps (%s)", st.fitMB, dur, st.targetKbps, ak, twoPass ? L"two passes" : L"one pass");
    } else if (st.fitMB > 0 && t.Audio() && (t.a == Target::AMp3 || t.a == Target::AAac || t.a == Target::AOpus || t.a == Target::AVorbis)) {
        // Audio only: the bit rate is the whole file (one pass: audio encoders have no second one).
        double dur = std::max(0.1, OutputDuration(e, false, kf));
        st.xo = true;
        st.audioKbps = FitAudioBitrate(st.fitMB, dur);
        Log(L"edit.av: fit in %.1f MB over %.2f s -> audio %d kbps", st.fitMB, dur, st.audioKbps);
    }
    // Loudness, pass 1 (unless the numbers came with the settings - a split export measures once for all its parts).
    if (e.normalize && t.Audio() && !st.loud.ok) {
        std::wstring merr;
        if (!MeasurePrepared(ss, e, st, kf, job, st.loud, merr)) {
            if (job.Cancelled()) return false;
            Log(L"edit.av: loudness not measured (%s) - one pass", merr.c_str());
        }
    }
    // Every file must still be there (a clip's file may have been moved or deleted while editing).
    for (auto& c : e.clips) {
        if (c.src < 0 || c.src >= (int)ss.size()) { err = L"a clip lost its file"; return false; }
        const Source& s = ss[c.src];
        const std::wstring& p = s.seq && !s.seqFiles.empty() ? s.seqFiles.front() : s.path;
        if (!c.gap && GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) { err = NameOf(s.path) + L" is missing - relink it first"; return false; }
    }
    for (auto& it : e.tr.items) {
        bool used = !it.IsText() && it.track >= 0 && it.track < (int)e.tr.tracks.size() && !e.tr.tracks[it.track].off;
        if (used && GetFileAttributesW(it.path.c_str()) == INVALID_FILE_ATTRIBUTES) { err = NameOf(it.path) + L" is missing - relink it first"; return false; }
    }
    CopyInfo cp = CopyStatus(ss, e, t);
    kf.resize(ss.size());
    if (cp.video && t.Video()) {
        // Lossless cuts start on keyframes: find them for every source that is cut somewhere other than a keyframe.
        for (size_t i = 0; i < ss.size(); ++i) {
            const Source& s = ss[i];
            if (s.intraOnly || !s.hasVideo || !kf[i].empty()) continue;
            bool anyCut = false, used = false;
            for (auto& c : e.clips) if (c.src == (int)i) { used = true; if (c.in > 0.0005 || e.clips.size() > 1) anyCut = true; }
            if (!used || !anyCut) continue;
            job.Progress(0, L"Finding keyframes…");
            ProbeKeyframes(s, kf[i], cancelled);
            if (job.Cancelled()) return false;
            if (kf[i].empty()) kf[i].push_back(0);
        }
    }
    static std::atomic<unsigned> counter{0};
    std::wstring listPath = TempDir() + Format(L"\\concat-%lu-%u.txt", GetCurrentProcessId(), counter.fetch_add(1));
    bool ok = false;
    std::vector<std::pair<std::wstring, std::string>> moreLists;
    auto dropLists = [&] { for (auto& l : moreLists) DeleteFileW(l.first.c_str()); };
    for (int attempt = 0; attempt < 2 && !ok; ++attempt) {
        Plan plan;
        if (!BuildPlan(ss, e, t, st, kf, outPath, listPath, attempt == 0, plan, err)) return false;
        if (!plan.listText.empty() && !WriteUtf8(listPath, plan.listText)) { err = L"couldn't write a temporary file"; return false; }
        for (auto& [lp, lt] : plan.moreLists) if (!WriteUtf8(lp, lt)) { err = L"couldn't write a temporary file"; return false; }
        moreLists = plan.moreLists;
        if (LogEnabled()) {
            std::wstring cmd;
            for (auto& x : plan.args) AppendArg(cmd, x);
            Log(L"edit.av: ffmpeg %s", cmd.c_str());
        }
        double t0 = NowMs(), outDur = std::max(0.001, plan.outDuration);
        auto runPass = [&](const std::vector<std::wstring>& args, float base0, float span0, const std::wstring& what) {
            std::string line;
            double outTime = 0, speed = 0, p0 = NowMs();
            // (a split export gives each part its own stretch of the bar)
            const float base = st.progBase + base0 * st.progSpan, span = span0 * st.progSpan;
            job.Progress(base, st.progPrefix + what);
            return RunProcess(FfmpegExe(), args, [&](const char* d, size_t n) {
                for (size_t i = 0; i < n; ++i) {
                    char ch = d[i];
                    if (ch != '\n') { if (ch != '\r') line += ch; continue; }
                    if (line.rfind("out_time_us=", 0) == 0 || line.rfind("out_time_ms=", 0) == 0) {
                        long long us = _atoi64(line.c_str() + 12);
                        if (us > 0) outTime = us / 1e6;
                    } else if (line.rfind("speed=", 0) == 0) speed = atof(line.c_str() + 6);
                    else if (line.rfind("progress=", 0) == 0) {
                        double frac = std::clamp(outTime / outDur, 0.0, 1.0);
                        double el = (NowMs() - p0) / 1000.0;
                        std::wstring txt = TimeText(outTime, false) + L" of " + TimeText(outDur, false);
                        if (span0 < 1) txt = (base0 > 0 ? L"Pass 2 · " : L"Pass 1 · ") + txt;
                        txt = st.progPrefix + txt;
                        if (speed > 0) txt += L" · " + Fmt(speed, speed < 10 ? 1 : 0) + L"×";
                        if (frac > 0.02 && el > 1) txt += L" · " + TimeText(el * (1 - frac) / frac, false) + L" left";
                        job.Progress(float(base + span * frac), txt);
                    }
                    line.clear();
                }
                return true;
            }, cancelled);
        };
        ProcResult r;
        if (twoPass && !plan.copy.lossless && plan.args.size() > 3) {
            // pass 1: same graph, statistics only (output to the null muxer); pass 2: the real file
            std::vector<std::wstring> p1(plan.args.begin(), plan.args.end() - 3), p2 = p1;
            AddAll(p1, {L"-pass", L"1", L"-passlogfile", passLog, L"-f", L"null", L"NUL"});
            AddAll(p2, {L"-pass", L"2", L"-passlogfile", passLog});
            p2.insert(p2.end(), plan.args.end() - 3, plan.args.end());
            r = runPass(p1, 0.f, 0.5f, L"Pass 1 of 2…");
            if (r.Ok() && !job.Cancelled()) r = runPass(p2, 0.5f, 0.5f, L"Pass 2 of 2…");
            for (auto* sfx : {L"-0.log", L"-0.log.mbtree", L"-0.log.temp", L"-0.log.mbtree.temp"}) DeleteFileW((passLog + sfx).c_str());
        } else r = runPass(plan.args, 0.f, 1.f, plan.copy.lossless ? L"Copying streams (lossless)…" : L"Encoding…");
        double ms = NowMs() - t0;
        if (r.cancelled || job.Cancelled()) { DeleteFileW(listPath.c_str()); dropLists(); return false; }
        if (r.Ok()) {
            ok = true;
            if (encodeSpeed) *encodeSpeed = ms > 0 ? plan.outDuration / (ms / 1000.0) : 0;
            Log(L"edit.av: export done in %.0f ms (%s, %.2f s out)", ms, plan.copy.lossless ? L"stream copy" : L"re-encode", plan.outDuration);
            break;
        }
        err = FfmpegProblem(r);
        Log(L"edit.av: ffmpeg failed (exit %lu): %s", r.exitCode, err.c_str());
        if (!plan.usesGpu) break;
        Log(L"edit.av: GPU encode failed - retrying with the software encoder");
        job.Progress(0, L"GPU encoder failed - using the software encoder");
        DeleteFileW(outPath.c_str());
    }
    DeleteFileW(listPath.c_str());
    dropLists();
    if (ok) err.clear();
    return ok;
}

bool MeasureLoudness(const Sources& ssIn, const Edits& eIn, const Settings& stIn, const KeyframeSets& kf, Job& job, Settings::Loud& out,
                     std::wstring& err) {
    if (ssIn.empty()) { err = L"nothing to measure"; return false; }
    Target ta;
    ta.ext = L"wav";
    ta.a = Target::APcm;
    ExportPrep prep{ssIn, eIn, stIn};   // reversed clips, ducking curve: the sound exactly as the export makes it
    if (!Prepare(prep, ta, job, err)) return false;
    return MeasurePrepared(prep.ss, prep.e, prep.st, kf, job, out, err);
}

// ================================================================================================ extraction
void ExtractThumbs(const Source& s, int n, int tw, int th, const std::function<void(int, std::vector<uint8_t>&&)>& got,
                   const std::function<bool()>& cancelled) {
    if (!s.hasVideo || n <= 0 || s.duration <= 0) return;
    const size_t frameBytes = size_t(tw) * th * 4;
    std::wstring scale = Format(L"scale=%d:%d:flags=fast_bilinear", tw, th);
    auto reader = [&](int firstIndex, int maxFrames, std::vector<int> order) {
        std::vector<uint8_t> cur;
        int k = 0;
        return [=, &got](const char* d, size_t len) mutable {
            while (len > 0 && k < maxFrames) {
                size_t take = std::min(len, frameBytes - cur.size());
                cur.insert(cur.end(), d, d + take);
                d += take; len -= take;
                if (cur.size() == frameBytes) {
                    int idx = order.empty() ? firstIndex + k : order[k];
                    got(idx, std::move(cur));
                    cur.clear();
                    cur.reserve(frameBytes);
                    ++k;
                }
            }
            return k < maxFrames;
        };
    };
    if (s.seq) {
        // Decode only the frames we show: a concat list of n evenly spaced files.
        int count = (int)s.seqFiles.size();
        n = std::min(n, count);
        std::string list = "ffconcat version 1.0\n";
        std::vector<int> order;
        for (int k = 0; k < n; ++k) {
            int i = std::min(count - 1, int((k + 0.5) * count / n));
            list += "file " + ConcatPath(s.seqFiles[i]) + "\nduration 1\n";
            order.push_back(k);
        }
        static std::atomic<unsigned> c{0};
        std::wstring lp = TempDir() + Format(L"\\thumbs-%lu-%u.txt", GetCurrentProcessId(), c.fetch_add(1));
        if (!WriteUtf8(lp, list)) return;
        RunProcess(FfmpegExe(), {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-f", L"concat", L"-safe", L"0", L"-i", lp,
                                 L"-vf", scale, L"-fps_mode", L"passthrough", L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                   reader(0, n, order), cancelled);
        DeleteFileW(lp.c_str());
        return;
    }
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    GetFileAttributesExW(s.path.c_str(), GetFileExInfoStandard, &fa);
    uint64_t size = (uint64_t(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    double step = s.duration / n;
    if (s.duration <= 150 && size < 700ull * 1024 * 1024) {
        // Short file: one decoding pass, frames come out in order (left to right).
        RunProcess(FfmpegExe(), {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-ss", Fmt(step * 0.5, 4), L"-i", s.path,
                                 L"-map", L"0:v:0", L"-an", L"-sn", L"-dn", L"-vf", L"fps=fps=" + Fmt(1.0 / step, 6) + L"," + scale,
                                 L"-frames:v", std::to_wstring(n), L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                   reader(0, n, {}), cancelled);
        return;
    }
    // Long file: one seek per thumbnail (nearest keyframe), coarse to fine, three at a time.
    std::vector<int> order;
    std::vector<bool> used(n, false);
    for (int div = 1; (int)order.size() < n; div *= 2) {
        for (int j = 0; j < div; ++j) {
            int k = std::min(n - 1, int((j + 0.5) * n / div));
            if (!used[k]) { used[k] = true; order.push_back(k); }
        }
        if (div > n * 2) break;
    }
    for (int k = 0; k < n; ++k) if (!used[k]) order.push_back(k);
    std::atomic<size_t> next{0};
    std::mutex gotMx;
    auto worker = [&] {
        for (;;) {
            size_t i = next.fetch_add(1);
            if (i >= order.size() || (cancelled && cancelled())) return;
            int k = order[i];
            double t = (k + 0.5) * step;
            std::vector<uint8_t> frame;
            RunProcess(FfmpegExe(), {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-noaccurate_seek", L"-ss", Fmt(t, 3),
                                     L"-i", s.path, L"-map", L"0:v:0", L"-an", L"-sn", L"-dn", L"-frames:v", L"1", L"-vf", scale,
                                     L"-f", L"rawvideo", L"-pix_fmt", L"bgra", L"pipe:1"},
                       [&](const char* d, size_t len) { frame.insert(frame.end(), d, d + len); return frame.size() < frameBytes; },
                       cancelled);
            if (frame.size() >= frameBytes) {
                frame.resize(frameBytes);
                std::lock_guard<std::mutex> l(gotMx);
                got(k, std::move(frame));
            }
        }
    };
    std::thread a(worker), b(worker), c(worker);
    a.join(); b.join(); c.join();
}

void ExtractWave(const Source& s, int rate, const std::function<void(const int16_t*, size_t)>& got,
                 const std::function<bool()>& cancelled) {
    if (!s.hasAudio || s.seq) return;
    std::vector<uint8_t> carry;
    RunProcess(FfmpegExe(), {L"-nostdin", L"-hide_banner", L"-loglevel", L"error", L"-i", s.path, L"-map", L"0:a:0", L"-vn", L"-sn",
                             L"-dn", L"-ac", L"1", L"-ar", std::to_wstring(rate), L"-f", L"s16le", L"pipe:1"},
               [&](const char* d, size_t n) {
                   carry.insert(carry.end(), d, d + n);
                   size_t samples = carry.size() / 2;
                   if (samples) {
                       got(reinterpret_cast<const int16_t*>(carry.data()), samples);
                       carry.erase(carry.begin(), carry.begin() + samples * 2);
                   }
                   return true;
               },
               cancelled);
}

bool ReadSamples(const Source& s, double start, double seconds, const std::function<bool()>& cancelled, std::vector<std::pair<int16_t, int16_t>>& out) {
    const int ch = std::clamp(s.channels, 1, 32), rate = s.srate > 0 ? s.srate : 48000;
    const size_t most = size_t(seconds * rate) + 1;
    std::vector<char> carry;
    out.clear();
    auto r = RunProcess(FfmpegExe(), {L"-nostdin", L"-v", L"error", L"-ss", Fmt(start, 8), L"-t", Fmt(seconds, 8), L"-i", s.path, L"-map", L"0:a:0", L"-vn", L"-sn",
                                      L"-ac", std::to_wstring(ch), L"-ar", std::to_wstring(rate), L"-f", L"s16le", L"pipe:1"},
        [&](const char* d, size_t n) {
            carry.insert(carry.end(), d, d + n);
            const size_t frames = carry.size() / 2 / ch;
            auto* p = reinterpret_cast<const int16_t*>(carry.data());
            for (size_t i = 0; i < frames && out.size() < most; ++i) {
                auto [lo, hi] = std::minmax_element(p + i * ch, p + (i + 1) * ch);
                out.emplace_back(*lo, *hi);
            }
            carry.erase(carry.begin(), carry.begin() + frames * ch * 2);
            return out.size() < most;
        }, cancelled, true);
    return !cancelled() && !out.empty() && r.started;
}

} // namespace glimpse::edit::av
