// Pluto - grid view: 2+ files selected + Space -> a virtualized thumbnail grid in the preview window.
//
// Only the cells on screen (plus one row) ask for a thumbnail; cells far away give theirs back, so a grid of 5 000
// files costs the same as one of 50. Thumbnails come from the shell's thumbnail cache first (cheap, on the grid's own
// STA thread); misses are decoded by us at <= 256 px on the MTA workers (WIC formats) or extracted by the shell (video,
// documents), finally the file-type icon. Enter / double-click opens a cell in the normal single view over the same
// items; Backspace or Tab comes back. Everything is dropped when the preview hides.
#include "host.h"
#include "ui/ui_tree.h"
#include "file_drag.h"
#include "config.h"
#include "deps.h"
#include "keymap.h"
#include "registry.h"
#include "thumbs.h"
#include "thumb_types.h"
#include "ui/flyout.h"
#ifdef GLIMPSE_WITH_MEDIA
#include "media/media_proc.h"
#endif
#include <shlwapi.h>
#include <shobjidl.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <thread>
#include "core/ready.h"

namespace glimpse {

namespace {
constexpr float kCellW = 180, kThumbH = 148, kNameH = 36, kGap = ui::Tok::S3, kPad = ui::Tok::S4;
constexpr int kOwnDecodeMax = 256;

bool IsVideoExt(const std::wstring& e) {
    return ExtIn(e, {L"mp4", L"m4v", L"mov", L"qt", L"mkv", L"webm", L"avi", L"wmv", L"asf", L"flv", L"mpg", L"mpeg", L"m2ts",
                     L"mts", L"ts", L"mxf", L"3gp", L"ogv", L"vob", L"dv", L"gseq"});
}
// Quick to draw in this process, so a shell-cache miss doesn't wait for the shell.
bool DrawnHere(const std::wstring& e) {
    const auto how = thumbs::DrawOf(e);
    return how == thumbs::Draw::Image || how == thumbs::Draw::Raw || how == thumbs::Draw::Psd || how == thumbs::Draw::Font;
}
std::wstring ExtOf(const std::wstring& name) {
    size_t d = name.find_last_of(L'.');
    return d == std::wstring::npos || d == 0 ? std::wstring() : ToLower(name.substr(d + 1));
}

} // namespace

PreviewHost::GridMetrics PreviewHost::GridLayout(float width) const {
    GridMetrics m{};
    m.pad = kPad; m.cellW = kCellW; m.thumbH = kThumbH; m.cellH = kThumbH + kNameH; m.gap = kGap;
    m.cols = std::max(1, int((width - 2 * kPad + kGap) / (kCellW + kGap)));
    m.x0 = std::max(kPad, (width - (m.cols * kCellW + (m.cols - 1) * kGap)) / 2);
    return m;
}

void PreviewHost::ShowGrid(const std::vector<std::wstring>& items, int index, HWND explorer, bool activate) {
    if (items.empty()) return;
    activateOnShow_ = activate;
    items_ = items;
    index_ = std::clamp(index, 0, (int)items_.size() - 1);
    explorer_ = explorer;
    subStack_.clear();
    ++trimEpoch_;
    KillTimer(hwnd_, 5 /*TIMER_IDLE_TRIM*/);
    KillTimer(hwnd_, 21 /*TIMER_GPU_DROP*/);
    GridRelease();
    grid_.clear();
    grid_.reserve(items_.size());
    for (auto& p : items_) {
        GridCell c;
        c.path = p;
        size_t s = p.find_last_of(L"\\/");
        c.name = s == std::wstring::npos ? p : p.substr(s + 1);
        c.video = IsVideoExt(ExtOf(c.name));
        grid_.push_back(std::move(c));
    }
    gridTypesPending_ = true;
    gridScroll_ = 0;
    EnterGrid(index_);
    const UINT gen = gridGen_;
    workers_.Push([this, gen, paths = items_] {
        // Batch notifications so a slow share never blocks initial grid paint.
        for (size_t start = 0; start < paths.size(); start += 32) {
            std::vector<bool> dirs;
            for (size_t i = start; i < std::min(paths.size(), start + 32); ++i) {
                if (gen != gridGen_) return;
                DWORD a = GetFileAttributesW(paths[i].c_str());
                dirs.push_back(a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY));
            }
            Post([this, gen, start, dirs] {
                if (gen != gridGen_) return;
                for (size_t j = 0; j < dirs.size(); ++j) {
                    auto& cell = grid_[start + j];
                    cell.dir = dirs[j];
                    if (cell.dir) cell.video = false;
                }
                if (start + dirs.size() == grid_.size()) gridTypesPending_ = false;
                Invalidate();
            });
        }
    });
}

