// Console check of the workbook editor's model (edit_sheet_model.h), without a window. tools/test-sheet-editor.py runs it:
//   sheet_check <out folder> <seed> <workbook>...
// For each workbook: random typing, looks, fills, merged cells, inserted and deleted rows and columns; undo it all and compare with the start;
// redo it all and save. The writer opens the saved file again and compares every cell. One line per workbook: OK / SKIP / FAIL.
#include "edit/edit_sheet_model.h"
#include <cstdio>
#include <random>

using namespace glimpse;
using namespace glimpse::edit;
using namespace glimpse::fil::sheet;

namespace {
std::string Print(const SheetModel& m) {   // everything a sheet says
    std::string o;
    for (auto& b : m.Sheets()) {
        const Sheet& s = b->sheet;
        for (int r = 0; r < s.rows; ++r) for (auto c = s.RowBegin(r); c != s.RowEnd(r); ++c) {
            if (c->kind == Cell::Empty && !c->formula && !c->style) continue;
            const Style& y = b->styles[c->style < b->styles.size() ? c->style : 0];
            char n[160];
            snprintf(n, sizeof n, "%d,%d:%d:%.17g:%u.%u.%d%d%d:", r, int(c->col), int(c->kind), c->num, y.fill, y.color, y.bold, y.wrap, y.align);
            o += n + zipw::ToUtf8(b->Text(c->text)) + "|" + zipw::ToUtf8(b->Text(c->formula)) + "|" + zipw::ToUtf8(y.format) + "\n";
        }
        for (auto& x : s.merges) o += "m" + std::to_string(x.r0) + "," + std::to_string(x.c0) + "," + std::to_string(x.r1) + "," + std::to_string(x.c1) + "\n";
        o += "size " + std::to_string(s.rows) + "x" + std::to_string(s.cols) + "\n";
    }
    return o;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) return 2;
    int bad = 0;
    for (int i = 3; i < argc; ++i) {
        const std::wstring path = argv[i], leaf = path.substr(path.find_last_of(L"\\/") + 1);
        auto say = [&](const char* what, const std::wstring& why) { printf("%s %s: %s\n", what, zipw::ToUtf8(leaf).c_str(), zipw::ToUtf8(why).c_str()); fflush(stdout); };
        SheetModel m;
        Job job;
        std::wstring err;
        if (!m.Load(path, job, err)) { say("SKIP", err); continue; }
        if (m.File().readOnly) { say("SKIP", L"protected"); continue; }
        unsigned mix = unsigned(_wtoi(argv[2]));
        for (wchar_t ch : leaf) mix = mix * 31 + ch;
        std::mt19937 rnd(mix);
        auto upTo = [&](int n) { return n <= 0 ? 0 : int(rnd() % unsigned(n)); };
        const std::string start = Print(m);
        std::vector<SheetModel::Step> steps;
        std::string did;
        for (int k = 0; k < 14; ++k) {
            const int s = upTo(int(m.Sheets().size()));
            const Sheet& sh = m.Sheets()[size_t(s)]->sheet;
            const int r = upTo(std::min(sh.rows, 3000) + 3), c = upTo(std::min(sh.cols, 60) + 2);
            SheetModel::Step t;
            const int kind = upTo(10);
            const std::string at = std::to_string(s) + "!" + zipw::ToUtf8(ColName(c)) + std::to_string(r + 1) + " ";
            if (kind < 4) {
                static const wchar_t* typed[] = {L"12.5", L"words & <more>", L"=SUM(A1:B9)*2", L"", L"12%", L"two\nlines", L" spaces ", L"TRUE", L"=IF(A1=\"\",\"none\",A1&\"!\")", L"2027-01-05"};
                const std::wstring w = typed[upTo(10)];
                Typed v = ReadTyped(w, L"", false);
                if (!v.formula.empty() && !m.Check(s, r, c, v.formula).empty()) continue;
                did += "type " + at;
                t = m.Change({{s, r, c, v, -1, {}}});
            } else if (kind < 6) {
                sheetfile::Look l;
                l.has = sheetfile::Look::Bold | sheetfile::Look::Fill | (upTo(2) ? sheetfile::Look::Format | sheetfile::Look::Border : sheetfile::Look::Align | sheetfile::Look::Wrap);
                l.on = l.has; l.fill = 0xFFCC00; l.align = 2; l.format = L"0.000";
                std::vector<SheetModel::Want> w;
                for (int a = r; a < r + 3; ++a) for (int b = c; b < c + 2; ++b) w.push_back({s, a, b, std::nullopt, -1, l});
                did += "look " + at;
                t = m.Change(w);
            } else if (kind == 6) { did += "fill " + at; t = m.Change(m.Fill(s, {r, c, r + 1, c}, {r, c, r + 5, c}, true)); }
            else if (kind == 7) { did += "merge " + at; t = m.Merge(s, {r, c, r + 1, c + 1}, true); }
            else { const bool rows = upTo(2), in = upTo(2); did += std::string(in ? "insert " : "delete ") + (rows ? "row " : "col ") + at; t = m.Apply({s, rows, in, rows ? r : c, 1 + upTo(3)}); }
            if (t) steps.push_back(std::move(t)); else did += "(no) ";
        }
        const std::string end = Print(m);
        for (size_t k = steps.size(); k--;) steps[k].undo();
        const std::string back = Print(m);
        auto differ = [](const std::string& a, const std::string& b) { size_t p = 0; while (p < a.size() && p < b.size() && a[p] == b[p]) ++p; const size_t q = a.rfind('\n', p) + 1; return zipw::FromUtf8(a.substr(p ? q : 0, 160) + " <> " + b.substr(p ? std::min(q, b.size()) : 0, 160)); };
        if (back != start) { ++bad; say("FAIL", L"undo: " + differ(start, back) + L" after " + zipw::FromUtf8(did)); continue; }
        for (auto& t : steps) t.redo();
        const std::string again = Print(m);
        if (again != end) { ++bad; say("FAIL", L"redo: " + differ(end, again) + L" after " + zipw::FromUtf8(did)); continue; }
        const std::wstring out = std::wstring(argv[1]) + L"\\" + leaf;
        if (!m.Save(out, job, err)) {
            for (size_t s = 0; s < m.Sheets().size() && err.starts_with(L"Could not verify "); ++s) {   // what does it say there?
                Book b;
                b.edit = true;
                std::wstring why;
                const size_t bang = err.rfind(L'!');
                int r = 0, c = 0;
                if (bang == err.npos || err.substr(17, bang - 17) != m.Sheets()[0]->names[s] || !ParseRef(zipw::ToUtf8(err.substr(bang + 1, err.find(L'.', bang) - bang - 1)), r, c)) continue;
                ReadXlsx(out, s, b, why, [] { return false; });
                auto text = [&](const Book& k) { const Cell* x = k.sheet.At(r, c); return x ? Format(L"[%d %.17g %s %s]", x->kind, x->num, k.Text(x->text).c_str(), k.Text(x->formula).c_str()) : std::wstring(L"[-]"); };
                err += L" screen " + text(*m.Sheets()[s]) + L" file " + text(b);
            }
            ++bad; say("FAIL", L"save: " + err + L" after " + zipw::FromUtf8(did));
            continue;
        }
        say("OK", zipw::FromUtf8(did));
    }
    return bad ? 1 : 0;
}
