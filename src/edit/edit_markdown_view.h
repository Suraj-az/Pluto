#pragma once
#include "docs/doc_markdown.h"
#include "edit/edit_shell.h"
#include <algorithm>
#include <map>

namespace glimpse::edit {

// Immutable parse result plus a small, discardable viewport cache. No
// previewer host or URL handler is attached to an editing session.
class MarkdownView {
    using Block = docs::markdown::Block;
    struct Row {
        size_t block, line;
        uint32_t start, length;
        int table = -1;
    };
    struct Layout {
        float height = 0, inset = 0, padding = 0;
        std::vector<ComPtr<IDWriteTextLayout>> cells;
    };
    std::vector<Block> blocks_;
    std::vector<Row> rows_;
    std::map<size_t, Layout> cache_;
    ComPtr<ID2D1SolidColorBrush> accent_, dim_, token_[docs::TK_Count];
    size_t top_ = 0;
    D2D1_RECT_F thumb_{};
    float skip_ = 0, delta_ = 0, width_ = 0, size_ = 0, height_ = 0;

    Layout& Get(size_t i, ID2D1DeviceContext* dc, IDWriteFactory* dw, const Theme& th) {
        auto [it, fresh] = cache_.try_emplace(i);
        auto& entry = it->second;
        if (!fresh) return entry;
        const auto& r = rows_[i];
        const auto& b = blocks_[r.block];
        using namespace docs::markdown;
        bool code = b.kind == Block::Code, heading = b.kind == Block::Heading;
        float px = heading ? size_ * (b.level == 1 ? 1.85f : b.level == 2 ? 1.5f : 1.2f) : code ? size_ * 0.92f : size_;
        entry.inset = b.kind == Block::Item ? 21.f + b.level * 12.f : b.kind == Block::Quote ? 16.f : code ? 10.f : 0;
        entry.padding = r.table >= 0 ? 7.f : code ? 3.f : heading ? 10.f : 5.f;
        entry.height = b.kind == Block::Rule ? 18.f : px * 1.2f + 2 * entry.padding;
        if (b.kind == Block::Rule) return entry;
        ComPtr<IDWriteTextFormat> fmt;
        const wchar_t* family = code ? th.monoFont : heading && px >= 20 ? th.displayFont : th.uiFont;
        if (FAILED(dw->CreateTextFormat(family, nullptr, heading ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, px, L"", &fmt))) return entry;
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
        size_t count = r.table < 0 ? 1 : b.table->cols;
        for (size_t k = 0; k < count; ++k) {
            auto cell = r.table < 0 ? TableCell{r.start, r.length} : b.table->rows[r.table][k];
            float avail = width_ / count - (r.table < 0 ? entry.inset + (code ? 10 : 0) : 16);
            auto& layout = entry.cells.emplace_back();
            if (FAILED(dw->CreateTextLayout(b.text.data() + cell.start, cell.len, fmt.Get(),
                                            std::max(8.f, avail), 100000.f, &layout))) continue;
            if (r.table >= 0 && b.table->align[k]) layout->SetTextAlignment(
                b.table->align[k] == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER : DWRITE_TEXT_ALIGNMENT_TRAILING);
            auto tint = [&](ComPtr<ID2D1SolidColorBrush>& brush, D2D1_COLOR_F color, DWRITE_TEXT_RANGE range) {
                if (!brush) dc->CreateSolidColorBrush(color, &brush);
                if (brush) layout->SetDrawingEffect(brush.Get(), range);
            };
            uint32_t end = cell.start + cell.len;
            for (uint32_t a = cell.start; a < end && a < b.styles.size();) {
                uint8_t style = b.styles[a];
                uint32_t z = a + 1;
                while (z < end && z < b.styles.size() && style == b.styles[z]) ++z;
                DWRITE_TEXT_RANGE range{a - cell.start, z - a};
                if (style & S_Bold) layout->SetFontWeight(DWRITE_FONT_WEIGHT_BOLD, range);
                if (style & S_Italic) layout->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, range);
                if (style & S_Strike) layout->SetStrikethrough(TRUE, range);
                if (style & S_Code) layout->SetFontFamilyName(th.monoFont, range);
                if (style & S_Link) tint(accent_, th.accent, range);
                if (style & S_Dim) tint(dim_, th.textDim, range);
                a = z;
            }
            if (code && !th.highContrast) {
                auto t = std::lower_bound(b.toks.begin(), b.toks.end(), cell.start,
                    [](auto& token, uint32_t pos) { return token.start + token.len <= pos; });
                for (; t != b.toks.end() && t->start < end; ++t) {
                    if (t->kind == docs::TK_Text || t->kind >= docs::TK_Count) continue;
                    auto start = std::max(t->start, cell.start);
                    tint(token_[t->kind], docs::TokenColor(t->kind, th.dark),
                         {start - cell.start, std::min(end, t->start + t->len) - start});
                }
            }
            DWRITE_TEXT_METRICS m{};
            if (SUCCEEDED(layout->GetMetrics(&m))) entry.height = std::max(entry.height, std::ceil(m.height) + 2 * entry.padding);
        }
        return entry;
    }

public:
    struct Heading { size_t row; std::wstring name; };
    std::vector<Heading> headings;
    size_t lists = 0, tables = 0, code = 0, links = 0;
    uint64_t revision = 0;
    std::atomic_bool obsolete{false};

