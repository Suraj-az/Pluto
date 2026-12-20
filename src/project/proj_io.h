// Pluto "project" module - low-level readers shared by the project-file previewers:
// a streaming gzip/DEFLATE decoder (Premiere .prproj is gzip-compressed XML that can be hundreds of MB
// uncompressed, so it is never held in memory), a push XML tokenizer, a tiny JSON DOM and a minimal ZIP
// reader (.mogrt is a zip). Everything here is self-contained so the module builds without "files".
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace glimpse::proj {

using Cancelled = std::function<bool()>;

// ---------------------------------------------------------------- DEFLATE / gzip
// Output sink: gets each decompressed span in order; return false to stop (not an error).
using Sink = std::function<bool(const char* p, size_t n)>;

// Streams a file through sink: gzip members are inflated (multi-member ok); a file that isn't gzip is passed
// through unchanged (old uncompressed projects). Stops at maxOut bytes of output (*capped = true).
bool StreamGzipFile(const std::wstring& path, const Sink& sink, uint64_t maxOut, const Cancelled& cancelled,
                    std::wstring& err, uint64_t* produced = nullptr, bool* capped = nullptr);

// Raw DEFLATE from memory (zip entries). Output capped at maxOut (returns false if the cap was hit).
bool InflateRaw(const uint8_t* src, size_t n, std::string& out, size_t maxOut);

// ---------------------------------------------------------------- XML (push tokenizer)
// Attributes are raw (entities not decoded); views are valid during the Start call only.
struct XmlAttr { std::string_view name, value; };

class XmlHandler {
public:
    virtual ~XmlHandler() = default;
    virtual void Start(std::string_view name, const std::vector<XmlAttr>& attrs, bool selfClosing) = 0;
    virtual void End(std::string_view name) = 0;
    virtual void Text(const char* p, size_t n) = 0;   // raw text (may arrive in several pieces); CDATA too
};

class XmlPush {
public:
    explicit XmlPush(XmlHandler& h) : h_(h) {}
    // Feed the next piece of the document. Returns false once the document is malformed beyond repair.
    bool Feed(const char* p, size_t n);
private:
    void FinishTag();
    XmlHandler& h_;
    enum { kText, kTag } state_ = kText;
    std::string tag_;
    char quote_ = 0;
    bool bang_ = false, bad_ = false;
    std::vector<XmlAttr> attrs_;
};

// &amp; &lt; &gt; &quot; &apos; &#NN; &#xNN; -> UTF-8
std::string XmlDecode(std::string_view s);
std::string_view XmlAttrValue(const std::vector<XmlAttr>& a, std::string_view name);

// ---------------------------------------------------------------- JSON
struct Json {
    enum Type { JNull, JBool, JNum, JStr, JArr, JObj } type = JNull;
    bool b = false;
    double n = 0;
    std::string s;                                    // UTF-8
    std::vector<Json> arr;
    std::vector<std::pair<std::string, Json>> obj;    // insertion order kept

    const Json* Get(std::string_view key) const;      // object member or nullptr
    const Json& operator[](std::string_view key) const;   // Null json when absent
    const Json& At(size_t i) const;
    std::string Str(std::string_view def = {}) const { return type == JStr ? s : std::string(def); }
    double Number(double def = 0) const { return type == JNum ? n : type == JBool ? (b ? 1 : 0) : def; }
    bool IsObj() const { return type == JObj; }
    bool IsArr() const { return type == JArr; }
};
bool ParseJson(std::string_view text, Json& out, size_t maxDepth = 128);

// ---------------------------------------------------------------- ZIP (read-only, from a file or memory)
struct ZipEntry {
    std::string name;           // UTF-8 (or CP437 decoded), '/' separators
    uint64_t csize = 0, usize = 0, offset = 0;
    uint16_t method = 0, flags = 0;
};

class ZipReader {
public:
    bool OpenFile(const std::wstring& path, std::wstring* err = nullptr);
    bool OpenMemory(std::string data, std::wstring* err = nullptr);
    ~ZipReader();
    const std::vector<ZipEntry>& Entries() const { return entries_; }
    const ZipEntry* Find(std::string_view name) const;     // case-insensitive (ASCII)
    bool Read(const ZipEntry& e, std::string& out, size_t maxOut);
private:
    bool ReadAt(uint64_t off, void* buf, size_t n);
    bool Parse(std::wstring* err);
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::string mem_;
    bool inMem_ = false;
    uint64_t size_ = 0;
    std::vector<ZipEntry> entries_;
};

// ---------------------------------------------------------------- small helpers
std::wstring W(std::string_view utf8);                // UTF-8 -> wide
bool ReadFileRange(HANDLE h, uint64_t off, void* buf, size_t n);

} // namespace glimpse::proj
