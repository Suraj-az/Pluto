// Pluto "project" module - the report every project parser produces (Premiere .prproj, After Effects .aep/.aepx,
// Motion Graphics templates .mogrt) and the view draws: a header, summary chips, and sections that are either
// key/value lists or tables (a tree is a table whose first column is indented).
#pragma once
#include "core/previewer.h"
#include "proj_io.h"
#include <string>
#include <vector>

namespace glimpse::proj {

enum CellStyle : uint8_t { kNormal = 0, kDim = 1, kMono = 2, kBad = 4, kBold = 8 };

struct Cell {
    std::wstring text;
    uint8_t style = kNormal;
    bool link = false;            // click = show `path` in Explorer
    uint32_t swatch = 0;          // 0xFFRRGGBB colour chip before the text (mogrt colour parameters); 0 = none
};

struct Row {
    std::vector<Cell> cells;
    int indent = 0;               // tree depth (first column)
    wchar_t icon = 0;             // Segoe Fluent glyph before the first column
    uint32_t iconColor = 0;       // 0xRRGGBB, 0 = dim text colour
    bool header = false;          // group header row (mogrt parameter groups): bold, no hover
    std::wstring path;            // media / footage path (links, Copy path, Show in Explorer, Preview)
    int media = -1;               // index into Doc::media (the missing check updates the row)
};

struct Column {
    std::wstring title;
    float width = 0;              // DIPs; 0 = flexible (shares what is left)
    bool right = false;           // right-aligned (numbers)
    bool optional = false;        // dropped first when the window is narrow
};

struct Section {
    std::wstring title;
    std::wstring badge;           // "12" / "3 missing"
    bool badBadge = false;
    std::vector<std::pair<std::wstring, std::wstring>> kv;   // key/value section when cols is empty
    std::vector<Column> cols;
    std::vector<Row> rows;
    size_t hiddenRows = 0;        // rows left out by a cap ("… and 1 234 more")
};

struct Chip { std::wstring text; bool bad = false; };

// A file the project points at. The missing check runs on a worker after the report is shown.
struct MediaRef {
    std::wstring path;            // absolute path as stored
    std::wstring alt;             // alternative (project-relative) path to try, may be empty
    enum State : uint8_t { Unknown, Found, Missing } state = Unknown;
    std::wstring foundAt;         // path that exists (alt when only that one does)
};

struct Doc {
    std::wstring filePath;           // the project itself (relative media links)
    std::wstring badge;           // two letters in the header tile: "Pr", "Ae", "Mg"
    std::wstring title;           // project / template name
    std::wstring subtitle;        // "Premiere Pro project · saved with Premiere Pro 2026 (26.2.2)"
    std::wstring app;             // "Premiere Pro 2026" - for the status line
    std::vector<Chip> chips;
    std::vector<Section> sections;
    std::vector<MediaRef> media;
    std::vector<InfoSection> info;    // BuildInfo (without the missing summary, added live)
    std::string thumb;                // encoded image (mogrt thumbnail), empty = none
    std::wstring countsStatus;        // "3 sequences · 159 media" (status line after the app name)
    std::wstring warning;             // "Only the first 500 MB were read" etc.
};

// Parsers (worker thread; check cancelled often). false + err when the file can't be read at all.
bool ParsePremiere(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err);
bool ParseAfterEffects(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err);
void RegisterPureRef();
bool ParseHip(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err);
bool ParseMogrt(const std::wstring& path, Doc& doc, const Cancelled& cancelled, std::wstring& err);

// AE parser entry for an in-memory .aep (the project inside a mogrt's .aegraphic). Fills comps etc. into doc.
bool ParseAepMemory(const std::string& data, Doc& doc, const Cancelled& cancelled, std::wstring& err, bool asEmbedded);

// ---- shared helpers (proj_common.cpp)
std::wstring Group(uint64_t n);                       // "1 234"
std::wstring Plural(uint64_t n, const wchar_t* one, const wchar_t* many);   // "3 sequences"
std::wstring FpsText(double fps);                     // "23.976 fps", "25 fps", "29.97 fps"
std::wstring DurationText(double seconds, double fps, bool dropFrame = false); // "0:01:23:12" style timecode when fps known, else 1:23.4
std::wstring BaseNameOf(const std::wstring& path);
std::wstring DirOf(const std::wstring& path);
std::wstring RootOf(const std::wstring& path);         // "C:\" or "\\server\share\"; empty for relative and odd paths
bool OnLocalDrive(const std::wstring& path);          // a fixed drive: looking there asks no other computer
// Adobe marketing year for a major version: Premiere 13 -> "CC 2019", 24 -> "2024"; AE 16 -> "CC 2019", 18 -> "2021".
std::wstring AdobeYear(int major, bool afterEffects);

// Probe local fixed-volume references within count and time limits. Skipped or inaccessible paths stay Unknown.
void CheckMedia(std::vector<MediaRef>& media, const Cancelled& cancelled, double budgetMs = 2000);

} // namespace glimpse::proj
