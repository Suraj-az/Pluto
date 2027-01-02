// Pluto - Guide window (tray > Guide): how to use Pluto and exactly what it opens.
// Extension lists come from the live registry metadata (PreviewerDesc::category / exts), so
// the Guide can't drift from what the build really supports; the tables below only decide the
// presentation (grouping, order, codec lists, tips) and are the fallback while a module's metadata
// is missing.
#include "ui/strings.h"
#include "tray/tray_window.h"
#include "core/config.h"
#include "core/editor.h"
#include "core/keymap.h"
#include "core/registry.h"
#include "core/util.h"
#include "core/version.h"
#include <algorithm>
#include <set>
#include <sstream>

namespace glimpse::tray {

namespace {

struct Group { const wchar_t* name; const wchar_t* exts; };
struct Codecs { const wchar_t* name; const wchar_t* items; };   // items separated by '|'
struct Tip { wchar_t icon; const wchar_t* title; const wchar_t* body; };

struct Category {
    const wchar_t* name;      // registry category; page title
    wchar_t icon;
    const wchar_t* summary;   // Settings > File types / overview one-liner
    const wchar_t* editTask;  // short task title for the editor index
    std::vector<Group> groups;
    std::vector<Codecs> codecs;
    std::vector<Tip> tips;
    const wchar_t* exclude = L"";   // extensions shown on another page (text view also opens .md / .csv)
    bool switchable = true;         // has a Settings > File types switch
};

// ---------------------------------------------------------------- the tables
const std::vector<Category>& Table() {
    static const std::vector<Category> t = {
        {L"Video", 0xE714, L"MP4, MOV, MKV, ProRes, DNxHR, HEVC, AV1, MXF and more",
         L"Trim clips, add layers and export a movie.",
         {{L"MPEG-4 / QuickTime", L"mp4 m4v mp4v mov qt 3gp 3gpp 3g2 3gp2 f4v"},
          {L"Matroska / WebM", L"mkv mk3d webm"},
          {L"Professional & camera", L"mxf dv mts m2ts m2t mod tod lrv insv"},
          {L"MPEG & broadcast", L"mpg mpeg mpe m1v m2v vob ts tsv"},
          {L"Windows & legacy", L"avi wmv wm asf divx xvid flv rm rmvb bik ogv ogm flc fli"},
          {L"Raw streams", L"h264 264 hevc 265 av1 obu ivf vc1 y4m nut mjpeg mjpg mj2"}},
         {{L"Professional / intermediate",
           L"Apple ProRes 422|ProRes 422 HQ|ProRes 422 LT|ProRes Proxy|ProRes 4444|ProRes 4444 XQ|Avid DNxHD|DNxHR LB / SQ / HQ / HQX / 444|"
           L"GoPro CineForm|HAP / HAP Alpha / HAP Q|QuickTime Animation (RLE)|Uncompressed 8 / 10-bit (v210, r210)|DV / DVCPRO|"
           L"Motion JPEG|FFV1|Ut Video|MagicYUV|HuffYUV"},
          {L"Delivery & web",
           L"H.264 / AVC (8 & 10-bit)|HEVC / H.265 (8, 10 & 12-bit, HDR)|AV1|VP9|VP8|VVC / H.266|MPEG-2|MPEG-1|"
           L"MPEG-4 Part 2 (Xvid, DivX)|WMV 7 / 8 / 9|VC-1|Theora"},
          {L"Legacy", L"H.263|Sorenson Spark / Video 3|RealVideo 3 / 4|Cinepak|Indeo 5|VP6"}},
         {{0xE8EE, L"Short clips loop", L"Change Loop short videos in Settings > Video & audio if a short clip starts over."},
          {0xE945, L"Opening several clips", L"Settings > Performance controls how long Pluto keeps the video engine ready."},
          {0xED1E, L"Tracks and subtitles", L"Embedded audio tracks and subtitles (SRT, ASS/SSA, PGS, VobSub, mov_text) can be "
                                            L"switched from the control bar or the right-click menu."}}},
        {L"Audio", 0xE8D6, L"MP3, WAV, FLAC, AAC, ALAC, Opus, AIFF, WMA and more",
         L"Select a passage, check levels or split into chapters.",
         {{L"Everyday", L"mp3 m4a aac wav wave flac ogg oga opus wma weba"},
          {L"Lossless & hi-res", L"alac aif aiff aifc caf ape wv tta dsf dff w64 rf64"},
          {L"Tracker music", L"mod xm it s3m stm mtm 669"},
          {L"Surround & film", L"ac3 eac3 dts thd mlp mka"},
          {L"Audiobooks & ringtones", L"m4b m4r"},
          {L"Other", L"mp2 mpa amr mpc spx au snd ra"}},
         {{L"Codecs", L"AAC (LC / HE)|MP3|Opus|Vorbis|FLAC|ALAC|PCM 16 / 24 / 32-bit & float|WMA / WMA Pro / WMA Lossless|"
                      L"AC-3|E-AC-3|DTS / DTS-HD|Dolby TrueHD|MLP|Monkey's Audio|WavPack|TTA|DSD (DSF / DFF)|AMR|Musepack|Speex|MP2|RealAudio"}},
         {{0xE767, L"Volume", L"Turn the wheel over the player to adjust volume. Choose how Pluto remembers volume in Settings > Video & audio."}}},
        {L"Images", 0xE8B9, L"JPEG, PNG, HEIC, AVIF, WebP, RAW, PSD, EXR, DPX, SVG and more",
         L"Crop, mark up and share a picture. Inspect EXR passes, FITS and HDR pictures.",
         {{L"Everyday", L"jpg jpeg jpe jfif jfi jif pjp pjpeg insp png apng gif bmp dib webp tif tiff ico cur ani icns"},
          {L"Modern", L"heic heif hif avif jxl jxr wdp hdp qoi"},
          {L"Vector", L"svg svgz emf wmf"},
          {L"CAD drawings", L"dxf"},
          {L"Pro / VFX", L"exr dpx cin hdr pic tga icb vda vst psd psb dds sgi rgb rgba bw pfm phm"},
          {L"Camera RAW", L"cr2 cr3 crw nef nrw arw srf sr2 dng orf rw2 raf pef srw x3f 3fr erf kdc mos mef mrw raw rwl iiq ori dcr"},
          {L"Pixel art", L"aseprite ase"},
          {L"Vector animation (Lottie)", L"lottie tgs"},
          {L"JPEG 2000", L"jp2 j2k j2c jpc jpx jpf jph"},
          {L"Classic & scientific", L"pcx ras sun im1 im8 im24 im32 xwd pbm pgm ppm pnm pam pcd wbmp xbm xpm fits fit fts iff lbm ilbm"}},
         {},
         {{0xE8A3, L"Zoom", L"Turn the wheel to zoom at the pointer. Drag to pan. Double-click to switch between fit and actual size."},
          {0xE706, L"FITS, HDR and EXR", L"These hold more range than a screen can show. The button at the top left changes the stretch or the exposure, the plane (N) or the pass. "
                                        L"For FITS, HDR and PFM the number under the pointer is the one in the file. Only the view changes, never the file."},
          {0xECC6, L"CAD drawings (DXF)", L"The button at the top left switches layers, opens the layouts (N), turns a drawing with height and gives a dark or light background. "
                                          L"The place under the pointer is shown in the units of the drawing. Solids and linked files aren't drawn."},
          {0xE768, L"Animations and sprites", L"Press K to pause a GIF, APNG, WebP, cursor, Lottie animation or Aseprite sprite, then , and . to go one frame back or on. Right-click a sprite to play one of its tags. "
                                                   L"A .json file that holds a Lottie animation plays too; right-click it for its text."},
          {0xE946, L"HEIC, AVIF, JPEG XL and RAW", L"Windows codecs can add support for these formats. Some files need a matching codec. "
                                           L"Pluto uses embedded camera previews where available and can fall back to FFmpeg for supported formats."}}},
        {L"3D models", 0xF158, L"Blender, glTF, GLB, FBX, OBJ, STL, PLY, 3MF, COLLADA, 3DS",
         L"Check scale, find textures or export a pose.",
         {{L"Blender", L"blend blend1 blend2"}, {L"glTF", L"gltf glb"}, {L"Autodesk FBX", L"fbx"}, {L"Wavefront OBJ", L"obj"}, {L"3D printing & scans", L"stl 3mf ply"}, {L"Point clouds", L"xyz pts pcd"}, {L"Exchange formats", L"dae 3ds off"}, {L"3D prints & milling (G-code)", L"gcode gco bgcode nc ngc cnc tap"}},
         {},
         {{0xE7C9, L"Mouse", L"Left-drag orbits, right- or middle-drag (or Shift+drag) pans, the wheel zooms, double-click fits the model."},
          {0xED5E, L"Measure and find parts", L"Measure (M) gives the length between two points you click and the size of the whole model. Right-click a part to show only that one or to hide it, "
                                              L"or step through them with N. The file isn't changed. A size without a unit means the file doesn't name one."},
          {0xE768, L"Animations", L"FBX and glTF / GLB files with baked animations play in the preview: a timeline and a clip picker "
                                  L"appear in the bar. The keys are listed under Animation above."},
          {0xF158, L"Point clouds", msg::Get(msg::Id::GuidePoint)},
          {0xE81E, L"G-code", L"Shows the moves of a 3D print or a milling program. Drag the slider under it, or press , and . to go through the layers. X shows one layer on its own, "
                              L"W the moves in between. The info panel names whatever a file asks for that isn't followed. Right-click for the text. Nothing is sent to a machine."},
          {0xE790, L"Textures", L"Use the link button to locate missing textures. Choose their folder, select files or drop them on the model. Pluto remembers the folder for nearby models."},
          {0xE8B9, L"Blender files", L"Scenes are shown without Blender: node materials with their packed textures, modifiers such as Mirror, Array and "
                                     L"Subdivision, instances and object animation. Load full scene needs a local copy of Blender."},
          {0xE946, L"Not supported", L"USD / USDZ and C4D show the info card: proprietary, or too heavy for an instant preview. COLLADA and 3DS files stand still, as they are at the start of their animation. 3ds Max scenes show their saved picture (Design files)."}}},
        {L"Projects", 0xE8F1, L"Premiere Pro, After Effects, templates, Unreal Engine, PureRef and Houdini",
         L"",
         {{L"Premiere Pro", L"prproj"}, {L"After Effects", L"aep aepx"}, {L"Templates", L"mogrt"},
          {L"Unreal Engine", L"uasset umap"}, {L"PureRef", L"pur"}, {L"Houdini", L"hip hiplc hipnc"}},
         {},
         {{0xE7BA, L"Missing media", L"Media paths that don't exist on this PC are marked missing, which helps after moving a project "
                                      L"to another drive or machine."},
          {0xE946, L"Info panel", L"The info panel lists the project's details next to the preview; every value can be copied "
                                  L"(see Browse and inspect)."}}},
        {L"Design files", 0xE771, L"Affinity, InDesign, Krita, Sketch, Figma, CorelDRAW, AutoCAD, SolidWorks and more",
         L"",
         {{L"Embedded EPS previews", L"eps epsf epsi"}, {L"Painting & layout", L"kra ora xcf procreate clip pdn cdr afdesign afphoto afpub af indd idml"}, {L"Interface design", L"sketch xd fig"}, {L"CAD & 3D", L"dwg skp max fcstd sldprt sldasm slddrw"},
          {L"Documents & maps", L"pages numbers key xmind"}, {L"Diagrams", L"drawio dio"}, {L"Routes", L"gpx kml"}, {L"Palettes & LUTs", L"aco ase cube"}},
         {},
         {{0xE946, L"The saved picture", L"These programs store a picture of the work inside the file. Pluto shows that one, at the size it was saved, and says so in the title bar. "
                                         L"A file saved without a picture shows its details."},
          {0xE81E, L"Layers", L"GIMP, Krita and OpenRaster files list their layers in the info panel. Right-click > Show layer shows one of them alone, without its masks and effects."},
          {0xE8A5, L"Draw.io", msg::Get(msg::Id::GuideDiagram)},
          {0xE707, L"Offline routes", msg::Get(msg::Id::GuideRoute)},
          {0xE790, L"Palettes", L"Photoshop swatches and Adobe Swatch Exchange files show every colour with its name. Click one, then press Ctrl+C to copy its HEX code."},
          {0xE7B3, L"LUTs", L"A CUBE file is tried on a test chart: before on the left, after on the right. Drag the divider."}}},
        {L"PDF", 0xE7C3, L"PDF documents and Illustrator files",
         L"Arrange pages, fill a form and verify a copy.",
         {{L"Documents", L"pdf"}, {L"Adobe Illustrator", L"ai"}}, {},
         {{0xE8A3, L"Zoom and pages", L"Use the zoom controls to read fine print. Scroll to move between pages."},
          {0xE72E, L"Protected files", L"Password-protected PDFs show the file's info card instead."},
          {0xE8A5, L"Illustrator", L"Illustrator files open when they were saved with Create PDF Compatible File, which is its default. Others show the small picture saved in them."}}},
        {L"Books", 0xE82D, L"E-books and comic books",
         L"Read chapter by chapter or page by page.",
         {{L"E-books", L"epub fb2 fbz mobi azw azw3 prc"}, {L"Comic books", L"cbz cbr cb7 cbt"}}, {},
         {{0xE8FD, L"Chapters", L"Move the mouse to show the bar. Click the chapter's name for the whole list, or use the arrows beside it. Backspace returns after a link to a note."},
          {0xE736, L"Comic books", L"Turn pages with the wheel or Page Down. Fit a page to the window or its width, show two side by side, or right-click to read from right to left and to see the files inside."},
          {0xE8A4, L"Remember page", L"Off by default. Choose Remember page in the More menu to reopen books and PDFs where you left them. Only numbers are kept, on this PC. Clear it there to delete them."},
          {0xE72E, L"Protected books", L"Books locked by a shop's own reader (DRM) and Kindle's newest format, KFX, show their details instead."}}},
        {L"Text & code", 0xE943, L"TXT, LOG, JSON, XML, C++, C#, Python, JavaScript and other source files",
         L"Review replacements, check JSON or time subtitles.",
         {{L"Plain text & logs", L"txt text log out err nfo diz readme license"},
          {L"C, C++ & C#", L"c h cpp cc cxx c++ hpp hh hxx h++ inl ipp cu cuh ino cs csx"},
          {L"Web", L"html htm xhtml css scss sass less js mjs cjs ts mts cts tsx jsx vue svelte astro php jsp aspx cshtml razor hbs twig erb webmanifest"},
          {L"Scripting & shell", L"py pyw pyi pyx rb rake gemspec pl pm lua luau r rmd sh bash zsh fish ksh ps1 psm1 psd1 psm ps1xml bat cmd vbs vb bas vba frm awk sed tcl"},
          {L"Java, .NET & mobile", L"java kt kts scala sc sbt groovy gvy gradle swift dart m mm fs fsx fsi"},
          {L"Systems & functional", L"go rs zig zon nim nims v sv svh vhd vhdl asm s hs lhs elm ml mli clj cljs cljc edn ex exs erl hrl el lisp scm rkt"},
          {L"Shaders", L"hlsl hlsli fx fxh glsl vert frag comp geom wgsl shader cg"},
          {L"Data & config", L"json jsonc json5 jsonl ndjson geojson xml xaml xsd xsl xslt yaml yml toml ini cfg conf config cnf env properties plist reg inf manifest lock resx"},
          {L"Notebooks", L"ipynb"},
          {L"Calendars", L"ics vcs ical ifb"},
          {L"Query & schema", L"sql psql pgsql graphql gql proto"},
          {L"Build & project", L"cmake mk mak makefile dockerfile csproj vcxproj vbproj fsproj sln props targets filters nuspec natvis user ruleset code-workspace storyboard xib wxs fcpxml service desktop"},
          {L"Dotfiles", L"gitignore gitattributes gitmodules gitconfig editorconfig dockerignore npmignore npmrc prettierrc eslintrc babelrc clang-format clang-tidy bashrc zshrc profile bash_profile"},
          {L"Docs & patches", L"tex sty cls ltx bib rst adoc asciidoc diff patch rej"},
          {L"Subtitles", L"srt vtt ass ssa"},
          {L"Databases", L"sqlite sqlite3 sqlitedb db db3 s3db sl3"}},
         {},
         {{0xE721, L"Find", L"Open Find, enter a phrase and use the arrows to step through matches."},
          {0xE8A4, L"Long and growing logs", L"A long log opens at its end, and new lines appear as they are written. Scroll up and the view stays put; press End to follow again. For other parts of a long file, right-click and choose Part of the file."},
          {0xE8A9, L"JSON as a tree", L"Right-click JSON text and choose Show as tree. Select a value to see its path and copy it. Copy JSON path also works in the text."},
          {0xE787, L"Invitations and calendars", L"See when an event is, in its own time zone and in yours, where, and who is invited. Nothing is added or answered."},
          {0xE82D, L"Notebooks", L"Jupyter notebooks show their notes, code and saved results. Click below a long result to see all of it. Nothing runs."},
          {0xE8A5, L"Files without an extension", L"Makefile, Dockerfile, LICENSE, README, CHANGELOG, Gemfile, .gitignore, .env and similar "
                                                 L"names open as text too. Unknown files that look like text are detected automatically."},
          {0xE80A, L"SQLite databases", L"Click a table's name at the bottom. A long table is shown 20,000 rows at a time: use the arrows at the top, or right-click for the last rows. The database is only read, never changed."}},
         L"md markdown mdown mkd mkdn mdx csv tsv tab"},
        {L"Markdown & CSV", 0xE80A, L"Markdown documents and CSV / TSV tables",
         L"Read formatted notes or clean up table rows.",
         {{L"Markdown", L"md markdown mdown mkd mkdn mdx"}, {L"Tables", L"csv tsv tab"}}, {},
         {{0xE8C8, L"Copy", L"Select text or drag across cells, then use Copy."}}},
        {L"Archives", 0xE7B8, L"ZIP, 7z, RAR, TAR, GZ, ISO, CAB, APK and more",
         L"Find a file, extract selected items or review changes.",
         {{L"ZIP family", L"zip jar apk aab xpi nupkg whl ear egg pyz snupkg war ipa xapk crx vsix appx msix appxbundle msixbundle"},
          {L"Linux packages", L"deb rpm"},
          {L"Other archives", L"7z rar tar gz tgz bz2 tbz2 tbz xz txz zst tzst lz4"},
          {L"Disc & installer images", L"iso img cab"}, {L"Torrent file lists (offline)", L"torrent"}},
         {}, {{0xE8B7, L"Browse inside", msg::Get(msg::Id::GuideArchive)},
             {0xE7B8, L"App packages", L"The line under the name shows the app, its version and its processor. Open the details for its publisher and what it asks for. Nothing is installed, and the publisher's name isn't checked."}}},
        {L"Fonts", 0xE8D2, L"TTF, OTF, TTC, WOFF, WOFF2",
         L"Check character coverage and edit font names.",
         {{L"Desktop fonts", L"ttf otf ttc otc"}, {L"Web fonts", L"woff woff2"}}, {},
         {{0xE70F, L"Try your own text", L"Click the sample text to type your own."}}},
        {L"Folders & shortcuts", 0xE8B7, L"Folders, drives, .lnk and .url shortcuts",
         L"Rename a batch or fix a shortcut target.",
         {{L"Shortcuts", L"lnk url"}}, {},
         {{0xE8B7, L"Folders and drives", L"Drives show free space. A shortcut preview shows the saved target without launching it."}}},
        {L"Programs & certificates", 0xE7EF, L"What an EXE, DLL, MSI, Linux program or certificate is",
         L"",
         {{L"Windows programs", L"exe dll sys ocx cpl scr drv efi"}, {L"Installers", L"msi msp"}, {L"Linux programs", L"so ko elf appimage"},
          {L"Certificates and keys", L"cer crt der pem p7b p7c p7s crl csr pfx p12 ppk key"}},
         {},
         {{0xE7EF, L"Programs", L"See the version, processor, maker and an offline Windows signature check for local programs. This does not scan for malware."},
          {0xE72E, L"Certificates and keys", L"See whose a certificate is, who issued it and when it ends. A private key is never shown."}}},
        {L"Office", 0xE8A5, L"Read Word, Excel, PowerPoint, e-mail and Outlook messages, rich text and contacts without Office",
         L"Edit cells and formulas, correct passages or speaker notes.",
         {{L"Word & documents", L"docx docm dotx dotm doc dot rtf odt ott"},
          {L"Excel & spreadsheets", L"xlsx xlsm xltx xltm xlsb xls xlt ods ots"},
          {L"PowerPoint & presentations", L"pptx pptm ppsx ppsm potx potm ppt pps pot odp otp odg otg"},
          {L"Outlook & more", L"msg eml vcf vcard contact pub vsd vsdx"}},
         {}, {{0xE946, L"Without Office", L"Workbooks open as a real grid: click a cell for its value and formula, and pick the sheet at the bottom. Documents keep their headings, tables and pictures, and slides look as they were laid out. Ctrl+F searches all of it. "
                                                  L"Older DOC and PPT files open as well. To see any of them drawn by Office itself, enable installed Office preview handlers in File types."},
              {0xE723, L"Email attachments", L"Select an attachment name or choose Preview attachment from the menu in an EML or MSG message. "
                                               L"Read text up to 1 MiB, or view common images and PDFs up to 12 MiB. Backspace returns to the message. "
                                               L"Nested messages and programs stay listed only."}}},
        {L"Everything else", 0xE9CE, L"Any other file",
         L"",
         {}, {},
         {{0xE7B8, L"Preview handlers", L"Pluto can try a compatible preview handler installed on this PC."},
          {0xE8A5, L"Text detection", L"Up to 64 MB of an unknown file is checked; if it is text, it opens in the text view."},
          {0xE946, L"Info card", L"Look here for the name, type, size and dates. Use Open with for a format that needs a specialist app."}},
         L"", false},
    };
    return t;
}

std::vector<std::wstring> Split(const std::wstring& s, wchar_t sep) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (c == sep || (sep == L' ' && (c == L'\t' || c == L',' || c == L';'))) { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}
std::wstring Norm(std::wstring e) {
    e = ToLower(e);
    while (!e.empty() && e[0] == L'.') e.erase(0, 1);
    return e;
}

bool IsKnownCategory(const wchar_t* c) {
    if (!c) return false;
    for (auto& k : Table()) if (k.switchable && _wcsicmp(k.name, c) == 0) return true;
    return false;
}

// Live metadata for a category ("Everything else" = previewers without a known category).
void Live(const Category& cat, std::vector<std::wstring>& exts) {
    std::set<std::wstring> seen;
    for (auto& d : AllPreviewers()) {
        bool mine = cat.switchable ? (d.category && _wcsicmp(d.category, cat.name) == 0) : !IsKnownCategory(d.category);
        if (!mine) continue;
        if (d.exts)
            for (auto& e : Split(d.exts, L' ')) { std::wstring n = Norm(e); if (!n.empty() && seen.insert(n).second) exts.push_back(n); }
    }
}

// Groups to show: the curated grouping applied to the live list (+ "Other" for anything new);
// the curated lists alone while the registry has no metadata for this category.
std::vector<std::pair<std::wstring, std::vector<std::wstring>>> Groups(const Category& cat) {
    std::vector<std::wstring> live;
    Live(cat, live);
    std::set<std::wstring> exclude;
    for (auto& e : Split(cat.exclude, L' ')) exclude.insert(e);
    std::vector<std::pair<std::wstring, std::vector<std::wstring>>> out;
    if (live.empty() && AllPreviewers().empty()) {
        for (auto& g : cat.groups) out.push_back({g.name, Split(g.exts, L' ')});
        return out;
    }
    std::set<std::wstring> liveSet(live.begin(), live.end()), used;
    for (auto& g : cat.groups) {
        std::vector<std::wstring> v;
        for (auto& e : Split(g.exts, L' ')) if (liveSet.count(e) && used.insert(e).second) v.push_back(e);
        if (!v.empty()) out.push_back({g.name, v});
    }
    std::vector<std::wstring> rest;
    for (auto& e : live) if (!used.count(e) && !exclude.count(e)) rest.push_back(e);
    if (!rest.empty()) out.push_back({cat.groups.empty() ? L"Extensions" : L"Other", rest});
    return out;
}

const Category* FindCat(const std::wstring& name) {
    for (auto& c : Table()) if (_wcsicmp(c.name, name.c_str()) == 0) return &c;
    return nullptr;
}

// ---------------------------------------------------------------- pages
enum : int { P_Start = 0, P_Keys, P_Grid, P_Edit, P_Files, P_FirstCat };
int CatPage(size_t i) { return P_FirstCat + (int)i; }
int PerfPage() { return P_FirstCat + (int)Table().size(); }
int DepsPage() { return PerfPage() + 1; }
int TroublePage() { return PerfPage() + 2; }
int SetupPage() { return PerfPage() + 3; }

std::wstring TriggerKey() { return ToLower(CfgStr(L"trigger", L"space")) == L"ctrlspace" ? L"Ctrl+Space" : L"Space"; }
// A gesture remains useful even when the keyboard shortcut has been removed.
std::wstring WithKey(const wchar_t* action, const wchar_t* label) {
    std::wstring k = keys::First(action);
    return k.empty() ? std::wstring(label) : std::wstring(label) + L" (" + k + L")";
}

class GuideWin final : public AppWindow {
public:
    void OpenPage(int page) { Open(page); }

protected:
    const wchar_t* ClassName() const override { return L"PlutoGuide"; }
    const wchar_t* WindowTitle() const override { return L"Pluto Guide"; }
    SIZE DefaultSizeDip() const override { return SIZE{1060, 760}; }