    bool Read(std::wstring& text, Job& job, std::wstring& error) {
        auto cancel = [&] { return obsolete.load(std::memory_order_relaxed) || job.Cancelled(); };
        docs::TextBuf buf;
        buf.text.swap(text);
        docs::BuildLineIndex(buf);
        if (cancel()) return false;
        if (!buf.lineNo.empty()) { error = L"Use Write for lines longer than 16,384 characters."; return false; }
        blocks_ = docs::markdown::Parse(buf, cancel);
        for (size_t i = 0; i < blocks_.size(); ++i) {
            if (cancel()) return false;
            auto& b = blocks_[i];
            links += b.links.size();
            lists += b.kind == Block::Item;
            code += b.kind == Block::Code;
            if (b.kind == Block::Heading) headings.push_back({rows_.size(), b.text.substr(0, 96)});
            if (b.table) {
                ++tables;
                if (b.table->cols > 12) { error = L"Use Write for tables with more than 12 columns."; return false; }
                for (size_t k = 0; k < b.table->rows.size(); ++k)
                    rows_.push_back({i, b.sourceLine + k + (k ? 1 : 0), 0, 0, int(k)});
            } else if (b.kind == Block::Code) {
                // One layout per visible code line, even for a long fence.
                size_t p = 0, line = b.sourceLine;
                auto start = buf.Line(line);
                size_t indent = start.find_first_not_of(L' ');
                if (indent < 4) start.remove_prefix(indent);
                if ((line == 0 && start == L"---") || start.starts_with(L"```") || start.starts_with(L"~~~")) ++line;
                while (p <= b.text.size()) {
                    if (cancel()) return false;
                    auto e = b.text.find(L'\n', p);
                    if (e == b.text.npos) e = b.text.size();
                    rows_.push_back({i, line++, uint32_t(p), uint32_t(e - p)});
                    p = e + 1;
                }
            } else {
                if (b.text.size() > 32768) { error = L"Split long paragraphs to use Preview."; return false; }
                rows_.push_back({i, b.sourceLine, 0, uint32_t(b.text.size())});
            }
        }
        return !cancel();
    }
    void ClearLayouts() {
        cache_.clear(); accent_.Reset(); dim_.Reset();
        for (auto& ink : token_) ink.Reset();
    }
    size_t Line() const { return rows_.empty() ? 0 : rows_[top_].line; }
    size_t SourceOf(size_t i) const { return rows_[i].line; }
    size_t RowCount() const { return rows_.size(); }
    size_t Cached() const { return cache_.size(); }
    void SetRow(size_t i) { top_ = rows_.empty() ? 0 : std::min(i, rows_.size() - 1); skip_ = delta_ = 0; }
    void Anchor(size_t line) {
        auto it = std::upper_bound(rows_.begin(), rows_.end(), line, [](size_t l, const Row& row) { return l < row.line; });
        SetRow(it == rows_.begin() ? 0 : size_t(it - rows_.begin() - 1));
    }
    bool HasScroll() const { return thumb_.bottom > thumb_.top; }
    void ScrollFraction(float y) {
        if (!HasScroll() || rows_.empty()) return;
        float t = std::clamp((y - (thumb_.bottom - thumb_.top) * 0.5f) /
                             std::max(1.f, height_ - (thumb_.bottom - thumb_.top)), 0.f, 1.f);
        SetRow(size_t(t * (rows_.size() - 1) + 0.5f));
    }
    void Scroll(float dip) { delta_ = std::clamp(delta_ + dip, -2000.f, 2000.f); }
    void Page(int dir) { Scroll(std::max(60.f, height_ - 56) * dir); }
    void Draw(ID2D1DeviceContext* dc, IDWriteFactory* dw, const Theme& th, D2D1_RECT_F rc, float size) {
        float w = std::clamp(rc.right - rc.left - 40.f, 60.f, 820.f);
        if (w != width_ || size != size_) { ClearLayouts(); width_ = w; size_ = size; }
        height_ = rc.bottom - rc.top;
        float x = (rc.left + rc.right - w) / 2;
        ui::Painter p(dc, th, dw);
        p.FillRound(rc, 0, th.bg);
        if (rows_.empty()) { p.Text(L"No formatted content yet", rc, ui::Tok::Body, th.textDim, 1); return; }
        skip_ += delta_;
        delta_ = 0;
        while (skip_ < 0 && top_) skip_ += Get(--top_, dc, dw, th).height;
        skip_ = std::max(0.f, skip_);
        for (;;) {
            float h = Get(top_, dc, dw, th).height;
            if (top_ + 1 == rows_.size()) { skip_ = std::min(skip_, std::max(0.f, h - height_ + 32)); break; }
            if (skip_ < h) break;
            skip_ -= h;
            ++top_;
        }
        dc->PushAxisAlignedClip(rc, D2D1_ANTIALIAS_MODE_ALIASED);
        float y = rc.top + 14 - skip_;
        size_t after = top_;
        for (size_t i = top_; i < rows_.size() && y < rc.bottom; ++i) {
            after = i + 1;
            const auto& r = rows_[i];
            const auto& b = blocks_[r.block];
            auto& entry = Get(i, dc, dw, th);
            auto box = D2D1::RectF(x, y, x + w, y + entry.height);
            if (r.table >= 0 || b.kind == Block::Code)
                p.FillRound(box, 0, r.table == 0 ? th.controlHover : th.card);
            if (b.kind == Block::Heading || r.table >= 0 || b.kind == Block::Rule) {
                float base = b.kind == Block::Rule ? y + 9 : box.bottom - 1;
                if (b.kind != Block::Heading || b.level <= 2)
                    p.FillRound({x, base, x + w, base + 1}, 0, th.border);
            }
            if (b.kind == Block::Quote) p.FillRound({x, y + 4, x + 3, box.bottom - 4}, 1, th.accent);
            if (b.kind == Block::Item) p.Text(b.marker, {x, y + entry.padding, x + entry.inset - 5, y + entry.padding + size * 1.3f},
                                               size, th.textDim, 2);
            for (size_t k = 0; k < entry.cells.size(); ++k) {
                if (!entry.cells[k]) continue;
                float dx = x + entry.inset;
                if (r.table >= 0) {
                    dx += w * k / entry.cells.size();
                    if (k) p.FillRound({dx, y, dx + 1, box.bottom}, 0, th.border);
                    dx += 8;
                }
                dc->DrawTextLayout({dx, y + entry.padding}, entry.cells[k].Get(),
                    p.Brush(b.kind == Block::Quote ? th.textDim : th.text), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
            y = box.bottom;
        }
        thumb_ = {};
        if (height_ > 44 && rows_.size() > 1 && (top_ || after < rows_.size() || y > rc.bottom)) {
            float h = std::clamp(height_ * (after - top_) / rows_.size(), 26.f, height_ * .85f);
            float t = (height_ - h) * top_ / (rows_.size() - 1);
            thumb_ = {rc.right - 8, t, rc.right - 5, t + h};
            p.ScrollThumb({rc.right - 11, t, rc.right - 2, t + h}, false, false);
        }
        dc->PopAxisAlignedClip();
        if (cache_.size() > 112) {
            for (auto it = cache_.begin(); it != cache_.end();)
                if (it->first + 12 < top_ || it->first > top_ + 96) it = cache_.erase(it); else ++it;
        }
    }
};
} // namespace glimpse::edit
