// Pluto - quick actions: the ONE table behind Pluto's entry in the Explorer right-click menu (PlutoMenu64.dll), the
// "Quick actions" submenu of the preview / grid and `Pluto.exe --job <action> <files...>`.
//
// Header-only and free of Pluto code (no util.h, no config): PlutoMenu64.dll runs inside Explorer and is built on its own with the
// static CRT. Inside Explorer the menu is built from file EXTENSIONS and item kinds only - never open a file here.
//
// How an action runs (Run):
//   Ui      the running Pluto shows something (Preview, grid, info, full scene): app::kCopyOpen to the resident, which starts
//           itself when it isn't running (main.cpp, Mode::Job -> RunOpen).
//   Edit    a Quick Edit window in its own process (the --job process becomes the editor process).
//   Job     background work in the --job process (app_job.cpp): below-normal priority, progress window with Cancel, results next
//           to the originals (never overwritten), "Show in folder" when done.
//   Dll     done inside the menu handler itself (Copy path), no process started. The --job process does it too (in-app menus).
// `w2` marks the image / PDF actions whose headless functions are in src/edit/edit_quick.h: listed in every menu,
// run by app_job_actions.cpp RunImagePdf - the one place that plugs them in.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>
#include <vector>

namespace glimpse::qa {

// ---------------------------------------------------------------- item kinds (one per selected item)
enum Kind : uint32_t {
    kVideo = 1u << 0, kAudio = 1u << 1, kImage = 1u << 2, kPdf = 1u << 3, kModel = 1u << 4, kBlend = 1u << 5,
    kUnreal = 1u << 6, kFont = 1u << 7, kWebFont = 1u << 8, kArchive = 1u << 9, kShortcut = 1u << 10, kText = 1u << 11,
    kOffice = 1u << 12, kCollection = 1u << 13, kUrl = 1u << 14, kOther = 1u << 15,
    kFolder = 1u << 16, kDrive = 1u << 17, kBackground = 1u << 18,   // a folder's empty space: the folder itself
};
constexpr uint32_t kAnyFile = 0xFFFFu;
constexpr uint32_t kAnyDir = kFolder | kDrive | kBackground;
constexpr uint32_t kAny = kAnyFile | kAnyDir;
constexpr uint32_t kEditable = kVideo | kAudio | kImage | kPdf | kModel | kFont | kWebFont | kArchive | kShortcut | kUrl | kText | kOffice;

// Space-separated lists, lower case. Kept in step with the previewers / editors (edit_av.cpp, edit_image.cpp, ...).
inline const wchar_t* ExtList(Kind k) {
    switch (k) {
    case kVideo: return L"mp4 m4v mov qt mkv mk3d webm avi wmv asf flv f4v mpg mpeg mpe m1v m2v m2ts m2t mts vob 3gp 3g2 mxf ogv ogm "
                        L"dv divx xvid rm rmvb y4m nut ivf hevc h264 264 265 vc1 mod tod mjpeg mjpg av1 obu bik ts";
    case kAudio: return L"mp3 wav wave flac ogg oga opus m4a m4b m4r aac aiff aif aifc wma alac ape wv mka ac3 eac3 dts caf au snd tta "
                        L"dsf dff amr mpc spx mp2 mpa weba ra w64 rf64 thd mlp";
    case kImage: return L"jpg jpeg jpe jfif png bmp dib gif tif tiff webp heic heif avif jxl ico cr2 cr3 crw nef nrw arw srf sr2 dng orf "
                        L"rw2 raf pef srw x3f 3fr erf kdc mos mrw raw rwl iiq psd tga exr hdr dpx qoi jp2 j2k";
    case kPdf: return L"pdf";
    case kModel: return L"gltf glb fbx obj stl ply 3mf";
    case kBlend: return L"blend blend1 blend2";
    case kUnreal: return L"uasset umap";
    case kFont: return L"ttf otf";
    case kCollection: return L"ttc";
    case kUrl: return L"url";
    case kWebFont: return L"woff";  // WOFF2 has preview support only.
    case kArchive: return L"zip jar apk xpi nupkg whl aab vsix 7z rar tar gz tgz bz2 tbz2 tbz xz txz zst tzst lz4 cab iso";
    case kShortcut: return L"lnk";
    case kText: return L"txt log md markdown csv tsv json jsonc xml yaml yml ini cfg conf toml js mjs ts jsx tsx css scss less html htm "
                       L"py c cc cpp cxx h hpp cs java go rs rb php sh bash ps1 psm1 bat cmd sql lua kt swift r m vue svelte srt vtt";
    case kOffice: return L"docx docm dotx dotm xlsx xlsm xltx pptx pptm ppsx potx odt";
    default: return L"";
    }
}

inline bool InList(const wchar_t* list, const wchar_t* ext, size_t n) {
    if (!n) return false;
    for (const wchar_t* p = list; *p;) {
        while (*p == L' ') ++p;
        const wchar_t* s = p;
        while (*p && *p != L' ') ++p;
        if (size_t(p - s) == n && !_wcsnicmp(s, ext, n)) return true;
    }
    return false;
}

// Kind of a file by its name (no file access). Folders / drives / the background are decided by the caller.
inline uint32_t KindOfName(const wchar_t* name) {
    const wchar_t* base = name;
    for (const wchar_t* p = name; *p; ++p) if (*p == L'\\' || *p == L'/') base = p + 1;
    const wchar_t* dot = wcsrchr(base, L'.');
    if (!dot || dot == base) return kOther;
    const wchar_t* ext = dot + 1;
    size_t n = wcslen(ext);
    for (uint32_t b = 1; b < kOther; b <<= 1)
        if (InList(ExtList(Kind(b)), ext, n)) return b;
    return kOther;
}

// The comparison pilot admits common WIC still containers on a drive-qualified path.
inline bool ComparisonName(const wchar_t* path) {
    if (!path || !iswalpha(path[0]) || path[1] != L':' || (path[2] != L'\\' && path[2] != L'/')) return false;
    const wchar_t* dot = wcsrchr(path, L'.');
    return dot && InList(L"jpg jpeg jpe jfif png bmp tif tiff", dot + 1, wcslen(dot + 1));
}

// ---------------------------------------------------------------- the actions
enum class Run : uint8_t { Ui, Edit, Job, Dll };
struct Action {
    const wchar_t* id;      // command-line name: Pluto.exe --job <id> <files...>
    const wchar_t* group;   // submenu ("Convert to"), nullptr = top level
    const wchar_t* label;   // menu text inside the group / at the top
    uint32_t kinds;         // every selected item must be one of these
    uint16_t minItems, maxItems;
    Run run;
    wchar_t glyph;          // Segoe Fluent Icons code point (same glyphs as ui::IconOf), 0 = none
    bool w2 = false;        // image / PDF work (edit_quick.h)
    bool explorerOnly = false;   // Explorer menu only (the preview has its own Preview / info / copy path / edit)
    const wchar_t* title = nullptr;   // progress window title ("Converting to MP4"); nullptr = label
};
constexpr uint16_t kMany = 0xFFFF;
// Submenu icons (the group's own entry).
struct Group { const wchar_t* name; wchar_t glyph; };
inline const std::vector<Group>& Groups() {
    static const std::vector<Group> g = {
        {L"Convert to", 0xE8AB}, {L"Compress", 0xE73F}, {L"Resize", 0xE740}, {L"Rotate", 0xE7AD}, {L"More", 0xE712},
    };
    return g;
}
inline wchar_t GroupGlyph(const wchar_t* name) {
    for (auto& g : Groups()) if (!wcscmp(g.name, name)) return g.glyph;
    return 0;
}

inline const std::vector<Action>& Actions() {
    static const std::vector<Action> a = {
        // ---- any item (Explorer only: the preview window has these as its own commands)
        {L"preview",       nullptr, L"Preview",             kAny, 1, kMany, Run::Ui, 0xE8FF, false, true},
        {L"grid",          nullptr, L"Preview as a grid",   kAny, 1, kMany, Run::Ui, 0xE80A, false, true},
        {L"info",          nullptr, L"Show info",           kAny, 1, 1, Run::Ui, 0xE946, false, true},
        {L"edit",          nullptr, L"Quick Edit",          kEditable, 1, 1, Run::Edit, 0xE70F, false, true},
        // ---- video
        {L"video.mp4",     L"Convert to", L"MP4",           kVideo, 1, kMany, Run::Job, 0, false, false, L"Converting to MP4"},
        {L"video.mov",     L"Convert to", L"MOV (ProRes)",  kVideo, 1, kMany, Run::Job, 0, false, false, L"Converting to MOV"},
        {L"video.webm",    L"Convert to", L"WebM",          kVideo, 1, kMany, Run::Job, 0, false, false, L"Converting to WebM"},
        {L"video.gif",     L"Convert to", L"GIF",           kVideo, 1, kMany, Run::Job, 0, false, false, L"Making a GIF"},
        {L"video.mp3",     L"Convert to", L"MP3 (sound only)", kVideo, 1, kMany, Run::Job, 0, false, false, L"Saving the sound as MP3"},
        {L"video.wav",     L"Convert to", L"WAV (sound only)", kVideo, 1, kMany, Run::Job, 0, false, false, L"Saving the sound as WAV"},
        {L"video.high",    L"Compress", L"High quality",    kVideo, 1, kMany, Run::Job, 0, false, false, L"Compressing (high quality)"},
        {L"video.balanced", L"Compress", L"Balanced",       kVideo, 1, kMany, Run::Job, 0, false, false, L"Compressing (balanced)"},
        {L"video.small",   L"Compress", L"Smallest file",   kVideo, 1, kMany, Run::Job, 0, false, false, L"Compressing (smallest file)"},
        {L"trim",          nullptr, L"Trim…",          kVideo | kAudio, 1, 1, Run::Edit, 0xE78A},
        {L"video.frame",   nullptr, L"Save a frame",        kVideo, 1, kMany, Run::Job, 0xE722, false, false, L"Saving a frame"},
        {L"video.mute",    nullptr, L"Remove audio",        kVideo, 1, kMany, Run::Job, 0xE74F, false, false, L"Removing the audio"},
        {L"video.reel",    nullptr, L"Make a Reel / Short (9:16)", kVideo, 1, kMany, Run::Job, 0xE8EA, false, false, L"Making a Reel / Short"},
        {L"video.loudness", nullptr, L"Normalise loudness", kVideo, 1, kMany, Run::Job, 0xE767, false, false, L"Normalising the loudness"},
        {L"merge",         nullptr, L"Merge into one video", kVideo, 2, 50, Run::Edit, 0xEA3C},
        // ---- audio
        {L"audio.mp3",     L"Convert to", L"MP3",           kAudio, 1, kMany, Run::Job, 0, false, false, L"Converting to MP3"},
        {L"audio.m4a",     L"Convert to", L"M4A",           kAudio, 1, kMany, Run::Job, 0, false, false, L"Converting to M4A"},
        {L"audio.wav",     L"Convert to", L"WAV",           kAudio, 1, kMany, Run::Job, 0, false, false, L"Converting to WAV"},
        {L"audio.flac",    L"Convert to", L"FLAC",          kAudio, 1, kMany, Run::Job, 0, false, false, L"Converting to FLAC"},
        {L"audio.opus",    L"Convert to", L"Opus",          kAudio, 1, kMany, Run::Job, 0, false, false, L"Converting to Opus"},
        {L"audio.loudness", nullptr, L"Normalise loudness", kAudio, 1, kMany, Run::Job, 0xE767, false, false, L"Normalising the loudness"},
        {L"audio.wave",    nullptr, L"Make a waveform video", kAudio, 1, kMany, Run::Job, 0xE9D9, false, false, L"Making a waveform video"},
        {L"audio.key",     nullptr, L"Show key and BPM",    kAudio, 1, 20, Run::Job, 0xEC4F, false, false, L"Finding the key and tempo"},
        // ---- images
        {L"image.jpg",     L"Convert to", L"JPG",           kImage, 1, kMany, Run::Job, 0, true, false, L"Converting to JPG"},
        {L"image.png",     L"Convert to", L"PNG",           kImage, 1, kMany, Run::Job, 0, true, false, L"Converting to PNG"},
        {L"image.webp",    L"Convert to", L"WebP",          kImage, 1, kMany, Run::Job, 0, true, false, L"Converting to WebP"},
        {L"image.avif",    L"Convert to", L"AVIF",          kImage, 1, kMany, Run::Job, 0, true, false, L"Converting to AVIF"},
        {L"image.pdf",     L"Convert to", L"PDF",           kImage, 1, kMany, Run::Job, 0, true, false, L"Converting to PDF"},
        {L"image.half",    L"Resize", L"50%",               kImage, 1, kMany, Run::Job, 0, true, false, L"Resizing to 50%"},
        {L"image.1080",    L"Resize", L"1080 px",           kImage, 1, kMany, Run::Job, 0, true, false, L"Resizing to 1080 px"},
        {L"image.2048",    L"Resize", L"2048 px",           kImage, 1, kMany, Run::Job, 0, true, false, L"Resizing to 2048 px"},
        {L"image.compress", nullptr, L"Compress",           kImage, 1, kMany, Run::Job, 0xE73F, true, false, L"Compressing"},
        {L"image.strip",   nullptr, L"Remove location and camera data", kImage, 1, kMany, Run::Job, 0xE7B7, true, false, L"Removing location and camera data"},
        {L"image.left",    nullptr, L"Rotate left",         kImage, 1, kMany, Run::Job, 0xE80C, true, false, L"Rotating left"},
        {L"image.right",   nullptr, L"Rotate right",        kImage, 1, kMany, Run::Job, 0xE7AD, true, false, L"Rotating right"},
        {L"image.compare", nullptr, L"Compare two images...", kImage, 2, 2, Run::Edit, 0xE8B3, false, true},
        {L"image.share",   nullptr, L"Make share-ready copies…", kImage, 1, 128, Run::Edit, 0xE72D},
        {L"pdf.pack",      nullptr, L"Create ordered PDF…", kPdf | kImage, 1, 64, Run::Edit, 0xEA90},
        {L"image.combine", nullptr, L"Combine into one PDF", kImage, 2, kMany, Run::Job, 0xEA90, true, false, L"Combining into one PDF"},
        {L"slideshow",     nullptr, L"Make a slideshow",    kImage, 2, 50, Run::Edit, 0xE786},
        // ---- PDF
        {L"pdf.merge",     nullptr, L"Merge PDFs",          kPdf, 2, kMany, Run::Job, 0xEA3C, true, false, L"Merging PDFs"},
        {L"pdf.split",     nullptr, L"Split into pages",    kPdf, 1, kMany, Run::Job, 0xE8C6, true, false, L"Splitting into pages"},
        {L"pdf.left",      L"Rotate", L"Rotate left",       kPdf, 1, kMany, Run::Job, 0xE80C, true, false, L"Rotating left"},
        {L"pdf.right",     L"Rotate", L"Rotate right",      kPdf, 1, kMany, Run::Job, 0xE7AD, true, false, L"Rotating right"},
        {L"pdf.strip",     nullptr, L"Clear document properties", kPdf, 1, kMany, Run::Job, 0xE74D, true, false, L"Clearing document properties"},
        {L"pdf.png",       nullptr, L"Export pages as PNG", kPdf, 1, kMany, Run::Job, 0xEDE1, true, false, L"Exporting pages as PNG"},
        // ---- folders (the folder editor: batch rename of what is inside)
        {L"rename",        nullptr, L"Batch rename",        kFolder | kBackground, 1, 1, Run::Edit, 0xE8AC},
        // ---- 3D, Unreal
        {L"full_scene",    nullptr, L"Load full scene",     kBlend, 1, 1, Run::Ui, 0xF158, false, true},
        {L"model.snapshot", nullptr, L"Save a snapshot (PNG)", kModel | kBlend, 1, kMany, Run::Job, 0xE722, false, false, L"Saving a snapshot"},
        {L"unreal.extract", nullptr, L"Extract texture / thumbnail", kUnreal, 1, kMany, Run::Job, 0xE8B9, false, false, L"Extracting the picture"},
        // ---- fonts, archives, shortcuts
        {L"font.install",  nullptr, L"Install",             kFont | kCollection, 1, kMany, Run::Job, 0xE896, false, false, L"Installing fonts"},
        {L"archive.here",  nullptr, L"Extract here",        kArchive, 1, kMany, Run::Job, 0xE8F4, false, false, L"Extracting"},
        {L"archive.folder", nullptr, L"Extract to folder",  kArchive, 1, kMany, Run::Job, 0xE8F4, false, false, L"Extracting"},
        {L"shortcut.target", nullptr, L"Open target folder", kShortcut, 1, 1, Run::Job, 0xE838},
        // ---- any item, last
        {L"copy_path",     nullptr, L"Copy path",           kAny, 1, kMany, Run::Dll, 0xE8C8, false, true},
    };
    return a;
}

inline const Action* Find(const wchar_t* id) {
    for (auto& x : Actions()) if (!_wcsicmp(x.id, id)) return &x;
    return nullptr;
}

// ---------------------------------------------------------------- what is selected
struct Selection {
    uint32_t kinds = 0;     // OR of the items' kinds
    uint32_t count = 0;
    bool tooMany = false;   // more items than were looked at: only the actions for any item
    unsigned comparisonNames = 0;
    void AddFile(const wchar_t* path) {
        if (ComparisonName(path)) ++comparisonNames;
        Add(KindOfName(path));
    }
    void Add(uint32_t k) { kinds |= k; ++count; }
};

inline bool Fits(const Action& a, const Selection& s) {
    if (!s.count || s.count < a.minItems || s.count > a.maxItems) return false;
    if (!wcscmp(a.id, L"image.compare") && s.comparisonNames != 2) return false;
    if (s.tooMany && a.kinds != kAny) return false;
    if (s.kinds & ~a.kinds) return false;
    // "Preview as a grid" needs more than one file, or a folder (its contents).
    if (!wcscmp(a.id, L"grid") && s.count == 1 && !(s.kinds & kAnyDir)) return false;
    // The preview of the folder you are in is "Preview as a grid"; a single background item has no "Preview".
    if (!wcscmp(a.id, L"preview") && (s.kinds & kBackground)) return false;
    return true;
}

// The menu for a selection: top-level entries in table order, a group's actions as one submenu where its first action is,
// a separator between the "any item" commands and the type's own ones, and everything after the 12th entry under "More".
struct Node {
    const Action* act = nullptr;   // a command (null: a submenu or a separator)
    std::wstring text;
    wchar_t glyph = 0;
    bool separator = false;
    std::vector<Node> kids;
};
constexpr size_t kMaxTop = 12;

inline std::vector<Node> BuildMenu(const Selection& s, bool explorer) {
    std::vector<Node> top;
    const Action* last = nullptr;
    auto generic = [](const Action* a) { return a->kinds == kAny || !wcscmp(a->id, L"edit"); };
    for (auto& a : Actions()) {
        // Preserve the original headless job IDs. Interactive selections go through the ordered review.
        if (!wcscmp(a.id, L"pdf.merge") || !wcscmp(a.id, L"image.combine")) continue;
        if (!explorer && a.explorerOnly) continue;
        if (!Fits(a, s)) continue;
        if (last && generic(last) != generic(&a) && !top.empty() && !top.back().separator) { Node sep; sep.separator = true; top.push_back(sep); }
        last = &a;
        Node n;
        n.act = &a;
        n.text = a.label;
        n.glyph = a.glyph;
        if (a.group) {
            Node* g = nullptr;
            for (auto& t : top) if (!t.act && !t.separator && t.text == a.group) g = &t;
            if (!g) {
                Node gn;
                gn.text = a.group;
                gn.glyph = GroupGlyph(a.group);
                top.push_back(gn);
                g = &top.back();
            }
            g->kids.push_back(n);
            continue;
        }
        top.push_back(n);
    }
    while (!top.empty() && top.back().separator) top.pop_back();
    size_t entries = 0;
    for (auto& t : top) entries += !t.separator;
    if (entries > kMaxTop) {
        std::vector<Node> keep, more;
        size_t k = 0;
        for (auto& t : top) {
            if (!t.separator) ++k;
            if (k < kMaxTop) keep.push_back(t);
            else if (!t.separator) more.push_back(t);
        }
        while (!keep.empty() && keep.back().separator) keep.pop_back();
        Node m;
        m.text = L"More";
        m.glyph = GroupGlyph(L"More");
        m.kids = std::move(more);
        keep.push_back(m);
        top = std::move(keep);
    }
    return top;
}

// One command-line argument in quotes, the way CommandLineToArgvW reads it back ("C:\" must not escape its quote).
inline std::wstring QuoteArg(const std::wstring& s) {
    std::wstring r = L"\"";
    size_t bs = 0;
    for (wchar_t c : s) {
        if (c == L'\\') { ++bs; continue; }
        r.append(c == L'"' ? bs * 2 + 1 : bs, L'\\');
        bs = 0;
        r += c;
    }
    r.append(bs * 2, L'\\');
    return r + L"\"";
}

// Every glyph a menu can show, sorted: PlutoMenu64.dll has one icon per glyph and theme (menu_icons.cpp writes them,
// pluto_menu.cpp picks them) - resource id kIconBase + 2 * index (+ 1 for dark menus).
constexpr int kIconBase = 200;
inline std::vector<wchar_t> MenuGlyphs() {
    std::vector<wchar_t> g;
    auto add = [&](wchar_t c) {
        if (!c) return;
        for (wchar_t x : g) if (x == c) return;
        g.push_back(c);
    };
    for (auto& a : Actions()) add(a.glyph);
    for (auto& x : Groups()) add(x.glyph);
    for (size_t i = 1; i < g.size(); ++i)
        for (size_t j = i; j > 0 && g[j] < g[j - 1]; --j) std::swap(g[j], g[j - 1]);
    return g;
}
inline int IconId(wchar_t glyph, bool dark) {
    auto g = MenuGlyphs();
    for (size_t i = 0; i < g.size(); ++i) if (g[i] == glyph) return kIconBase + 2 * int(i) + (dark ? 1 : 0);
    return 0;
}

} // namespace glimpse::qa