void PreviewHost::EnterGrid(int sel) {
    if (grid_.empty()) return;
    ui::Flyout::CloseAll();
    CloseCurrent();
    KillTimer(hwnd_, 3 /*TIMER_LOADING*/);
    KillTimer(hwnd_, 4 /*TIMER_NAV*/);
    KillTimer(hwnd_, 8 /*TIMER_THUMB*/);
    phShow_ = false; phWic_.Reset(); phBmp_.Reset();
    // The single view may have moved through the same items: keep the cell of the file it was showing.
    std::wstring cur = CurrentPath();
    if (items_.size() != grid_.size()) {
        items_.clear();
        for (auto& c : grid_) items_.push_back(c.path);
        auto it = std::find(items_.begin(), items_.end(), cur);
        if (it != items_.end()) sel = int(it - items_.begin());
    }
    gridMode_ = true;
    editor_ = nullptr;
    seq_.reset();
    std::wstring dir = grid_[0].path.substr(0, grid_[0].path.find_last_of(L"\\/") + 1);
    while (dir.size() > 3 && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
    size_t s = dir.find_last_of(L"\\/");
    status_ = s == std::wstring::npos || s + 1 >= dir.size() ? dir : dir.substr(s + 1);
    readyMs_ = 0;
    openT0_ = NowMs();
    // Window fit: up to 5 columns x 3 rows of cells.
    int n = (int)grid_.size(), cols = std::clamp(n, 1, 5), rows = std::min((n + cols - 1) / cols, 3);
    float w = 2 * kPad + cols * kCellW + (cols - 1) * kGap, h = 2 * kPad + rows * (kThumbH + kNameH) + (rows - 1) * kGap;
    contentSize_ = {LONG(w * scale_), LONG(h * scale_)};
    // Not yet: the window may still have the size of the last preview (the first row ended up scrolled away).
    GridSelect(sel, false);
    gridEnsure_ = true;
    UpdateContentVisibility();
    InvalidateRect(title_, nullptr, FALSE);
    if (scriptOut) scriptOut(Format(L"grid: %d items, selected %d", n, gridSel_ + 1));
    Log(L"grid: %d items", n);
    if (!visible_ && !pendingShow_) {
        pendingShow_ = true;
        ShowNow();
    }
    if (onReady) onReady();
}

void PreviewHost::OpenFromGrid(int i) {
    if (grid_.empty()) return;
    gridMode_ = false;
    gridHover_ = -1;
    index_ = std::clamp(i, 0, (int)items_.size() - 1);
    OpenCurrent(false);
}

void PreviewHost::GridSelect(int i, bool ensureVisible) {
    if (grid_.empty()) return;
    gridSel_ = std::clamp(i, 0, (int)grid_.size() - 1);
    index_ = gridSel_;
    // Title bar, menus, Open / Open with, info panel all act on the selected cell.
    LoadSelection(true, false);
    fileTypeName_.clear();
    infoSel_ = -1;
    RebuildInfo();
    if (ensureVisible) GridEnsureVisible();
    InvalidateRect(title_, nullptr, FALSE);
    Invalidate();
    ui::Announce(hwnd_, Format(L"%s, %d of %d", grid_[gridSel_].name.c_str(), gridSel_ + 1, (int)grid_.size()));
}

void PreviewHost::GridEnsureVisible() {
    RECT rc;
    GetClientRect(canvas_, &rc);
    float W = rc.right / scale_, H = rc.bottom / scale_;
    GridMetrics m = GridLayout(W);
    int row = gridSel_ / m.cols;
    float top = m.pad + row * (m.cellH + m.gap), bottom = top + m.cellH;
    if (top - gridScroll_ < m.pad) gridScroll_ = std::max(0.f, top - m.pad);
    else if (bottom - gridScroll_ > H - m.pad) gridScroll_ = bottom - H + m.pad;
}

// The content for a screen reader: the file with its details, or the cells of the grid.
void PreviewHost::DescribeCanvas(std::vector<ui::Node>& out) const {
    RECT rc{};
    GetClientRect(canvas_, &rc);
    if (!gridMode_) {
        ui::Node n;
        n.id = 1;
        n.role = ui::NodeRole::Content;
        n.name = DisplayName();
        n.value = status_;
        n.rect = rc;
        out.push_back(std::move(n));
        std::vector<std::wstring> lines;
        if (cur_ && cur_->IsReady()) cur_->SayContent(lines);
        int id = 1000;
        for (auto& line : lines) {
            if (line.find_first_not_of(L" \t\r\n") == std::wstring::npos) continue;
            ui::Node t;
            t.id = id++;
            t.role = ui::NodeRole::Text;
            t.name = std::move(line);
            t.rect = rc;
            out.push_back(std::move(t));
            if (id >= 1300) break;
        }
        return;
    }
    const GridMetrics m = GridLayout(rc.right / scale_);
    for (int i = 0; i < (int)grid_.size(); ++i) {
        const float x = m.x0 + (i % m.cols) * (m.cellW + m.gap), y = m.pad + (i / m.cols) * (m.cellH + m.gap) - gridScroll_;
        ui::Node n;
        n.id = 100 + i;
        n.role = ui::NodeRole::Choice;
        n.name = grid_[i].name;
        n.on = n.focused = i == gridSel_;
        n.rect = ui::NodeRect(D2D1::RectF(x, y, x + m.cellW, y + m.cellH), scale_);
        n.hidden = n.rect.bottom <= 0 || n.rect.top >= rc.bottom;
        out.push_back(std::move(n));
    }
}

int PreviewHost::GridHit(D2D1_POINT_2F pt) const {
    RECT rc;
    GetClientRect(canvas_, &rc);
    GridMetrics m = GridLayout(rc.right / scale_);
    float y = pt.y + gridScroll_ - m.pad, x = pt.x - m.x0;
    if (x < 0 || y < 0) return -1;
    int col = int(x / (m.cellW + m.gap)), row = int(y / (m.cellH + m.gap));
    if (col >= m.cols || x - col * (m.cellW + m.gap) > m.cellW || y - row * (m.cellH + m.gap) > m.cellH) return -1;
    int i = row * m.cols + col;
    return i < (int)grid_.size() ? i : -1;
}

void PreviewHost::GridRequest(int i) {
    GridCell& c = grid_[i];
    c.state = 1;
    if (!gridSta_.Started()) gridSta_.Start(1, true, L"pluto-grid", THREAD_PRIORITY_BELOW_NORMAL);
    UINT gen = gridGen_;
    std::wstring path = c.path;
    bool here = !c.dir && DrawnHere(ExtOf(c.name));
    int px = std::clamp(int(kThumbH * scale_ + .5f), 64, kOwnDecodeMax);
    auto lo = gridVisLo_, hi = gridVisHi_;
    // Cells that scrolled away before their turn go back to "not requested" (asked again if they come back).
    auto stale = [this, gen, lo, hi, i] { return gen != gridGen_ || i < lo->load() || i > hi->load(); };
    auto deliver = [this, gen, i](ComPtr<IWICBitmap> b, bool requeue) {
        Post([this, gen, i, b, requeue] {
            if (gen != gridGen_ || i >= (int)grid_.size()) return;
            GridCell& g = grid_[i];
            if (requeue) { if (g.state == 1) g.state = 0; return; }
            if (b) { g.wic = b; g.bmp.Reset(); g.state = 2; }
            else g.state = 3;
            if (gridMode_) Invalidate();
        });
    };
    // Last resort for anything: let the shell extract a thumbnail (video, documents - it caches it), else the icon.
    std::wstring ext = c.dir ? std::wstring() : ExtOf(c.name);
    auto extract = [this, path, ext, px, stale, deliver]() {
        ComPtr<IWICBitmap> b;
        FileInfo f;
        f.attrs = GetFileAttributesW(path.c_str());
        if (f.attrs != INVALID_FILE_ATTRIBUTES && OnlineOnly(f)) {   // reading it would download it
            GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &b);
            deliver(b, false);
            return;
        }
        bool icon = FAILED(GetShellImage(path, px, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK, &b));
        if (icon) GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &b);
        deliver(b, false);
        // The icon stands in while we make a real one, after everything that is quick (end of the queue).
        if (icon && ext != L"gseq" && thumbs::Supported(ext))
            gridSta_.Push([this, path, ext, stale, deliver] {
                if (stale()) return;
                thumbs::Pixels px;
                if (!thumbs::MakeThumb(wic_.Get(), path, ext, kOwnDecodeMax, true, stale, px)) return;
                if (ComPtr<IWICBitmap> own = thumbs::ToBitmap(wic_.Get(), px)) deliver(own, false);
            });
    };
    gridSta_.Push([this, path, ext, px, here, stale, deliver, extract] {
        if (stale()) { deliver(nullptr, true); return; }
        ComPtr<IWICBitmap> b;
        if (SUCCEEDED(GetShellImage(path, px, SIIGBF_THUMBNAILONLY | SIIGBF_INCACHEONLY | SIIGBF_BIGGERSIZEOK, &b))) { deliver(b, false); return; }
        FileInfo f;
        f.attrs = GetFileAttributesW(path.c_str());
        if (here && (f.attrs == INVALID_FILE_ATTRIBUTES || !OnlineOnly(f))) {
            workers_.Push([this, path, ext, stale, deliver, extract] {
                if (stale()) { deliver(nullptr, true); return; }
                thumbs::Pixels drawn;
                ComPtr<IWICBitmap> own;
                if (thumbs::MakeThumb(wic_.Get(), path, ext, kOwnDecodeMax, true, stale, drawn)) own = thumbs::ToBitmap(wic_.Get(), drawn);
                if (own) deliver(own, false);
                else if (stale()) deliver(nullptr, true);
                else gridSta_.Push(extract);   // nothing here reads it: ask the shell
            });
            return;
        }
        extract();
    });
}