    std::vector<NavItem> BuildNav() override {
        std::vector<NavItem> n = {{0xE7BE, L"Quick start"}, {0xE765, L"Keyboard shortcuts"}, {0xF0E2, L"Browse and inspect"},
                                  {0xE70F, L"Quick Edit"}, {0xE8E5, L"Supported files"}};
        for (auto& c : Table()) n.push_back({c.icon, c.name, true});
        n.push_back({0xEC4A, L"Speed and storage"});
        n.push_back({0xEA86, L"Dependencies & logs"});
        n.push_back({0xE90F, L"Troubleshooting"});
        n.push_back({0xE74E, L"Setup and backups"});
        n.push_back({0xE946, L"About"});
        return n;
    }

    void BuildPage(int page, PageBuilder& b) override {
        if (page == P_Start) return StartPage(b);
        if (page == P_Keys) return KeysPage(b);
        if (page == P_Grid) return GridPage(b);
        if (page == P_Edit) return EditPage(b);
        if (page == P_Files) return FilesPage(b);
        if (page >= P_FirstCat && page < PerfPage()) return CategoryPage(b, Table()[page - P_FirstCat]);
        if (page == PerfPage()) return PerfPageBuild(b);
        if (page == DepsPage()) return DepsPageBuild(b);
        if (page == TroublePage()) return TroublePageBuild(b);
        if (page == SetupPage()) return SetupPageBuild(b);
        return AboutPageBuild(b);
    }

