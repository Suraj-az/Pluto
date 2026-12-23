// Pluto "files" module - what Office files say about themselves, and the previewers of Office and mail files. The readers and views are
// in fil_docx, fil_odf, fil_page (texts), fil_pptx, fil_odp, fil_slides (slides), fil_xlsx, fil_sheet (workbooks), fil_mail and fil_rtf.
#include "fil_doc.h"
#include "fil_page.h"
#include "fil_sheet.h"
#include "fil_slides.h"
#include "fil_zip.h"
#include "core/menu.h"
#include <objidl.h>

namespace glimpse {
using namespace fil::doc;

// ---------------------------------------------------------------- 2.2 document properties (info panel)
namespace {
std::wstring XmlDecode(std::string_view s) {
    std::string o;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { o += s[i]; continue; }
        size_t e = s.find(';', i);
        if (e == std::string_view::npos || e - i > 8) { o += '&'; continue; }
        std::string_view ent = s.substr(i + 1, e - i - 1);
        if (ent == "amp") o += '&'; else if (ent == "lt") o += '<'; else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"'; else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            unsigned cp = ent.size() > 1 && ent[1] == 'x' ? (unsigned)strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16)
                                                          : (unsigned)strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10);
            if (cp < 0x80) o += char(cp);
            else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 0x3F)); }
            else { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 0x3F)); o += char(0x80 | (cp & 0x3F)); }
        }
        i = e;
    }
    return Utf8ToWide(o.c_str());
}
// Text of the first <tag ...>text</tag> (tag with its prefix, e.g. "dc:creator").
std::wstring TagValue(const std::string& x, const char* tag) {
    std::string open = std::string("<") + tag;
    for (size_t p = x.find(open); p != std::string::npos; p = x.find(open, p + 1)) {
        char c = p + open.size() < x.size() ? x[p + open.size()] : 0;
        if (c != '>' && c != ' ' && c != '/') continue;
        size_t gt = x.find('>', p);
        if (gt == std::string::npos || x[gt - 1] == '/') return L"";
        size_t end = x.find(std::string("</") + tag, gt);
        if (end == std::string::npos) return L"";
        std::wstring v = XmlDecode(std::string_view(x).substr(gt + 1, end - gt - 1));
        while (!v.empty() && iswspace(v.back())) v.pop_back();
        return v;
    }
    return L"";
}
std::wstring AttrValue(const std::string& x, const char* tag, const char* attr) {
    size_t p = x.find(std::string("<") + tag);
    if (p == std::string::npos) return L"";
    size_t gt = x.find('>', p);
    std::string a = std::string(" ") + attr + "=\"";
    size_t q = x.find(a, p);
    if (q == std::string::npos || q > gt) return L"";
    size_t e = x.find('"', q + a.size());
    return e == std::string::npos ? L"" : XmlDecode(std::string_view(x).substr(q + a.size(), e - q - a.size()));
}
std::wstring IsoDate(std::wstring d) {   // "2024-05-01T10:20:30Z" -> "2024-05-01 10:20:30 UTC"
    if (d.size() >= 19 && d[10] == L'T') {
        std::wstring o = d.substr(0, 10) + L" " + d.substr(11, 8);
        if (d.back() == L'Z') o += L" UTC";
        return o;
    }
    return d;
}
std::wstring Minutes(const std::wstring& m) {
    long v = wcstol(m.c_str(), nullptr, 10);
    if (v <= 0) return m.empty() ? L"" : L"Under a minute";
    return v < 60 ? Format(L"%ld min", v) : Format(L"%ld h %ld min", v / 60, v % 60);
}
std::wstring OdfDuration(const std::wstring& d) {   // "PT1H2M3S"
    int h = 0, m = 0, s = 0;
    if (swscanf_s(d.c_str(), L"PT%dH%dM%dS", &h, &m, &s) == 3 || swscanf_s(d.c_str(), L"P0DT%dH%dM%dS", &h, &m, &s) == 3)
        return h ? Format(L"%d h %d min", h, m) : Format(L"%d min %d s", m, s);
    return d;
}
} // namespace

bool fil::doc::Locked(const std::wstring& path) {
    ComPtr<IStorage> root;
    ComPtr<IStream> st;
    if (SUCCEEDED(StgOpenStorage(path.c_str(), nullptr, STGM_READ | STGM_TRANSACTED | STGM_SHARE_DENY_NONE, nullptr, 0, &root)))
        return SUCCEEDED(root->OpenStream(L"EncryptedPackage", nullptr, STGM_READ | STGM_SHARE_EXCLUSIVE, 0, &st));
    zip::Archive z;
    std::string m;
    const zip::Entry* e = z.Open(path, 100000) ? z.Find(L"META-INF/manifest.xml") : nullptr;
    return e && z.Extract(*e, m, 4u << 20) && m.find("encryption-data") != m.npos;
}

