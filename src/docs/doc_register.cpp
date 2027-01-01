// docs module registration: PDF (PDFium), markdown, CSV/TSV, text/code, maybe-text sniffing.
#include "doc_common.h"
#include "doc_json.h"
#include <algorithm>
#include <unordered_set>

namespace glimpse {
namespace docs {
namespace {

using ExtSet = std::unordered_set<std::wstring>;

const ExtSet& TextExts() {
    static const ExtSet s = {
        L"txt", L"text", L"log", L"md", L"markdown", L"mdown", L"mkd", L"mkdn", L"json", L"jsonc", L"json5", L"ipynb", L"xml", L"xaml",
        L"yaml", L"yml", L"toml", L"ini", L"cfg", L"conf", L"env", L"properties", L"csv", L"tsv", L"c", L"h", L"cpp",
        L"cc", L"cxx", L"hpp", L"hh", L"hxx", L"inl", L"cs", L"java", L"kt", L"kts", L"swift", L"go", L"rs", L"py",
        L"pyw", L"pyi", L"rb", L"php", L"js", L"mjs", L"cjs", L"ts", L"tsx", L"jsx", L"css", L"scss", L"sass", L"less",
        L"html", L"htm", L"xhtml", L"vue", L"svelte", L"sh", L"bash", L"zsh", L"fish", L"ps1", L"psm1", L"psd1", L"bat",
        L"cmd", L"sql", L"lua", L"pl", L"pm", L"r", L"m", L"mm", L"dart", L"scala", L"groovy", L"gradle", L"cmake",
        L"mk", L"makefile", L"dockerfile", L"gitignore", L"gitattributes", L"editorconfig", L"srt", L"vtt", L"ass",
        L"ssa", L"nfo", L"diz", L"reg", L"inf", L"manifest", L"lock", L"license", L"readme", L"tex", L"bib", L"rst",
        L"adoc", L"proto", L"graphql", L"gql", L"hlsl", L"glsl", L"vert", L"frag", L"fx", L"shader", L"cg", L"csproj",
        L"vcxproj", L"sln", L"props", L"targets", L"nuspec", L"plist", L"jsonl", L"ndjson", L"diff", L"patch", L"asm",
        L"s", L"vb", L"vbs", L"fs", L"fsx", L"ml", L"clj", L"ex", L"exs", L"erl", L"hs", L"elm", L"nim", L"zig", L"v",
        L"sv", L"vhd", L"tcl", L"awk", L"sed",
        // a few more common text formats
        L"hlsli", L"fxh", L"comp", L"geom", L"wgsl", L"c++", L"h++", L"ipp", L"cu", L"cuh", L"ino", L"csx", L"mts",
        L"cts", L"pyx", L"rake", L"gemspec", L"ksh", L"bashrc", L"zshrc", L"profile", L"bash_profile", L"psm", L"ps1xml",
        L"config", L"resx", L"xsd", L"xsl", L"xslt", L"vbproj", L"fsproj", L"filters", L"natvis", L"cnf", L"gitconfig",
        L"gitmodules", L"npmrc", L"editorconfig", L"vhdl", L"svh", L"sty", L"cls", L"ltx", L"asciidoc", L"fsi", L"mli",
        L"lhs", L"cljs", L"cljc", L"edn", L"el", L"lisp", L"scm", L"rkt", L"hrl", L"nims", L"zon", L"psql", L"pgsql",
        L"mak", L"dockerignore", L"npmignore", L"prettierrc", L"eslintrc", L"babelrc", L"webmanifest", L"geojson",
        L"tab", L"out", L"err", L"rej", L"mdx", L"astro", L"cshtml", L"razor", L"hbs", L"twig", L"code-workspace",
        L"clang-format", L"clang-tidy", L"service", L"desktop", L"user", L"ruleset", L"storyboard", L"xib", L"wxs",
        L"fcpxml", L"jsp", L"aspx", L"bas", L"vba", L"frm", L"gvy", L"sbt", L"sc", L"rmd", L"luau", L"erb",
    };
    return s;
}

// Files whose *name* says they're text (lower case).
bool TextName(const std::wstring& n) {
    static const ExtSet names = {
        L"makefile", L"gnumakefile", L"dockerfile", L"containerfile", L"license", L"licence", L"readme", L"copying",
        L"authors", L"contributors", L"changelog", L"changes", L"news", L"notice", L"todo", L"install", L"vagrantfile",
        L"gemfile", L"rakefile", L"podfile", L"procfile", L"jenkinsfile", L"cmakelists.txt", L".gitignore",
        L".gitattributes", L".editorconfig", L".bashrc", L".zshrc", L".profile", L".env", L"codeowners", L"build",
        L"workspace", L".npmrc", L".clang-format",
    };
    if (names.count(n)) return true;
    for (const wchar_t* p : {L"readme", L"license", L"licence", L"changelog", L"dockerfile.", L"makefile.", L".env."})
        if (n.rfind(p, 0) == 0 && n.find(L'.') == std::wstring::npos) return true;
    return n.rfind(L"dockerfile.", 0) == 0 || n.rfind(L".env.", 0) == 0;
}

// Never worth sniffing (known binary formats). Extensions that text files use as well stay out of it: a public key (.pub),
// a gene table (.vcf), Fortran (.max), Xfig (.fig), a list somebody called .db.
const ExtSet& BinaryExts() {
    static const ExtSet s = {
        L"exe", L"dll", L"sys", L"ocx", L"drv", L"cpl", L"scr", L"msi", L"msp", L"msu", L"cab", L"zip", L"7z", L"rar",
        L"gz", L"tgz", L"bz2", L"xz", L"zst", L"lz4", L"lzma", L"tar", L"iso", L"img", L"vhd", L"vhdx", L"vmdk", L"wim",
        L"esd", L"dmg", L"jpg", L"jpeg", L"png", L"gif", L"bmp", L"tif", L"tiff", L"webp", L"heic", L"heif", L"avif",
        L"jxl", L"ico", L"cur", L"psd", L"psb", L"ai", L"eps", L"epsf", L"epsi", L"mef", L"torrent", L"p7s",
        L"crx", L"ipa", L"xapk", L"ear", L"egg", L"snupkg", L"pyz", L"war", L"raw", L"cr2", L"cr3", L"nef", L"arw", L"dng", L"orf",
        L"rw2", L"raf", L"exr", L"dpx", L"tga", L"hdr", L"mp3", L"mp4", L"m4a", L"m4v", L"mov", L"mkv", L"avi", L"wmv",
        L"webm", L"flv", L"wav", L"flac", L"ogg", L"opus", L"aac", L"aiff", L"aif", L"mxf", L"mts", L"m2ts", L"mpg",
        L"mpeg", L"vob", L"3gp", L"pdf", L"docx", L"xls", L"xlsx", L"ppt", L"pptx", L"odt", L"ods", L"odp",
        L"vsd", L"vsdx", L"one", L"pst", L"ost", L"ttf", L"otf", L"woff", L"woff2", L"ttc", L"fon",
        L"class", L"jar", L"pyc", L"pyd", L"obj", L"o", L"lib", L"a", L"so", L"dylib", L"pdb", L"ilk", L"exp", L"idb",
        L"ipch", L"pch", L"mdb", L"accdb", L"bin", L"blend", L"fbx", 
        L"mb", L"c4d", L"aep", L"prproj", L"drp", L"veg", L"indd", L"sketch", L"lnk", L"apk",
        L"appx", L"msix", L"nupkg", L"swf", L"dds", L"ktx", L"svg", L"svgz", L"mid", L"midi", L"wma", L"ac3", L"dts",
        L"crdownload", L"part", L"tmp", L"etl", L"evtx", L"dmp", L"hiberfil", L"pagefile", L"sav",
    };
    return s;
}

// Illustrator saves its files as PDF inside ("Create PDF Compatible File"). One without it fails here and shows its details.
bool MatchPdf(const FileInfo& f) { return !f.isDir && (f.ext == L"pdf" || f.ext == L"ai"); }
bool MatchMarkdown(const FileInfo& f) {
    return !f.isDir && (f.ext == L"md" || f.ext == L"markdown" || f.ext == L"mdown" || f.ext == L"mkd" || f.ext == L"mkdn" || f.ext == L"mdx");
}
bool MatchCsv(const FileInfo& f) { return f.content != FileInfo::Content::Transport && !f.isDir && (f.ext == L"csv" || f.ext == L"tsv" || f.ext == L"tab"); }
bool MatchText(const FileInfo& f) {
    if (f.content == FileInfo::Content::Transport) return false;
    if (f.isDir) return false;
    if (!f.ext.empty() && TextExts().count(f.ext)) return true;
    return TextName(ToLower(f.name));
}
bool MatchSniff(const FileInfo& f) {
    if (f.isDir || f.size == 0 || f.size >= (64ull << 20)) return false;
    if (f.ext.empty()) return !TextName(ToLower(f.name));
    return !TextExts().count(f.ext) && !BinaryExts().count(f.ext);
}

// Space-separated, sorted list of everything MatchText accepts by extension (for the Guide).
const wchar_t* TextExtList() {
    static const std::wstring list = [] {
        std::vector<std::wstring> v(TextExts().begin(), TextExts().end());
        std::sort(v.begin(), v.end());
        std::wstring s;
        for (auto& e : v) { if (!s.empty()) s += L' '; s += e; }
        return s;
    }();
    return list.c_str();
}

} // namespace
} // namespace docs

void RegisterDocPreviewers() {
    using namespace docs;
    PreviewerDesc pdf{L"docs.pdf", kPrioSpecific, MatchPdf, CreatePdfPreviewer};
    pdf.category = L"PDF";
    pdf.exts = L"pdf ai";
    pdf.about = L"Rendered with PDFium, page by page at screen resolution, in a continuous scrolling view. "
                L"Page pill: previous / next page, click the page number to type one, zoom out / in, click the "
                L"percentage for actual size, fit width. Select text with the mouse (double-click selects a word) and "
                L"copy it (Ctrl+C or right-click > Copy); links open in your browser, links inside the document jump to "
                L"their page. Find (Ctrl+F) searches every page with PDFium and highlights the matches. Right-click: Copy, "
                L"Select all on page, Find, Go to page (G), Fit width / Fit page, Zoom. "
                L"Password-protected PDFs fall back to the info card. Illustrator files (.ai) saved with PDF compatibility open the same way, to look at only.";
    AddPreviewer(pdf);
    PreviewerDesc pal{L"docs.palette", kPrioDocument, [](const FileInfo& f) { return !f.isDir && (f.ext == L"aco" || f.ext == L"ase"); }, CreatePalettePreviewer};
    pal.category = L"Design files";
    pal.exts = L"aco ase";
    pal.about = L"Colour palettes from Photoshop (aco) and Adobe Swatch Exchange (ase): every colour with its name, in its groups. Click one to "
                L"select it: the title bar shows its values, Ctrl+C or a double-click copies the HEX code, the arrow keys move on and Esc lets go. "
                L"The menu copies RGB, the values as they were saved, or the whole list. CMYK colours are shown without a print profile. Pantone "
                L"and other library colours show their name only.";
    AddPreviewer(pal);
    PreviewerDesc lut{L"docs.lut", kPrioDocument, [](const FileInfo& f) { return !f.isDir && f.ext == L"cube"; }, CreateLutPreviewer};
    lut.category = L"Design files";
    lut.exts = L"cube";
    lut.about = L"Colour look-up tables (LUTs), 1D, 3D or both in one file, tried on a test chart: the original on the left, the result on the "
                L"right, and a divider to drag. The menu shows only one of the two. The info panel (I) lists the title, the size and the "
                L"values it takes and gives. Files of another kind with this ending open as text.";
    AddPreviewer(lut);
    // Markdown and CSV first: at the same priority the text view (registered after) is their fallback.
    PreviewerDesc md{L"docs.markdown", kPrioDocument, MatchMarkdown, CreateMarkdownPreviewer};
    md.category = L"Markdown & CSV";
    md.exts = L"md markdown mdown mkd mkdn mdx";
    md.about = L"Rendered Markdown in a reading column: headings, lists and task lists, quotes, tables, fenced code with "
               L"syntax highlighting, inline styles. Links are clickable (web links open in your browser, #anchors "
               L"scroll, relative links to local files preview them in place - Backspace returns). Select and copy "
               L"text, Find (Ctrl+F, F3 / Shift+F3), font size via right-click or Ctrl+Plus / Ctrl+Minus. "
               L"Use Preview and Source on the bottom bar to switch between reading and code. Copy keeps the original Markdown.";
    AddPreviewer(md);
    PreviewerDesc csv{L"docs.csv", kPrioDocument, MatchCsv, CreateCsvPreviewer};
    csv.category = L"Markdown & CSV";
    csv.exts = L"csv tsv tab";
    csv.about = L"Table view with a sticky header and row numbers; the delimiter (comma, semicolon, tab, pipe) and the "
                L"encoding are detected; the first 10,000 rows are shown. Click a cell to select it, drag (or Shift+click) "
                L"for a range, click a row number for whole rows; Ctrl+C copies the selection as tab-separated text "
                L"(pastes straight into Excel). Click a column header to sort ascending / descending - numbers, sizes "
                L"(\"700 MB\" < \"1.2 GB\"), percentages and currency sort numerically, text sorts naturally. Find "
                L"(Ctrl+F) highlights matching cells. Right-click: Copy cell / row / selection, Sort, Find. "
                L"Switch between Preview and Source on the bottom bar. Copy preserves the original order, quotes and separators.";
    AddPreviewer(csv);
    PreviewerDesc tree{L"docs.json", kPrioDocument, json::MatchTree, json::CreateTreePreviewer};   // only when it was chosen
    tree.category = L"Text & code";
    tree.exts = L"";
    tree.about = L"JSON as a tree of fields and items, chosen with Show as tree in the menu of the text view. Click an arrow or double-click to open "
                 L"and close, then use the arrow keys. The path of the selected value is at the bottom and can be copied, like the value itself. Find opens "
                 L"what holds a match. Comments and trailing commas are fine; a damaged file is shown up to the place where reading stopped.";
    AddPreviewer(tree);
    PreviewerDesc text{L"docs.text", kPrioDocument, MatchText, CreateTextPreviewer};
    text.category = L"Text & code";
    text.exts = TextExtList();
    text.about = L"Plain text, logs, configuration files and source code with syntax highlighting for about 50 languages, line "
                 L"numbers and horizontal scrolling (prose formats such as .txt use a proportional font with word wrap). "
                 L"The bottom bar can toggle wrapping and copy text. For long files, Copy part copies only the loaded section. "
                 L"Files are read up to 8 MB; encodings UTF-8 / UTF-16 / the system code page are detected; minified JSON "
                 L"is pretty-printed. Also matches files by name: Makefile, Dockerfile, Containerfile, LICENSE / LICENCE, "
                 L"README, COPYING, AUTHORS, CONTRIBUTORS, CHANGELOG, CHANGES, NEWS, NOTICE, TODO, INSTALL, Vagrantfile, "
                 L"Gemfile, Rakefile, Podfile, Procfile, Jenkinsfile, CMakeLists.txt, CODEOWNERS, BUILD, WORKSPACE, .gitignore, "
                 L".gitattributes, .editorconfig, .bashrc, .zshrc, .profile, .env / .env.*, .npmrc, .clang-format. Select with "
                 L"the mouse (double-click = word), copy, Find (Ctrl+F) with match count and case toggle; right-click for "
                 L"Word wrap, Line numbers and Font size.";
    AddPreviewer(text);
    PreviewerDesc sniff{L"docs.sniff", kPrioSniff, MatchSniff, CreateSniffPreviewer};
    sniff.category = L"Text & code";
    sniff.exts = L"";
    sniff.about = L"Files with an unknown extension (or none) under 64 MB are checked for text: if the start of the file "
                  L"decodes as text it is shown in the text view (same selection, copy and Find), otherwise the next "
                  L"previewer (finally the info card) takes it. Known binary formats are never sniffed.";
    AddPreviewer(sniff);
}


} // namespace glimpse
