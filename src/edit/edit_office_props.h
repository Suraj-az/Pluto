// Included by the Office editors after edit_office_xml.h: title, author and the other document properties.
// ------------------------------------------------------------------ properties
struct Prop { const char* ooxml; const char* odf; const wchar_t* label; };
const Prop kProps[] = {
    {"dc:title", "dc:title", L"Title"},
    {"dc:subject", "dc:subject", L"Subject"},
    {"dc:creator", "meta:initial-creator", L"Author"},
    {"cp:keywords", "meta:keyword", L"Keywords"},
    {"cp:category", nullptr, L"Category"},
    {"dc:description", "dc:description", L"Comments"},
};
constexpr int kNumProps = 6;

std::wstring GetElem(const std::string& xml, const char* tag) {
    if (!tag) return {};
    std::string open = std::string("<") + tag, close = std::string("</") + tag + ">";
    size_t i = xml.find(open);
    while (i != std::string::npos && !TagIs(xml, i, tag)) i = xml.find(open, i + 1);
    if (i == std::string::npos) return {};
    size_t gt = xml.find('>', i);
    if (gt == std::string::npos || xml[gt - 1] == '/') return {};
    size_t e = xml.find(close, gt);
    return e == std::string::npos ? std::wstring() : XmlDecode(xml.substr(gt + 1, e - gt - 1));
}

void SetElem(std::string& xml, const char* tag, const std::wstring& v, const char* rootClose) {
    if (!tag) return;
    std::string open = std::string("<") + tag, close = std::string("</") + tag + ">";
    size_t i = xml.find(open);
    while (i != std::string::npos && !TagIs(xml, i, tag)) i = xml.find(open, i + 1);
    if (i != std::string::npos) {
        size_t gt = xml.find('>', i);
        if (gt == std::string::npos) return;
        if (xml[gt - 1] == '/') {   // <dc:title/>
            xml.replace(gt - 1, 2, ">" + XmlEncode(v) + close);
            return;
        }
        size_t e = xml.find(close, gt);
        if (e != std::string::npos) xml.replace(gt + 1, e - gt - 1, XmlEncode(v));
        return;
    }
    if (v.empty()) return;
    size_t rc = xml.rfind(rootClose);
    if (rc == std::string::npos) return;
    std::string prefix(tag, strchr(tag, ':') - tag);
    const char* ns = prefix == "dc" ? "http://purl.org/dc/elements/1.1/" :
                     prefix == "cp" ? "http://schemas.openxmlformats.org/package/2006/metadata/core-properties" :
                                      "urn:oasis:names:tc:opendocument:xmlns:meta:1.0";
    xml.insert(rc, std::string("<") + tag + " xmlns:" + prefix + "=\"" + ns + "\">" + XmlEncode(v) + close);
}

