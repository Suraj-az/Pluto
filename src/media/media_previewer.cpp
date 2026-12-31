#include "media_player.h"
#include "media_probe.h"
#include "media_ui.h"
#include "core/config.h"
#include "core/registry.h"
#include "core/keymap.h"
#include "ui/overlay.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace glimpse::media {

namespace {

struct NameMap { const char* codec; const wchar_t* name; };

const NameMap kVideoCodecs[] = {
    {"h264", L"H.264"}, {"hevc", L"HEVC"}, {"av1", L"AV1"}, {"vp9", L"VP9"}, {"vp8", L"VP8"},
    {"prores", L"ProRes"}, {"dnxhd", L"DNxHD"}, {"cfhd", L"CineForm"}, {"mpeg2video", L"MPEG-2"},
    {"mpeg1video", L"MPEG-1"}, {"mpeg4", L"MPEG-4 Part 2"}, {"msmpeg4v3", L"MS MPEG-4 v3"}, {"wmv1", L"WMV7"},
    {"wmv2", L"WMV8"}, {"wmv3", L"WMV9"}, {"vc1", L"VC-1"}, {"qtrle", L"QuickTime Animation"},
    {"mjpeg", L"Motion JPEG"}, {"theora", L"Theora"}, {"dvvideo", L"DV"}, {"rawvideo", L"Uncompressed"},
    {"ffv1", L"FFV1"}, {"hap", L"HAP"}, {"utvideo", L"Ut Video"}, {"huffyuv", L"HuffYUV"}, {"flv1", L"Sorenson Spark"},
    {"h263", L"H.263"}, {"rv40", L"RealVideo 4"}, {"rv30", L"RealVideo 3"}, {"svq3", L"Sorenson Video 3"},
    {"cinepak", L"Cinepak"}, {"vvc", L"VVC"}, {"mpeg4part2", L"MPEG-4"}, {"v210", L"10-bit 4:2:2"},
    {"r210", L"10-bit RGB"}, {"magicyuv", L"MagicYUV"}, {"vp6f", L"VP6"}, {"indeo5", L"Indeo 5"},
    // stills
    {"exr", L"OpenEXR"}, {"dpx", L"DPX"}, {"targa", L"TGA"}, {"jpegxl", L"JPEG XL"}, {"jpegxl_anim", L"JPEG XL"},
    {"psd", L"Photoshop"}, {"hdr", L"Radiance HDR"}, {"pcx", L"PCX"}, {"sgi", L"SGI"}, {"sunrast", L"Sun Raster"},
    {"xwd", L"XWD"}, {"pbm", L"PBM"}, {"pgm", L"PGM"}, {"ppm", L"PPM"}, {"pam", L"PAM"}, {"pfm", L"PFM"},
    {"qoi", L"QOI"}, {"jpeg2000", L"JPEG 2000"}, {"tiff", L"TIFF"}, {"bmp", L"BMP"}, {"png", L"PNG"},
    {"webp", L"WebP"}, {"gif", L"GIF"}, {"dds", L"DDS"}, {"cin", L"Cineon"}, {"pictor", L"PICtor"},
    {"xbm", L"XBM"}, {"xpm", L"XPM"}, {"fits", L"FITS"}, {"photocd", L"Photo CD"}, {"wbmp", L"WBMP"},
};

const NameMap kAudioCodecs[] = {
    {"aac", L"AAC"}, {"mp3", L"MP3"}, {"mp3float", L"MP3"}, {"mp2", L"MP2"}, {"flac", L"FLAC"}, {"opus", L"Opus"},
    {"vorbis", L"Vorbis"}, {"alac", L"ALAC"}, {"ac3", L"AC-3"}, {"eac3", L"E-AC-3"}, {"dts", L"DTS"},
    {"truehd", L"TrueHD"}, {"wmav1", L"WMA"}, {"wmav2", L"WMA"}, {"wmapro", L"WMA Pro"}, {"wmalossless", L"WMA Lossless"},
    {"ape", L"Monkey's Audio"}, {"wavpack", L"WavPack"}, {"tta", L"TTA"}, {"amr_nb", L"AMR-NB"}, {"amr_wb", L"AMR-WB"},
    {"amrnb", L"AMR-NB"}, {"amrwb", L"AMR-WB"}, {"musepack7", L"Musepack"}, {"musepack8", L"Musepack"},
    {"speex", L"Speex"}, {"dsd_lsbf", L"DSD"}, {"dsd_msbf", L"DSD"}, {"dsd_lsbf_planar", L"DSD"},
    {"dsd_msbf_planar", L"DSD"}, {"cook", L"RealAudio"}, {"ra_144", L"RealAudio"}, {"gsm_ms", L"GSM"},
    {"adpcm_ima_wav", L"IMA ADPCM"}, {"adpcm_ms", L"MS ADPCM"}, {"pcm_mulaw", L"µ-law"}, {"pcm_alaw", L"A-law"},
};

std::wstring Lookup(const NameMap* m, size_t n, const std::string& codec) {
    for (size_t i = 0; i < n; ++i)
        if (codec == m[i].codec) return m[i].name;
    std::wstring s = Utf8ToWide(codec.c_str());
    for (auto& c : s) c = (wchar_t)towupper(c);
    return s;
}

} // namespace

