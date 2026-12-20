// SpreadsheetML needs two coordinate systems: the original byte ranges
// and the logical cells which may point to the same <si>. Keep the former
// immutable. Duplicate only displayed text, within a workbook-wide budget.
struct SheetTags {
    std::string_view xml, tag, name;
    size_t begin = 0, next = 0;
    bool closing = false, empty = false, unsupported = false;

    std::string_view Attr(std::string_view key) const {
        auto [i, n] = AttributeSpan(tag, key);
        return i == tag.npos ? std::string_view{} : tag.substr(i, n);
    }
    static unsigned Number(std::string_view value) {
        unsigned n = 0;
        if (value.empty() || value.size() > 9) return UINT_MAX;
        for (char c : value) {
            if (c < '0' || c > '9') return UINT_MAX;
            n = n * 10 + (c - '0');
        }
        return n;
    }
    bool Read() {
        for (;;) {
            begin = xml.find('<', next);
            if (begin == xml.npos) return false;
            auto tail = xml.substr(begin);
            if (tail.starts_with("<!--") || tail.starts_with("<?") || tail.starts_with("<![CDATA[")) {
                auto end = tail.starts_with("<!--") ? std::string_view("-->") : tail.starts_with("<?") ? "?>" : "]]>";
                auto last = xml.find(end, begin + 2);
                if (last == xml.npos) return false;
                if (end == "]]>") unsupported = true;
                next = last + end.size();
                continue;
            }
            char quote = 0;
            size_t i = begin + 1;
            for (; i < xml.size(); ++i) {
                char c = xml[i];
                if (quote) { if (c == quote) quote = 0; }
                else if (c == '\'' || c == '"') quote = c;
                else if (c == '>') break;
            }
            if (i == xml.size()) return false;
            next = i + 1;
            tag = xml.substr(begin, next - begin);
            closing = tag[1] == '/';
            empty = xml[i - 1] == '/';
            size_t start = closing ? 2 : 1;
            name = tag.substr(start, tag.find_first_of(" \t\r\n/>", start) - start);
            return true;
        }
    }
    static bool Coordinate(std::string_view ref, unsigned& row, unsigned& column) {
        size_t n = 0;
        column = 0;
        while (n < ref.size() && ref[n] >= 'A' && ref[n] <= 'Z') {
            if (n == 3) return false;
            column = column * 26 + (ref[n++] - 'A' + 1);
        }
        row = Number(ref.substr(n));
        return n && column <= 16384 && row >= 1 && row <= 1048576 && ref[n] != '0';
    }
};

bool HasSheetEscape(std::wstring_view text) {
    for (size_t i = 0; (i = text.find(L"_x", i)) != text.npos; ++i) {
        if (i + 6 < text.size() && text[i + 6] == L'_' &&
            text.substr(i + 2, 4).find_first_not_of(L"0123456789ABCDEFabcdef") == text.npos) return true;
    }
    return false;
}

struct WorkbookBudget {
    size_t labels = 0, runs = 0, units = 0;
    bool Take(size_t count) {
        units += count;
        return ++runs <= 200000 && units <= (8u << 20);
    }
};

bool ReadLabel(SheetTags& tags, CellLabel& cell, std::vector<TNode>& runs, WorkbookBudget& budget, Job& job) {
    auto outer = tags.name;
    cell.begin = tags.begin;
    cell.first = runs.size();
    if (!tags.empty) {
        std::vector<std::string_view> parents;
        for (;;) {
            if (job.Cancelled() || !tags.Read()) return false;
            if (tags.closing) {
                if (parents.empty()) { if (tags.name != outer) return false; break; }
                parents.pop_back();
                continue;
            }
            if (tags.name == "rPh" || tags.name == "phoneticPr" || tags.name == "extLst") cell.locked = true;
            if (tags.name == "t" && !tags.empty) {
                auto end = tags.xml.find('<', tags.next);
                if (end == tags.xml.npos || !tags.xml.substr(end).starts_with("</t>")) return false;
                if (parents.empty() || (parents.size() == 1 && parents[0] == "r")) {
                    TNode n;
                    n.start = tags.next;
                    n.end = end;
                    n.tagStart = tags.begin;
                    n.text = n.orig = XmlDecode(std::string(tags.xml.substr(tags.next, end - tags.next)));
                    if (!budget.Take(n.text.size())) return false;
                    if (HasSheetEscape(n.text)) cell.locked = true;
                    runs.push_back(std::move(n));
                } else cell.locked = true;
            }
            if (!tags.empty) parents.push_back(tags.name);
        }
    }
    cell.limit = runs.size();
    cell.end = tags.next;
    return true;
}

bool ReadShared(Part& table, WorkbookBudget& budget, Job& job) {
    SheetTags t{table.xml};
    bool sst = false;
    while (t.Read()) {
        if (job.Cancelled()) return false;
        if (t.name == "sst" && !t.closing) {
            sst = true;
            table.tableStart = t.begin;
            table.tableEnd = t.next;
        }
        if (t.closing || t.name != "si") continue;
        if (!sst || table.labels.size() >= 100000) return false;
        CellLabel item;
        if (!ReadLabel(t, item, table.nodes, budget, job)) return false;
        table.labels.push_back(std::move(item));
    }
    return sst && !t.unsupported;
}

