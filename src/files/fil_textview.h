// Pluto "files" module - what the views of formatted text have in common: selection across paragraphs and cells, copying, finding.
#pragma once
#include "fil_flow.h"
#include "core/keymap.h"
#include "docs/doc_common.h"
#include "ui/ui.h"

namespace glimpse::fil::page {

using docs::FindBar;
using docs::FindMatch;

class TextView : public Previewer {
public:
    using Previewer::Previewer;
    bool WantsKey(UINT vk) override { return find_ && find_->WantsKey(vk); }
    bool OnChar(wchar_t ch) override { return find_ && find_->OnChar(ch); }

protected:
    struct Pos { int leaf = 0; uint32_t at = 0; auto operator<=>(const Pos&) const = default; };
    enum class Sep : uint8_t { None, Paragraph, Line, Cell, Row };   // what divides a paragraph from the one before it
    struct Leaf { const Block* b; int item; Sep sep; };

    virtual int FirstOnScreen() = 0;   // the first paragraph there
    virtual void Show() = 0;           // brings matches_[cur_] into view

    // A paragraph for SayContent; the cells of a table's row make one line. first: the first one on screen.
    void SayLeaf(int leaf, bool first, std::vector<std::wstring>& lines) const {
        if (leaf < 0 || size_t(leaf) >= leaves_.size()) return;
        const Leaf& l = leaves_[size_t(leaf)];
        std::wstring t = l.b->text.substr(0, 2000);
        for (size_t p = 0; (p = t.find(L'\xFFFC', p)) != std::wstring::npos;) t.replace(p, 1, L"[picture]");
        if (!l.b->label.empty()) t = l.b->label + L" " + t;
        if (l.sep == Sep::Cell && !first && !lines.empty() && lines.back().size() < 2000) lines.back() += L", " + t;
        else docs::Say(lines, t);
    }

    // ---------------------------------------------------------------- the paragraphs in reading order
    void Walk(Block& b, int item, Sep sep, std::vector<Table>& tables) {
        if (b.kind == Block::Rule) return;
        if (b.kind != Block::Grid) { b.leaf = int(leaves_.size()); leaves_.push_back({&b, item, sep}); return; }
        if (b.table < 0 || size_t(b.table) >= tables.size()) return;
        Table& t = tables[size_t(b.table)];
        for (size_t r = 0; r < t.rows.size(); ++r) WalkRow(t, r, item, r ? Sep::Row : sep, tables);
    }
    void WalkRow(Table& t, size_t r, int item, Sep sep, std::vector<Table>& tables) {
        for (size_t c = 0; c < t.rows[r].cells.size(); ++c) {
            bool first = true;
            for (auto& b : t.rows[r].cells[c].blocks) { Walk(b, item, first ? (c ? Sep::Cell : sep) : Sep::Line, tables); first = false; }
        }
    }
    void SelectWord(Pos p) {
        const std::wstring& t = leaves_[size_t(p.leaf)].b->text;
        uint32_t a = std::min<uint32_t>(p.at, uint32_t(t.size())), e = a;
        auto word = [](wchar_t c) { return iswalnum(c) || c == L'_' || c == L'\'' || (c > 0x2000 && c != 0xFFFC); };
        if (a > 0 && (a == t.size() || !word(t[a])) && word(t[a - 1])) e = --a;
        while (a > 0 && word(t[a - 1])) --a;
        while (e < t.size() && word(t[e])) ++e;
        if (e == a && e < t.size()) ++e;
        anchor_ = {p.leaf, a};
        focus_ = {p.leaf, e};
    }
    bool TextKey(UINT vk, bool ctrl, bool shift) {
        if (find_ && find_->IsOpen() && find_->OnKey(vk, ctrl, shift)) return true;
        if (keys::Is(L"doc.find", vk, ctrl, shift)) { if (find_ && find_->Focused()) find_->Close(); else OpenFind(); return true; }
        const bool next = keys::Is(L"doc.find_next", vk, ctrl, shift), prev = keys::Is(L"doc.find_prev", vk, ctrl, shift);
        if (next || prev) { if (!find_ || !find_->IsOpen()) OpenFind(); else Step(prev ? -1 : 1); return true; }
        if (keys::Is(L"doc.select_all", vk, ctrl, shift)) { SelectAll(); return true; }
        if (Selected() && keys::Is(L"doc.copy", vk, ctrl, shift)) { Copy(); return true; }   // nothing selected: the host copies the file
        return false;
    }