std::wstring VideoCodecName(const std::string& codec, const std::string& profile, bool still) {
    if (still && codec == "av1") return L"AVIF";
    if (still && codec == "hevc") return L"HEIF";
    std::wstring name = Lookup(kVideoCodecs, std::size(kVideoCodecs), codec);
    std::wstring prof = Utf8ToWide(profile.c_str());
    if (codec == "prores") {
        // FFmpeg profile names: Proxy, LT, Standard, HQ, 4444, XQ
        if (profile == "Standard") return L"ProRes 422";
        if (profile == "HQ" || profile == "LT" || profile == "Proxy") return L"ProRes 422 " + prof;
        if (profile == "4444") return L"ProRes 4444";
        if (profile == "XQ") return L"ProRes 4444 XQ";
        return name;
    }
    if (codec == "dnxhd") {
        // "DNXHR HQ", "DNXHR SQ", "DNXHD"...
        if (profile.rfind("DNXHR", 0) == 0) return L"DNxHR" + prof.substr(5);
        return name;
    }
    return name;
}

std::wstring AudioCodecName(const std::string& codec) {
    if (codec.rfind("pcm_", 0) == 0 && codec != "pcm_mulaw" && codec != "pcm_alaw") {
        // pcm_s16le, pcm_s24be, pcm_f32le, pcm_u8...
        std::string bits;
        for (char c : codec.substr(5)) { if (isdigit((unsigned char)c)) bits += c; else if (!bits.empty()) break; }
        std::wstring s = L"PCM";
        if (!bits.empty()) s += L" " + Utf8ToWide(bits.c_str()) + L"-bit";
        if (codec.size() > 4 && codec[4] == 'f') s += L" float";
        return s;
    }
    return Lookup(kAudioCodecs, std::size(kAudioCodecs), codec);
}