void PreviewHost::GridRelease() {
    ++gridGen_;
    for (auto& c : grid_) { c.wic.Reset(); c.bmp.Reset(); c.state = 0; }
    gridHover_ = -1;
}

void PreviewHost::RenderGrid(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
    float W = rc.right - rc.left, H = rc.bottom - rc.top;
    GridMetrics m = GridLayout(W);
    int n = (int)grid_.size(), rows = (n + m.cols - 1) / m.cols;
    float contentH = 2 * m.pad + rows * m.cellH + std::max(0, rows - 1) * m.gap;
    if (gridEnsure_) { gridEnsure_ = false; GridEnsureVisible(); }
    gridScroll_ = std::clamp(gridScroll_, 0.f, std::max(0.f, contentH - H));
    int firstRow = std::max(0, int((gridScroll_ - m.pad) / (m.cellH + m.gap)));
    int lastRow = std::min(rows - 1, int((gridScroll_ + H - m.pad) / (m.cellH + m.gap)));
    int first = firstRow * m.cols, last = std::min(n - 1, (lastRow + 1) * m.cols - 1);
    // Requests: what is on screen plus one row below; anything queued outside that is dropped when it gets its turn.
    const auto now = GetTickCount64();
    if (now >= gridBudgetCheck_) {
        gridTight_ = MemoryNow().tight;
        gridBudgetCheck_ = now + 1000;
    }
    const int prefetch = gridTight_ ? 0 : m.cols;
    gridVisLo_->store(std::max(0, first - prefetch));
    gridVisHi_->store(std::min(n - 1, last + prefetch));
    for (int i = first; i <= std::min(n - 1, last + prefetch); ++i)
        if (grid_[i].state == 0) GridRequest(i);
    // Memory: cells more than two screens away give their thumbnails back.
    int span = gridTight_ ? 0 : std::max(1, last - first + 1) * 2;
    for (int i = 0; i < n; ++i) {
        if (i >= first - span && i <= last + span) continue;
        GridCell& c = grid_[i];
        if (c.state == 2 || c.state == 3) { c.wic.Reset(); c.bmp.Reset(); c.state = 0; }
    }

    ui::Painter p(dc, theme_, dw_.Get());
    if (!fmtGrid_) {
        dw_->CreateTextFormat(theme_.uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                              ui::Tok::TextSm, L"", &fmtGrid_);
        if (fmtGrid_) {
            fmtGrid_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmtGrid_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            fmtGrid_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
            ComPtr<IDWriteInlineObject> ell;
            dw_->CreateEllipsisTrimmingSign(fmtGrid_.Get(), &ell);
            fmtGrid_->SetTrimming(&tr, ell.Get());
        }
    }
    for (int i = first; i <= last; ++i) {
        GridCell& c = grid_[i];
        int row = i / m.cols, col = i % m.cols;
        float x = m.x0 + col * (m.cellW + m.gap), y = rc.top + m.pad + row * (m.cellH + m.gap) - gridScroll_;
        D2D1_RECT_F cell = D2D1::RectF(x, y, x + m.cellW, y + m.cellH);
        bool sel = i == gridSel_, hov = i == gridHover_;
        if (sel) {
            p.FillRound(cell, ui::Tok::Radius, ui::WithAlpha(theme_.accent, theme_.dark ? 0.20f : 0.14f));
            p.StrokeRound(cell, ui::Tok::Radius, theme_.accent, 1.5f);
        } else if (hov) {
            p.FillRound(cell, ui::Tok::Radius, ui::WithAlpha(theme_.text, 0.06f));
        }
        D2D1_RECT_F box = D2D1::RectF(x + ui::Tok::S2, y + ui::Tok::S2, x + m.cellW - ui::Tok::S2, y + m.thumbH);
        if (c.state == 2 && c.wic && !c.bmp) {
            dc->CreateBitmapFromWicBitmap(c.wic.Get(), nullptr, &c.bmp);
            if (c.bmp) c.wic.Reset();   // keep one copy only (GPU); asked again if the device is lost
        }
        if (c.state == 2 && !c.bmp && !c.wic) c.state = 0;   // device lost: request again
        if (c.bmp) {
            D2D1_SIZE_U s = c.bmp->GetPixelSize();
            float bw = float(s.width), bh = float(s.height);
            float k = std::min((box.right - box.left) / bw, (box.bottom - box.top) / bh);
            if (bw * k > bw * 2 / scale_) k = 2 / scale_;   // icons: don't blow them up
            float w = bw * k, h = bh * k, cx = (box.left + box.right) / 2, cy = (box.top + box.bottom) / 2;
            D2D1_RECT_F dst = D2D1::RectF(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2);
            dc->DrawBitmap(c.bmp.Get(), dst, 1.f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
            if (c.video) {   // type badge: small play pill in the thumbnail's corner
                D2D1_RECT_F b = D2D1::RectF(dst.left + ui::Tok::S2, dst.bottom - ui::Tok::S2 - ui::Tok::BadgeH, dst.left + ui::Tok::S2 + 28, dst.bottom - ui::Tok::S2);
                p.FillRound(b, ui::Tok::BadgeH / 2, D2D1::ColorF(0, 0, 0, 0.6f));   // over a picture: always dark
                p.Glyph(ui::Icon::Play, b, 10.f, D2D1::ColorF(1, 1, 1));
            }
        } else {
            p.FillRound(box, ui::Tok::RadiusSm, ui::WithAlpha(theme_.text, 0.04f));   // still loading
            if (c.video) p.Glyph(ui::Icon::Video, box, 20.f, theme_.textDim);
        }
        if (fmtGrid_) {
            D2D1_RECT_F nr = D2D1::RectF(x + ui::Tok::S2, y + m.thumbH + 2, x + m.cellW - ui::Tok::S2, y + m.cellH - 4);
            dc->DrawText(c.name.c_str(), (UINT32)c.name.size(), fmtGrid_.Get(), nr, p.Brush(sel ? theme_.text : theme_.textDim));
        }
    }
    if (contentH > H + 1) {   // scroll indicator
        float th = std::max(24.f, H * H / contentH), ty = (H - th) * gridScroll_ / std::max(1.f, contentH - H);
        p.ScrollThumb(D2D1::RectF(rc.right - 12, rc.top + ty + 2, rc.right, rc.top + ty + th - 2), false);
    }
}

bool PreviewHost::GridKey(UINT vk, bool ctrl, bool shift) {
    if (ctrl || shift || grid_.empty()) return false;
    RECT rc;
    GetClientRect(canvas_, &rc);
    GridMetrics m = GridLayout(rc.right / scale_);
    int page = std::max(1, int((rc.bottom / scale_) / (m.cellH + m.gap))) * m.cols;
    int n = (int)grid_.size(), s = gridSel_;
    LogDebug(L"grid key %u: sel %d of %d, %d cols, page %d", vk, s, n, m.cols, page);
    switch (vk) {
    case VK_LEFT: s -= 1; break;
    case VK_RIGHT: s += 1; break;
    case VK_UP: if (s - m.cols >= 0) s -= m.cols; break;
    case VK_DOWN: if (s + m.cols < n) s += m.cols; else if (s / m.cols < (n - 1) / m.cols) s = n - 1; break;
    case VK_HOME: s = 0; break;
    case VK_END: s = n - 1; break;
    case VK_PRIOR: s = std::max(0, s - page); break;
    case VK_NEXT: s = std::min(n - 1, s + page); break;
    case VK_RETURN: OpenFromGrid(gridSel_); return true;
    default: return false;
    }
    s = std::clamp(s, 0, n - 1);
    if (s != gridSel_) GridSelect(s);
    return true;
}

bool PreviewHost::GridMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
    switch (msg) {
    case WM_MOUSEMOVE: {
        int h = GridHit(pt);
        if (h != gridHover_) { gridHover_ = h; Invalidate(); }
        return true;
    }
    case WM_MOUSELEAVE:
        if (gridHover_ >= 0) { gridHover_ = -1; Invalidate(); }
        return true;
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        int h = GridHit(pt);
        if (h >= 0 && h != gridSel_) GridSelect(h, false);
        if (msg == WM_LBUTTONDOWN && h >= 0) {
            filedrag::Arm(canvas_, {LONG(pt.x * scale_), LONG(pt.y * scale_)},
                [this, path = grid_[h].path](filedrag::Ticket t) { filedrag::Files(t, {path}, false, this); });
        }
        return msg == WM_LBUTTONDOWN;
    }
    case WM_LBUTTONUP: return true;
    case WM_LBUTTONDBLCLK: {
        int h = GridHit(pt);
        if (h >= 0) OpenFromGrid(h);
        return true;
    }
    case WM_MOUSEWHEEL: {
        gridScroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA) * (kThumbH + kNameH + kGap) * 0.6f;
        gridScroll_ = std::max(0.f, gridScroll_);   // the far end is clamped while rendering
        Invalidate();
        return true;
    }
    }
    return false;   // right button up: the host shows the context menu for the selected cell
}

} // namespace glimpse