    // ---------------------------------------------------------------- selection
    bool Selected() const { return anchor_ != focus_; }
    void SelectAll() { if (leaves_.empty()) return; anchor_ = {}; focus_ = {int(leaves_.size()) - 1, uint32_t(leaves_.back().b->text.size())}; host.Invalidate(); }
    void Marks(const Block& b, const Theme& th, std::vector<Span>& out) const {
        for (auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{b.leaf, 0, 0}); it != matches_.end() && it->item == b.leaf; ++it) {
            const bool now = cur_ >= 0 && &*it == &matches_[size_t(cur_)];
            out.push_back({it->pos, it->pos + it->len, now ? th.findCurrent : th.findHit, now});
        }
        const Pos a = std::min(anchor_, focus_), z = std::max(anchor_, focus_);
        if (a == z || b.leaf < a.leaf || b.leaf > z.leaf) return;
        out.push_back({b.leaf == a.leaf ? a.at : 0, b.leaf == z.leaf ? z.at : uint32_t(b.text.size()), ui::WithAlpha(th.accent, th.dark ? 0.38f : 0.3f)});
    }
    std::wstring SelectedText() const {
        const Pos a = std::min(anchor_, focus_), z = std::max(anchor_, focus_);
        std::wstring o;
        if (a == z) return o;
        for (int i = a.leaf; i <= z.leaf && o.size() < 30u << 20; ++i) {
            const Leaf& l = leaves_[size_t(i)];
            const uint32_t from = i == a.leaf ? a.at : 0, to = i == z.leaf ? z.at : uint32_t(l.b->text.size());
            if (i > a.leaf) o += l.sep == Sep::Cell ? L"\t" : l.sep == Sep::Line ? L" " : L"\r\n";
            if (!from && to && !l.b->label.empty()) o += l.b->label + L"\t";
            for (uint32_t k = from; k < to; ++k) if (const wchar_t c = l.b->text[k]; c == L'\n') o += L"\r\n"; else if (c != 0xFFFC) o += c;
        }
        return o;
    }
    void Copy() {
        const std::wstring t = SelectedText();
        if (TestDump()) Out(L"doc copied = %zu characters\ndoc copy = %s", t.size(), Flat(t).c_str());
        if (!t.empty()) CopyText(host.Window(), t);
    }

    // ---------------------------------------------------------------- find
    void OpenFind() {
        if (!find_) {
            find_ = std::make_unique<FindBar>(host);
            find_->onChange = [this] { Search(); };
            find_->onStep = [this](int d) { Step(d); };
            find_->onClosed = [this] { matches_.clear(); cur_ = -1; host.Invalidate(); };
        }
        const std::wstring seed = Selected() && anchor_.leaf == focus_.leaf ? SelectedText() : L"";
        find_->Open(seed.size() <= 60 && seed.find(L'\n') == std::wstring::npos ? seed : L"");
        host.Invalidate();
    }
    void Search() {
        std::wstring q = find_->Query();
        const bool mc = find_->MatchCase();
        matches_.clear();
        cur_ = -1;
        if (!q.empty()) {
            if (!mc) for (auto& ch : q) ch = docs::Fold(ch);
            for (size_t i = 0; i < leaves_.size() && matches_.size() < docs::kMaxMatches; ++i) {
                const std::wstring& t = leaves_[i].b->text;
                docs::FindAll(t.data(), t.size(), q, mc, [&](size_t p) { matches_.push_back({int(i), uint32_t(p), uint32_t(q.size())}); return true; });
            }
            if (!matches_.empty()) {   // the first one from what is on screen on
                const int leaf = FirstOnScreen();
                const auto it = std::lower_bound(matches_.begin(), matches_.end(), FindMatch{leaf, 0, 0});
                cur_ = it == matches_.end() ? 0 : int(it - matches_.begin());
                Show();
            }
        }
        find_->SetResult(cur_, int(matches_.size()), false, matches_.size() >= docs::kMaxMatches);
        host.Invalidate();
    }
    void Step(int d) {
        if (matches_.empty()) return;
        const int n = int(matches_.size());
        cur_ = ((cur_ + d) % n + n) % n;
        Show();
        find_->SetResult(cur_, n, false, matches_.size() >= docs::kMaxMatches);
    }

    static std::wstring Flat(std::wstring s) {
        for (size_t p = 0; (p = s.find(L'\xFFFC', p)) != std::wstring::npos;) s.replace(p, 1, L"[picture]");
        std::erase(s, L'\r');
        for (auto& c : s) if (c < L' ') c = c == L'\n' ? L'\x21B5' : L' ';
        return s.substr(0, 20000);
    }

    std::vector<Leaf> leaves_;
    Pos anchor_, focus_;
    std::unique_ptr<FindBar> find_;
    std::vector<FindMatch> matches_;
    int cur_ = -1;
};

} // namespace glimpse::fil::page
