// Folders and drives: icon, name, date, a live recursive count (capped), drive space bar, and
// the first few hundred direct children. Rows hover / select; double-click a row previews that
// item inside Pluto (IHost::PreviewPath - a sub-folder opens as another folder preview,
// Backspace goes back up).
#include "fil_common.h"
#include "fil_zip.h"
#include "core/thumbs.h"
#include "core/keymap.h"
#include "core/file_drag.h"
#include "ui/ui_tree.h"
#include <set>
#include <shlwapi.h>
#include <shobjidl.h>
#include "core/menu.h"

namespace glimpse {
namespace {

constexpr size_t kListMax = 300;          // rows shown
constexpr size_t kListScanMax = 20000;    // direct children examined for sorting
constexpr double kCountMs = 3000;         // recursive count budget
constexpr uint64_t kCountMax = 300000;    // ... and entry cap

std::wstring Join(const std::wstring& dir, const wchar_t* name) {
    std::wstring r = dir;
    if (!r.empty() && r.back() != L'\\') r += L'\\';
    return r + name;
}

// \\?\ form so the recursive walk isn't limited to MAX_PATH.
std::wstring LongPath(const std::wstring& p) {
    if (p.rfind(L"\\\\?\\", 0) == 0) return p;
    if (p.rfind(L"\\\\", 0) == 0) return L"\\\\?\\UNC\\" + p.substr(2);
    return L"\\\\?\\" + p;
}

bool IsDots(const wchar_t* n) { return n[0] == L'.' && (!n[1] || (n[1] == L'.' && !n[2])); }

struct Counts {
    std::atomic<uint64_t> files{0}, dirs{0}, bytes{0};
    std::atomic<bool> done{false}, capped{false};
};

struct Child {
    std::wstring name;
    bool dir = false;
    uint64_t size = 0;
    FILETIME mtime{};
};

class FolderPreviewer final : public Previewer {
public:
    using Previewer::Previewer;

    void Open(const FileInfo& f) override {
        file_ = f;
        root_ = PathIsRootW(f.path.c_str()) != FALSE;
        name_ = f.name;
        float s = host.Scale();
        host.SetContentSize(int(820 * s), int(700 * s));

        // Icon + friendly name ("Local Disk (C:)") on the shell STA.
        struct Shell { ComPtr<IWICBitmap> bmp; std::wstring display, type; };
        auto sh = std::make_shared<Shell>();
        std::wstring path = f.path;
        int px = int(64 * s);
        AsyncSta(
            [sh, path, px] {
                if (FAILED(GetShellImage(path, px, SIIGBF_BIGGERSIZEOK, &sh->bmp)))
                    GetShellImage(path, px, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &sh->bmp);
                ComPtr<IShellItem> item;
                if (SUCCEEDED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
                    PWSTR dn = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &dn)) && dn) {
                        sh->display = dn;
                        CoTaskMemFree(dn);
                    }
                }
                sh->type = ShellTypeName(path);
            },
            [this, sh] {
                wic_ = sh->bmp;
                bmp_.Reset();
                if (!sh->display.empty()) name_ = sh->display;
                if (!sh->type.empty()) type_ = sh->type;
                host.Invalidate();
            });