namespace {

std::wstring FormatFps(double fps) {
    if (fps <= 0) return {};
    if (std::fabs(fps - std::round(fps)) < 0.005) return Format(L"%d fps", (int)std::lround(fps));
    std::wstring s = Format(L"%.3f", fps);
    while (!s.empty() && s.back() == L'0') s.pop_back();
    if (!s.empty() && s.back() == L'.') s.pop_back();
    return s + L" fps";
}

std::wstring Channels(int64_t n) {
    switch (n) {
    case 0: return {};
    case 1: return L"Mono";
    case 2: return L"Stereo";
    case 6: return L"5.1";
    case 8: return L"7.1";
    default: return Format(L"%d ch", (int)n);
    }
}

std::wstring SampleRate(int64_t hz) {
    if (hz <= 0) return {};
    if (hz % 1000 == 0) return Format(L"%d kHz", (int)(hz / 1000));
    std::wstring s = Format(L"%.1f kHz", hz / 1000.0);
    return s;
}

bool HasAlpha(const std::string& pf) {
    return pf.find("yuva") == 0 || pf.find("rgba") != std::string::npos || pf.find("bgra") != std::string::npos ||
           pf.find("argb") != std::string::npos || pf.find("abgr") != std::string::npos || pf.find("gbrap") == 0 ||
           pf.find("ya") == 0 || pf.find("rgbaf") != std::string::npos;
}

// Bit depth hint for stills from FFmpeg pixel format names (gbrpf32le, rgb48le, yuv420p10le...).
std::wstring Depth(const std::string& pf) {
    if (pf.find("f32") != std::string::npos) return L"32-bit float";
    if (pf.find("f16") != std::string::npos) return L"16-bit float";
    if (pf.find("48") != std::string::npos || pf.find("64") != std::string::npos || pf.find("16") != std::string::npos)
        return L"16-bit";
    if (pf.find("12") != std::string::npos) return L"12-bit";
    if (pf.find("10") != std::string::npos) return L"10-bit";
    return {};
}

// High bit depth of a video pixel format (yuv420p10le, p010, y210, nv12 = 8-bit...); empty for 8-bit.
std::wstring VideoDepth(const std::string& pf) {
    auto has = [&](const char* x) { return pf.find(x) != std::string::npos; };
    if (has("p010") || has("p10") || has("10le") || has("10be") || has("y210") || has("x2rgb10") || has("x2bgr10"))
        return L"10-bit";
    if (has("p012") || has("p12") || has("12le") || has("12be") || has("y212")) return L"12-bit";
    if (has("p016") || has("p16") || has("16le") || has("16be")) return L"16-bit";
    return {};
}

std::wstring Join(std::initializer_list<std::wstring> parts) {
    std::wstring s;
    for (auto& p : parts) {
        if (p.empty()) continue;
        if (!s.empty()) s += L" · ";
        s += p;
    }
    return s;
}

} // namespace

// ------------------------------------------------------------------ lifecycle
MediaPreviewer::~MediaPreviewer() {
    if (attached_) Engine::Get().Detach(this);
}

void MediaPreviewer::Open(const FileInfo& file) {
    file_ = file;
    t0_ = NowMs();
    std::wstring err;
    if (!Engine::Get().Attach(this, host, file.path, kind_, err)) {
        failed_ = true;
        host.Fail(err, PreviewIssue::EngineUnavailable);
        return;
    }
    attached_ = true;
    host.StartTimer(250);   // watchdog, see OnTimer
}

void MediaPreviewer::Close() {
    if (closed_) return;
    closed_ = true;
    host.StopTimer();
    if (dragging_ || lDown_) ReleaseCapture();
    if (subsRaised_) { Engine::Get().SetString("sub-margin-y", "22"); subsRaised_ = false; }
    bar_.reset();
    zoomPill_.reset();
    toast_.reset();
    if (attached_) Engine::Get().Detach(this);
    attached_ = false;
    if (audio_) { audio_->Stop(); audio_.reset(); }   // kills ffmpeg; the peaks go with the last reference
    probePending_ = false;
    probe_.reset();
    gop_.reset();
}

