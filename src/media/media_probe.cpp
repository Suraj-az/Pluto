// Pluto media module - ffprobe metadata + audio analysis. See media_probe.h.
#include "media_probe.h"
#include "media_proc.h"
#include "core/deps.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numeric>
#include <thread>

namespace glimpse::media {

// ===================================================================================== tiny JSON reader
namespace {

struct JVal {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    double num = 0;
    bool b = false;
    std::string str;
    std::vector<JVal> arr;
    std::vector<std::pair<std::string, JVal>> obj;

    const JVal* Get(const char* k) const {
        if (type != Obj) return nullptr;
        for (auto& kv : obj) if (kv.first == k) return &kv.second;
        return nullptr;
    }
    // String value of a key (numbers are converted: ffprobe writes some numbers as strings, some not).
    std::string S(const char* k) const {
        const JVal* v = Get(k);
        if (!v) return {};
        if (v->type == Str) return v->str;
        if (v->type == Num) {
            char buf[64];
            if (v->num == std::floor(v->num) && std::fabs(v->num) < 1e15) snprintf(buf, sizeof buf, "%lld", (long long)v->num);
            else snprintf(buf, sizeof buf, "%g", v->num);
            return buf;
        }
        if (v->type == Bool) return v->b ? "true" : "false";
        return {};
    }
    double D(const char* k, double def = 0) const {
        std::string s = S(k);
        if (s.empty()) return def;
        char* end = nullptr;
        double d = strtod(s.c_str(), &end);
        return end == s.c_str() ? def : d;
    }
    // tags/<k>, case-insensitive (containers differ: "creation_time", "TIMECODE" ...)
    std::string Tag(const char* k) const {
        const JVal* t = Get("tags");
        if (!t || t->type != Obj) return {};
        for (auto& kv : t->obj) if (_stricmp(kv.first.c_str(), k) == 0 && kv.second.type == Str) return kv.second.str;
        return {};
    }
};

class JParser {
public:
    explicit JParser(const std::string& s) : s_(s) {}
    bool Parse(JVal& out) { Ws(); return Value(out, 0); }
private:
    void Ws() { while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\n' || s_[i_] == '\r' || s_[i_] == '\t')) ++i_; }
    bool Value(JVal& v, int depth) {
        if (depth > 64 || i_ >= s_.size()) return false;
        char c = s_[i_];
        if (c == '{') {
            v.type = JVal::Obj;
            ++i_; Ws();
            if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
            for (;;) {
                Ws();
                std::string k;
                if (!String(k)) return false;
                Ws();
                if (i_ >= s_.size() || s_[i_] != ':') return false;
                ++i_; Ws();
                v.obj.emplace_back(std::move(k), JVal{});
                if (!Value(v.obj.back().second, depth + 1)) return false;
                Ws();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == '}') { ++i_; return true; }
                return false;
            }
        }
        if (c == '[') {
            v.type = JVal::Arr;
            ++i_; Ws();
            if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
            for (;;) {
                Ws();
                v.arr.emplace_back();
                if (!Value(v.arr.back(), depth + 1)) return false;
                Ws();
                if (i_ < s_.size() && s_[i_] == ',') { ++i_; continue; }
                if (i_ < s_.size() && s_[i_] == ']') { ++i_; return true; }
                return false;
            }
        }
        if (c == '"') { v.type = JVal::Str; return String(v.str); }
        if (s_.compare(i_, 4, "true") == 0) { v.type = JVal::Bool; v.b = true; i_ += 4; return true; }
        if (s_.compare(i_, 5, "false") == 0) { v.type = JVal::Bool; i_ += 5; return true; }
        if (s_.compare(i_, 4, "null") == 0) { i_ += 4; return true; }
        char* end = nullptr;
        v.num = strtod(s_.c_str() + i_, &end);
        if (end == s_.c_str() + i_) return false;
        v.type = JVal::Num;
        i_ = end - s_.c_str();
        return true;
    }
    bool String(std::string& out) {
        if (i_ >= s_.size() || s_[i_] != '"') return false;
        ++i_;
        while (i_ < s_.size() && s_[i_] != '"') {
            char c = s_[i_++];
            if (c != '\\') { out += c; continue; }
            if (i_ >= s_.size()) return false;
            char e = s_[i_++];
            switch (e) {
            case 'n': out += '\n'; break;
            case 't': out += '\t'; break;
            case 'r': out += '\r'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'u': {
                if (i_ + 4 > s_.size()) return false;
                unsigned cp = (unsigned)strtoul(s_.substr(i_, 4).c_str(), nullptr, 16);
                i_ += 4;
                if (cp >= 0xD800 && cp < 0xDC00 && i_ + 6 <= s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
                    unsigned lo = (unsigned)strtoul(s_.substr(i_ + 2, 4).c_str(), nullptr, 16);
                    i_ += 6;
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                }
                if (cp < 0x80) out += char(cp);
                else if (cp < 0x800) { out += char(0xC0 | (cp >> 6)); out += char(0x80 | (cp & 0x3F)); }
                else if (cp < 0x10000) { out += char(0xE0 | (cp >> 12)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
                else { out += char(0xF0 | (cp >> 18)); out += char(0x80 | ((cp >> 12) & 0x3F)); out += char(0x80 | ((cp >> 6) & 0x3F)); out += char(0x80 | (cp & 0x3F)); }
                break;
            }
            default: out += e; break;
            }
        }
        if (i_ >= s_.size()) return false;
        ++i_;
        return true;
    }
    const std::string& s_;
    size_t i_ = 0;
};

std::wstring W(const std::string& s) { return Utf8ToWide(s.c_str()); }

double Rational(const std::string& s) {
    size_t sl = s.find('/');
    if (sl == std::string::npos) return atof(s.c_str());
    double n = atof(s.substr(0, sl).c_str()), d = atof(s.substr(sl + 1).c_str());
    return d != 0 ? n / d : 0;
}

std::wstring FpsLabel(double fps) {
    if (fps <= 0) return {};
    // 24000/1001 -> "23.976 fps", 30000/1001 -> "29.97 fps", 25 -> "25 fps"
    std::wstring s = Format(L"%.3f", fps);
    while (!s.empty() && s.back() == L'0') s.pop_back();
    if (!s.empty() && s.back() == L'.') s.pop_back();
    return s + L" fps";
}

std::wstring Bitrate(double bps) {
    if (bps <= 0) return {};
    if (bps >= 1e6) return Format(L"%.1f Mb/s", bps / 1e6);
    return Format(L"%.0f kb/s", bps / 1e3);
}

std::wstring Lookup(const std::map<std::string, const wchar_t*>& m, const std::string& k) {
    auto it = m.find(k);
    return it != m.end() ? std::wstring(it->second) : W(k);
}

std::wstring MatrixName(const std::string& s) {
    static const std::map<std::string, const wchar_t*> m = {
        {"bt709", L"BT.709"}, {"bt2020nc", L"BT.2020 non-constant"}, {"bt2020c", L"BT.2020 constant"},
        {"smpte170m", L"BT.601 (SMPTE 170M)"}, {"bt470bg", L"BT.601 (BT.470 BG)"}, {"smpte240m", L"SMPTE 240M"},
        {"gbr", L"RGB"}, {"ycgco", L"YCgCo"}, {"fcc", L"FCC"}, {"ictcp", L"ICtCp"}, {"chroma-derived-nc", L"Chroma-derived NC"}};
    return Lookup(m, s);
}
std::wstring PrimariesName(const std::string& s) {
    static const std::map<std::string, const wchar_t*> m = {
        {"bt709", L"BT.709"}, {"bt2020", L"BT.2020"}, {"smpte170m", L"BT.601 NTSC (SMPTE 170M)"}, {"bt470bg", L"BT.601 PAL (BT.470 BG)"},
        {"smpte432", L"Display P3 (SMPTE EG 432)"}, {"smpte431", L"DCI-P3 (SMPTE RP 431)"}, {"smpte428", L"XYZ (SMPTE 428)"},
        {"film", L"Film"}, {"bt470m", L"BT.470 M"}, {"smpte240m", L"SMPTE 240M"}, {"jedec-p22", L"EBU 3213"}};
    return Lookup(m, s);
}
std::wstring TransferName(const std::string& s) {
    static const std::map<std::string, const wchar_t*> m = {
        {"bt709", L"BT.709"}, {"smpte2084", L"PQ (SMPTE ST 2084)"}, {"arib-std-b67", L"HLG (ARIB STD-B67)"},
        {"iec61966-2-1", L"sRGB"}, {"linear", L"Linear"}, {"gamma22", L"Gamma 2.2"}, {"gamma28", L"Gamma 2.8"},
        {"smpte170m", L"BT.601 (SMPTE 170M)"}, {"smpte240m", L"SMPTE 240M"}, {"bt2020-10", L"BT.2020 10-bit"},
        {"bt2020-12", L"BT.2020 12-bit"}, {"smpte428", L"SMPTE 428"}, {"log100", L"Log 100:1"}, {"log316", L"Log 316:1"},
        {"iec61966-2-4", L"xvYCC"}};
    return Lookup(m, s);
}

// Bit depth + chroma subsampling from an FFmpeg pixel format name.
void PixFmtInfo(const std::string& pfIn, int rawBits, std::wstring& depth, std::wstring& chroma) {
    std::string pf = pfIn;
    if (pf.size() > 2 && (pf.ends_with("le") || pf.ends_with("be"))) pf.resize(pf.size() - 2);
    auto has = [&](const char* x) { return pf.find(x) != std::string::npos; };
    auto starts = [&](const char* x) { return pf.rfind(x, 0) == 0; };
    bool alpha = starts("yuva") || starts("gbrap") || has("rgba") || has("bgra") || has("argb") || has("abgr") || starts("ya");
    // depth
    int bits = 0;
    bool fl = false;
    size_t f = pf.find_last_of('f');
    if (f != std::string::npos && f + 1 < pf.size() && isdigit((unsigned char)pf[f + 1]) && (has("f16") || has("f32"))) {
        fl = true;
        bits = atoi(pf.c_str() + f + 1);
    } else if (starts("p0") || starts("p2") || starts("p4") || starts("y2") || starts("y4") || starts("xv")) {
        size_t d = pf.find_first_of("0123456789");
        std::string num = pf.substr(d);
        bits = num.size() >= 3 ? atoi(num.substr(1).c_str()) : atoi(num.c_str());   // p010 -> 10, y210 -> 10
    } else {
        size_t e = pf.size();
        size_t d = e;
        while (d > 0 && isdigit((unsigned char)pf[d - 1])) --d;
        int n = d < e ? atoi(pf.c_str() + d) : 0;
        if (starts("rgb") || starts("bgr")) bits = n >= 48 ? 16 : 8;        // rgb24 / rgb48 / rgba64
        else if (d > 0 && pf[d - 1] == 'p' && n > 0 && n <= 16) bits = n;     // yuv422p10
        else if (starts("gray")) bits = n > 0 ? n : 8;
        else bits = 8;
    }
    if (rawBits > 0 && !fl) bits = rawBits;
    depth = bits > 0 ? Format(L"%d-bit%s", bits, fl ? L" float" : L"") : L"";
    // chroma
    if (has("420") || starts("nv12") || starts("nv21") || starts("p01") || starts("yuvj420")) chroma = L"4:2:0";
    else if (has("422") || starts("nv16") || starts("p21") || starts("y21") || has("uyvy") || has("yuyv")) chroma = L"4:2:2";
    else if (has("444") || starts("p41") || starts("y41") || starts("xv3") || starts("xv4")) chroma = L"4:4:4";
    else if (has("411")) chroma = L"4:1:1";
    else if (has("410")) chroma = L"4:1:0";
    else if (has("440")) chroma = L"4:4:0";
    else if (starts("gbr") || starts("rgb") || starts("bgr") || has("argb") || has("abgr") || starts("0rgb") || starts("x2rgb"))
        chroma = L"RGB 4:4:4";
    else if (starts("gray") || starts("ya") || starts("mono")) chroma = L"Monochrome";
    else chroma.clear();
    if (alpha && !chroma.empty()) chroma += L" + alpha";
}

std::wstring Level(const std::string& codec, int level) {
    if (level <= 0) return {};
    if (codec == "h264") return Format(L"%d.%d", level / 10, level % 10);
    if (codec == "hevc") return level % 30 == 0 ? Format(L"%d", level / 30) : Format(L"%d.%d", level / 30, (level % 30) / 3);
    if (codec == "av1") return Format(L"%d.%d", 2 + (level >> 2), level & 3);
    return Format(L"%d", level);
}

std::wstring ChannelText(int ch, const std::string& layout) {
    std::wstring l = W(layout);
    if (l == L"stereo") l = L"Stereo";
    else if (l == L"mono") l = L"Mono";
    if (ch <= 0) return l;
    if (l.empty()) return Format(L"%d", ch);
    return Format(L"%d (%s)", ch, l.c_str());
}

std::wstring SampleFmtDepth(const std::string& fmt, int bits) {
    if (bits > 0) return Format(L"%d-bit%s", bits, fmt.rfind("flt", 0) == 0 || fmt.rfind("dbl", 0) == 0 ? L" float" : L"");
    if (fmt.rfind("flt", 0) == 0) return L"32-bit float";
    if (fmt.rfind("dbl", 0) == 0) return L"64-bit float";
    if (fmt.rfind("s16", 0) == 0) return L"16-bit";
    if (fmt.rfind("s32", 0) == 0) return L"32-bit";
    if (fmt.rfind("u8", 0) == 0) return L"8-bit";
    return {};
}

std::wstring DateText(const std::string& iso) {
    // "2026-03-14T09:26:53.000000Z" -> "2026-03-14 09:26:53 UTC"
    if (iso.size() < 19) return W(iso);
    std::string s = iso.substr(0, 10) + " " + iso.substr(11, 8);
    if (iso.back() == 'Z') s += " UTC";
    return W(s);
}

std::wstring PrimariesFromMastering(double gx) {
    if (std::fabs(gx - 0.265) < 0.01) return L"Display P3";
    if (std::fabs(gx - 0.170) < 0.01) return L"BT.2020";
    if (std::fabs(gx - 0.300) < 0.01) return L"BT.709";
    return Format(L"G %.3f", gx);
}

void AddRow(InfoSection& s, const wchar_t* k, const std::wstring& v, bool mono = false) {
    if (!v.empty()) s.rows.push_back({k, v, mono});
}

std::string RunTool(const std::wstring& exe, const std::vector<std::wstring>& args, const std::function<bool()>& cancel) {
    auto p = std::make_shared<ChildProc>();
    // Normal priority: ffprobe is short, and at below-normal it took 9 s behind a busy machine (the info panel
    // and the timecode readout wait for it). The long audio analysis stays below normal.
    if (!p->Start(exe, args, false, false, true)) return {};
    // ffprobe on a network share / huge MXF can take a while: honour cancellation (user arrowed on).
    std::string out = p->ReadAllOut(cancel);
    p->Wait(2000);
    return out;
}

} // namespace

// ===================================================================================== timecode
bool ParseTimecode(const std::string& s, int base, bool drop, long long& frames) {
    int hh = 0, mm = 0, ss = 0, ff = 0;
    char a = 0, b = 0, c = 0;
    if (sscanf_s(s.c_str(), "%d%c%d%c%d%c%d", &hh, &a, 1, &mm, &b, 1, &ss, &c, 1, &ff) != 7 || base <= 0) return false;
    long long total = (long long)(hh * 3600 + mm * 60 + ss) * base + ff;
    if (drop) {
        int d = (int)std::lround(base / 15.0);   // 2 for 30, 4 for 60
        int minutes = hh * 60 + mm;
        total -= (long long)d * (minutes - minutes / 10);
    }
    frames = total;
    return true;
}

std::wstring FramesToTimecode(long long frames, int base, bool drop) {
    if (base <= 0) return {};
    if (frames < 0) frames = 0;
    if (drop) {
        int d = (int)std::lround(base / 15.0);
        long long per10 = (long long)base * 600 - d * 9, perMin = (long long)base * 60 - d;
        long long tens = frames / per10, rem = frames % per10;
        frames += (long long)d * 9 * tens + (rem > d ? d * ((rem - d) / perMin) : 0);
    }
    long long ff = frames % base, secs = frames / base;
    return Format(L"%02lld:%02lld:%02lld%c%02lld", (secs / 3600) % 24, (secs / 60) % 60, secs % 60, drop ? L';' : L':', ff);
}

// ===================================================================================== ffprobe
std::shared_ptr<ProbeResult> RunProbe(const std::wstring& path, const std::function<bool()>& cancel) {
    auto r = std::make_shared<ProbeResult>();
    std::wstring probe = FindTool(L"ffprobe.exe");
    if (probe.empty()) { r->error = MissingDepText(Dep::Ffprobe); return r; }
    double t0 = NowMs();
    std::string json = RunTool(probe, {L"-v", L"error", L"-print_format", L"json", L"-show_format", L"-show_streams", path}, cancel);
    if (cancel && cancel()) return r;
    JVal root;
    if (json.empty() || !JParser(json).Parse(root) || root.type != JVal::Obj) { r->error = L"ffprobe could not read this file"; return r; }
    const JVal* streams = root.Get("streams");
    const JVal* fmt = root.Get("format");
    static const JVal empty;
    if (!fmt) fmt = &empty;

    const JVal* video = nullptr;
    std::vector<const JVal*> audios;
    int nv = 0, na = 0, ns = 0, nd = 0;
    std::string tcStr, reel;
    if (streams && streams->type == JVal::Arr) {
        for (auto& s : streams->arr) {
            std::string type = s.S("codec_type");
            const JVal* disp = s.Get("disposition");
            bool pic = disp && disp->D("attached_pic") > 0;
            if (type == "video" && !pic) { ++nv; if (!video) video = &s; }
            else if (type == "audio") { if (!na) r->audioCodec = s.S("codec_name"); ++na; audios.push_back(&s); }
            else if (type == "subtitle") ++ns;
            else if (type == "data") ++nd;
            // Source timecode: the video stream's tag, else a tmcd / data stream, else the container.
            std::string tc = s.Tag("timecode");
            if (!tc.empty() && (tcStr.empty() || type == "video")) tcStr = tc;
            std::string rn = s.Tag("reel_name");
            if (!rn.empty() && reel.empty()) reel = rn;
        }
    }
    if (tcStr.empty()) tcStr = fmt->Tag("timecode");
    if (reel.empty()) reel = fmt->Tag("com.apple.proapps.reel");
    if (reel.empty()) reel = fmt->Tag("reel_name");

    // ---- General
    InfoSection g{L"General", {}};
    {
        // FFmpeg calls every ISO-BMFF file "QuickTime / MOV"; the brand tells MP4 from QuickTime.
        std::wstring container = W(fmt->S("format_long_name"));
        std::string brand = fmt->Tag("major_brand");
        while (!brand.empty() && brand.back() == ' ') brand.pop_back();
        if (fmt->S("format_name").rfind("mov,mp4", 0) == 0 && !brand.empty()) {
            if (brand == "qt") container = L"QuickTime";
            else if (brand.rfind("3g", 0) == 0) container = L"3GPP (" + W(brand) + L")";
            else if (brand == "M4A" || brand == "M4B") container = L"MPEG-4 audio (" + W(brand) + L")";
            else container = L"MPEG-4 (" + W(brand) + L")";
        }
        AddRow(g, L"Container", container);
    }
    double dur = fmt->D("duration");
    r->duration = dur > 0 ? dur : 0;
    if (dur > 0) AddRow(g, L"Duration", FormatDuration(dur) + Format(L" (%.3f s)", dur));
    AddRow(g, L"Overall bitrate", Bitrate(fmt->D("bit_rate")));
    {
        std::wstring st;
        auto part = [&](int n, const wchar_t* one, const wchar_t* many) {
            if (n <= 0) return;
            if (!st.empty()) st += L", ";
            st += Format(L"%d %s", n, n == 1 ? one : many);
        };
        part(nv, L"video", L"video");
        part(na, L"audio", L"audio");
        part(ns, L"subtitle", L"subtitles");
        part(nd, L"data", L"data");
        AddRow(g, L"Streams", st);
    }
    std::string created = fmt->Tag("creation_time");
    if (created.empty()) created = fmt->Tag("com.apple.quicktime.creationdate");
    if (created.empty() && video) created = video->Tag("creation_time");
    AddRow(g, L"Created", DateText(created));
    std::string make = fmt->Tag("com.apple.quicktime.make"), model = fmt->Tag("com.apple.quicktime.model");
    if (!make.empty() || !model.empty()) AddRow(g, L"Camera", W(make + (make.empty() || model.empty() ? "" : " ") + model));
    std::string app = fmt->Tag("com.apple.quicktime.software");
    if (app.empty()) app = fmt->Tag("encoder");
    if (app.empty()) app = fmt->Tag("encoding_tool");
    if (app.empty()) app = fmt->Tag("application_name");   // MXF
    AddRow(g, L"Writing application", W(app));
    if (video) AddRow(g, L"Video encoder", W(video->Tag("encoder")));
    r->sections.push_back(std::move(g));

    // ---- Video + Color
    if (video) {
        const JVal& v = *video;
        std::string codec = v.S("codec_name"), profile = v.S("profile");
        InfoSection vs{L"Video", {}};
        std::wstring cname = VideoCodecName(codec, profile);
        std::wstring prof = W(profile);
        std::wstring lvl = Level(codec, (int)v.D("level", -99));
        std::wstring cline = cname;
        if (!prof.empty() && cname.find(prof) == std::wstring::npos && codec != "prores" && codec != "dnxhd") cline += L" " + prof;
        if (!lvl.empty()) cline += L" @ L" + lvl;
        AddRow(vs, L"Codec", cline);
        std::string tag = v.S("codec_tag_string");
        if (!tag.empty() && tag.find('[') == std::string::npos) AddRow(vs, L"Codec ID", W(tag), true);
        int w = (int)v.D("width"), h = (int)v.D("height");
        if (w > 0 && h > 0) AddRow(vs, L"Resolution", Format(L"%d × %d", w, h));
        std::string sar = v.S("sample_aspect_ratio"), dar = v.S("display_aspect_ratio");
        if (!sar.empty() || !dar.empty()) {
            std::wstring a = dar.empty() ? L"" : L"DAR " + W(dar);
            if (!sar.empty() && sar != "1:1") a += (a.empty() ? L"" : L" · ") + std::wstring(L"SAR ") + W(sar) + L" (anamorphic)";
            else if (!sar.empty()) a += (a.empty() ? L"" : L" · ") + std::wstring(L"square pixels");
            AddRow(vs, L"Aspect ratio", a);
        }
        double rfr = Rational(v.S("r_frame_rate")), afr = Rational(v.S("avg_frame_rate"));
        r->fps = rfr > 0 && rfr < 1000 ? rfr : afr;
        r->vfr = rfr > 0 && afr > 0 && std::fabs(rfr - afr) / rfr > 0.002;
        if (r->fps > 0) {
            std::wstring fr = FpsLabel(r->fps);
            std::string rs = v.S("r_frame_rate");
            if (rs.find('/') != std::string::npos && rs.substr(rs.find('/') + 1) != "1") fr += L" (" + W(rs) + L")";
            if (r->vfr) fr += L" · variable (average " + FpsLabel(afr) + L")";
            AddRow(vs, L"Frame rate", fr);
        }
        std::string fo = v.S("field_order");
        std::wstring scan;
        if (fo == "progressive") scan = L"Progressive";
        else if (fo == "tt" || fo == "tb") scan = L"Interlaced, top field first";
        else if (fo == "bb" || fo == "bt") scan = L"Interlaced, bottom field first";
        AddRow(vs, L"Scan type", scan);
        std::wstring depth, chroma;
        PixFmtInfo(v.S("pix_fmt"), atoi(v.S("bits_per_raw_sample").c_str()), depth, chroma);
        AddRow(vs, L"Bit depth", depth);
        AddRow(vs, L"Chroma subsampling", chroma);
        AddRow(vs, L"Pixel format", W(v.S("pix_fmt")), true);
        AddRow(vs, L"Bitrate", Bitrate(v.D("bit_rate")));
        std::string nb = v.S("nb_frames");
        if (!nb.empty() && atoll(nb.c_str()) > 0) AddRow(vs, L"Frames", W(nb));
        r->sections.push_back(std::move(vs));

        InfoSection cs{L"Colour", {}};
        std::string cm = v.S("color_space"), cp = v.S("color_primaries"), ct = v.S("color_transfer"), cr = v.S("color_range");
        if (!cm.empty() && cm != "unknown") AddRow(cs, L"Matrix", MatrixName(cm));
        if (!cp.empty() && cp != "unknown") AddRow(cs, L"Primaries", PrimariesName(cp));
        if (!ct.empty() && ct != "unknown") AddRow(cs, L"Transfer", TransferName(ct));
        if (cr == "tv") AddRow(cs, L"Range", L"Limited (16–235)");
        else if (cr == "pc") AddRow(cs, L"Range", L"Full (0–255)");
        // HDR: transfer + mastering display / content light level (stream side data, else the first frame's).
        bool pq = ct == "smpte2084", hlg = ct == "arib-std-b67";
        const JVal* sd = v.Get("side_data_list");
        JVal frameRoot;
        bool dovi = false, mastering = false, cll = false;
        auto scanSide = [&](const JVal* list) {
            if (!list || list->type != JVal::Arr) return;
            for (auto& e : list->arr) {
                std::string t = e.S("side_data_type");
                if (t.find("DOVI") != std::string::npos || t.find("Dolby Vision") != std::string::npos) {
                    dovi = true;
                    std::string p = e.S("dv_profile");
                    AddRow(cs, L"Dolby Vision", p.empty() ? L"Yes" : L"Profile " + W(p) + (e.S("dv_bl_signal_compatibility_id").empty()
                                                                                              ? L""
                                                                                              : L", compatibility " + W(e.S("dv_bl_signal_compatibility_id"))));
                } else if (t == "Mastering display metadata" && !mastering) {
                    mastering = true;
                    double minL = Rational(e.S("min_luminance")), maxL = Rational(e.S("max_luminance"));
                    double gx = Rational(e.S("green_x"));
                    std::wstring m = PrimariesFromMastering(gx);
                    if (maxL > 0) m += Format(L" · %g–%g nits", std::round(minL * 10000) / 10000, std::round(maxL));
                    AddRow(cs, L"Mastering display", m);
                } else if (t == "Content light level metadata" && !cll) {
                    cll = true;
                    AddRow(cs, L"MaxCLL / MaxFALL", Format(L"%d / %d nits", (int)e.D("max_content"), (int)e.D("max_average")));
                }
            }
        };
        scanSide(sd);
        if ((pq || hlg) && !mastering && !(cancel && cancel())) {
            // HEVC / AV1 carry it in the first frame (SEI / OBU metadata), not in the container.
            std::string fj = RunTool(probe, {L"-v", L"error", L"-print_format", L"json", L"-select_streams", L"v:0", L"-read_intervals", L"%+#1",
                                             L"-show_frames", L"-show_entries", L"frame=side_data_list", path},
                                     cancel);
            if (!fj.empty() && JParser(fj).Parse(frameRoot)) {
                const JVal* frames = frameRoot.Get("frames");
                if (frames && frames->type == JVal::Arr && !frames->arr.empty()) scanSide(frames->arr[0].Get("side_data_list"));
            }
        }
        std::wstring hdr;
        if (dovi) hdr = L"Dolby Vision";
        else if (pq) hdr = mastering || cll ? L"HDR10 (PQ)" : L"PQ";
        else if (hlg) hdr = L"HLG";
        if (!hdr.empty()) cs.rows.insert(cs.rows.begin(), InfoRow{L"HDR", hdr});
        else if (!cs.rows.empty()) cs.rows.insert(cs.rows.begin(), InfoRow{L"Dynamic range", L"SDR"});
        if (!cs.rows.empty()) r->sections.push_back(std::move(cs));
    }

    // ---- Timecode
    if (!tcStr.empty() || !reel.empty()) {
        InfoSection ts{L"Timecode", {}};
        if (!tcStr.empty()) {
            bool drop = tcStr.find(';') != std::string::npos || tcStr.find('.') != std::string::npos;
            int base = r->fps > 0 ? (int)std::lround(r->fps) : 0;
            if (base <= 0) base = 25;
            long long start = 0;
            if (ParseTimecode(tcStr, base, drop, start)) {
                r->tc.valid = true;
                r->tc.base = base;
                r->tc.drop = drop;
                r->tc.start = start;
                r->tc.text = W(tcStr);
                ts.rows.push_back({L"Start", W(tcStr), true});
                long long frames = video && atoll(video->S("nb_frames").c_str()) > 0 ? atoll(video->S("nb_frames").c_str())
                                                                                      : (long long)std::floor(dur * (r->fps > 0 ? r->fps : base) + 0.5);
                if (frames > 0) ts.rows.push_back({L"End", FramesToTimecode(start + frames - 1, base, drop), true});
                ts.rows.push_back({L"Counting", Format(L"%d fps, %s", base, drop ? L"drop-frame" : L"non-drop")});
            } else {
                ts.rows.push_back({L"Start", W(tcStr), true});
            }
        }
        if (!reel.empty()) { ts.rows.push_back({L"Reel", W(reel)}); r->reel = W(reel); }
        r->sections.push_back(std::move(ts));
    }

    // ---- Audio
    int ai = 0;
    for (const JVal* a : audios) {
        ++ai;
        InfoSection as{audios.size() > 1 ? Format(L"Audio %d", ai) : std::wstring(L"Audio"), {}};
        std::string codec = a->S("codec_name"), profile = a->S("profile");
        std::wstring cn = AudioCodecName(codec);
        if (!profile.empty() && profile != "unknown" && codec.rfind("pcm_", 0) != 0) cn += L" " + W(profile);
        AddRow(as, L"Codec", cn);
        AddRow(as, L"Channels", ChannelText((int)a->D("channels"), a->S("channel_layout")));
        double sr = a->D("sample_rate");
        if (sr > 0) AddRow(as, L"Sample rate", std::fmod(sr, 1000) == 0 ? Format(L"%g kHz", sr / 1000) : Format(L"%.1f kHz", sr / 1000));
        int bits = atoi(a->S("bits_per_raw_sample").c_str());
        if (bits <= 0) bits = (int)a->D("bits_per_sample");
        // Lossy codecs have no bit depth (their decoder's float output says nothing about the source).
        bool lossless = bits > 0 || codec.rfind("pcm_", 0) == 0 || codec == "flac" || codec == "alac" || codec == "wavpack" ||
                        codec == "ape" || codec == "tta" || codec == "truehd" || codec == "mlp";
        if (lossless) AddRow(as, L"Bit depth", SampleFmtDepth(a->S("sample_fmt"), bits));
        AddRow(as, L"Bitrate", Bitrate(a->D("bit_rate")));
        std::string lang = a->Tag("language");
        if (!lang.empty() && lang != "und") AddRow(as, L"Language", W(lang));
        AddRow(as, L"Title", W(a->Tag("title")));
        r->sections.push_back(std::move(as));
    }
    // ---- 2.2 advanced: every stream, the video stream's coding details, the container's tags
    if (streams && streams->type == JVal::Arr && !streams->arr.empty()) {
        InfoSection all{L"Streams", {}, true};
        for (auto& s : streams->arr) {
            std::string type = s.S("codec_type");
            const JVal* disp = s.Get("disposition");
            bool pic = disp && disp->D("attached_pic") > 0;
            std::wstring kind = type == "video" ? (pic ? L"Cover art" : L"Video") : type == "audio" ? L"Audio" : type == "subtitle" ? L"Subtitles"
                              : type == "data" ? L"Data" : type == "attachment" ? L"Attachment" : W(type);
            std::wstring v = W(s.S("codec_long_name").empty() ? s.S("codec_name") : s.S("codec_long_name"));
            if (s.S("codec_name") == "none" || v.empty()) v = W(s.S("codec_tag_string"));
            if (type == "video" && s.D("width") > 0) v += Format(L" · %d × %d", (int)s.D("width"), (int)s.D("height"));
            if (type == "audio" && s.D("sample_rate") > 0) v += Format(L" · %g kHz · %d ch", s.D("sample_rate") / 1000, (int)s.D("channels"));
            if (s.D("bit_rate") > 0) v += L" · " + Bitrate(s.D("bit_rate"));
            std::string lang = s.Tag("language"), handler = s.Tag("handler_name");
            if (!lang.empty() && lang != "und") v += L" · " + W(lang);
            if (!handler.empty()) v += L" · handler \"" + W(handler) + L"\"";
            if (disp && disp->D("default") > 0) v += L" · default";
            if (disp && disp->D("forced") > 0) v += L" · forced";
            if (type == "data" && !s.Tag("timecode").empty()) v += L" · timecode track " + W(s.Tag("timecode"));
            all.rows.push_back({Format(L"#%d %s", (int)s.D("index"), kind.c_str()), v});
        }
        r->sections.push_back(std::move(all));
    }
    if (video) {
        const JVal& v = *video;
        InfoSection vd{L"Video coding", {}, true};
        AddRow(vd, L"Codec", W(v.S("codec_name")) + (v.S("profile").empty() ? L"" : L" · profile " + W(v.S("profile"))) +
                                 (v.D("level", -99) > 0 ? Format(L" · level %d", (int)v.D("level")) : L""), true);
        if (v.Get("has_b_frames")) AddRow(vd, L"B-frames", v.D("has_b_frames") > 0 ? Format(L"Yes (reorder depth %d)", (int)v.D("has_b_frames")) : L"No");
        if (v.D("refs") > 0) AddRow(vd, L"Reference frames", Format(L"%d", (int)v.D("refs")));
        std::string cl = v.S("chroma_location"), fo = v.S("field_order");
        AddRow(vd, L"Chroma location", cl.empty() || cl == "unspecified" ? L"" : W(cl));
        AddRow(vd, L"Field order", fo.empty() ? L"" : W(fo) + (fo == "progressive" ? L"" : fo == "tt" || fo == "tb" ? L" (top first)" : L" (bottom first)"));
        auto raw = [&](const char* k) { std::string s = v.S(k); return s.empty() || s == "unknown" ? std::wstring(L"unspecified") : W(s); };
        AddRow(vd, L"Colour (raw)", L"primaries " + raw("color_primaries") + L", transfer " + raw("color_transfer") + L", matrix " +
                                        raw("color_space") + L", range " + raw("color_range"), true);
        AddRow(vd, L"Time base", W(v.S("time_base")), true);
        AddRow(vd, L"Start time", v.S("start_time").empty() ? L"" : W(v.S("start_time")) + L" s", true);
        AddRow(vd, L"Encoder", W(v.Tag("encoder")));
        AddRow(vd, L"Vendor", W(v.Tag("vendor_id")));
        AddRow(vd, L"Handler", W(v.Tag("handler_name")));
        if (v.D("bits_per_raw_sample") > 0) AddRow(vd, L"Bits per raw sample", W(v.S("bits_per_raw_sample")));
        r->sections.push_back(std::move(vd));
    }
    {
        InfoSection ct{L"Container", {}, true};
        AddRow(ct, L"Format", W(fmt->S("format_name")), true);
        if (fmt->D("probe_score") > 0) AddRow(ct, L"Probe score", W(fmt->S("probe_score")) + L" / 100");
        AddRow(ct, L"Start time", fmt->S("start_time").empty() ? L"" : W(fmt->S("start_time")) + L" s", true);
        if (fmt->D("nb_programs") > 0) AddRow(ct, L"Programs", W(fmt->S("nb_programs")));
        if (const JVal* tags = fmt->Get("tags"); tags && tags->type == JVal::Obj) {
            int n = 0;
            for (auto& kv : tags->obj) {
                if (kv.second.type != JVal::Str || kv.second.str.empty() || kv.second.str.size() > 300 || ++n > 30) continue;
                ct.rows.push_back({W(kv.first), W(kv.second.str)});
            }
        }
        if (!ct.rows.empty()) r->sections.push_back(std::move(ct));
    }
    r->ok = true;
    Log(L"media: ffprobe %.0f ms: %d video, %d audio, tc %s, fps %.3f%s", NowMs() - t0, nv, na, tcStr.empty() ? L"-" : W(tcStr).c_str(),
        r->fps, r->vfr ? L" (VFR)" : L"");
    return r;
}

// ===================================================================================== 2.2: keyframes and bitrate mode
InfoSection RunPacketProbe(const std::wstring& path, const std::function<bool()>& cancel) {
    InfoSection s{L"Keyframes and bitrate", {}, true};
    std::wstring probe = FindTool(L"ffprobe.exe");
    if (probe.empty()) { s.rows.push_back({L"Note", MissingDepText(Dep::Ffprobe)}); return s; }
    double t0 = NowMs();
    // Packets only (no decoding) of the first video stream, first 60 seconds.
    std::string json = RunTool(probe, {L"-v", L"error", L"-select_streams", L"v:0", L"-read_intervals", L"%+60", L"-show_entries",
                                       L"packet=dts_time,pts_time,size,flags", L"-of", L"json=c=1", path},
                               cancel);
    if (cancel && cancel()) return s;
    JVal root;
    const JVal* pk = nullptr;
    if (json.empty() || !JParser(json).Parse(root) || !(pk = root.Get("packets")) || pk->type != JVal::Arr || pk->arr.empty()) {
        s.rows.push_back({L"Note", L"Could not read the packets"});
        return s;
    }
    std::vector<double> keyT;
    std::vector<int> gopFrames;
    int sinceKey = -1, n = 0;
    double tFirst = 1e300, tLast = -1e300;
    std::map<long long, double> perSec;   // bytes per second of dts
    for (auto& p : pk->arr) {
        double t = p.D("dts_time", p.D("pts_time", NAN));
        bool key = p.S("flags").find('K') != std::string::npos;
        ++n;
        if (key) {
            if (sinceKey > 0) gopFrames.push_back(sinceKey);
            sinceKey = 0;
            if (!std::isnan(t)) keyT.push_back(t);
        }
        if (sinceKey >= 0) ++sinceKey;
        if (!std::isnan(t)) {
            tFirst = std::min(tFirst, t);
            tLast = std::max(tLast, t);
            perSec[(long long)std::floor(t)] += p.D("size");
        }
    }
    double span = tLast - tFirst;
    if (!gopFrames.empty() && (int)keyT.size() == n) {
        s.rows.push_back({L"Keyframes", L"Every frame (intra-only codec)"});
    } else if (!gopFrames.empty()) {
        int mn = *std::min_element(gopFrames.begin(), gopFrames.end()), mx = *std::max_element(gopFrames.begin(), gopFrames.end());
        double avg = std::accumulate(gopFrames.begin(), gopFrames.end(), 0.0) / gopFrames.size();
        double sec = keyT.size() > 1 ? (keyT.back() - keyT.front()) / (keyT.size() - 1) : 0;
        s.rows.push_back({L"GOP length", mn == mx ? Format(L"%d frames (fixed)", mn) : Format(L"%.0f frames on average (%d–%d)", avg, mn, mx)});
        if (sec > 0) s.rows.push_back({L"Keyframe interval", Format(L"%.2f s", sec)});
        s.rows.push_back({L"Keyframes", Format(L"%zu in the first %.0f s", keyT.size(), std::max(1.0, span))});
    } else {
        s.rows.push_back({L"Keyframes", keyT.size() == 1 ? Format(L"One, at %.2f s (no other in the first %.0f s)", keyT[0], span) : L"None found"});
    }
    // Bitrate mode from the bytes per whole second (the last, partial second left out).
    std::vector<double> rates;
    for (auto& [sec, bytes] : perSec)
        if (sec < (long long)std::floor(tLast)) rates.push_back(bytes * 8);
    if (rates.size() >= 3) {
        double mean = std::accumulate(rates.begin(), rates.end(), 0.0) / rates.size(), var = 0, peak = 0;
        for (double r : rates) { var += (r - mean) * (r - mean); peak = std::max(peak, r); }
        double cv = std::sqrt(var / rates.size()) / std::max(1.0, mean);
        s.rows.push_back({L"Bitrate mode", cv < 0.08 ? L"Constant (CBR)" : L"Variable (VBR)"});
        s.rows.push_back({L"Bitrate per second", Format(L"%s average, %s peak", Bitrate(mean).c_str(), Bitrate(peak).c_str())});
    }
    s.rows.push_back({L"Measured", Format(L"%d packets of the first %.0f s", n, std::max(1.0, span))});
    Log(L"media: packet probe %.0f ms, %d packets, %zu keyframes", NowMs() - t0, n, keyT.size());
    return s;
}

// ===================================================================================== audio analysis
void AudioAnalysis::Stop() {
    stop = true;
    std::shared_ptr<ChildProc> p;
    {
        std::lock_guard<std::mutex> lk(mx);
        p = proc;
    }
    if (p) p->Kill();
}

// StartAudioAnalysis (the worker that decodes the sound once for the waveform, the loudness and the music analysis)
// lives in media_analysis.cpp.

} // namespace glimpse::media