bool ReadSheet(Part& part, Part* table, WorkbookBudget& budget, Job& job) {
    struct Range { unsigned top, left, bottom, right; };
    std::vector<Range> ranges;
    SheetTags t{part.xml};
    bool sheet = false, inData = false, rowHidden = false, uncertain = false;
    unsigned line = 0;
    std::set<uint64_t> seen;
    auto restrict = [&](std::string_view ref) {
        size_t split = ref.find(':');
        Range r{};
        if (!SheetTags::Coordinate(ref.substr(0, split), r.top, r.left) ||
            !SheetTags::Coordinate(ref.substr(split == ref.npos ? 0 : split + 1), r.bottom, r.right) ||
            r.top > r.bottom || r.left > r.right) uncertain = true;
        else ranges.push_back(r);
    };
    while (t.Read()) {
        if (job.Cancelled()) return false;
        if (t.name == "worksheet") sheet = true;
        if (t.name == "sheetData") inData = !t.closing && !t.empty;
        if (t.closing) { if (t.name == "row") line = 0; continue; }
        if (t.name == "mergeCell") restrict(t.Attr("ref"));
        if (t.name == "col" && (t.Attr("hidden") == "1" || t.Attr("hidden") == "true")) {
            auto first = t.Number(t.Attr("min")), last = t.Number(t.Attr("max"));
            if (!first || last < first || last > 16384) uncertain = true;
            else ranges.push_back({1, first, 1048576, last});
        }
        if (t.name == "row") {
            line = t.Number(t.Attr("r"));
            rowHidden = t.Attr("hidden") == "1" || t.Attr("hidden") == "true";
        }
        if (!inData || t.name != "c") continue;
        CellLabel cell;
        auto ref = t.Attr("r"), type = t.Attr("t");
        if (!t.Coordinate(ref, cell.row, cell.column) || cell.row != line) uncertain = true;
        if (t.empty) continue;
        if (!seen.insert(uint64_t(cell.row) * 16385 + cell.column).second) uncertain = true;
        if (seen.size() > 300000) return false;
        cell.locked = rowHidden || part.rank == SIZE_MAX || part.label.ends_with(L" (hidden)") ||
                      !t.Attr("cm").empty() || !t.Attr("vm").empty();
        bool label = false, formula = false;
        while (t.Read()) {
            if (job.Cancelled()) return false;
            if (t.closing && t.name == "c") break;
            if (t.closing) continue;
            if (t.name == "f") {
                formula = true;
                if (auto span = t.Attr("ref"); !span.empty()) restrict(span);
            }
            if (t.name == "is" && type == "inlineStr") {
                if (label || !ReadLabel(t, cell, part.nodes, budget, job)) return false;
                label = true;
            }
            if (t.name == "v" && type == "s" && !t.empty) {
                if (label || !table) return false;
                cell.begin = t.next;
                cell.end = t.xml.find('<', t.next);
                if (cell.end == t.xml.npos || !t.xml.substr(cell.end).starts_with("</v>")) return false;
                cell.shared = t.Number(t.xml.substr(cell.begin, cell.end - cell.begin));
                if (cell.shared >= table->labels.size()) return false;
                auto& entry = table->labels[cell.shared];
                ++entry.uses;
                cell.locked |= entry.locked;
                cell.first = part.nodes.size();
                for (size_t i = entry.first; i < entry.limit; ++i) {
                    if (!budget.Take(table->nodes[i].text.size())) return false;
                    part.nodes.push_back(table->nodes[i]);
                }
                cell.limit = part.nodes.size();
                label = true;
            }
        }
        if (!label) continue;
        if (++budget.labels > 100000) return false;
        cell.locked |= formula;
        cell.address.assign(ref.begin(), ref.end());
        part.labels.push_back(std::move(cell));
    }
    if (!sheet || t.unsupported) return false;
    // Bound work on sheets with many merged regions. Never assume an
    // unchecked cell is independent just because the sheet is complex.
    if (ranges.size() > 8000000 / std::max<size_t>(part.labels.size(), 1)) uncertain = true;
    for (size_t i = 0; i < part.labels.size(); ++i) {
        if (job.Cancelled()) return false;
        auto& c = part.labels[i];
        if (!uncertain && !c.locked) for (auto& r : ranges) {
            if (r.top <= c.row && c.row <= r.bottom && r.left <= c.column && c.column <= r.right) {
                c.locked = true; break;
            }
        }
        for (size_t k = c.first; k < c.limit; ++k) {
            part.nodes[k].para = int(i);
            part.nodes[k].locked = uncertain || c.locked;
        }
    }
    return true;
}

