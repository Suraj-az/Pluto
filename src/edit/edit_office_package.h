// Office package checks. All XML parsing and ZIP access happen on the job
// thread. Internal links are package paths, never filesystem or network paths.
struct PackagePolicy {
    bool macros = false, signatures = false, readOnlyFile = false, protectedContent = false;
    bool CopyOnly() const { return macros || signatures || readOnlyFile || protectedContent; }
    std::wstring Message() const {
        std::wstring warning;
        if (protectedContent) warning = L"Protected document. Read only. Use the original app to edit. ";
        if (macros) warning += L"Macro content may be present. Pluto does not run macros. ";
        if (signatures) warning += L"Signature content detected. Editing can invalidate a signature. ";
        if (readOnlyFile) warning += L"The original file is read-only. ";
        if (CopyOnly() && !protectedContent) warning += L"Save to a new file.";
        return warning;
    }
    bool Inspect(const std::string& xml, Job& job) {
        return ValidXml(xml, [&](IXmlReader* r, std::wstring_view name) {
            if (name == L"documentProtection") {
                auto value = ToLower(Attr(r, L"w:enforcement"));
                if (value != L"0" && value != L"false" && value != L"off") protectedContent = true;
            } else if (name == L"workbookProtection") {
                // Some writers add <workbookProtection/> to every plain workbook.
                UINT count = 0;
                if (FAILED(r->GetAttributeCount(&count)) || count) protectedContent = true;
            } else if (name == L"sheetProtection" ||
                       name == L"modifyVerifier" || name == L"writeProtection" || name == L"fileSharing" ||
                       name == L"document-protection" || name == L"protection-key" ||
                       (name == L"section" && Attr(r, L"text:protected") == L"true")) {
                protectedContent = true;
            }
            return !job.Cancelled();
        });
    }
};

using PartNames = std::set<std::wstring>;
using Modified = std::map<std::wstring, std::string>;

bool InternalTarget(const PartNames& names, const std::wstring& owner, std::wstring target) {
    if (target.empty() || target.find_first_of(L"\\:") != target.npos) return false;
    if (auto at = target.find_first_of(L"#?"); at != target.npos) target.resize(at);
    if (target.empty()) return !owner.empty() && names.contains(owner);
    std::wstring path;
    if (target.front() == L'/') target.erase(0, 1);
    else path = owner.substr(0, owner.find_last_of(L'/') + 1);
    for (size_t i = 0; i < target.size();) {
        auto end = target.find(L'/', i);
        auto segment = target.substr(i, end - i);
        if (segment == L"..") {
            if (path.empty()) return false;
            path.pop_back();
            path.resize(path.find_last_of(L'/') + 1);
        } else if (segment != L".") {
            if (segment.empty()) return false;
            path += segment;
            if (end != target.npos) path += L"/";
        }
        if (end == target.npos) break;
        i = end + 1;
    }
    if (names.contains(path)) return true;
    // A space may be escaped in a relationship and literal in the ZIP.
    for (size_t i = 0; (i = path.find(L"%20", i)) != path.npos; ++i) path.replace(i, 3, L" ");
    return names.contains(path);
}