bool fil::IsOfficeZip(const std::wstring& ext) {
    return ExtIn(ext, {L"docx", L"docm", L"dotx", L"dotm", L"xlsx", L"xlsm", L"xltx", L"xltm", L"xlsb", L"pptx", L"pptm", L"ppsx", L"ppsm", L"potx", L"potm",
                       L"odt", L"ods", L"odp", L"odg", L"ott", L"ots", L"otp", L"otg"});
}

std::vector<InfoSection> fil::ReadOfficeInfo(const std::wstring& path) {
    std::vector<InfoSection> out;
    zip::Archive z;
    if (!z.Open(path, 100000)) return out;
    auto part = [&](const wchar_t* name) {
        std::string s;
        if (const zip::Entry* e = z.Find(name)) z.Extract(*e, s, 1u << 20);
        return s;
    };
    InfoSection d{L"Document", {}}, a{L"Document details", {}, true};
    auto add = [](InfoSection& s, const wchar_t* k, const std::wstring& v) { if (!v.empty()) s.rows.push_back({k, v}); };
    std::string core = part(L"docProps/core.xml"), app = part(L"docProps/app.xml");
    if (!core.empty() || !app.empty()) {
        add(d, L"Title", TagValue(core, "dc:title"));
        add(d, L"Subject", TagValue(core, "dc:subject"));
        add(d, L"Author", TagValue(core, "dc:creator"));
        add(d, L"Last saved by", TagValue(core, "cp:lastModifiedBy"));
        add(d, L"Created", IsoDate(TagValue(core, "dcterms:created")));
        add(d, L"Modified", IsoDate(TagValue(core, "dcterms:modified")));
        std::wstring appName = TagValue(app, "Application"), ver = TagValue(app, "AppVersion");
        add(d, L"Application", appName + (ver.empty() ? L"" : L" (version " + ver + L")"));
        add(a, L"Revision", TagValue(core, "cp:revision"));
        add(a, L"Total editing time", Minutes(TagValue(app, "TotalTime")));
        add(a, L"Last printed", IsoDate(TagValue(core, "cp:lastPrinted")));
        add(a, L"Keywords", TagValue(core, "cp:keywords"));
        add(a, L"Category", TagValue(core, "cp:category"));
        add(a, L"Status", TagValue(core, "cp:contentStatus"));
        add(a, L"Template", TagValue(app, "Template"));
        add(a, L"Company", TagValue(app, "Company"));
        add(a, L"Manager", TagValue(app, "Manager"));
        for (auto [tag, key] : {std::pair{"Pages", L"Pages"}, {"Words", L"Words"}, {"Characters", L"Characters"},
                                {"CharactersWithSpaces", L"Characters with spaces"}, {"Lines", L"Lines"}, {"Paragraphs", L"Paragraphs"},
                                {"Slides", L"Slides"}, {"Notes", L"Slides with notes"}, {"HiddenSlides", L"Hidden slides"},
                                {"MMClips", L"Media clips"}})
            add(a, key, TagValue(app, tag));
        std::wstring sec = TagValue(app, "DocSecurity");
        if (!sec.empty() && sec != L"0")
            add(a, L"Security", sec == L"1" ? L"Password protected" : sec == L"2" ? L"Recommended read-only" : sec == L"4" ? L"Read-only (enforced)" : sec);
        if (z.Find(L"word/vbaProject.bin") || z.Find(L"xl/vbaProject.bin") || z.Find(L"ppt/vbaProject.bin")) add(a, L"Macros", L"Yes (VBA project)");
        if (z.Find(L"customXml/item1.xml")) add(a, L"Custom XML", L"Yes");
        add(a, L"Parts in the package", Format(L"%zu", z.Entries().size()));
    } else {
        std::string meta = part(L"meta.xml");
        if (meta.empty()) return out;
        add(d, L"Title", TagValue(meta, "dc:title"));
        add(d, L"Author", TagValue(meta, "meta:initial-creator"));
        add(d, L"Last saved by", TagValue(meta, "dc:creator"));
        add(d, L"Created", IsoDate(TagValue(meta, "meta:creation-date")));
        add(d, L"Modified", IsoDate(TagValue(meta, "dc:date")));
        add(d, L"Application", TagValue(meta, "meta:generator"));
        add(a, L"Revision", TagValue(meta, "meta:editing-cycles"));
        add(a, L"Total editing time", OdfDuration(TagValue(meta, "meta:editing-duration")));
        for (auto [attr, key] : {std::pair{"meta:page-count", L"Pages"}, {"meta:word-count", L"Words"}, {"meta:character-count", L"Characters"},
                                 {"meta:paragraph-count", L"Paragraphs"}, {"meta:table-count", L"Tables"}, {"meta:image-count", L"Images"},
                                 {"meta:cell-count", L"Cells"}, {"meta:object-count", L"Objects"}})
            add(a, key, AttrValue(meta, "meta:document-statistic", attr));
        add(a, L"Parts in the package", Format(L"%zu", z.Entries().size()));
    }
    if (!d.rows.empty()) out.push_back(std::move(d));
    if (!a.rows.empty()) out.push_back(std::move(a));
    return out;
}