    void OnDestroyed() override;

private:
    void Jump(PageBuilder& b, int target, wchar_t icon, const std::wstring& title, const std::wstring& hint) {
        b.Link(icon, title, hint, [this, target] { Select(target); });
    }
    void Setting(PageBuilder& b, int target, const wchar_t* name, const wchar_t* hint) {
        b.Link(0xE713, name, hint, [target] { detail::OpenSettingsPage(target); });
    }

    // ---- search: every page is built once without being shown, and its cards are the entries
    struct Entry { int page; std::wstring title, about, text, low; };
    std::wstring query_;
    std::vector<Entry> index_;

    void BuildIndex() {
        index_.clear();
        const std::wstring query = std::move(query_);
        query_.clear();   // or the first page would build its results again
        const auto nav = BuildNav();
        for (int page = 0; page < (int)nav.size(); ++page) {
            std::vector<std::unique_ptr<Block>> blocks;
            PageBuilder b(blocks);
            BuildPage(page, b);
            std::wstring section;
            for (auto& x : blocks) {
                if (x->kind == Block::Section) section = x->title;
                if (x->kind == Block::Keys) {
                    for (auto& [caps, what] : x->keys) {
                        std::wstring keys;
                        for (auto& c : caps) keys += c == L"or" ? L" or " : c;
                        index_.push_back({page, what, nav[page].text + (section.empty() ? L"" : L" \u00b7 " + section), keys, L""});
                    }
                    continue;
                }
                if (x->title.empty() || x->kind == Block::Title || x->kind == Block::Section || x->kind == Block::Search || x->ctl == Block::Link) continue;
                std::wstring text = x->text;
                for (auto& c : x->chips) text += (text.empty() ? L"" : L", ") + c;
                index_.push_back({page, x->title, nav[page].text + (section.empty() || section == x->title ? L"" : L" \u00b7 " + section), text, L""});
            }
        }
        for (auto& e : index_) e.low = ToLower(L" " + e.title + L" " + e.about + L" " + e.text);
        query_ = query;
    }