void MediaPreviewer::OnTimer() {
    if (closed_) { host.StopTimer(); return; }
    if (IsReady()) {
        if (shuttle_.Reverse()) {
            ReverseTick();
            if (NowMs() - lastHouse_ < 240) return;
        }
        lastHouse_ = NowMs();
        if (probePending_) StartProbe();
        if (waveAt_ > 0 && lastHouse_ >= waveAt_) { waveAt_ = 0; SyncWaveform(); }
        // Light housekeeping while shown (250 ms): mpv may recreate its window (new VO after an
        // idle trim), the throttled seek may have a pending target, toasts expire.
        auto& e = Engine::Get();
        e.PatchMpvWindow();
        if (SpecOn() && CardShown() && !e.Play().pause) InvalidateRect(e.VideoWindow(), nullptr, FALSE);   // the playhead
        if (pendingSeek_ >= 0 && !bar_w_.seek.dragging) { double t = pendingSeek_; pendingSeek_ = -1; SeekTo(t, true); }
        else if (pendingSeek_ >= 0 && NowMs() - lastSeekSent_ > 60) { double t = pendingSeek_; pendingSeek_ = -1; SeekTo(t, false); }
        if (toast_ && ((!toast_->Visible() && NowMs() - toastAt_ > 500) || NowMs() - toastAt_ > 5000)) toast_.reset();
        // Lift subtitles above the control bar while it's shown (sub-margin-y is in 720p units).
        bool raise = bar_ && bar_->Visible() && HasPicture();
        if (raise != subsRaised_) {
            subsRaised_ = raise;
            RECT rc = host.ContentRectPx();
            double barPx = (BarGeo::Margin + BarGeo::Shadow + BarGeo::PillHFor(barWave_) + 10) * host.Scale();
            double m = raise && rc.bottom > 0 ? std::clamp(barPx / rc.bottom * 720.0, 22.0, 300.0) : 22.0;
            std::string v = std::to_string((int)std::lround(m));
            e.SetString("sub-margin-y", v.c_str());
        }
        // Hide the cursor over a playing video once the controls have faded out (Media Player does).
        if (bar_ && HasPicture() && !albumArt_ && !Engine::Get().Play().pause && !bar_->Visible()) {
            POINT c; GetCursorPos(&c);
            HWND v = e.VideoWindow();
            RECT r; GetWindowRect(v, &r);
            if (PtInRect(&r, c) && GetForegroundWindow() == host.Window() && GetCapture() == nullptr) {
                HWND under = WindowFromPoint(c);
                if (under == v) SetCursor(nullptr);
            }
        }
        return;
    }
    // A file mpv can neither play nor reject (stuck demuxer, hung GPU): fall through to the
    // next previewer / info card instead of showing a placeholder forever.
    double limit = kind_ == Kind::Still ? 10000 : 20000;
    if (NowMs() - t0_ > limit) OnLoadError(L"timed out waiting for the first frame");
}

void MediaPreviewer::OnResize(const RECT& rc) {
    if (attached_) Engine::Get().Resize(rc);
}

void MediaPreviewer::OnLoadError(const std::wstring& why, PreviewIssue issue) {
    if (failed_ || closed_) return;
    failed_ = true;
    host.StopTimer();
    host.Fail(L"mpv: " + why, issue);
}

void MediaPreviewer::OnReload() {
    infoPending_ = 0; infoDone_ = false; dimsPending_ = 0;
    restartSeen_ = readyMarkSent_ = false;
}

// ------------------------------------------------------------------ mpv events
void MediaPreviewer::OnFileLoaded() {
    auto& e = Engine::Get();
    infoPending_ = 6;
    tracksChanged_ = false;
    e.GetProp(kTagFormat, "file-format", MPV_FORMAT_STRING);
    e.GetProp(kTagVideoTrack, "current-tracks/video", MPV_FORMAT_NODE);
    e.GetProp(kTagAudioTrack, "current-tracks/audio", MPV_FORMAT_NODE);
    e.GetProp(kTagDuration, "duration", MPV_FORMAT_DOUBLE);
    e.GetProp(kTagContainerFps, "container-fps", MPV_FORMAT_DOUBLE);
    e.GetProp(kTagMetadata, "metadata", MPV_FORMAT_NODE);
}

void MediaPreviewer::OnVideoReconfig() {
    auto& e = Engine::Get();
    dimsPending_ = 6;
    e.GetProp(kTagDw, "dwidth", MPV_FORMAT_INT64);
    e.GetProp(kTagDh, "dheight", MPV_FORMAT_INT64);
    e.GetProp(kTagRotate, "video-params/rotate", MPV_FORMAT_INT64);
    e.GetProp(kTagPixfmt, "video-params/pixelformat", MPV_FORMAT_STRING);
    e.GetProp(kTagHwPixfmt, "video-params/hw-pixelformat", MPV_FORMAT_STRING);
    // The demuxer doesn't always know the profile (ProRes flavour); the opened decoder does.
    e.GetProp(kTagProfile, "current-tracks/video/codec-profile", MPV_FORMAT_STRING);
}