bool CheckIndex(const std::wstring& part, const std::string& data, const PartNames& names,
                const std::wstring& mainPart, Job& job) {
    bool types = part == L"[Content_Types].xml", manifest = part == L"META-INF/manifest.xml";
    bool root = false, document = false;
    std::wstring owner;
    if (!types && !manifest && part != L"_rels/.rels") {
        size_t marker = part.rfind(L"_rels/");
        if (marker == part.npos || (marker && part[marker - 1] != L'/')) return false;
        owner = part.substr(0, marker) + part.substr(marker + 6);
        if (owner.size() <= 5) return false;
        owner.resize(owner.size() - 5);
        if (!names.contains(owner)) return false;
    }
    PartNames ids;
    bool valid = ValidXml(data, [&](IXmlReader* r, std::wstring_view tag) {
        if (job.Cancelled()) return false;
        if (!root) {
            root = tag == (types ? L"Types" : manifest ? L"manifest" : L"Relationships");
            return root;
        }
        if (types) {
            if (tag != L"Override") return true;
            auto path = Attr(r, L"PartName");
            if (path == L"/" + mainPart) document = true;
            return !Attr(r, L"ContentType").empty() && path.starts_with(L"/") && ids.insert(path).second &&
                   InternalTarget(names, {}, path);
        }
        if (manifest) {
            if (tag != L"file-entry") return true;
            auto path = Attr(r, L"manifest:full-path");
            if (path == L"content.xml") document = true;
            return !path.empty() && ids.insert(path).second && (path.ends_with(L"/") || InternalTarget(names, {}, path));
        }
        if (tag != L"Relationship") return false;
        auto id = Attr(r, L"Id"), type = Attr(r, L"Type"), target = Attr(r, L"Target"), mode = Attr(r, L"TargetMode");
        if (id.empty() || type.empty() || target.empty() || !ids.insert(id).second) return false;
        if (mode == L"External") return true;
        if (!mode.empty() && mode != L"Internal") return false;
        if (owner.empty() && type.ends_with(L"/officeDocument")) {
            if (document || (target != mainPart && target != L"/" + mainPart && target != L"./" + mainPart)) return false;
            document = true;
        }
        return InternalTarget(names, owner, target);
    });
    return valid && root && (!owner.empty() || document);
}

// Reopen the finished stage, before the shared editor can publish it. Validate
// all relationships and compare edited XML to the exact requested bytes. Raw
// media stays compressed. Tests independently compare those compressed streams.
bool VerifyDocument(const std::wstring& path, const zipw::ZipReader& source, const Modified& changes,
                    const std::vector<std::pair<std::wstring, std::string>>& added, Kind kind, Job& job, std::wstring& err) {
    bool odt = kind == Kind::Odt;
    std::wstring mainPart = kind == Kind::Word ? L"word/document.xml" : kind == Kind::Excel ? L"xl/workbook.xml" :
                            kind == Kind::Slides ? L"ppt/presentation.xml" : L"content.xml";
    zipw::ZipReader saved;
    if (!saved.Open(path, err)) return false;
    const auto& entries = saved.Entries();
    const auto& original = source.Entries();
    PartNames names;
    err = L"The saved package has an unexpected part list. Keep the original.";
    if (entries.size() != original.size() + added.size()) return false;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& item = entries[i];
        if (!names.insert(item.name).second || (item.flags & 1)) return false;
        if (i >= original.size()) {
            if (item.name != added[i - original.size()].first) return false;
        } else {
            const auto& old = original[i];
            if (item.name != old.name) return false;
            if (!changes.contains(item.name) && (item.crc != old.crc || item.method != old.method ||
                item.csize != old.csize || item.usize != old.usize)) return false;
        }
    }
    if (odt ? !names.contains(L"META-INF/manifest.xml") :
        (!names.contains(L"[Content_Types].xml") || !names.contains(L"_rels/.rels"))) return false;
    uint64_t total = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (job.Cancelled()) return false;
        const auto& item = entries[i];
        const auto& name = item.name;
        bool index = odt ? name == L"META-INF/manifest.xml" : name.ends_with(L".rels") || name == L"[Content_Types].xml";
        auto found = changes.find(name);
        const std::string* expected = i >= original.size() ? &added[i - original.size()].second :
                                      found != changes.end() ? &found->second : nullptr;
        if (!index && !expected) continue;
        err = L"Could not verify " + name + L". Check the document in its original app.";
        std::string data;
        if (item.csize > (40u << 20) || item.usize > (32u << 20) || (total += item.usize) > (96u << 20)) return false;
        if (!saved.ExtractToMemory(item, data, err, 32u << 20)) return false;
        if (expected && data != *expected) return false;
        if (index && !CheckIndex(name, data, names, mainPart, job)) return false;
    }
    err.clear();
    return true;
}