    // What people call things, next to the words of the Guide.
    static std::vector<std::wstring> Same(const std::wstring& word) {
        static const std::vector<std::vector<std::wstring>> t = {
            {L"ocr", L"text recognition", L"select text in image"}, {L"excel", L"spreadsheet", L"workbook"}, {L"worksheet", L"sheet"}, {L"photo", L"picture", L"image"}, {L"movie", L"video"},
            {L"convert", L"export", L"format"}, {L"restore", L"recover"}, {L"undo", L"recover"}, {L"rebind", L"rebinding", L"shortcuts", L"bindings"}, {L"hotkey", L"shortcut"}, {L"sequence", L"numbered frames"},
            {L"artwork", L"textures", L"media"}, {L"missing", L"find missing"}, {L"redact", L"cover box", L"covered parts", L"hide details"}, {L"dwg", L"cad"}, {L"cad", L"dxf"}, {L"slides", L"powerpoint"}, {L"music", L"audio", L"sound"},
            {L"noise", L"hiss"}, {L"cut", L"trim", L"split"}, {L"dark", L"appearance", L"theme"}, {L"install", L"setup"}, {L"password", L"protected"}, {L"slow", L"speed"}, {L"narrator", L"without a mouse"}};
        std::vector<std::wstring> v{word};
        for (auto& row : t) if (row[0] == word || (row[0].size() > 4 && word.rfind(row[0], 0) == 0)) v.insert(v.end(), row.begin() + 1, row.end());
        return v;
    }

    void Results(PageBuilder& b) {
        if (index_.empty()) BuildIndex();
        static const std::set<std::wstring> filler = {L"a", L"an", L"the", L"to", L"do", L"i", L"how", L"can", L"my", L"in", L"of", L"for", L"with", L"is", L"file", L"files"};
        std::vector<std::wstring> words;
        for (auto& w : Split(ToLower(query_), L' ')) if (!filler.count(w)) words.push_back(w[0] == L'.' && w.size() > 1 ? w.substr(1) : w);
        std::vector<std::pair<int, const Entry*>> hits;
        for (auto& e : index_) {
            const std::wstring title = ToLower(L" " + e.title);
            int score = 0;
            for (auto& w : words) {
                int best = 0, at = 0;
                for (auto& s : Same(w)) {   // the start of a word counts more than its middle, the word itself more than another name for it
                    auto starts = [&](const std::wstring& in) { return in.find(L" " + s) != std::wstring::npos || in.find(L"." + s) != std::wstring::npos; };
                    const int here = starts(title) ? 12 : title.find(s) != std::wstring::npos ? 8 : starts(e.low) ? 5 : s.size() > 3 && e.low.find(s) != std::wstring::npos ? 2 : 0;
                    best = std::max(best, here - (at++ && here ? 1 : 0));
                }
                if (!best) { score = 0; break; }
                score += best;
            }
            if (score) hits.push_back({score, &e});
        }
        std::stable_sort(hits.begin(), hits.end(), [](auto& x, auto& y) { return x.first > y.first; });
        if (hits.empty()) {
            b.Para(L"Nothing found. Try one word, such as crop, subtitles or a file type like .dxf.");
            return;
        }
        if (hits.size() > 14) hits.resize(14);
        b.Section(L"Results");
        const auto nav = BuildNav();
        for (auto& [score, e] : hits) {
            std::wstring text = e->text;
            if (text.size() > 130) { size_t cut = text.rfind(L' ', 130); text = text.substr(0, cut == std::wstring::npos ? 130 : cut) + L"\u2026"; }
            const int page = e->page;
            const std::wstring title = e->title;
            b.Link(nav[page].icon, title, e->about + (text.empty() ? L"" : L"\n" + text), [this, page, title] { Select(page); ShowBlock(title); });
        }
    }

    void StartPage(PageBuilder& b) {
        b.Title(L"Quick start");
        b.Search(L"Search the Guide", query_, [this](const std::wstring& t) {
            if (query_.empty()) index_.clear();   // shortcuts may have changed since
            query_ = t;
            PostRebuild();
        });
        if (query_.find_first_not_of(L' ') != std::wstring::npos) return Results(b);
        b.Para(L"Start with a picture in File Explorer. Select it once and leave the folder open.");
        b.Step(1, L"Select a file and press " + TriggerKey(), L"Click the file once. Move the pointer over the preview to see its controls.");
        b.Step(2, WithKey(L"next", L"Try the next file"), L"Click another file in Explorer to switch previews. To keep the current file open, turn off " +
               WithKey(L"view.follow_selection", L"Follow Explorer selection") + L" in the preview menu. "
               L"To compare several files, select them together before opening the preview. Save or export the open file again and its preview updates by itself.");
        b.Step(3, WithKey(L"quick_edit", L"Choose Edit"), L"Try a crop. Choose Save a copy and a new name to keep the original. "
               L"No Edit button? See Supported files for the tools available for that format.");
        b.Step(4, WithKey(L"close", L"Close the preview"), WithKey(L"media.play_pause", L"Play or pause") + L" controls a video. Use the close button to leave it.");
        b.Section(L"Try another task");
        Jump(b, P_Grid, 0xF0E2, L"Browse a folder or ZIP", L"Look inside, copy one file or compare pictures.");
        Jump(b, P_Edit, 0xE70F, L"Choose an editor", L"Trim a video, mark up a PDF or fix a spreadsheet.");
        Jump(b, P_Files, 0xE8E5, L"Find a file type", L"Expand the list of formats and see what each reader can do.");
        Jump(b, TroublePage(), 0xE74E, L"Recover unsaved work", L"Find a draft, check the source and save a separate copy.");
        Jump(b, TroublePage(), 0xE90F, L"Preview did not open", L"Check the preview key, file type and components.");
        b.Section(L"Find Pluto later");
        b.Para(L"Right-click the Pluto icon near the clock to pause previews, replay the welcome tour, read the Changelog or exit.");
        Setting(b, detail::kSetGeneral, L"General settings", L"Change the preview key, Explorer thumbnails and appearance.");
    }

    // Keycaps for the current bindings of an action: Ctrl + Shift + C  or  F3
    static std::vector<std::wstring> Caps(const std::vector<keys::Combo>& combos) {
        std::vector<std::wstring> v;
        for (size_t i = 0; i < combos.size(); ++i) {
            const keys::Combo& c = combos[i];
            if (i) v.push_back(L"or");
            auto part = [&](const std::wstring& t) { if (!v.empty() && v.back() != L"or") v.push_back(L"+"); v.push_back(t); };
            if (c.ctrl) part(L"Ctrl");
            if (c.alt) part(L"Alt");
            if (c.shift) part(L"Shift");
            std::wstring k = keys::KeyName(c.vk);
            // a key literally named like a separator ("+", "/") must still be drawn as a keycap
            if (k == L"+" || k == L"/" || k == L"or") k += L"\u200A";
            part(k);
        }
        return v;
    }

    void KeysPage(PageBuilder& b) {
        std::wstring key = TriggerKey();
        b.Title(L"Keyboard shortcuts");
        b.Para(L"Look under the tool you are using first. A shortcut can have a different job in an editor or player. Export a backup before changing your bindings.");
        b.Link(0xE765, L"Change shortcuts\u2026", L"Settings > Shortcuts", [] { detail::OpenSettingsPage(detail::kSetShortcuts); });
        b.Section(L"In File Explorer, dialogs and file managers");
        b.Keys({{{key}, L"Preview the selected file. Change the preview key in General."}});
        b.Para(L"For a quick glance, turn on Hold to preview in Settings > General. Hold " + key +
               L" for at least half a second, then release to close. A short tap works as usual.");
        for (auto& area : keys::Areas()) {
            std::vector<std::pair<std::vector<std::wstring>, std::wstring>> rows;
            for (auto& a : keys::Actions()) {
                if (area != a.area) continue;
                auto combos = keys::Get(a.id);
                std::wstring label = a.label;
                if (combos.empty()) label += L" (not set)";
                if (auto hint = keys::Context(a.id); *hint) label += std::wstring(L" — ") + hint;
                rows.push_back({Caps(combos), label});
            }
            if (rows.empty()) continue;
            b.Section(area);
            b.Keys(rows);
        }
        b.Section(L"Without a mouse");
        std::vector<std::wstring> parts = Caps(keys::Get(L"view.focus_controls"));
        if (parts.empty()) parts = {L"(not set)"};
        b.Keys({{parts, L"Go to the next part of the window: title bar, page controls, playback bar, details. In an editor: commands, tools, content, properties. With Shift, go back"},
                {{L"Tab"}, L"Next control in that part. Arrow keys also move, or change a slider"},
                {{L"Space", L"or", L"Enter"}, L"Press the control"},
                {{L"Esc"}, L"Back to the file"}});
        b.Section(L"Mouse");
        b.Keys({{{L"Click"}, L"Video: play / pause. Archives: expand a folder"},
                {{L"Double-click"}, L"Video: full screen. Images: fit / 100%. Folders and archives: look inside"},
                {{L"Wheel"}, L"Scroll, zoom a picture or change playback volume"},
                {{L"Right-click"}, L"Menu with everything you can do with the file"}});
    }

