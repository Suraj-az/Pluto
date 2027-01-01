// Pluto "files" module - the reading view's document: headings, paragraphs and tables. Filled by the readers of Office files
// (fil_office.cpp), RTF (fil_rtf.cpp), mail and contacts (fil_mail.cpp); drawn by fil_office.cpp. Workbooks and databases: fil_sheet.h.
#pragma once
#include "fil_common.h"
#include <functional>
#include <string_view>

namespace glimpse::fil::doc {

inline constexpr size_t kMaxXml = 24u << 20;      // decompressed XML cap per part
inline constexpr size_t kMaxChars = 400000;       // text shown
inline constexpr size_t kMaxBlocks = 4000;
inline constexpr int kMaxRows = 500, kMaxCols = 40;

// ---------------------------------------------------------------- XML scanning
struct Tag {
    std::string_view qname, attrs;
    bool close = false, self = false;
};

class Xml {
public:
    explicit Xml(const std::string& s) : s_(s) {}
    size_t Position() const { return p_; }   // byte just past the last complete token
    // 0 end, 1 tag, 2 text (entity-encoded), 3 CDATA (raw)
    int Next(Tag& t, std::string_view& text) {
        const size_t n = s_.size();
        while (p_ < n) {
            if (s_[p_] != '<') {
                size_t q = s_.find('<', p_);
                if (q == std::string::npos) q = n;
                text = std::string_view(s_).substr(p_, q - p_);
                p_ = q;
                return 2;
            }
            if (s_.compare(p_, 4, "<!--") == 0) {
                size_t q = s_.find("-->", p_ + 4);
                p_ = q == std::string::npos ? n : q + 3;
                continue;
            }
            if (s_.compare(p_, 9, "<![CDATA[") == 0) {
                size_t q = s_.find("]]>", p_ + 9);
                if (q == std::string::npos) q = n;
                text = std::string_view(s_).substr(p_ + 9, q - p_ - 9);
                p_ = q == n ? n : q + 3;
                return 3;
            }
            size_t q = s_.find('>', p_);
            if (q == std::string::npos) { p_ = n; return 0; }
            if (s_[p_ + 1] == '?' || s_[p_ + 1] == '!') { p_ = q + 1; continue; }
            std::string_view in = std::string_view(s_).substr(p_ + 1, q - p_ - 1);
            p_ = q + 1;
            t = Tag{};
            if (!in.empty() && in[0] == '/') { t.close = true; in.remove_prefix(1); }
            if (!in.empty() && in.back() == '/') { t.self = true; in.remove_suffix(1); }
            size_t e = in.find_first_of(" \t\r\n");
            t.qname = in.substr(0, e);
            t.attrs = e == std::string_view::npos ? std::string_view() : in.substr(e);
            return 1;
        }
        return 0;
    }

private:
    const std::string& s_;
    size_t p_ = 0;
};

inline void AppendUtf8(std::string& o, uint32_t cp) {
    if (cp < 0x80) o += char(cp);
    else if (cp < 0x800) { o += char(0xC0 | (cp >> 6)); o += char(0x80 | (cp & 63)); }
    else if (cp < 0x10000) { o += char(0xE0 | (cp >> 12)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
    else { o += char(0xF0 | (cp >> 18)); o += char(0x80 | ((cp >> 12) & 63)); o += char(0x80 | ((cp >> 6) & 63)); o += char(0x80 | (cp & 63)); }
}

inline void AppendText(std::string& o, std::string_view t) {
    for (size_t i = 0; i < t.size(); ++i) {
        char c = t[i];
        if (c != '&') { o += c; continue; }
        size_t semi = t.find(';', i);
        if (semi == std::string_view::npos || semi - i > 10) { o += c; continue; }
        std::string_view ent = t.substr(i + 1, semi - i - 1);
        if (ent == "amp") o += '&';
        else if (ent == "lt") o += '<';
        else if (ent == "gt") o += '>';
        else if (ent == "quot") o += '"';
        else if (ent == "apos") o += '\'';
        else if (!ent.empty() && ent[0] == '#') {
            uint32_t cp = ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X')
                ? uint32_t(strtoul(std::string(ent.substr(2)).c_str(), nullptr, 16))
                : uint32_t(strtoul(std::string(ent.substr(1)).c_str(), nullptr, 10));
            AppendUtf8(o, cp);
        } else {
            o.append(t.substr(i, semi - i + 1));
        }
        i = semi;
    }
}

inline std::string Attr(std::string_view attrs, std::string_view name) {
    size_t p = 0;
    while ((p = attrs.find(name, p)) != std::string_view::npos) {
        bool startOk = p == 0 || attrs[p - 1] == ' ' || attrs[p - 1] == '\t' || attrs[p - 1] == '\n' || attrs[p - 1] == '\r';
        size_t e = p + name.size();
        if (startOk && e + 1 < attrs.size() && attrs[e] == '=' && (attrs[e + 1] == '"' || attrs[e + 1] == '\'')) {
            char quote = attrs[e + 1];
            size_t end = attrs.find(quote, e + 2);
            if (end == std::string_view::npos) return {};
            std::string out;
            AppendText(out, attrs.substr(e + 2, end - e - 2));
            return out;
        }
        p = e;
    }
    return {};
}

// ---------------------------------------------------------------- document model
// The name is display text only. Read the exact MIME span or MSG storage
// entry lazily, even when different attachments have identical names.
struct Attachment {
    std::wstring name, storage;
    std::string encoding;
    uint64_t offset = 0, length = 0;
    UINT charset = 0;
    bool available = false;
    uint64_t decoded = 0;   // upper bound for quoted-printable
};

struct Table {
    std::vector<std::vector<std::wstring>> rows;
    size_t cols = 0;
    bool sheet = false;   // spreadsheet: draw A B C / 1 2 3 headers
    std::vector<std::wstring> heads;   // sheet: these instead of A B C (database columns)
    bool attachments = false;
};

struct Block {
    enum Kind { Title, Heading, Sub, Label, Para, Rule, Grid } kind = Para;
    std::wstring text;
    int table = -1;
};

struct Doc {
    std::vector<Block> blocks;
    std::vector<Table> tables;
    std::wstring status;
    std::vector<std::wstring> sheets;
    size_t sheet = 0;
    const wchar_t* chooser = L"Worksheet";   // what one of the sheets is called in the menu
    bool textOnly = true;                    // the original has a layout this view doesn't show
    size_t chars = 0;
    bool truncated = false;
    std::vector<InfoSection> info;   // document properties (fil::ReadOfficeInfo)

    std::vector<Attachment> attachments;

    void Add(Block::Kind k, const std::string& utf8) { AddW(k, Utf8ToWide(utf8.c_str(), utf8.size())); }
    void AddW(Block::Kind k, std::wstring w) {
        if (blocks.size() >= kMaxBlocks || chars >= kMaxChars) { truncated = true; return; }
        while (!w.empty() && (w.back() == L' ' || w.back() == L'\n')) w.pop_back();
        if (w.empty() && k != Block::Rule) return;
        if (w.size() > kMaxChars - chars) { w.resize(kMaxChars - chars); truncated = true; }
        chars += w.size();
        blocks.push_back(Block{k, std::move(w), -1});
    }
    void AddTable(Table&& t) {
        if (t.rows.empty()) return;
        if (blocks.size() >= kMaxBlocks) { truncated = true; return; }
        tables.push_back(std::move(t));
        blocks.push_back(Block{Block::Grid, L"", int(tables.size() - 1)});
    }
};

// Readers: worker thread. false + err = this file isn't one of theirs. sheet: which of d.sheets to show.
using Stop = std::function<bool()>;
bool ReadRtf(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop);
void ParseRtf(const std::string& rtf, Doc& d, const Stop& stop);
bool ReadEml(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop);
bool ReadMsg(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop);
bool ReadIcs(const std::wstring& path, Doc& d, std::wstring& err, const Stop& stop);
bool AddCalendar(const std::string& text, Doc& d, const Stop& stop, bool inMail);   // false: there is no calendar in it
void AddMeeting(Table& t, uint64_t start, uint64_t end, bool allDay, const std::wstring& zone);
bool ReadContacts(const std::wstring& path, const std::wstring& ext, Doc& d, std::wstring& err, const Stop& stop);

// The whole file, up to cap bytes.
inline constexpr const wchar_t* kLocked = L"password protected";
bool Locked(const std::wstring& path);            // an Office or OpenDocument file that is encrypted as a whole
bool ReadAll(const std::wstring& path, size_t cap, std::string& out, bool* more = nullptr);

} // namespace glimpse::fil::doc