void RegisterOfficePreviewer() {
    PreviewerDesc d{L"files.slides", kPrioHandler - 5, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"pptx", L"pptm", L"ppsx", L"ppsm", L"potx", L"potm", L"ppt", L"pps", L"odp", L"otp", L"odg", L"otg"}); },
                    [](IHost& h) { return fil::slides::CreateView(h); }};
    d.category = L"Office";
    d.exts = L"pptx pptm ppsx ppsm potx potm ppt pps odp otp odg otg";
    d.about = L"PowerPoint presentations, also the old ones, and OpenDocument presentations and drawings, slide below slide, as they were laid out: pictures, shapes, tables and "
              L"text in their places and colours. PgUp / PgDn turn the slides; after a click the arrow keys do too, and Esc gives them back. "
              L"Drag over text to select it, Ctrl+F searches every slide, Ctrl+wheel zooms, and the menu lists the slides by title. Links "
              L"open on a click. Animations, sounds and macros are never run; charts are named but not drawn.";
    AddPreviewer(d);
    PreviewerDesc w{L"files.word", kPrioHandler - 5, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"docx", L"docm", L"dotx", L"dotm", L"odt", L"ott"}); },
                    [](IHost& h) { return fil::page::CreateView(h, [](const std::wstring& p, const std::wstring& x, fil::page::Page& o, std::wstring& e, const Stop& s) { // by what is inside: either is sometimes saved with the other's name
                            if (x[0] == L'o') return fil::page::ReadOdt(p, o, e, s) || (o = {}, fil::page::ReadDocx(p, o, e, s));
                            return fil::page::ReadDocx(p, o, e, s) || (o = {}, fil::page::ReadOdt(p, o, e, s)); }, 900, 1000); }};
    w.category = L"Office";
    w.exts = L"docx docm dotx dotm odt ott";
    w.about = L"Word and OpenDocument texts with their headings, lists, tables, pictures, links and notes, in one column as wide as the "
              L"document's own text. Drag to select, also across table cells, double-click a word, Ctrl+C copies. Ctrl+F finds, Ctrl+wheel "
              L"zooms, and the menu jumps to a heading. Links open on a click; pictures from the internet are never fetched and macros are "
              L"never run.";
    AddPreviewer(w);

    PreviewerDesc o{L"files.word97", kPrioHandler - 5, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"doc", L"dot"}); },
                    [](IHost& h) { return fil::page::CreateView(h, [](const std::wstring& p, const std::wstring&, fil::page::Page& o, std::wstring& e, const Stop& s) {   // by what is inside: other texts are often saved as .doc
                            std::string head;
                            ReadAll(p, 8, head);
                            if (head.starts_with("PK")) return fil::page::ReadDocx(p, o, e, s) || (o = {}, fil::page::ReadOdt(p, o, e, s));
                            if (head.starts_with("{\\rtf")) { Doc d; if (!ReadRtf(p, d, e, s)) return false; o = fil::page::FromPlain(std::move(d)); return true; }
                            return fil::page::ReadDoc97(p, o, e, s); }, 900, 1000); }};
    o.category = L"Office";
    o.exts = L"doc dot";
    o.about = L"Documents of Word 97 to 2003 without Office, with their headings, lists, tables, pictures, links and notes; of Word 6 and 95 the text "
              L"and tables. Drag to select, Ctrl+C copies, Ctrl+F finds, Ctrl+wheel zooms, and the menu jumps to a heading. Macros are never run.";
    AddPreviewer(o);

    auto make = [](IHost& h) {
        return fil::page::CreateView(h, [](const std::wstring& path, const std::wstring& e, fil::page::Page& o, std::wstring& err, const Stop& stop) {
            Doc d;
            if (!(e == L"rtf" ? ReadRtf(path, d, err, stop) : e == L"msg" ? ReadMsg(path, d, err, stop) : e == L"eml" ? ReadEml(path, d, err, stop) : ReadContacts(path, e, d, err, stop))) return false;
            o = fil::page::FromPlain(std::move(d));
            return true;
        }, 900, 900);
    };
    PreviewerDesc m{L"files.message", kPrioHandler - 5, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"msg", L"eml", L"rtf", L"vcf", L"contact"}); }, make};
    m.category = L"Office";
    m.exts = L"msg eml rtf vcf contact";
    m.about = L"E-mail files, Outlook messages, rich text and contact cards without Office. A message shows who wrote it to whom and when, its text and the "
              L"names and sizes of its attachments; an invitation shows when and where the meeting is. Pictures and links in it are never fetched and attachments are never opened. RTF shows "
              L"text and tables, contact cards every name, number and address in the file.";
    AddPreviewer(m);
    PreviewerDesc c{L"files.calendar", kPrioDocument + 1, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"ics", L"vcs", L"ical"}); }, [](IHost& h) {
        return fil::page::CreateView(h, [](const std::wstring& path, const std::wstring&, fil::page::Page& o, std::wstring& err, const Stop& stop) {
            Doc d;
            if (!ReadIcs(path, d, err, stop)) return false;
            o = fil::page::FromPlain(std::move(d));
            return true;
        }, 900, 760); }};
    c.category = L"Text & code";
    c.exts = L"ics vcs ical";
    c.about = L"Invitations and calendars: when an event is, in its own time zone and in yours, where, who is invited and how it repeats. A whole "
              L"calendar is a list by date. Nothing is added to a calendar and no answer is sent.";
    AddPreviewer(c);
    PreviewerDesc x{L"files.sheet", kPrioHandler - 5, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"xlsx", L"xlsm", L"xltx", L"xltm", L"xlsb", L"xls", L"xlt", L"ods", L"ots"}); },
                    [](IHost& h) { return fil::sheet::CreateView(h, [](const std::wstring& p, size_t i, fil::sheet::Book& b, std::wstring& e, const Stop& s) {   // by what is inside: programs save one under the name of another
                            const auto dot = p.rfind(L'.');
                            const std::wstring x = dot == std::wstring::npos ? L"" : p.substr(dot + 1);
                            using namespace fil::sheet;
                            std::wstring first;
                            const Reader order[] = {ReadXlsx, ReadXlsb, ReadOds, ReadXls, ReadXlsText};
                            const int start = !_wcsicmp(x.c_str(), L"xlsb") ? 1 : towlower(x[0]) == L'o' ? 2 : !_wcsicmp(x.c_str(), L"xls") || !_wcsicmp(x.c_str(), L"xlt") ? 3 : 0;
                            for (int n = 0; n < 5; ++n) {
                                b = Book{};
                                if (order[(start + n) % 5](p, i, b, e, s)) return true;
                                if (s()) return false;
                                if (!n) first = e;
                            }
                            e = first;
                            return false; }); }};
    x.category = L"Office";
    x.exts = L"xlsx xlsm xltx xltm xlsb xls xlt ods ots";
    x.about = L"Excel workbooks, also the old and the binary ones, and OpenDocument spreadsheets as a real grid: click a cell to see everything in it at the top, with its formula, link and note. Drag or "
              L"Shift+click for a range, click a letter or number for a whole column or row, Ctrl+C pastes into Excel as cells. The sheets "
              L"are at the bottom (Ctrl+PgUp / Ctrl+PgDn), next to the count, average and sum of the selection. Colours, number formats, "
              L"merged cells, column widths and frozen rows come from the file. Arrow keys move the cell after a click, Esc gives them "
              L"back. Ctrl+F finds, Ctrl+wheel zooms, drag a column's edge to widen it. Formulas show their saved result and are never "
              L"calculated; in xls and xlsb files only the result is shown; charts and pictures in a sheet are named but not drawn.";
    AddPreviewer(x);
    PreviewerDesc q{L"files.sqlite", kPrioDocument, [](const FileInfo& f) { return !f.isDir && ExtIn(f.ext, {L"sqlite", L"sqlite3", L"sqlitedb", L"db", L"db3", L"s3db", L"sl3"}); },
                    [](IHost& h) { return fil::sheet::CreateView(h, fil::sheet::ReadSqlite); }};
    q.category = L"Text & code";
    q.exts = L"sqlite sqlite3 sqlitedb db db3 s3db sl3";
    q.about = L"SQLite databases, read with the SQLite that comes with Windows: up to 20,000 rows of a table in the same grid as a workbook, "
              L"its other tables at the bottom, and how it was created in the info panel. The file is opened for reading only and nothing "
              L"is written beside it.";
    AddPreviewer(q);
}

} // namespace glimpse
