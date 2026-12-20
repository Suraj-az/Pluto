// The same XmlLite reader walks navigation and relationship records. It never
// follows external resources or opens the document in an automation server.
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

struct Passage { unsigned part, first, limit; };
struct Outline {
    std::vector<Passage> rows;
    std::vector<size_t> sections;
    size_t chars = 0;
};

// Presentation order is independent of the numeric suffix of slideN.xml.
void OrderParts(zipw::ZipReader& zr, Kind kind, std::vector<Part>& parts) {
    bool book = kind == Kind::Excel;
    if (!book && kind != Kind::Slides) return;
    std::wstring dir = book ? L"xl/" : L"ppt/", main = book ? L"workbook.xml" : L"presentation.xml";
    std::map<std::wstring, std::wstring> links;
    std::map<std::wstring, std::pair<size_t, std::wstring>> order;
    for (bool rel : {true, false}) {
        auto name = rel ? dir + L"_rels/" + main + L".rels" : dir + main;
        for (const auto& ent : zr.Entries()) if (ent.name == name) {
            std::string xml;
            std::wstring why;
            if (!zr.ExtractToMemory(ent, xml, why, 4u << 20)) return;
            if (!ValidXml(xml, [&](IXmlReader* r, std::wstring_view tag) {
                if (rel && tag == L"Relationship" && Attr(r, L"TargetMode") != L"External") {
                    auto target = Attr(r, L"Target");
                    if (!target.empty()) links[Attr(r, L"Id")] = target[0] == '/' ? target.substr(1) : dir + target;
                } else if (!rel && tag == (book ? L"sheet" : L"sldId")) {
                    auto link = links.find(Attr(r, L"r:id"));
                    if (link != links.end()) {
                        size_t n = order.size() + 1;
                        auto label = book ? Attr(r, L"name") : Format(L"Slide %zu", n);
                        if (book && ToLower(Attr(r, L"state")).ends_with(L"hidden")) label += L" (hidden)";
                        order.emplace(link->second, std::make_pair(n, label.substr(0, 128)));
                    }
                }
                return true;
            })) return;
        }
    }
    for (auto& part : parts) if (auto it = order.find(part.name); it != order.end()) {
        part.rank = it->second.first;
        part.label = it->second.second;
    }
    std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.rank < b.rank; });
}

// A slide's relationship, not the number in the notes filename, tells us
// which speaker notes belong to it. Do not edit unplaced or shared notes.
void MapNotes(zipw::ZipReader& zr, std::vector<Part>& parts, Job& job) {
    std::map<std::wstring, const zipw::ZEntry*> links;
    for (auto& entry : zr.Entries())
        if (entry.name.starts_with(L"ppt/slides/_rels/") && entry.name.ends_with(L".rels"))
            links.emplace(entry.name, &entry);
    std::map<std::wstring, size_t> owners;
    size_t budget = 16u << 20;
    bool complete = true;
    for (auto& slide : parts) {
        if (job.Cancelled()) return;
        if (!slide.name.starts_with(L"ppt/slides/") || slide.rank == SIZE_MAX) continue;
        auto ordinal = slide.rank;
        slide.rank = 2 * ordinal;
        auto it = links.find(L"ppt/slides/_rels/" + slide.name.substr(11) + L".rels");
        if (it == links.end()) continue;
        std::string xml;
        std::wstring error, reference;
        if (it->second->usize > budget || !zr.ExtractToMemory(*it->second, xml, error, 2u << 20)) {
            complete = false; continue;
        }
        budget -= xml.size();
        bool ok = ValidXml(xml, [&](IXmlReader* reader, std::wstring_view tag) {
            if (job.Cancelled()) return false;
            if (tag != L"Relationship" || !Attr(reader, L"Type").ends_with(L"/notesSlide")) return true;
            if (!reference.empty() || Attr(reader, L"TargetMode") == L"External") return false;
            auto link = Attr(reader, L"Target");
            if (link.starts_with(L"../notesSlides/")) reference = L"ppt/" + link.substr(3);
            else if (link.starts_with(L"/ppt/notesSlides/")) reference = link.substr(1);
            else return false;
            return true;
        });
        if (!ok) { complete = false; continue; }
        if (!reference.empty() && !owners.emplace(reference, ordinal).second) owners[reference] = 0;
    }
    for (auto& part : parts) {
        if (part.name.starts_with(L"ppt/notesSlides/") && complete) {
            auto it = owners.find(part.name);
            if (it != owners.end() && it->second) {
                part.rank = 2 * it->second + 1;
                part.label = Format(L"Notes for slide %zu", it->second);
            }
        }
        if (part.rank == SIZE_MAX) {
            part.label = L"Unmapped · " + part.name;
            for (auto& n : part.nodes) n.locked = true;
        }
    }
    std::stable_sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.rank < b.rank; });
}

bool IndexPassages(const std::vector<Part>& parts, Outline& out, Job& job, Section section = Section::All, size_t sheet = SIZE_MAX) {
    for (unsigned i = 0; i < parts.size(); ++i) {
        if (sheet != SIZE_MAX && sheet != i) continue;
        const Part& part = parts[i];
        const auto& nodes = part.nodes;
        if (part.name.starts_with(L"ppt/") && section != Section::All &&
            (part.name.starts_with(L"ppt/notesSlides/") ? Section::Notes : Section::Body) != section) continue;
        bool first = true;
        for (unsigned j = 0; j < nodes.size();) {
            if (job.Cancelled()) return false;
            unsigned start = j;
            bool visible = false;
            do {
                const auto& t = nodes[j++].text;
                out.chars += t.size();
                visible |= t.find_first_not_of(L" \r\n\t") != t.npos;
            } while (j < nodes.size() && nodes[j].para == nodes[start].para);
            if (!visible || (section != Section::All && nodes[start].section != section)) continue;
            if (first || nodes[start].heading) out.sections.push_back(out.rows.size());
            out.rows.push_back({i, start, j});
            first = false;
        }
        if (first && part.rank != SIZE_MAX && !part.name.starts_with(L"ppt/notesSlides/")) {
            out.sections.push_back(out.rows.size());
            out.rows.push_back({i, 0, 0});
        }
    }
    return true;
}