    void GridPage(PageBuilder& b) {
        b.Title(L"Browse and inspect");
        b.Section(L"See files side by side");
        b.Step(1, L"Make a grid", L"Select several files in Explorer and press " + TriggerKey() +
               L". Pick a thumbnail for a single preview. The other files stay in the grid.");
        b.Step(2, WithKey(L"view.grid", L"Return to the grid"), L"Use the arrow keys to move the highlight. Press Enter to preview the highlighted item.");
        b.TextCard(0xE946, L"Find an action", WithKey(L"quick.search", L"Find a quick action") +
                   L" searches the commands available for this selection. Try it on two pictures or a PDF.");
        b.Section(L"Find one file");
        b.TextCard(0xE8B7, L"Inside a folder", L"Select one row for a side preview. Move up or down to inspect the next item. "
                   L"Double-click or choose Full preview to look closer. Cloud placeholders and links can show details only.");
        b.TextCard(0xE7B8, L"Inside a ZIP", L"Expand a folder. Right-click a file row and choose Copy, then paste in Explorer. "
                   L"Or drag the row into a folder. Using Copy file on the outer preview copies the archive itself.");
        b.TextCard(0xE72B, WithKey(L"back", L"Go back"), L"Return from a nested preview to the folder or archive.");
        b.Section(L"Info");
        b.TextCard(0xE946, WithKey(L"info.toggle", L"Show file information"), L"Check frame rate, camera settings, page count or encoding. "
                   L"Scroll down for more details. Check for private paths or GPS data before sharing copied values.");
        b.Section(L"Give a preview more room");
        b.TextCard(0xE740, WithKey(L"fullscreen", L"Full screen"), L"The title bar stays available. Move the pointer to bring the playback controls back.");
        b.TextCard(0xE73F, WithKey(L"view.keep_size", L"Remember window size"),
                   L"Turn this on in the preview menu and drag a window edge. New previews use that size. Turn it off to fit each file again.");
        Setting(b, detail::kSetPreview, L"Preview window", L"Choose size, placement and whether previews stay on top.");
    }

    void EditPage(PageBuilder& b) {
        b.Title(L"Quick Edit");
        b.Step(1, WithKey(L"quick_edit", L"Open a preview and choose Edit"),
               L"Choose a tool if a toolbar is shown. Scroll the panel on the right for more options.");
        b.Step(2, WithKey(L"edit.rename", L"Click the filename"), L"Type a name for the output. Enter accepts it and Esc cancels. "
               L"Changing the name here leaves the file on disk alone until you save.");
        b.Step(3, L"Choose the result", L"Use Save a copy or Export copy for a separate file. Replace original changes the source. "
               L"Look in More for commands that do not fit. Apply changes in a folder renames the checked items in place.");
        b.Section(L"Save and export");
        b.TextCard(0xE74E, L"Save a project", L"In video or audio, open Project to save your draft. In a picture, open Export and choose Image project. Keep the source files alongside the project.");
        b.TextCard(0xE8B9, L"Make a file to share", L"Check the range and output format first. Export copy renders a playable file. Exporting leaves editable changes in the project, so save the draft before closing.");
        b.Section(L"Choose a task");
        // Resolve categories and extensions from this build, including editors that share a category.
        const auto& editors = AllEditors();
        for (size_t i = 0; i < Table().size(); ++i) {
            const Category& c = Table()[i];
            if (std::any_of(editors.begin(), editors.end(), [&](const auto& e) {
                    return e.category && !_wcsicmp(e.category, c.name);
                })) Jump(b, CatPage(i), c.icon, c.name, c.editTask);
        }
        b.Section(L"Before closing");
        b.TextCard(0xE74E, L"Check the result", L"Preview the saved copy. Check transparency in pictures, page order in PDFs and the beginning and end of time selections.");
        b.TextCard(0xE946, L"Limits", L"An editor can open fewer formats than the preview. If the original is protected, choose a new name. "
                   L"After a cancelled export check the list of completed files before retrying.");
        Jump(b, TroublePage(), 0xE90F, L"Recover an edit", L"Reopen a draft or check a failed save.");
        Jump(b, P_Keys, 0xE765, L"Editor shortcuts", L"Find the current bindings for Save, Undo and the active tool.");
    }

    void FilesPage(PageBuilder& b) {
        b.Title(L"Supported files");
        std::set<std::wstring> types;
        for (auto& c : Table()) for (auto& e : detail::CategoryExtensions(c.name)) types.insert(e);
        b.Para(Format(L"Pluto lists %zu distinct extensions on this PC. Choose a category for steps and file types. "
                      L"Some previews need a Windows codec or another app’s preview handler.", types.size()));
        b.Gap(4);
        for (size_t i = 0; i < Table().size(); ++i) {
            const Category& c = Table()[i];
            size_t n = detail::CategoryExtensions(c.name).size();
            std::wstring desc = c.summary;
            if (n) desc += Format(n == 1 ? L"  ·  %zu type" : L"  ·  %zu types", n);
            int page = CatPage(i);
            b.Link(c.icon, c.name, desc, [this, page] { Select(page); });
        }
    }

