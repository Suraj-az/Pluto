// Shared by the Office editors (edit_office.cpp, edit_sheet_file.cpp), inside an unnamed namespace of glimpse::edit:
// XML text, attribute positions and the package checks. XmlLite validates, byte positions change only what was edited.
enum class Kind { Word, Excel, Slides, Odt };

// ------------------------------------------------------------------ XML text helpers
std::wstring XmlDecode(const std::string& s) {
    std::wstring w = FromUtf8(s), o;
    o.reserve(w.size());
    for (size_t i = 0; i < w.size(); ++i) {
        if (w[i] != L'&') { o += w[i]; continue; }
        size_t e = w.find(L';', i);
        if (e == std::wstring::npos || e - i > 10) { o += w[i]; continue; }
        std::wstring ent = w.substr(i + 1, e - i - 1);
        if (ent == L"amp") o += L'&';
        else if (ent == L"lt") o += L'<';
        else if (ent == L"gt") o += L'>';
        else if (ent == L"quot") o += L'"';
        else if (ent == L"apos") o += L'\'';
        else if (!ent.empty() && ent[0] == L'#') {
            unsigned long cp = ent.size() > 1 && (ent[1] == L'x' || ent[1] == L'X') ? wcstoul(ent.c_str() + 2, nullptr, 16) : wcstoul(ent.c_str() + 1, nullptr, 10);
            if (cp >= 0x10000) { cp -= 0x10000; o += wchar_t(0xD800 + (cp >> 10)); o += wchar_t(0xDC00 + (cp & 0x3FF)); }
            else o += wchar_t(cp);
        } else { o += w.substr(i, e - i + 1); }
        i = e;
    }
    return o;
}
std::string XmlEncode(const std::wstring& w) {
    std::wstring o;
    for (wchar_t c : w) {
        switch (c) {
        case L'&': o += L"&amp;"; break;
        case L'<': o += L"&lt;"; break;
        case L'>': o += L"&gt;"; break;
        case L'"': o += L"&quot;"; break;
        default: o += c;
        }
    }
    return ToUtf8(o);
}

// XmlLite is a Windows component, delay-loaded only for Office Quick Edit.
using XmlVisitor = std::function<bool(IXmlReader*, std::wstring_view)>;
bool ValidXml(const std::string& bytes, const XmlVisitor& visit = {}) {
    static const auto createReader = [] {
        HMODULE module = LoadLibraryExW(L"xmllite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return module ? reinterpret_cast<decltype(&CreateXmlReader)>(GetProcAddress(module, "CreateXmlReader")) : nullptr;
    }();
    if (!createReader) return false;
    ComPtr<IStream> stream;
    stream.Attach(SHCreateMemStream(reinterpret_cast<const BYTE*>(bytes.data()), UINT(bytes.size())));
    ComPtr<IXmlReader> xml;
    if (!stream || FAILED(createReader(IID_PPV_ARGS(&xml), nullptr)) || FAILED(xml->SetInput(stream.Get()))) return false;
    XmlNodeType type;
    HRESULT result;
    while ((result = xml->Read(&type)) == S_OK) {
        if (visit && type == XmlNodeType_Element) {
            const wchar_t* local = nullptr;
            if (xml->GetLocalName(&local, nullptr) != S_OK || !visit(xml.Get(), local)) return false;
        }
    }
    return result == S_FALSE;
}

std::wstring Attr(IXmlReader* r, const wchar_t* name) {
    if (r->MoveToFirstAttribute() != S_OK) return {};
    std::wstring out;
    do {
        const wchar_t *key = nullptr, *value = nullptr;
        if (r->GetQualifiedName(&key, nullptr) == S_OK && !wcscmp(name, key) &&
            r->GetValue(&value, nullptr) == S_OK) { out = value; break; }
    } while (r->MoveToNextAttribute() == S_OK);
    r->MoveToElement();
    return out;
}

// The byte range excludes quotes. Text resembling an attribute inside
// another quoted value must not count as a field marker or xml:space.
std::pair<size_t, size_t> AttributeSpan(std::string_view tag, std::string_view wanted) {
    size_t i = tag.find_first_of(" \t\r\n");
    while (i < tag.size()) {
        i = tag.find_first_not_of(" \t\r\n", i);
        if (i == tag.npos || tag[i] == '/' || tag[i] == '>') break;
        auto keyEnd = tag.find_first_of("= \t\r\n", i);
        if (keyEnd == tag.npos) break;
        auto quote = tag.find_first_of("\"'", keyEnd);
        if (quote == tag.npos) break;
        auto end = tag.find(tag[quote], quote + 1);
        if (end == tag.npos) break;
        if (tag.substr(i, keyEnd - i) == wanted) return {quote + 1, end - quote - 1};
        i = end + 1;
    }
    return {tag.npos, 0};
}

bool TagIs(const std::string& x, size_t i, const char* name) {   // x[i] == '<'
    size_t n = strlen(name);
    if (x.compare(i + 1, n, name) != 0) return false;
    char c = i + 1 + n < x.size() ? x[i + 1 + n] : '>';
    return c == '>' || c == ' ' || c == '/' || c == '\t' || c == '\r' || c == '\n';
}

#include "edit_office_package.h"