// Writes changed properties into docProps/core.xml (meta.xml). Without one, a new part is made and registered in the package.
bool ChangeProps(bool odt, zipw::ZipReader& zr, const std::wstring& metaName, const std::string& metaXml, const std::wstring* props, const std::wstring* was,
                 bool clear, Modified& changed, std::vector<std::pair<std::wstring, std::string>>& added, std::wstring& err) {
    bool propsChanged = clear;
    for (int i = 0; i < kNumProps; ++i) if (props[i] != was[i]) propsChanged = true;
    if (propsChanged && !metaName.empty()) {
        if (metaXml.find("<!--") != metaXml.npos || metaXml.find("<![CDATA[") != metaXml.npos) {
            err = L"open this document in its owning app to edit complex metadata"; return false;
        }
        std::string x = metaXml;
        const char* root = odt ? "</office:meta>" : "</cp:coreProperties>";
        for (int i = 0; i < kNumProps; ++i) {
            const char* tag = odt ? kProps[i].odf : kProps[i].ooxml;
            if (props[i] != was[i] || (i == 2 && clear)) SetElem(x, tag, props[i], root);
        }
        if (clear) {
            SetElem(x, odt ? "dc:creator" : "cp:lastModifiedBy", L"", root);
            if (odt) SetElem(x, "meta:initial-creator", L"", root);
        }
        for (int i = 0; i < kNumProps; ++i) {
            auto tag = odt ? kProps[i].odf : kProps[i].ooxml;
            if (tag && props[i] != was[i] && GetElem(x, tag) != props[i]) {
                err = L"open this document in its owning app to change these properties"; return false;
            }
        }
        changed[metaName] = std::move(x);
    }
    // No properties part yet: create one and register it (content types + package relationship / manifest).
    bool createMeta = propsChanged && metaName.empty();
    std::wstring vals[kNumProps];
    for (int i = 0; i < kNumProps; ++i) vals[i] = props[i];
    if (createMeta) {
        std::string x;
        if (odt) {
            x = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<office:document-meta xmlns:office=\"urn:oasis:names:tc:opendocument:xmlns:office:1.0\" "
                "xmlns:meta=\"urn:oasis:names:tc:opendocument:xmlns:meta:1.0\" xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
                "office:version=\"1.2\"><office:meta>";
            for (int i = 0; i < kNumProps; ++i)
                if (kProps[i].odf && !vals[i].empty()) x += std::string("<") + kProps[i].odf + ">" + XmlEncode(vals[i]) + "</" + kProps[i].odf + ">";
            x += "</office:meta></office:document-meta>";
            added.push_back({L"meta.xml", x});
        } else {
            x = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\r\n<cp:coreProperties "
                "xmlns:cp=\"http://schemas.openxmlformats.org/package/2006/metadata/core-properties\" "
                "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" xmlns:dcterms=\"http://purl.org/dc/terms/\" "
                "xmlns:dcmitype=\"http://purl.org/dc/dcmitype/\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">";
            for (int i = 0; i < kNumProps; ++i)
                if (!vals[i].empty()) x += std::string("<") + kProps[i].ooxml + ">" + XmlEncode(vals[i]) + "</" + kProps[i].ooxml + ">";
            x += "</cp:coreProperties>";
            added.push_back({L"docProps/core.xml", x});
        }
    }
    auto& e = err;
    if (createMeta) {
        // patch the package index so the new part is found
        auto patch = [&](const wchar_t* name, const char* closeTag, const std::string& ins) {
            for (auto& en : zr.Entries()) {
                if (en.name != name) continue;
                std::string x;
                if (!zr.ExtractToMemory(en, x, e)) return false;
                if (x.find("rIdPlutoCore") != x.npos || x.find(odt ? "meta.xml" : "docProps/core.xml") != x.npos ||
                    (en.name == L"_rels/.rels" && x.find("metadata/core-properties") != x.npos)) {
                    e = L"existing package registration needs the owning app"; return false;
                }
                size_t at = x.rfind(closeTag);
                if (at == std::string::npos) { e = L"unsupported package index in " + en.name; return false; }
                x.insert(at, ins);
                changed[name] = x;
                return true;
            }
            e = L"missing package index: " + std::wstring(name); return false;
        };
        if (odt) {
            if (!patch(L"META-INF/manifest.xml", "</manifest:manifest>",
                  "<manifest:file-entry manifest:full-path=\"meta.xml\" manifest:media-type=\"text/xml\"/>")) return false;
        } else {
            if (!patch(L"[Content_Types].xml", "</Types>",
                  "<Override PartName=\"/docProps/core.xml\" ContentType=\"application/vnd.openxmlformats-package.core-properties+xml\"/>")) return false;
            if (!patch(L"_rels/.rels", "</Relationships>",
                  "<Relationship Id=\"rIdPlutoCore\" Type=\"http://schemas.openxmlformats.org/package/2006/relationships/metadata/core-properties\" Target=\"docProps/core.xml\"/>")) return false;
        }
    }
    return true;
}