    void DocumentWorkflow(PageBuilder& b, const std::wstring& cat) {
        if (cat == L"Text & code") {
            b.Step(1, WithKey(L"doc.find", L"Find a passage"), L"Choose Edit to change the text. Use line and column to go to an error. "
                   L"Turn on line numbers or syntax colours as needed. Right-click for Cut, Copy, Paste and Select all.");
            b.Step(2, L"Review replacements", L"Open Replace. Check case and whole-word options. Review the proposed changes and clear any matches to keep.");
            b.Step(3, L"Keep the file readable", L"Open File to review Encoding and Line endings or trim trailing spaces. If characters cannot be represented, "
                   L"keep the original encoding or save a separate UTF-8 copy.");
            b.TextCard(0xE943, L"Check JSON", L"Choose Validate to find a syntax error. Format adds indentation and Compact removes extra spacing. "
                       L"Check repeated keys yourself before using the result.");
            b.TextCard(0xE714, L"Time SRT or WebVTT subtitles", L"Open Cue list, choose a line and check its start and end. "
                       L"Choose media and Loop cue to hear it. Review shifted timings and any conversion warnings before saving a different format.");
            b.TextCard(0xE916, L"Retime subtitles", L"In an SRT or VTT, open Cue list and check the current cue. Shift range starts with that cue. Review the start time, overlaps and last cue before Apply shift. Shift all timings and format conversion affect the whole file.");
            Jump(b, TroublePage(), 0xE74E, L"Protect unsaved text", L"Optional recovery for small local text files.");
        } else if (cat == L"Markdown & CSV") {
            b.TextCard(0xE8A5, L"Check Markdown while writing", L"Choose Edit, then Split to see formatting beside the source. "
                       L"Use Preview for more reading space and Write to return. Links stay inactive in Quick Edit. MDX opens as source.");
            b.Section(L"Clean a table");
            b.Step(1, L"Check columns", L"Before editing, choose Review import. Check the delimiter, quotes and first row. "
                   L"Keep identifiers as text to preserve leading zeros.");
            b.Step(2, L"Find rows", L"Use Find and filter to narrow the table. Keep the first row as a header when appropriate. "
                   L"Check the filter before pasting a block. Review overwritten cells, blanks and expansion.");
            b.Step(3, L"Check changes", L"Select columns and choose Clean rows. With a filter on, choose the rows shown or all rows. Inspect the examples before trimming values or removing duplicates. "
                   L"Clear the filter and check the whole table before saving a copy.");
            b.TextCard(0xE8B9, L"Export rows", L"Output controls the saved delimiter and quoting. Saving keeps all rows. For a subset, use Find and filter and choose Export visible rows.");
        } else if (cat == L"Office") {
            if (!CategoryOn(L"Office")) Setting(b, detail::kSetTypes, L"Office previews are off", L"Turn on Office in File types to preview these documents.");
            b.Section(L"Excel workbooks");
            b.TextCard(0xE80A, L"Edit in the grid", L"Choose Edit, click a cell and type. Start with = for a formula and click cells to use them in it. Results are worked out at once. "
                       L"A small corner marks a result Pluto can't work out: the last one stays, and Excel calculates it when it opens the file.");
            b.TextCard(0xE8C8, L"Copy, fill and arrange", L"Copy, cut and paste cells, also from other programs. Drag the small square at the corner of a selection to continue a series. "
                       L"Choose Format for colours, borders and number formats. Back to cells restores the whole grid. Use Insert for rows and columns.");
            b.TextCard(0xE8A5, L"What stays as it is", L"Charts, pivot tables, pictures and macros are kept in the file but edited only in Excel. "
                       L"A cell with several fonts gets a single one when its text changes.");
            b.Section(L"Word and PowerPoint");
            b.Step(1, L"Find the right passage", L"In Edit, choose Read and select a passage. Longer documents have a Passage box and may also have an Outline. "
                   L"Check headers, footers and speaker notes separately from the main text.");
            b.Step(2, L"Correct the text", L"Choose Correct passage for a single fix. For repeated text, review matches and select which to replace. "
                   L"Use the original app for layout.");
            b.Step(3, L"Check a separate copy", L"Open the result in the authoring app to verify positioning, fonts and page breaks. "
                   L"Protection or an unsupported document structure can prevent editing.");
        } else if (cat == L"Archives") {
            b.Step(1, L"Locate the member", L"Open a folder in the archive. Double-click a file to preview it. For a long list use Edit, then Browse and search.");
            b.Step(2, L"Take just what you need", L"Copy the selected row or drag it to a folder. With the keyboard, press F6 to reach the list and use the arrow keys. To unpack several items, check the selection, "
                   L"destination and name conflicts before extraction. Encrypted or unsupported members may need another app.");
            b.Step(3, L"Keep changes separate", L"Choose Edit in Archive tools to add, rename or remove entries. Review changes before saving. Browse lets you extract without rewriting the archive. "
                   L"For a read-only format, choose a supported output type. Check the new archive before removing the old one.");
        } else if (cat == L"Folders & shortcuts") {
            b.Step(1, L"Preview the names", L"Open a folder and choose Edit. Check the items to rename. Try Trip_### under Name pattern. Review changes counts all edits, even when you filter the list.");
            b.Step(2, L"Apply in place", L"Use Next conflict to find names to fix. Apply changes renames real files. After an interruption reopen the same folder "
                   L"and review the recovery information before attempting another rename.");
            b.TextCard(0xE8A7, L"Repair a shortcut", L"Inspect the target and arguments first. For a local target choose Check locally. Browse to the intended file, "
                       L"verify the working folder and save a copy. A target can be offline. Leave Icon file blank to use the default icon.");
            Jump(b, P_Grid, 0xF0E2, L"Folder side preview", L"Inspect a file without leaving the list.");
        } else if (cat == L"Books") {
            b.TextCard(0xE82D, L"What a book shows", L"Text, pictures, tables, notes and links in reading order, in one long page. Zoom changes the size of the letters. "
                       L"Nothing inside a book runs, and nothing is fetched from the internet; sound and video are left out.");
        } else if (cat == L"Programs & certificates") {
            b.Para(L"See what a program, installer or certificate says about itself before you open it: its name, version, maker and what it is for. "
                   L"Pluto reads the file without running or installing it.");
            b.TextCard(0xE72E, L"Windows signature", L"Windows checks local programs against embedded signatures and local catalogs offline. A name alone is unverified. This does not scan for malware or check online for revocation. "
                       L"Private keys are never shown.");
        } else if (cat == L"Fonts") {
            b.Step(1, L"Try a phrase", L"Open Edit on a supported font. Type sample text, try Languages or Symbols and check for missing characters. "
                   L"Coverage checks individual characters. Test shaping and spacing in your design app.");
            b.Step(2, L"Try a variable font", L"Choose a style or move the sliders for weight, width and the font's other axes. "
                   L"Compare with the default shows both. The setting is for the sample only: a saved font keeps all its axes.");
            b.Step(3, L"Keep the original", L"Use Show all font name fields to edit names and credits. Sample size and text affect only the preview. "
                   L"Collections and WOFF2 are for preview only.");
        } else if (cat == L"Design files") {
            b.Para(L"See what is in a drawing or project without opening its program. Pluto shows the picture the program saved in the file, so it can be small "
                   L"and shows the last save.");
            b.TextCard(0xE946, L"No picture?", L"Some programs only save one when an option is on. Look for a preview or thumbnail option in the program's save settings, "
                       L"then save the file again.");
        } else {
            b.Para(L"Pluto checks for a compatible preview handler or readable text. If neither is available, use the details card to identify the file.");
            Jump(b, TroublePage(), 0xE90F, L"Check a missing preview", L"Find out whether the type is enabled and the component is available.");
        }
    }

    void Workflow(PageBuilder& b, const std::wstring& cat) {
        if (cat == L"Video") {
            b.Step(1, L"Find the cut", L"Choose Edit. Drag the playhead to each end of the part you want. "
                   L"Use Set in and Set out on the timeline. Step a frame at a time to check the cut.");
            b.Step(2, WithKey(L"edit.split", L"Split at the playhead"), L"Select a segment to delete it. Drag its edge to adjust the cut. "
                   L"On the main track, Ctrl-click separate clips or Shift-click a range to edit them together.");
            b.Step(3, L"Build the sequence", L"Use Add media or drop files on the timeline. Add track puts a layer above the main picture or adds sound. "
                   L"Drag clips into place. Snap aligns edges. More tools (More in a small window) includes Track height and Preview quality.");
            b.TextCard(0xE916, L"Leave time for an end title", L"Use Project duration in Timeline to add seconds. Fit to content returns to the end of the material. "
                       L"Check the output time after adding text or a music tail.");
            b.TextCard(0xE790, L"Adjust a layer", L"Select the upper clip to crop, turn or flip it. Check the first and last frames. "
                       L"Use the clip controls to adjust colour or speed. Detached audio can be returned to its clip.");
            b.Section(L"Finish the movie");
            b.TextCard(0xE74E, L"Draft or export?", L"Open Project and save a draft to continue later. For a playable file choose Export copy, "
                       L"check the range, format and size, then choose a new filename. Watch the joins and listen to the end.");
            b.TextCard(0xE946, L"Read the output mode", L"Original quality copies the stream when possible. Cuts can land on nearby keyframes. "
                       L"Process audio keeps the video stream. Re-encode renders changes such as overlays and precise cuts. Check again after choosing a format.");
            b.Keys({{Caps(keys::Get(L"edit.add_clips")), L"Add clips"}, {Caps(keys::Get(L"edit.snap")), L"Toggle snapping"},
                    {Caps(keys::Get(L"menu")), L"Open timeline tools with the timeline active"}});
            b.TextCard(0xE945, L"Smooth scrubbing in large clips", L"When a 4K clip is slow to scrub, Pluto makes a small temporary copy to show while you edit. Exports always use the original, "
                       L"and the copy is deleted when you close the editor. Change this under Light copies for scrubbing in the timeline menu.");
            Setting(b, detail::kSetVideo, L"Video and audio settings", L"Set playback volume, looping and waveforms.");
        } else if (cat == L"Audio") {
            b.Step(1, L"Pick a passage", L"In Edit, Shift-drag on the waveform. Use Zoom to selection to see the edges. "
                   L"Use Set in and Set out for the trim. Fit returns to the whole recording.");
            b.Step(2, L"Adjust the sound", L"In Audio, open Mix to check the main track, fades and output channels. To hide a word, mark a range and use Bleep. "
                   L"Choose a tone or silence. Check the edges by ear.");
            b.Step(3, L"Take away steady noise", L"In Effects under Background noise choose Light, Medium or Strong for hiss, fans and hum. Pluto measures the quietest moment. "
                   L"To choose it yourself, mark a range where only the noise is heard. Cut low rumble removes sound below 80 Hz.");
            b.Step(4, L"Listen before exporting", L"Use Listen here and switch between Original and Edited. With extra tracks choose Listen to mix. "
                   L"Loop sample repeats up to five seconds. For longer sections or unavailable effects, export a test copy.");
            b.TextCard(0xE720, L"Record a voice-over", L"Place the playhead, open Record and check the input. Start the take, wait for the count-in and watch the level. Stop keeps the take. Discard removes it.");
            b.TextCard(0xE8B9, L"Export the mix", L"Check the contributing tracks and channels in Export. Choose Whole timeline for everything or Save range for one passage.");
            b.TextCard(0xE8D6, L"Save separate chapters", L"Add markers where chapters begin. Open Chapters, check names and output order, "
                       L"then choose an empty folder. For one excerpt, review the selected range before saving.");
            b.Keys({{Caps(keys::Get(L"media.mute")), L"Mute playback"}, {Caps(keys::Get(L"media.waveform")), L"Show or hide the preview waveform"}});
            Setting(b, detail::kSetVideo, L"Video and audio settings", L"Choose how playback starts.");
        } else if (cat == L"Images") {
            b.Step(1, WithKey(L"image.background", L"Check transparency"), L"Use the checkerboard button to put a light, dark or custom colour behind transparent pixels. "
                   L"It lasts until you close the preview. Opaque images have no background button.");
            b.Step(2, WithKey(L"image.text", L"Select text in image"), WithKey(L"image.copy", L"Copy") +
                   L" takes the selected words. Outlined words are detections. Drag to select them in the accent colour. Check names and numbers for recognition errors.");
            b.Section(L"Share a picture");
            b.TextCard(0xE7A7, L"Frame and correct", L"Choose Edit. Crop for an exact size or line up four corners to straighten a document. "
                       L"Check the histogram in Adjust. For extra room around the picture use canvas sizing.");
            b.TextCard(0xE70F, L"Explain a screenshot", L"Add arrows, callouts or numbered steps in Mark up. Paste artwork, then use Select to move objects. "
                       L"Renumber the remaining steps after deleting one.");
            b.TextCard(0xE72E, L"Remove private details", L"Choose Hide details, then Find text. Zoom to each line and use Cover line. "
                       L"Draw opaque boxes over anything missed. Save a flattened copy and reopen it to inspect the result. Keep editable projects private.");
            b.TextCard(0xE74E, L"Keep a project", L"Open Export and choose Image project. Save the project separately. "
                       L"To resume, reopen the unchanged source picture and choose Image project, then Open project.");
            b.TextCard(0xE8B9, L"Deliver copies", L"Under Export use Share-ready copy to add more files and review size, transparency and names. "
                       L"Choose a separate output folder. Use Create ordered PDF if you need pages in one document.");
            b.Keys({{Caps(keys::Get(L"edit.image_original")), L"Hold to compare with the original in Quick Edit"},
                    {Caps(keys::Get(L"edit.image_zoom_selection")), L"Zoom to the selection"},
                    {Caps(keys::Get(L"edit.image_inspector")), L"Show or hide Properties"}});
            b.Section(L"Frames and render passes");
            b.TextCard(0xE768, L"Play numbered frames", L"Preview one frame and check the count and gaps in the title bar. Choose Play to see the sequence. "
                       L"For animated images choose Edit animation or Edit sequence. Check timing and transparency on export.");
            b.TextCard(0xE8B9, L"Inspect an EXR", L"Choose Layers, pick a pass, then try Channels or Exposure. Copy image captures the displayed view. "
                       L"On a numbered sequence, use Layers during playback to change passes without losing your place. "
                       L"Deep data and some compression modes cannot show individual passes.");
            b.TextCard(0xE790, L"Pick a Cryptomatte ID", L"Open a Cryptomatte group in Layers. Click a colour for its coverage mask and name or ID. "
                       L"Ctrl-drag to pan. Choose Show all IDs to return. Incomplete or lower precision channels may be unavailable.");
        } else if (cat == L"Projects") {
            b.TextCard(0xE714, L"Check an edit or composition", L"Inspect saved sequences, compositions and media paths. "
                       L"Review missing references before opening the project in its authoring app.");
            b.TextCard(0xE8B9, L"PureRef", L"Start with the saved board or choose Browse images and open a reference. Use Back to images to continue. "
                       L"Some boards contain only embedded references or links without pictures.");
            b.TextCard(0xF158, L"Houdini", L"Check saved node information, timing and version where available. A thumbnail can use saved artwork or a summary. "
                       L"Pluto never cooks a scene or runs its scripts. Use Houdini for a live viewport.");
            b.TextCard(0xE946, L"Unreal Engine", L"Look for saved asset details and artwork. Some package versions, cooked assets or missing thumbnails can limit the result.");
        } else if (cat == L"3D models") {
            b.Step(1, WithKey(L"model.find_links", L"Find missing textures"), L"Keep the model, materials and images together. Orbit and inspect the result before exporting.");
            b.Step(2, L"Set the real size", L"In Edit, choose File units if the model has none. Change one dimension to resize proportionally, or pick a factor and choose Apply scale. Each application scales the current size.");
            b.Step(3, L"Review export", L"The review lists what this model loses in the chosen format. GLB keeps the most. Move companion files together. "
                   L"Use a snapshot for a single view or export a range for motion.");
            Setting(b, detail::kSetPerf, L"3D preview quality", L"Balance edge smoothing and movement for the next model.");
        } else if (cat == L"PDF") {
            b.Step(1, L"Assemble pages", L"In Edit choose Pages and open Page overview. Select and reorder pages, rotate them or insert pages. "
                   L"Choose Export and then Create ordered PDF to combine saved pictures and documents.");
            b.Step(2, L"Fill and mark up", L"Choose Fill for a check mark, date or handwriting. In Mark up add text, ink or highlights. A handwritten mark is visual only. "
                   L"Rebuilding a PDF can invalidate digital signatures and remove accessibility information.");
            b.Step(3, L"Verify the copy", L"In Export choose Review copy. Inspect generated pages, then save under a new name. "
                   L"Check page order and output names before splitting or exporting pictures.");
            b.TextCard(0xE721, L"Find text on a scan", L"Try Find first. If the page contains only a picture, use text recognition and check the words before copying. "
                       L"Covering text with a shape can leave it searchable underneath.");
            b.TextCard(0xE72E, L"Remove what you covered", L"Draw Cover box over it, then choose Save with covered parts removed. "
                       L"Every page of the new file becomes a picture, so its text can no longer be searched or copied. "
                       L"Pluto checks the new file before saving it. Look through it yourself before sharing.");
            b.TextCard(0xE9D5, L"Save an answered form", L"Answers become part of the page in the copy, so every reader shows them. "
                       L"The copy can't be filled in again. Keep the original.");
            b.TextCard(0xE74E, L"Reduce a scan", L"For an unchanged image-only PDF choose Smaller scan copy in Export. Compare fine print before saving. "
                       L"Keep your original for printing.");
        } else {
            DocumentWorkflow(b, cat);
        }
    }