        // Direct children (fast) -> ready; then the recursive count.
        struct List {
            std::vector<fil::ListRow> rows;
            size_t total = 0;
            bool more = false, error = false;
            uint64_t freeB = 0, totalB = 0;
            std::wstring fs, label;
        };
        auto ls = std::make_shared<List>();
        bool root = root_;
        Async(
            [this, ls, path, root] {
                std::vector<Child> kids;
                WIN32_FIND_DATAW fd;
                HANDLE h = FindFirstFileExW(LongPath(Join(path, L"*")).c_str(), FindExInfoBasic, &fd,
                                            FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (h == INVALID_HANDLE_VALUE) {
                    ls->error = GetLastError() != ERROR_FILE_NOT_FOUND;
                } else {
                    do {
                        if (IsDots(fd.cFileName)) continue;
                        // Like Explorer's default view: no hidden/system items in the list.
                        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) &&
                            (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM)) continue;
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
                        ++ls->total;
                        if (kids.size() < kListScanMax) {
                            Child c;
                            c.name = fd.cFileName;
                            c.dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                            c.size = (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                            c.mtime = fd.ftLastWriteTime;
                            kids.push_back(std::move(c));
                        }
                    } while (!Cancelled() && FindNextFileW(h, &fd));
                    FindClose(h);
                }
                std::sort(kids.begin(), kids.end(), [](const Child& a, const Child& b) {
                    if (a.dir != b.dir) return a.dir;
                    return StrCmpLogicalW(a.name.c_str(), b.name.c_str()) < 0;
                });
                for (size_t i = 0; i < kids.size() && i < kListMax; ++i) {
                    fil::ListRow r;
                    r.name = kids[i].name;
                    r.dir = kids[i].dir;
                    r.size = r.dir ? L"" : FormatSize(kids[i].size);
                    r.date = fil::ShortDate(kids[i].mtime);
                    ls->rows.push_back(std::move(r));
                }
                ls->more = ls->total > ls->rows.size();
                if (root) {
                    ULARGE_INTEGER freeU{}, totalU{}, availU{};
                    if (GetDiskFreeSpaceExW(path.c_str(), &availU, &totalU, &freeU)) {
                        ls->freeB = freeU.QuadPart;
                        ls->totalB = totalU.QuadPart;
                    }
                    wchar_t label[MAX_PATH + 1] = {}, fsName[MAX_PATH + 1] = {};
                    if (GetVolumeInformationW(path.c_str(), label, MAX_PATH, nullptr, nullptr, nullptr, fsName, MAX_PATH)) {
                        ls->label = label;
                        ls->fs = fsName;
                    }
                }
            },
            [this, ls] {
                rows_ = std::move(ls->rows);
                direct_ = ls->total;
                more_ = ls->more;
                denied_ = ls->error;
                freeB_ = ls->freeB;
                totalB_ = ls->totalB;
                fs_ = ls->fs;
                host.SetStatus((root_ ? std::wstring(L"Drive") : std::wstring(L"Folder")) + L"  ·  " + fil::Group(direct_) +
                               (direct_ == 1 ? L" item" : L" items"));
                SetReady();
                StartCount();
            });
    }

    void SayContent(std::vector<std::wstring>& lines) const override {
        const float from = scroll_.y - rowsTop_, to = from + scroll_.view;
        for (size_t i = size_t(std::max(0.f, from / fil::kRowH)); i < rows_.size() && i * fil::kRowH < to; ++i)
            lines.push_back(fil::SayListRow(rows_[i], multi_.count(int(i)) != 0));
    }

    void Render(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!ui_.Ensure(host, dc)) return;
        const Theme& th = host.GetTheme();
        if (wic_ && !bmp_) dc->CreateBitmapFromWicBitmap(wic_.Get(), nullptr, &bmp_);
        float W = rc.right - rc.left, m = fil::PageMargin(W);
        scroll_.view = rc.bottom - rc.top;
        float y = rc.top + ui::Tok::S5 - scroll_.y;
        float y0 = y;
        std::wstring type = !type_.empty() ? type_ : root_ ? L"Drive" : L"File folder";
        std::wstring sub = type;
        if (!root_ && (file_.modified.dwLowDateTime || file_.modified.dwHighDateTime))
            sub += L"  \u00B7  Modified " + FormatFileTime(file_.modified);
        if (root_ && !fs_.empty()) sub += L"  \u00B7  " + fs_;
        // Same header as the other document views; the live recursive count is a chip that updates.
        std::vector<fil::Chip> chips{{fil::Group(direct_) + (direct_ == 1 ? L" item" : L" items")}, {CountText()}};
        y = fil::DrawPageHeader(dc, ui_, th, host, m, rc.right - m, y, bmp_.Get(), 0xE8B7, name_, sub, chips);

        if (root_ && totalB_) {
            float bw = rc.right - 2 * m;
            float used = float(double(totalB_ - std::min(freeB_, totalB_)) / double(totalB_));
            D2D1_ROUNDED_RECT bg = D2D1::RoundedRect(D2D1::RectF(m, y, m + bw, y + 10), 5, 5);
            ui_.br->SetColor(th.panelHi);
            dc->FillRoundedRectangle(bg, ui_.br.Get());
            D2D1_COLOR_F c = used > 0.9f ? th.critical : th.accent;
            ui_.br->SetColor(c);
            dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(m, y, m + std::max(10.f, bw * used), y + 10), 5, 5), ui_.br.Get());
            y += 16;
            std::wstring t = FormatSize(freeB_) + L" free of " + FormatSize(totalB_) +
                             Format(L"  ·  %.0f%% used", used * 100.f);
            fil::DrawStr(dc, t, ui_.dim.Get(), D2D1::RectF(m, y, rc.right - m, y + 20), ui_.br.Get(), th.textDim);
            y += 30;
        }

        bool showPane=!multi_.empty() && rc.bottom>=185;
        float listRight=rc.right-m;
        if (showPane) {
            float left=std::max(W*.53f,W-480.f);
            if (W<540) left=std::max(135.f,W-224.f);
            pane_={left,std::clamp(y,12.f,std::max(12.f,rc.bottom-180.f)),rc.right-12,rc.bottom-12};
            listRight=left-18;
        } else pane_={};
        auto cols = fil::ListCols::For(m, listRight);
        if (denied_ && rows_.empty()) {
            fil::DrawStr(dc, L"This folder can't be read (access denied).", ui_.body.Get(),
                         D2D1::RectF(m, y, rc.right - m, y + 24), ui_.br.Get(), th.textDim);
            y += 30;
        } else if (rows_.empty()) {
            fil::DrawStr(dc, L"This folder is empty.", ui_.body.Get(), D2D1::RectF(m, y, rc.right - m, y + 24),
                         ui_.br.Get(), th.textDim);
            y += 30;
        } else {
            fil::DrawListHeader(dc, ui_, th, cols, y);
            y += fil::kRowH + ui::Tok::S1;
            rowsTop_ = y - (rc.top - scroll_.y);   // in content coordinates
            cols_ = cols;
            size_t first = size_t(std::max(0.f, (rc.top - y) / fil::kRowH));
            for (size_t i = first; i < rows_.size(); ++i) {
                float ry = y + i * fil::kRowH;
                if (ry > rc.bottom) break;
                fil::DrawListRow(dc, ui_, th, cols, ry, rows_[i], int(i) == hover_, multi_.count(int(i)) != 0);
            }
            y += rows_.size() * fil::kRowH;
            if (more_) {
                std::wstring t = L"… and " + fil::Group(direct_ - rows_.size()) + L" more";
                fil::DrawStr(dc, t, ui_.dim.Get(), D2D1::RectF(m + 28, y + 6, rc.right - m, y + 28), ui_.br.Get(), th.textDim);
                y += 30;
            }
        }
        scroll_.content = (y - y0) + 48;
        scroll_.Clamp();
        auto list=rc;
        if (showPane) { list.right=pane_.left-6; DrawPane(dc); }
        scroll_.DrawBar(dc, list, ui_.br.Get(), th);
    }

    void OnTimer() override {
        BeginPane();
        if (counts_ && counts_->done && !countReported_) {
            countReported_=true;
            std::wstring st = (root_ ? std::wstring(L"Drive") : std::wstring(L"Folder")) + L"  ·  " +
                              (counts_->capped ? L"at least " : L"") + fil::Group(counts_->files) + L" files  ·  " +
                              FormatSize(counts_->bytes);
            host.SetStatus(st);
            host.InfoChanged();
            fil::DumpInfoForTest(*this);
        }
        if (countReported_ && !sideQueued_) host.StopTimer();
        host.Invalidate();
    }

    void BuildInfo(std::vector<InfoSection>& out) override {
        InfoSection s;
        s.title = root_ ? L"Drive" : L"Folder";
        if (sideRow_>=0 && side_ && size_t(sideRow_)<rows_.size()) {
            s.rows.push_back({L"Selected item",rows_[sideRow_].name});
            s.rows.push_back({L"Pane",side_->kind});
        }
        if (!type_.empty()) s.rows.push_back({L"Type", type_});
        s.rows.push_back({L"Items", fil::Group(direct_) + L" (top level, hidden items not counted)"});
        if (!counts_ || !counts_->done) {
            s.rows.push_back({L"Contents", L"counting…"});
        } else {
            std::wstring pre = counts_->capped ? L"at least " : L"";
            s.rows.push_back({L"Files", pre + fil::Group(counts_->files)});
            s.rows.push_back({L"Folders", pre + fil::Group(counts_->dirs)});
            s.rows.push_back({L"Total size", pre + FormatSize(counts_->bytes) + Format(L" (%s bytes)", fil::Group(counts_->bytes).c_str())});
            if (counts_->capped) s.rows.push_back({L"Note", L"Count stopped after 3 s / 300 000 entries"});
        }
        if (root_ && totalB_) {
            s.rows.push_back({L"Capacity", FormatSize(totalB_)});
            s.rows.push_back({L"Free", FormatSize(freeB_) + Format(L" (%.0f%%)", 100.0 * double(freeB_) / double(totalB_))});
            if (!fs_.empty()) s.rows.push_back({L"File system", fs_});
        }
        out.push_back(std::move(s));
    }
    bool OnMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
        if (msg == WM_MOUSEWHEEL) {
            if (scroll_.Wheel(wp)) { UpdateHover(pt); host.Invalidate(); }
            return true;
        }
        if (!multi_.empty() && pane_.right>0 && ui::InRect(pane_,pt) && pendingSingle_<0) {
            if (hover_>=0) { hover_=-1; host.Invalidate(); }
            if (sideRow_>=0) {
                if (open_.Track(msg,pt)) PreviewRow(sideRow_);
                host.Invalidate();
            }
            return true;
        }
        if (open_.hover || open_.pressed) { open_.hover=open_.pressed=false; host.Invalidate(); }
        int r = RowAtPt(pt);
        switch (msg) {
        case WM_MOUSEMOVE:
            UpdateHover(pt);
            return false;
        case WM_MOUSELEAVE: if (hover_ != -1) { hover_ = -1; host.Invalidate(); } return false;
        case WM_LBUTTONUP:
            if (pendingSingle_ >= 0) { multi_ = {pendingSingle_}; sel_ = anchor_ = pendingSingle_; pendingSingle_ = -1; SelectPane(); }
            return false;
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN: {
            keys_ = false;
            bool ctrl = (wp & MK_CONTROL) != 0, shift = (wp & MK_SHIFT) != 0;
            if (r < 0) {
                if (msg == WM_LBUTTONDOWN && !ctrl && !shift && (sel_ != -1 || !multi_.empty())) { sel_ = -1; multi_.clear(); SelectPane(); }
                return false;
            }
            if (msg == WM_RBUTTONDOWN) {
                if (!multi_.count(r)) { multi_ = {r}; anchor_ = r; }
                sel_ = r;
            } else if (ctrl) {
                if (!multi_.erase(r)) multi_.insert(r);
                sel_ = anchor_ = r;
            } else if (shift && anchor_ >= 0) {
                multi_.clear();
                for (int i = std::min(anchor_, r); i <= std::max(anchor_, r); ++i) multi_.insert(i);
                sel_ = r;
            } else if (multi_.count(r) && multi_.size() > 1) {
                pendingSingle_ = r;   // maybe a drag of the whole selection; decided on mouse up
                sel_ = r;
            } else {
                multi_ = {r}; sel_ = anchor_ = r;
            }
            SelectPane();
            if (msg == WM_LBUTTONDOWN && multi_.count(r)) {
                auto self = std::static_pointer_cast<FolderPreviewer>(shared_from_this());
                filedrag::Arm(GetCapture(), {LONG(pt.x * host.Scale()), LONG(pt.y * host.Scale())},
                    [self, wp](filedrag::Ticket ticket) {
                        if (self->Cancelled()) return;
                        self->pendingSingle_ = -1;
                        self->BeginDrag(ticket, wp);
                    });
            }
            host.Invalidate();
            return true;
        }
        case WM_LBUTTONDBLCLK:
            if (r < 0) return false;   // empty area: host toggles fullscreen
            PreviewRow(r);
            return true;
        }
        return false;
    }
    // F6 goes to the list; from there Enter opens an item and Esc goes back. The arrows move once one is selected.
    bool WantsKey(UINT vk) override {
        if (keys_ && (vk==VK_RETURN || vk==VK_ESCAPE || vk==VK_UP || vk==VK_DOWN)) return true;
        if (!keys_ && !rows_.empty() && keys::Is(L"view.focus_controls",vk,GetKeyState(VK_CONTROL)<0,GetKeyState(VK_SHIFT)<0)) return true;
        return sideRow_>=0 && (vk==VK_UP || vk==VK_DOWN) &&
            (keys::Is(L"prev",vk,false,false) || keys::Is(L"next",vk,false,false));
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
        if (!ctrl && !shift && WantsKey(vk)) {
            if (vk==VK_ESCAPE) { keys_=false; sel_=anchor_=-1; multi_.clear(); SelectPane(); host.Invalidate(); return true; }
            if (vk==VK_RETURN) { PreviewRow(sel_); return true; }
            const bool move=vk==VK_UP || vk==VK_DOWN;
            if (!move) keys_=true;
            int row=std::clamp(move?sel_+(vk==VK_DOWN?1:-1):sel_,0,int(rows_.size())-1);
            if (keys_) ui::Announce(host.Window(),rows_[size_t(row)].name+(rows_[size_t(row)].dir?L", folder":L""));
            if (row!=sideRow_) {
                sel_=anchor_=row; multi_={row};
                float top=rowsTop_+row*fil::kRowH;
                scroll_.y=std::max(0.f,std::clamp(scroll_.y,std::min(top,top+fil::kRowH-scroll_.view),top));
                scroll_.Clamp(); SelectPane();
            }
            return true;
        }
        if (ctrl && vk == 'C' && sel_ >= 0) {
            std::wstring t;
            for (int i : multi_) if (size_t(i) < rows_.size()) t += (t.empty() ? L"" : L"\r\n") + ChildPath(i);
            fil::CopyText(host.Window(), t.empty() ? ChildPath(sel_) : t);
            return true;
        }
        if (scroll_.Key(vk, ctrl)) { host.Invalidate(); return true; }
        return false;
    }

    enum : UINT { kMiPreview = 1, kMiExplorer, kMiCopyItemPath, kMiOpenItem };
    void BuildMenu(Menu& m) override {
        bool sel = sel_ >= 0 && size_t(sel_) < rows_.size();
        if (sel) {
            m.Add(kMiPreview, L"Preview " + rows_[size_t(sel_)].name);
            m.Add(kMiOpenItem, L"Open " + rows_[size_t(sel_)].name);
        }
        m.Add(kMiExplorer, L"Open in Explorer");
        m.Add(kMiCopyItemPath, L"Copy item path", L"Ctrl+C", sel);
    }
    void OnMenu(UINT id) override {
        bool sel = sel_ >= 0 && size_t(sel_) < rows_.size();
        switch (id) {
        case kMiPreview: if (sel) PreviewRow(sel_); break;
        case kMiOpenItem:
            if (sel && !fil::DryRun(L"open " + ChildPath(sel_))) ShellOpen(ChildPath(sel_));
            break;
        case kMiExplorer:
            // With a selected row: Explorer opens this folder with that item selected.
            if (sel) fil::RevealInExplorer(ChildPath(sel_));
            else if (!fil::DryRun(L"open in Explorer: " + file_.path))
                ShellExecuteW(nullptr, L"open", file_.path.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case kMiCopyItemPath: if (sel) fil::CopyText(host.Window(), ChildPath(sel_)); break;
        }
    }
    void OnDeviceLost() override { ui_.DropDevice(); bmp_.Reset(); sideBitmap_.Reset(); }
    void Close() override {
        host.StopTimer();
        ++sideRequest_; side_.reset(); sideBitmap_.Reset(); sideRow_=-1;
        rows_.clear();
        wic_.Reset();
        bmp_.Reset();
    }

private:
#include "fil_folder_pane.h"
    // Drag the selected rows out of the window as real files. Shift at the start of the drag allows Move too.
    void BeginDrag(filedrag::Ticket ticket, WPARAM wp) {
        std::vector<std::wstring> paths;
        for (int i : multi_) if (i >= 0 && size_t(i) < rows_.size()) paths.push_back(ChildPath(i));
        if (paths.empty()) return;
        Log(L"folder: drag out %zu item(s)", paths.size());
        filedrag::Files(ticket, std::move(paths), (wp & MK_SHIFT) != 0, &host);
    }
    std::wstring ChildPath(int r) const { return Join(file_.path, rows_[size_t(r)].name.c_str()); }
    int RowAtPt(D2D1_POINT_2F pt) const {
        if (rowsTop_ <= 0 || pt.x < cols_.x0 - 6 || pt.x > cols_.dateR + 6) return -1;
        return fil::RowAt(pt.y + scroll_.y, rowsTop_, rows_.size());
    }
    void UpdateHover(D2D1_POINT_2F pt) {
        int r = RowAtPt(pt);
        if (r != hover_) { hover_ = r; host.Invalidate(); }
    }
    void PreviewRow(int r) {
        if (r < 0 || size_t(r) >= rows_.size()) return;
        std::wstring path = ChildPath(r);
        Log(L"folder: sub-preview %s", path.c_str());
        // Deferred: PreviewPath replaces this previewer, so not from inside our own OnMouse.
        auto self = std::static_pointer_cast<FolderPreviewer>(shared_from_this());
        host.Post([self, path] { if (!self->Cancelled()) self->host.PreviewPath(path); });
    }

    std::wstring CountText() const {
        if (!counts_) return L"Counting…";
        uint64_t f = counts_->files, d = counts_->dirs, b = counts_->bytes;
        std::wstring t = fil::Group(f) + (f == 1 ? L" file" : L" files") + L", " + fil::Group(d) +
                         (d == 1 ? L" folder" : L" folders") + L"  ·  " + FormatSize(b);
        if (!counts_->done) return L"Counting…  " + t;
        if (counts_->capped) return L"At least " + t;
        return t;
    }

    void StartCount() {
        counts_ = std::make_shared<Counts>();
        host.StartTimer(100);   // repaint partial results ~10x per second
        auto c = counts_;
        std::wstring start = LongPath(file_.path);
        Async([this, c, start] {
            double t0 = NowMs();
            std::vector<std::wstring> stack{start};
            uint64_t seen = 0;
            WIN32_FIND_DATAW fd;
            while (!stack.empty() && !Cancelled()) {
                std::wstring dir = std::move(stack.back());
                stack.pop_back();
                HANDLE h = FindFirstFileExW(Join(dir, L"*").c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch,
                                            nullptr, FIND_FIRST_EX_LARGE_FETCH);
                if (h == INVALID_HANDLE_VALUE) continue;
                do {
                    if (IsDots(fd.cFileName)) continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        c->dirs.fetch_add(1, std::memory_order_relaxed);
                        // Don't follow junctions / symlinks: loops and double counting.
                        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) stack.push_back(Join(dir, fd.cFileName));
                    } else {
                        c->files.fetch_add(1, std::memory_order_relaxed);
                        c->bytes.fetch_add((uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow, std::memory_order_relaxed);
                    }
                    if ((++seen & 255) == 0 && (Cancelled() || NowMs() - t0 > kCountMs || seen >= kCountMax)) {
                        c->capped = true;
                        break;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
                if (c->capped) break;
            }
            c->done = true;
        });
    }

    FileInfo file_;
    bool root_ = false, more_ = false, denied_ = false;
    std::wstring name_, type_, fs_;
    size_t direct_ = 0;
    uint64_t freeB_ = 0, totalB_ = 0;
    std::vector<fil::ListRow> rows_;
    std::shared_ptr<Counts> counts_;
    ComPtr<IWICBitmap> wic_;
    ComPtr<ID2D1Bitmap> bmp_;
    fil::Ui ui_;
    fil::Scroller scroll_;
    fil::ListCols cols_{};
    float rowsTop_ = 0;
    bool keys_ = false;   // the keyboard is in the list
    int hover_ = -1, sel_ = -1, anchor_ = -1, pendingSingle_ = -1;
    std::set<int> multi_;   // selected row indexes
};

} // namespace

void RegisterFolderPreviewer() {
    PreviewerDesc d{L"files.folder", kPrioDocument, [](const FileInfo& f) { return f.isDir; },
                    [](IHost& h) -> std::shared_ptr<Previewer> { return std::make_shared<FolderPreviewer>(h); }};
    d.category = L"Folders & shortcuts";
    d.exts = nullptr;   // folders and drives (no extension)
    d.about = L"Folders and drives: shell icon and name, a live recursive count of files, folders and total size "
              L"(capped at 3 s / 300 000 entries so huge trees never stall), free space bar for drives, and the first "
              L"300 items sorted like Explorer (hidden items skipped). Select an item for the side preview. Double-click for a full preview in "
              L"Pluto - folders open as another folder preview - and Backspace to go back up.";
    AddPreviewer(d);
}

} // namespace glimpse