void MediaPreviewer::OnRestart() {
    restartSeen_ = true;
    revBusy_ = false;
    if (!readyMarkSent_) {
        // Async requests are answered in order: when this reply arrives, the info / size
        // replies requested earlier have been handled, so the window shows up at the right
        // size with the status already filled in.
        readyMarkSent_ = true;
        Engine::Get().GetProp(kTagReadyMark, "video-params/w", MPV_FORMAT_INT64);   // only there once a frame was decoded
    }
}

void MediaPreviewer::OnProp(Tag tag, mpv_event_property* p, int error) {
    bool ok = error >= 0 && p && p->format != MPV_FORMAT_NONE && p->data;
    switch (tag) {
    case kTagVideoTrack: {
        const mpv_node* n = ok && p->format == MPV_FORMAT_NODE ? static_cast<mpv_node*>(p->data) : nullptr;
        hasVideo_ = n && n->format == MPV_FORMAT_NODE_MAP;
        image_ = albumArt_ = false;
        if (hasVideo_) {
            vcodec_ = NodeStr(n, "codec");
            vprofile_ = NodeStr(n, "codec-profile");
            image_ = NodeFlag(n, "image");
            albumArt_ = NodeFlag(n, "albumart");
            if (fps_ <= 0) fps_ = NodeDouble(n, "demux-fps");
            int64_t w = NodeInt(n, "demux-w"), h = NodeInt(n, "demux-h"), rot = NodeInt(n, "demux-rotation");
            if (w > 0 && h > 0 && w_ == 0) {
                // Early size from the container, refined by dwidth/dheight at VIDEO_RECONFIG.
                if (rot % 180 == 90) std::swap(w, h);
                w_ = w; h_ = h;
                UpdateSize();
            }
        }
        break;
    }
    case kTagAudioTrack: {
        const mpv_node* n = ok && p->format == MPV_FORMAT_NODE ? static_cast<mpv_node*>(p->data) : nullptr;
        if (n && n->format == MPV_FORMAT_NODE_MAP) {
            acodec_ = NodeStr(n, "codec");
            srate_ = NodeInt(n, "demux-samplerate");
            chans_ = NodeInt(n, "demux-channel-count");
        }
        break;
    }
    case kTagFormat:   // the one kind of list the access-references option lets through
        if (ok && p->format == MPV_FORMAT_STRING && !strcmp(*(char**)p->data, "concat")) { OnLoadError(L"a list of other files"); return; }
        break;
    case kTagDuration:
        if (ok && p->format == MPV_FORMAT_DOUBLE) dur_ = *(double*)p->data;
        break;
    case kTagContainerFps:
        if (ok && p->format == MPV_FORMAT_DOUBLE && *(double*)p->data > 0) fps_ = *(double*)p->data;
        break;
    case kTagMetadata: {
        // Tag names vary in case between containers (ID3 "title", Vorbis "TITLE").
        const mpv_node* n = ok && p->format == MPV_FORMAT_NODE ? static_cast<mpv_node*>(p->data) : nullptr;
        if (n && n->format == MPV_FORMAT_NODE_MAP) {
            for (int i = 0; i < n->u.list->num; ++i) {
                const char* k = n->u.list->keys[i];
                const mpv_node& v = n->u.list->values[i];
                if (!k || v.format != MPV_FORMAT_STRING || !v.u.string || !*v.u.string) continue;
                std::wstring val = Utf8ToWide(v.u.string);
                if (_stricmp(k, "title") == 0) title_ = val;
                else if (_stricmp(k, "artist") == 0 || (_stricmp(k, "album_artist") == 0 && artist_.empty())) artist_ = val;
                else if (_stricmp(k, "album") == 0) album_ = val;
            }
        }
        break;
    }
    case kTagDw:
        if (ok && p->format == MPV_FORMAT_INT64 && *(int64_t*)p->data > 0) w_ = *(int64_t*)p->data;
        break;
    case kTagDh:
        if (ok && p->format == MPV_FORMAT_INT64 && *(int64_t*)p->data > 0) h_ = *(int64_t*)p->data;
        break;
    case kTagRotate:
        rotate_ = ok && p->format == MPV_FORMAT_INT64 ? *(int64_t*)p->data : 0;
        break;
    case kTagPixfmt:
        if (ok && p->format == MPV_FORMAT_STRING) pixfmt_ = *(char**)p->data;
        break;
    case kTagHwPixfmt:
        hwPixfmt_ = ok && p->format == MPV_FORMAT_STRING ? *(char**)p->data : "";
        break;
    case kTagProfile:
        if (ok && p->format == MPV_FORMAT_STRING && **(char**)p->data) vprofile_ = *(char**)p->data;
        break;
    case kTagReadyMark:
        // mpv "plays" a damaged picture to its end without one frame, and shows nothing.
        if (!ok && !IsReady() && acodec_.empty() && (hasVideo_ || kind_ == Kind::Still)) { OnLoadError(L"no frame could be decoded"); return; }
        TryReady();
        return;
    default:
        return;
    }

    if (tag >= kTagVideoTrack && tag <= kTagFormat && infoPending_ > 0 && --infoPending_ == 0) {
        infoDone_ = true;
        if (kind_ == Kind::Av && image_ && !acodec_.empty()) albumArt_ = true;
        if (tracksChanged_) RefreshVideoSelection();
        if (bar_) { UpdateKeep(); bar_->Invalidate(); }
        host.InfoChanged();
        UpdateStatus();
        // "Loop short videos" preference (Settings > Video & audio).
        if (MovingVideo() && dur_ > 0 && dur_ < 30 && CfgBool(L"loop_short", true)) {
            Engine::Get().SetString("loop-file", "inf");
            loopAuto_ = true;
        }
        if (!hasVideo_ && acodec_.empty() && !IsReady()) { OnLoadError(L"nothing in it could be decoded"); return; }
        if (!hasVideo_) {
            // Audio without cover art: a compact window; the card is drawn in our video window
            // (mpv's own, empty window is hidden on top of it) and the bar stays visible.
            float s = host.Scale();
            host.SetContentSize(int(640 * s), int(440 * s));   // card + bar (with its waveform row)
            Engine::Get().SetMpvWindowHidden(true);
            if (HWND v = Engine::Get().VideoWindow()) InvalidateRect(v, nullptr, TRUE);
            restartSeen_ = true;
            TryReady();
        }
    }
    if (tag >= kTagDw && tag <= kTagProfile && dimsPending_ > 0 && --dimsPending_ == 0) {
        // dwidth/dheight are before rotation (phone videos store landscape + a rotate flag).
        if (std::abs(rotate_ % 180) == 90) std::swap(w_, h_);
        UpdateSize();
        UpdateStatus();
    }
}