    void CategoryPage(PageBuilder& b, const Category& c) {
        Block& t = b.Title(c.name, L"Supported files");
        t.value = P_Files;   // breadcrumb target
        Workflow(b, c.name);
        std::set<std::wstring> editable;
        for (const auto& e : AllEditors()) {
            if (!e.category || _wcsicmp(e.category, c.name) || !e.exts) continue;
            for (const auto& ext : Split(e.exts, L' ')) editable.insert(L"." + Norm(ext));
        }
        if (!editable.empty()) {
            b.Section(L"Quick Edit file types");
            b.Chips(L"Open for editing", {editable.begin(), editable.end()}, true);
        }
        auto groups = Groups(c);
        size_t n = 0;
        for (auto& g : groups) n += g.second.size();
        if (n) {
            std::wstring name = c.name;
            b.Section(Format(L"Preview file types (%zu)", n));
            for (auto& [gname, exts] : groups) {
                std::vector<std::wstring> chips;
                for (auto& e : exts) chips.push_back(L"." + e);
                b.Chips(gname, chips, true, Format(exts.size() == 1 ? L"%zu type" : L"%zu types", exts.size()));
            }
            Block& btns = b.Buttons({{L"Copy list", nullptr}});
            Block* pb = &btns;
            btns.clicks[0] = [this, name, pb] {
                const Category* cat = FindCat(name);
                if (!cat) return;
                std::wstring s = std::wstring(cat->name) + L" files supported by Pluto " GLIMPSE_VERSION_WSTR L"\r\n";
                for (auto& [g, ex] : Groups(*cat)) {
                    s += g + L":";
                    for (auto& e : ex) s += L" ." + e;
                    s += L"\r\n";
                }
                CopyToClipboard(s);
                SetButtonLabel(pb, 0, L"Copied", 1600);
            };
        }
        if (!c.codecs.empty()) {
            b.Section(c.name == std::wstring(L"Audio") ? L"Audio codecs" : L"Video codecs");
            for (auto& cg : c.codecs) b.Chips(cg.name, Split(cg.items, L'|'), false);
        }
        if (c.name == std::wstring(L"3D models")) {
            // Live bindings: the user may have changed them in Settings > Shortcuts.
            b.Section(L"Measure and parts");
            b.Keys({{Caps(keys::Get(L"model.measure")), L"Measure: click two points. Enter takes the middle of the view, Backspace the last point back"},
                    {Caps(keys::Get(L"model.next_part")), L"Next part on its own"},
                    {Caps(keys::Get(L"model.prev_part")), L"Previous part on its own"},
                    {Caps(keys::Get(L"model.all_parts")), L"Show all parts"}});
            b.Section(L"Animation");
            b.Para(L"Models with baked animations (FBX, glTF / GLB, including skinned characters and morph targets) can play right in "
                   L"the preview. Pick the clip in the bar when a file has several. The bones button draws the skeleton on top of the "
                   L"mesh and follows the animation; it only appears when the file has one.");
            b.Keys({{Caps(keys::Get(L"model.anim_play")), L"Play / pause the animation"},
                    {Caps(keys::Get(L"model.anim_prev_frame")), L"Previous frame (pauses)"},
                    {Caps(keys::Get(L"model.anim_next_frame")), L"Next frame (pauses)"},
                    {Caps(keys::Get(L"model.bones")), L"Show or hide the bones"}});
            b.TextCard(0xE70F, L"In Quick Edit", L"Choose a frame range (say 60 to 200 of 300), loop it, and export it as MP4, GIF or a PNG "
                       L"sequence, or as GLB with just that part of the animation. A single frame's pose can be saved as a static mesh.");
        }
        if (!c.tips.empty()) {
            b.Section(L"Good to know");
            for (auto& tip : c.tips) b.TextCard(tip.icon, tip.title, tip.body);
        }
        if (c.switchable) {
            b.Section(L"Related settings");
            b.Link(0xE713, L"Turn " + std::wstring(c.name) + L" previews on or off", L"Settings > File types", [] {
                detail::OpenSettingsPage(detail::kSetTypes);
            });
        }
    }

