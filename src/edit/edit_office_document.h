// XML has already passed XmlLite validation. Keep original UTF-8 byte
// positions for the writer. Never serialize a complete part to change text.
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

bool DocumentRuns(Part& part, Kind kind, Job& job) {
    bool odt = kind == Kind::Odt, slides = kind == Kind::Slides;
    bool notes = part.name.starts_with(L"ppt/notesSlides/");
    std::set<uint32_t> shapes, ambiguous;
    const std::string_view xml(part.xml);
    struct Frame {
        std::string_view tag;
        Section section = Section::Body;
        bool paragraph = false, heading = false, locked = false, container = false;
        bool skip = false, body = false, speaker = false;
        uint32_t shape = 0;
    };
    Frame base;
    if (part.name.starts_with(L"word/header")) base.section = Section::Header;
    if (part.name.starts_with(L"word/footer")) base.section = Section::Footer;
    if (part.name == L"word/footnotes.xml" || part.name == L"word/endnotes.xml") base.section = Section::Notes;
    if (odt) base.section = Section::Unknown;
    if (notes) base.section = Section::Notes;
    std::vector<Frame> stack{base};
    int para = 0, fields = 0, tracked = 0;
    auto consume = [&](size_t start, size_t end, size_t tagStart) {
        const auto& frame = stack.back();
        if (end <= start || !frame.paragraph || frame.section == Section::Unknown) return;
        if (slides) {
            if (frame.tag != "a:t" || frame.skip || !frame.body || (notes && !frame.speaker)) return;
        } else if (!odt && frame.tag != "w:t") return;
        TNode node;
        node.start = start;
        node.end = end;
        node.tagStart = tagStart;
        node.ooxml = !odt;
        node.heading = frame.heading;
        node.section = frame.section;
        node.shape = frame.shape;
        node.text = node.orig = XmlDecode(part.xml.substr(start, end - start));
        node.para = para;
        node.locked = frame.locked || fields || tracked || !frame.container;
        part.nodes.push_back(std::move(node));
    };
    size_t tagStart = 0;
    for (size_t i = 0; i < xml.size();) {
        if (job.Cancelled()) return false;
        auto open = xml.find('<', i);
        if (open == xml.npos) break;
        consume(i, open, tagStart);
        auto tail = xml.substr(open);
        if (tail.starts_with("<!--") || tail.starts_with("<![CDATA[") || tail.starts_with("<?")) {
            std::string_view end = tail.starts_with("<!--") ? "-->" : tail.starts_with("<?") ? "?>" : "]]>";
            auto pos = xml.find(end, open + 2);
            if (pos == xml.npos) return false;
            i = pos + end.size();
            ++para;
            continue;
        }
        char quote = 0;
        size_t end = open + 1;
        for (; end < xml.size(); ++end) {
            char c = xml[end];
            if (quote) { if (c == quote) quote = 0; }
            else if (c == '\'' || c == '"') quote = c;
            else if (c == '>') break;
        }
        if (end == xml.size()) return false;
        i = end + 1;
        tagStart = open;
        bool closing = xml[open + 1] == '/', empty = xml[end - 1] == '/';
        size_t a = open + (closing ? 2 : 1);
        auto tag = xml.substr(a, xml.find_first_of(" \t\r\n/>", a) - a);
        auto token = xml.substr(open, end - open);
        if (closing) {
            if (stack.size() < 2 || tag != stack.back().tag) return false;
            const auto old = stack.back();
            stack.pop_back();
            if (old.paragraph != stack.back().paragraph || old.section != stack.back().section ||
                old.locked != stack.back().locked || tag == "w:hyperlink" || tag == "text:a") ++para;
            continue;
        }
        Frame f = stack.back();
        const auto parent = f.tag;
        f.tag = tag;
        if (slides) {
            // Only ordinary text runs underneath a mapped text shape.
            // Never follow a chart, OLE object, group, master or field.
            if (tag == "p:grpSp" || tag == "p:graphicFrame" || tag == "p:oleObj" ||
                tag == "mc:AlternateContent" || tag == "a:fld") f.skip = true;
            if (tag == "p:sp") {
                f.shape = 0;
                f.body = f.speaker = false;
                if (parent != "p:spTree") f.skip = true;
            }
            if (tag == "p:cNvPr" && parent == "p:nvSpPr" && !f.skip) {
                auto [offset, n] = AttributeSpan(token, "id");
                auto value = offset == token.npos ? std::string_view{} : token.substr(offset, n);
                if (value.size() <= 10 && value.find_first_not_of("0123456789") == value.npos) {
                    uint64_t id = 0;
                    for (auto c : value) id = id * 10 + c - '0';
                    if (id && id <= UINT32_MAX) {
                        for (auto it = stack.rbegin(); it != stack.rend(); ++it) if (it->tag == "p:sp") {
                            it->shape = uint32_t(id);
                            if (!shapes.insert(it->shape).second) ambiguous.insert(it->shape);
                            break;
                        }
                    }
                }
            }
            if (tag == "p:ph" && parent == "p:nvPr") {
                auto [offset, n] = AttributeSpan(token, "type");
                auto type = offset == token.npos ? std::string_view{} : token.substr(offset, n);
                for (auto it = stack.rbegin(); it != stack.rend(); ++it) if (it->tag == "p:sp") {
                    it->speaker = type == "body";
                    if (type == "sldNum" || type == "dt" || type == "ftr" || type == "hdr" || type == "sldImg")
                        it->skip = true;
                    break;
                }
            }
            if (tag == "p:txBody" && parent == "p:sp") f.body = true;
            if (tag == "a:p") { f.paragraph = true; ++para; }
            if (tag == "a:br" || tag == "a:fld") ++para;
            if (tag == "a:r" && parent != "a:p") f.locked = true;
            f.container = tag == "a:t" && parent == "a:r" && f.shape;
        } else if (!odt) {
            if (tag == "w:p") { f.paragraph = true; f.heading = false; ++para; }
            if (tag == "w:pStyle" && (token.find("Heading") != token.npos || token.find("Title") != token.npos)) {
                for (auto it = stack.rbegin(); it != stack.rend() && it->paragraph; ++it) it->heading = true;
            }
            if (tag == "w:fldChar") {
                auto [offset, length] = AttributeSpan(token, "w:fldCharType");
                auto type = offset == token.npos ? std::string_view{} : token.substr(offset, length);
                if (type == "end") fields = std::max(0, fields - 1);
                else if (type != "separate") ++fields;
                ++para;
            }
            if (tag == "w:ins" || tag == "w:del" || tag == "w:moveFrom" || tag == "w:moveTo" ||
                tag == "w:fldSimple" || tag == "w:sdt" || tag == "w:txbxContent" || tag == "mc:AlternateContent")
                f.locked = true;
            if (f.paragraph && (tag == "w:tab" || tag == "w:br" || tag == "w:cr" || tag == "w:hyperlink" ||
                tag == "w:drawing" || tag == "w:sym" || tag == "w:instrText" || tag == "w:footnoteReference" ||
                tag == "w:endnoteReference")) ++para;
            if (tag == "w:moveFromRangeStart" || tag == "w:moveToRangeStart") ++tracked;
            if (tag == "w:moveFromRangeEnd" || tag == "w:moveToRangeEnd") tracked = std::max(0, tracked - 1);
            if (tag == "w:r" && parent != "w:p" && parent != "w:hyperlink") f.locked = true;
            if (tag == "w:hyperlink" && parent != "w:p") f.locked = true;
            f.container = tag == "w:t" && parent == "w:r";
        } else {
            if (tag == "office:body") f.section = Section::Body;
            if (tag == "style:header" || tag == "style:header-left" || tag == "style:header-first") f.section = Section::Header;
            if (tag == "style:footer" || tag == "style:footer-left" || tag == "style:footer-first") f.section = Section::Footer;
            if (tag == "text:note-body") { f.section = Section::Notes; f.paragraph = false; }
            if (tag == "text:change-start") ++tracked;
            if (tag == "text:change-end") tracked = std::max(0, tracked - 1);
            if (tag == "text:tracked-changes" || tag == "office:annotation" || tag == "text:changed-region" ||
                tag == "text:note-citation" || tag == "text:deletion" || tag == "text:insertion") f.locked = true;
            if (tag == "text:p" || tag == "text:h") {
                ++para;
                f.paragraph = true;
                f.heading = tag == "text:h";
            }
            f.container = tag == "text:p" || tag == "text:h" || tag == "text:span" || tag == "text:a";
            if (f.paragraph && !f.container && tag != "text:note") f.locked = true;
            if (f.paragraph && (empty || tag == "text:a" || tag == "text:note")) ++para;
        }
        if (f.locked != stack.back().locked || f.section != stack.back().section) ++para;
        if (!empty) stack.push_back(f);
    }
    if (!ambiguous.empty()) for (auto& node : part.nodes) if (ambiguous.contains(node.shape)) node.locked = true;
    part.paras = para + 1;
    return stack.size() == 1;
}

// In ODT, runs of literal spaces collapse. Keep ordinary words readable
// and encode only the whitespace that needs an explicit element.
std::string EncodeOdt(const std::wstring& text) {
    std::string out;
    size_t first = 0;
    for (size_t i = 0; i < text.size();) {
        wchar_t c = text[i];
        if (c != L' ' && c != L'\t' && c != L'\n' && c != L'\r') { ++i; continue; }
        size_t end = i + 1;
        if (c == L' ') {
            while (end < text.size() && text[end] == L' ') ++end;
            if (i && end < text.size() && end == i + 1) { i = end; continue; }
        }
        out += XmlEncode(text.substr(first, i - first));
        if (c == L' ') out += "<text:s text:c=\"" + std::to_string(end - i) + "\"/>";
        else if (c == L'\t') out += "<text:tab/>";
        else {
            out += "<text:line-break/>";
            if (c == L'\r' && end < text.size() && text[end] == L'\n') ++end;
        }
        i = first = end;
    }
    out += XmlEncode(text.substr(first));
    return out;
}