void MediaPreviewer::TryReady() {
    if (IsReady() || failed_ || closed_ || !restartSeen_) return;
    auto& e = Engine::Get();
    e.ShowVideo(true);
    SetReady();
    CreateOverlays();
    // The 250 ms timer was the first-frame watchdog; from now on it does light housekeeping.
    host.StartTimer(250);
    lastPauseShown_ = e.Play().pause;
    UpdateStatus();
    Log(L"media: first frame after %.1f ms: %s", NowMs() - t0_, file_.name.c_str());
    StartAnalysis();   // ffprobe / waveform + loudness: only now, so they never delay the first frame
}

void MediaPreviewer::UpdateSize() {
    if (w_ <= 0 || h_ <= 0) return;
    host.SetContentSize((int)w_, (int)h_);
}

void MediaPreviewer::UpdateStatus() {
    std::wstring status;
    std::wstring dims = w_ > 0 && h_ > 0 ? Format(L"%lld×%lld", (long long)w_, (long long)h_) : std::wstring();
    if (!hasVideo_ || albumArt_) {
        status = Join({acodec_.empty() ? std::wstring() : AudioCodecName(acodec_), SampleRate(srate_), Channels(chans_),
                       dur_ > 0 ? FormatDuration(dur_) : std::wstring()});
    } else if (IsStill()) {
        status = Join({dims, VideoCodecName(vcodec_, vprofile_, true), Depth(pixfmt_), HasAlpha(pixfmt_) ? L"alpha" : L""});
    } else {
        // With hardware decoding pixelformat is "d3d11"; the real layout is hw-pixelformat (p010...).
        std::string pf = hwPixfmt_.empty() ? pixfmt_ : hwPixfmt_;
        bool profileSaysDepth = vcodec_ == "prores" || vcodec_ == "dnxhd" || vcodec_ == "cfhd";
        std::wstring depth = profileSaysDepth ? std::wstring() : VideoDepth(pf);
        status = Join({dims, VideoCodecName(vcodec_, vprofile_), depth, HasAlpha(pixfmt_) ? L"alpha" : L"", FormatFps(fps_),
                       dur_ > 0 ? FormatDuration(dur_) : std::wstring()});
    }
    // Paused state in the details (also what scripted tests check with expect:Paused).
    if (!IsStill() && IsReady() && Engine::Get().Play().pause) status = Join({status, L"Paused"});
    host.SetStatus(status);
}