    void PerfPageBuild(PageBuilder& b) {
        b.Title(L"Speed and storage");
        b.Section(L"While another app is rendering");
        b.TextCard(0xEC4A, L"Keep previews responsive", L"Start with automatic readiness. Pluto can free resources when memory is tight. "
                   L"Keeping the engine ready may speed up the next clip at the cost of idle memory.");
        b.TextCard(0xF158, L"3D preview quality", L"Automatic adjusts edge smoothing to the load. Try Faster movement for a heavy model or Smoother edges "
                   L"for a still inspection. Reopen the model to see the change.");
        b.TextCard(0xE7F4, L"Check this PC", L"Expand About this PC for graphics, memory and display information. If video or windows draw incorrectly, try CPU rendering. "
                   L"For video problems, check Hardware decoding in Performance and reopen the file.");
        Setting(b, detail::kSetPerf, L"Performance", L"Choose readiness, rendering and model quality.");
        b.Section(L"Free disk space");
        b.Step(1, L"Check the meter", L"Open Storage and choose Refresh. One cache limit covers reusable files such as 3D scenes, materials and video shaders. "
               L"The usual starting limit is 2 GB. A larger existing allowance can carry over.");
        b.Step(2, L"Choose what to clear", L"At 95% you may see a notice. Increase Cache limit, clear one activity or leave it alone. "
               L"At the limit Pluto removes older eligible files in batches. In-use files can delay cleanup.");
        b.Step(3, L"Check working files and recovery", L"Clear all cache leaves working files, recordings and recovery data alone. "
               L"The next preview may take longer as files are rebuilt. Manage old logs and crash reports separately.");
        Setting(b, detail::kSetStorage, L"Storage", L"See cache use, working files and recovery copies.");
        Setting(b, detail::kSetLogs, L"Logs & diagnostics", L"Review logs and crash reports before removing them.");
    }

    void DepsPageBuild(PageBuilder& b) {
        b.Title(L"Dependencies & logs");
        b.Section(L"Something is missing");
        b.Step(1, L"Check the feature", L"Open Dependencies to see local components. Video playback uses libmpv, PDFs use PDFium and conversion uses FFmpeg. "
               L"Windows supplies its own archive tool. A presence check alone cannot detect every damaged file.");
        b.Step(2, L"Verify files", L"Where available, compare the installed files with the record from Setup. Save your work before a repair.");
        b.Step(3, L"Reinstall components", L"Choose the PlutoSetup of this version and select Repair. If you don\u2019t have it any more, download it from Pluto\u2019s releases on GitHub. Keep settings and shortcuts enabled. "
               L"If the repair record is missing, open the original Setup directly. Reopen the same file to check the result.");
        Setting(b, detail::kSetDeps, L"Dependencies", L"Check or restore the components supplied with Pluto.");
        b.Section(L"Share a diagnostic report");
        b.TextCard(0xE9F9, L"Reproduce once", L"In Logs & diagnostics, use Normal for everyday logging. If more detail is needed, switch to Debug, repeat the problem and switch back.");
        b.TextCard(0xE8C8, L"Review before copying", L"Choose the affected feature and Review report. The default omits private paths and raw log messages. "
                   L"Check the text before copying it. You decide where to send it.");
        b.TextCard(0xE90F, L"Crash reports", L"Note the time, process, error and what you were doing. Original reports and memory dumps may contain private data. "
                   L"Keep them local unless you decide to share them separately.");
        Setting(b, detail::kSetLogs, L"Logs & diagnostics", L"Review activity or a recent crash.");
    }

    void TroublePageBuild(PageBuilder& b) {
        b.Title(L"Troubleshooting");
        b.Section(L"Preview did not open");
        b.Step(1, L"Check the tray", L"Look for Pluto near the clock and resume if paused. Click a file once, leave any rename box and press " + TriggerKey() + L".");
        b.Step(2, L"Try a local picture", L"If that works, check the other file’s category in File types. Download an online-only file first. "
               L"Some password-protected or damaged files show only details, with the reason. If a file on another computer does not open, copy it to this PC first.");
        b.Step(3, WithKey(L"view.center", L"Bring the window back"), L"Restore a minimised preview first. Check placement in Preview window after disconnecting a monitor.");
        Setting(b, detail::kSetTypes, L"File types", L"Check that the category is enabled.");
        Jump(b, DepsPage(), 0xEA86, L"Check components or report a problem", L"Repair a missing part or collect a local diagnostic report.");
        b.Section(L"Recover an edit");
        b.TextCard(0xE74E, L"Recover a video or an image", L"Reopen the source in Edit and check any recovery offer. For a saved project or draft, keep the original media available. "
                   L"Check missing items before you export. A project can still contain details hidden in the exported picture.");
        b.TextCard(0xE943, L"Protect unsaved text", L"Open File in Text tools to turn this on for a local .txt file up to 1 MiB. It applies to this session. "
                   L"After a crash, reopen the same path with the same Windows account. Inspect draft, then Recover as copy. Check the recovered UTF-8 text and line endings.");
        b.TextCard(0xE74E, L"Pluto or Windows stopped during a save", L"Start Pluto again. It finishes that save or leaves the earlier version, and removes the temporary folder beside the file. "
                   L"A drive that was unplugged is checked when it is back.");
        b.TextCard(0xE90F, L"Save stopped", L"Keep the editor open. Check free space and close other apps holding the destination. If the original changed, "
                   L"save under a different name. Check completed parts before retrying a batch.");
        Jump(b, PerfPage(), 0xEC4A, L"Check speed and disk use", L"Find protected data and reusable caches.");
    }

    void SetupPageBuild(PageBuilder& b) {
        b.Title(L"Setup and backups");
        b.Section(L"Keep your choices");
        b.Step(1, L"Export settings", L"In General choose Export settings for a readable .ini record of your preferences. "
               L"Keep it as a reference. It excludes shortcuts, history and window positions.");
        b.Step(2, L"Export shortcuts separately", L"Open Shortcuts and export the bindings. Use its import control on the other PC and review conflicts.");
        Setting(b, detail::kSetGeneral, L"General settings", L"Back up settings or change the preview key.");
        Setting(b, detail::kSetShortcuts, L"Shortcuts", L"Export or import keyboard bindings.");
        b.Section(L"Install, move or repair");
        b.TextCard(0xE8B7, L"Choose a location", L"In PlutoSetup choose Change and select a writable local folder on the drive you want. "
                   L"Use an empty folder outside the current installation. Check available space and avoid links.");
        b.TextCard(0xE74E, L"Move an installation", L"Save open edits first. Confirm the destination under Move to, then choose Move or Update and move. "
                   L"Leave Keep settings and shortcuts on. Turning it off resets preferences after confirmation.");
        b.TextCard(0xE90F, L"Repair in place", L"Leave the current folder selected and use the matching Setup. After Repair, open the same file again. "
                   L"If the issue continues, review a diagnostic report.");
        b.Section(L"Make Explorer thumbnails useful");
        b.TextCard(0xE8B9, L"Choose a provider", L"In General under Thumbnail preferences, select Show groups. Fill missing keeps existing providers. Review Use Pluto for all supported types "
                   L"or choose Always use Pluto for one group. Off disables Pluto for that group. Windows policy and other apps can limit coverage. "
                   L"If a new picture does not appear, press F5 in the folder. Windows keeps older pictures and icons in its own cache.");
        b.TextCard(0xE790, L"Appearance", L"Use Transparency effects for subtle window backgrounds. Choose Animations to adjust transitions and switches. "
                   L"With a Windows contrast theme Pluto uses its colours and solid backgrounds. Pictures and pages keep their own colours. Settings and Guide use the text size you set in Windows.");
        b.Keys({{Caps(keys::Get(L"fun.confetti")), L"Confetti. Press again to add a burst. A Ctrl+Alt+Shift binding works outside Pluto."}});
        Setting(b, detail::kSetNew, L"Changelog", L"See changes by version. The installed label identifies the copy you are running.");
    }

    void AboutPageBuild(PageBuilder& b) {
        b.Title(L"About");
        b.Hero(L"Pluto", L"Version " GLIMPSE_VERSION_WSTR, L"Instant previews and quick edits for Windows. Select a file and press " + TriggerKey() + L".");
        b.Section(L"Built with");
        b.TextCard(0xE714, L"libmpv and FFmpeg", L"Video, audio and unusual picture formats. Licensed under the GPL 3.");
        b.TextCard(0xE7C3, L"PDFium", L"PDF rendering. BSD 3-Clause and Apache 2.0 licences.");
        b.TextCard(0xE7F8, L"Windows", L"Direct2D, DirectWrite, Windows Imaging Component and the shell's preview handlers. No "
                   L"browser engine, no runtime to install.");
        b.Section(L"Files");
        b.Info(0xE70F, L"Settings file", ConfigPath());
        b.Info(0xE8B7, L"Logs and crash reports", LogDir());
        b.Buttons({{L"Open Settings", [] { OpenSettings(); }}, {L"Open log folder", [] { detail::OpenFolder(LogDir()); }}});
    }
};

GuideWin* g_guide = nullptr;

void GuideWin::OnDestroyed() {
    if (g_guide == this) g_guide = nullptr;
    delete this;
}

} // namespace

// ---------------------------------------------------------------- shared with Settings
namespace detail {

std::vector<FileCategory> FileCategories() {
    std::vector<FileCategory> v;
    for (auto& c : Table()) if (c.switchable) v.push_back({c.name, c.icon, c.summary});
    return v;
}

std::vector<std::wstring> CategoryExtensions(const std::wstring& name) {
    std::vector<std::wstring> out;
    if (const Category* c = FindCat(name))
        for (auto& g : Groups(*c)) out.insert(out.end(), g.second.begin(), g.second.end());
    return out;
}

int GuidePageOf(const std::wstring& category) {
    for (size_t i = 0; i < Table().size(); ++i) if (_wcsicmp(Table()[i].name, category.c_str()) == 0) return CatPage(i);
    return -1;
}
int GuideSupportedFilesPage() { return P_Files; }

AppWindow* GuideWindow() { return g_guide; }

void OpenGuidePage(int page) {
    if (!g_guide) g_guide = new GuideWin();
    g_guide->OpenPage(page);
}

} // namespace detail

void OpenGuide() { detail::OpenGuidePage(-1); }

} // namespace glimpse::tray