bool IndexWorkbook(std::vector<Part>& parts, Job& job, std::wstring& e, bool unmapped) {
    WorkbookBudget budget;
    Part* table = nullptr;
    e = L"This workbook has unsupported or oversized cell mappings. Use the spreadsheet app.";
    for (auto& part : parts) if (part.name == L"xl/sharedStrings.xml") {
        table = &part;
        if (!ReadShared(part, budget, job)) return false;
    }
    for (auto& part : parts)
        if (&part != table && !ReadSheet(part, table, budget, job)) return false;
    // Search by sheet cell, never once more by the shared string table.
    if (table) {
        std::vector<TNode>().swap(table->nodes);
        auto end = table->xml.find('>', table->tableStart);
        auto head = std::string_view(table->xml).substr(table->tableStart, end - table->tableStart);
        size_t count = 0;
        for (const auto& item : table->labels) count += item.uses;
        for (auto attribute : {"count", "uniqueCount"}) {
            auto [offset, n] = AttributeSpan(head, attribute);
            if (offset != head.npos && SheetTags::Number(head.substr(offset, n)) !=
                (std::string_view(attribute) == "count" ? count : table->labels.size())) unmapped = true;
        }
        for (auto& part : parts) {
            if (&part == table) continue;
            for (auto& cell : part.labels) if (cell.shared != SIZE_MAX) {
                cell.uses = table->labels[cell.shared].uses;
                if (unmapped) for (size_t k = cell.first; k < cell.limit; ++k) part.nodes[k].locked = true;
            }
        }
    }
    e.clear();
    return true;
}

bool WriteWorkbook(const std::vector<Part>& parts, Modified& changed, Job& job, std::wstring& e) {
    const Part* table = nullptr;
    for (const auto& part : parts) if (part.name == L"xl/sharedStrings.xml") table = &part;
    // Single-use entries keep their index. A shared rich string is copied
    // with all run styles, and only the edited cell receives its new index.
    std::map<size_t, std::string> single;
    std::map<std::string, size_t> clones;
    std::string added;
    size_t delta = 0;
    e = L"Cannot safely update these workbook labels. Reduce the selection or reopen the file.";
    for (const auto& part : parts) {
        if (!part.changes) continue;
        std::string sheet;
        size_t at = 0;
        for (const auto& c : part.labels) {
            if (job.Cancelled()) return false;
            bool edited = false;
            for (size_t i = c.first; i < c.limit; ++i) {
                const auto& n = part.nodes[i];
                if (n.text == n.orig) continue;
                if (n.locked || HasSheetEscape(n.text) || n.text.size() > 32767) return false;
                edited = true;
            }
            if (!edited) continue;
            size_t characters = 0;
            for (size_t i = c.first; i < c.limit; ++i) characters += part.nodes[i].text.size();
            if (characters > 32767 || c.begin < at || c.end > part.xml.size()) return false;
            std::string value;
            if (c.shared == SIZE_MAX) {
                value = Rebuild(part, part.nodes, c.first, c.limit, c.begin, c.end);
            } else {
                if (!table || c.shared >= table->labels.size()) return false;
                auto& s = table->labels[c.shared];
                auto xml = Rebuild(*table, part.nodes, c.first, c.limit, s.begin, s.end);
                if (s.uses == 1) {
                    if (!single.emplace(c.shared, std::move(xml)).second) return false;
                    continue;
                }
                auto [it, fresh] = clones.emplace(xml, table->labels.size() + clones.size());
                if (fresh) {
                    delta += xml.size();
                    if (delta > (16u << 20)) return false;
                    added += xml;
                }
                value = std::to_string(it->second);
            }
            sheet.append(part.xml, at, c.begin - at);
            sheet += value;
            at = c.end;
        }
        if (at) {
            sheet.append(part.xml, at);
            if (sheet.size() > (32u << 20)) return false;
            changed[part.name] = std::move(sheet);
        }
    }
    if (table && (!added.empty() || !single.empty())) {
        std::string result;
        size_t at = 0;
        if (!added.empty()) {
            std::string tag = table->xml.substr(table->tableStart, table->tableEnd - table->tableStart);
            auto [offset, length] = AttributeSpan(tag, "uniqueCount");
            // Total reference count is unchanged. uniqueCount denotes the
            // number of table entries and is optional in SpreadsheetML.
            if (offset != tag.npos) tag.replace(offset, length, std::to_string(table->labels.size() + clones.size()));
            result.assign(table->xml, 0, table->tableStart);
            result += tag;
            at = table->tableEnd;
        }
        for (const auto& [id, replacement] : single) {
            if (job.Cancelled()) return false;
            const auto& item = table->labels[id];
            if (item.begin < at) return false;
            result.append(table->xml, at, item.begin - at);
            result += replacement;
            at = item.end;
        }
        if (!added.empty()) {
            auto end = table->labels.back().end;
            if (end < at) return false;
            result.append(table->xml, at, end - at);
            result += added;
            at = end;
        }
        result.append(table->xml, at);
        if (result.size() > (32u << 20)) return false;
        changed[table->name] = std::move(result);
    }
    e.clear();
    return true;
}