// ------------------------------------------------------------------ input
bool MediaPreviewer::OnKey(UINT vk, bool ctrl, bool shift) {
    if (!attached_) return false;
    auto& e = Engine::Get();
    auto is = [&](const wchar_t* id) { return keys::Is(id, vk, ctrl, shift); };
    if (IsStill()) {
        POINT none{-1, -1};
        if (is(L"zoom_in")) { Zoom(0.5, none, false); return true; }
        if (is(L"zoom_out")) { Zoom(-0.5, none, false); return true; }
        if (is(L"zoom_fit")) { ResetZoom(); return true; }
        if (is(L"zoom_100")) { ZoomTo100(); return true; }
        if (is(L"media.copy_frame")) { CopyFrame(); return true; }
        return false;
    }
    if (bar_) bar_->Poke();
    if (is(L"media.play_pause")) { TogglePause(); return true; }
    if (is(L"media.shuttle_fwd")) { ShuttleKey(1); return true; }
    if (is(L"media.shuttle_back")) { ShuttleKey(-1); return true; }
    if (is(L"media.stop")) { if (!keys::IsRepeat()) ShuttleStop(true); return true; }
    if (is(L"media.seek_back")) { SeekRelative(-10); return true; }
    if (is(L"media.seek_fwd")) { SeekRelative(10); return true; }
    if (is(L"media.step_back")) { SeekRelative(-5); return true; }
    if (is(L"media.step_fwd")) { SeekRelative(5); return true; }
    if (MovingVideo() && is(L"media.frame_prev")) { e.Cmd({"frame-back-step"}); return true; }
    if (MovingVideo() && is(L"media.frame_next")) { e.Cmd({"frame-step"}); return true; }
    if (is(L"media.loop")) { ToggleLoop(); return true; }
    if (is(L"media.start")) { SeekTo(0, true); return true; }
    if (is(L"media.end")) { if (e.Play().duration > 1) SeekTo(e.Play().duration - 1, true); return true; }
    if (is(L"media.copy_frame")) { if (HasPicture()) { CopyFrame(); return true; } return false; }
    if (is(L"media.volume_up")) { ChangeVolume(5); return true; }
    if (is(L"media.volume_down")) { ChangeVolume(-5); return true; }
    if (is(L"media.mute")) { ToggleMute(); return true; }
    if (is(L"media.waveform")) { ToggleWaveform(); return true; }
    if (is(L"media.spectrogram")) { ToggleSpectrogram(); return true; }
    return false;
}

} // namespace glimpse::media
