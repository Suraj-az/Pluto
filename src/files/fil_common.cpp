#include "fil_common.h"
#include "core/file_drag.h"
#include <shlobj.h>
#include <shobjidl.h>

namespace glimpse {

void RegisterFilePreviewers() {
    RegisterHandlerPreviewer();
    RegisterOfficePreviewer();
    RegisterArchivePreviewer();
    RegisterComicPreviewer();
    RegisterNotebookPreviewer();
    RegisterEbookPreviewer();
    RegisterProgramPreviewer();
    RegisterCertPreviewer();
    RegisterFontPreviewer();
    RegisterFolderPreviewer();
    RegisterShortcutPreviewer();
    RegisterAppleDoublePreviewer();
    RegisterInfoPreviewer();
}

namespace fil {

std::wstring Group(uint64_t n) {
    std::wstring d = std::to_wstring(n), out;
    int k = 0;
    for (size_t i = d.size(); i-- > 0;) {
        out.insert(out.begin(), d[i]);
        if (++k % 3 == 0 && i > 0) out.insert(out.begin(), L' ');
    }
    return out;
}

std::wstring ShortDate(const FILETIME& ft) {
    if (!ft.dwLowDateTime && !ft.dwHighDateTime) return {};
    return FormatFileTime(ft);
}

ComPtr<IDWriteTextFormat> MakeFormat(IHost& host, const wchar_t* family, float size, DWRITE_FONT_WEIGHT w,
                                     DWRITE_TEXT_ALIGNMENT align, bool wrap) {
    ComPtr<IDWriteTextFormat> f;
    auto* dw = host.DWrite();
    if (FAILED(dw->CreateTextFormat(family, nullptr, w, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                    L"", &f)))
        return nullptr;
    f->SetTextAlignment(align);
    if (!wrap) {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        DWRITE_TRIMMING tr{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
        ComPtr<IDWriteInlineObject> ell;
        dw->CreateEllipsisTrimmingSign(f.Get(), &ell);
        f->SetTrimming(&tr, ell.Get());
    } else {
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_EMERGENCY_BREAK);
    }
    return f;
}

bool Ui::Ensure(IHost& host, ID2D1DeviceContext* dc) {
    const Theme& th = host.GetTheme();
    if (!title) {
        title = MakeFormat(host, th.uiFont, 20.f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        h2 = MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        body = MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        dim = MakeFormat(host, th.uiFont, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, true);
        cell = MakeFormat(host, th.uiFont, ui::Tok::Body, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        cellR = MakeFormat(host, th.uiFont, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_TRAILING, false);
        note = MakeFormat(host, th.uiFont, ui::Tok::Caption, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, false);
        icon = MakeFormat(host, th.iconFont, ui::Tok::Icon, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
        chev = MakeFormat(host, th.iconFont, 10.f, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
        chip = MakeFormat(host, th.uiFont, ui::Tok::TextSm, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_CENTER, false);
        for (auto* f : {cell.Get(), cellR.Get(), note.Get(), icon.Get(), chev.Get(), chip.Get()})
            if (f) f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    }
    if (!br) dc->CreateSolidColorBrush(th.text, &br);
    return title && body && cell && cellR && note && icon && chev && br;
}

void DrawStr(ID2D1DeviceContext* dc, const std::wstring& s, IDWriteTextFormat* f, const D2D1_RECT_F& r,
             ID2D1SolidColorBrush* br, D2D1_COLOR_F c) {
    if (s.empty() || !f || r.right <= r.left) return;
    br->SetColor(c);
    dc->DrawText(s.c_str(), (UINT32)s.size(), f, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

bool Scroller::Wheel(WPARAM wp) {
    float notches = GET_WHEEL_DELTA_WPARAM(wp) / float(WHEEL_DELTA);
    UINT lines = 3;
    SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &lines, 0);
    float step = lines == WHEEL_PAGESCROLL ? view * 0.9f : std::max(1u, lines) * kRowH;
    float old = y;
    y -= notches * step;
    Clamp();
    return y != old;
}

bool Scroller::Key(UINT vk, bool ctrl) {
    switch (vk) {
    case VK_PRIOR: y -= view * 0.9f; break;
    case VK_NEXT: y += view * 0.9f; break;
    case VK_HOME: y = 0; break;
    case VK_END: y = Max(); break;
    case VK_UP: if (!ctrl) return false; y -= 52; break;
    case VK_DOWN: if (!ctrl) return false; y += 52; break;
    default: return false;
    }
    Clamp();
    return true;
}

void Scroller::DrawBar(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc, ID2D1SolidColorBrush* br, const Theme& th) const {
    if (content <= view + 1 || view <= 0) return;
    float H = rc.bottom - rc.top;
    float h = std::max(28.f, H * view / content);
    float t = rc.top + (H - h) * (y / std::max(1.f, Max()));
    ui::DrawScrollThumb(dc, br, th, D2D1::RectF(rc.right - 12, t + 2, rc.right, t + h - 2), false);
}

ListCols ListCols::For(float left, float right) {
    ListCols c{};
    c.x0 = left;
    c.dateR = right;
    float W = right - left;
    float dateW = W > 560 ? 150.f : W > 420 ? 120.f : 0.f;
    float sizeW = W > 340 ? 86.f : 0.f;
    c.dateL = right - dateW;
    c.sizeR = c.dateL - (dateW > 0 ? ui::Tok::S5 : 0.f);
    c.nameR = c.sizeR - sizeW - 12.f;
    return c;
}

void DrawListHeader(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, const ListCols& c, float y) {
    D2D1_RECT_F r{c.x0 + 44, y, c.nameR, y + kRowH};
    DrawStr(dc, L"Name", ui.note.Get(), r, ui.br.Get(), th.textDim);
    if (c.sizeR - 4 > c.nameR + 12) {
        ui.cellR->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
        DrawStr(dc, L"Size", ui.cellR.Get(), D2D1::RectF(c.nameR + 12, y, c.sizeR, y + kRowH), ui.br.Get(), th.textDim);
    }
    if (c.dateR > c.dateL)
        DrawStr(dc, L"Modified", ui.note.Get(), D2D1::RectF(c.dateL, y, c.dateR, y + kRowH), ui.br.Get(), th.textDim);
    ui.br->SetColor(th.border);
    dc->DrawLine(D2D1::Point2F(c.x0, y + kRowH - 0.5f), D2D1::Point2F(c.dateR, y + kRowH - 0.5f), ui.br.Get(), 1.f);
}

std::wstring SayListRow(const ListRow& r, bool selected) {
    const size_t dot = r.dir ? std::wstring::npos : r.name.rfind(L'.');
    std::wstring ext = dot == std::wstring::npos || r.name.size() - dot > 12 ? L"" : r.name.substr(dot + 1);
    for (auto& c : ext) c = wchar_t(towupper(c));
    std::wstring t = r.name.substr(0, 500) + (r.dir ? L", folder" : ext.empty() ? L", file" : L", " + ext + L" file");
    if (r.expanded) t += L", open";
    for (auto* s : {&r.size, &r.date}) if (!s->empty()) t += L", " + *s;
    return selected ? t + L", selected" : t;
}

void DrawListRow(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, const ListCols& c, float y, const ListRow& row,
                 bool hover, bool selected) {
    if (hover || selected) {
        ui::Painter(dc, th, nullptr).ListRow(D2D1::RectF(c.x0 - ui::Tok::S2, y + 1, c.dateR + ui::Tok::S2, y + kRowH - 1), hover, selected);
    }
    float x = c.x0 + std::min(row.depth, 24) * 18.f;
    // Segoe Fluent: E76C chevron right, E70D chevron down (small, like Explorer's navigation tree).
    if (row.expandable)
        DrawStr(dc, row.expanded ? L"" : L"", ui.chev.Get(), D2D1::RectF(x, y, x + 16, y + kRowH), ui.br.Get(),
                th.textDim);
    float ix = x + 18;
    // Segoe Fluent: E8B7 folder (Explorer's folder yellow), E8A5 document.
    DrawStr(dc, row.dir ? L"" : L"", ui.icon.Get(), D2D1::RectF(ix, y, ix + 20, y + kRowH), ui.br.Get(),
            row.dir ? ui::FolderColor() : th.textDim);
    DrawStr(dc, row.name, ui.cell.Get(), D2D1::RectF(ix + 26, y, c.nameR, y + kRowH), ui.br.Get(), th.text);
    if (c.sizeR - 4 > c.nameR + 12)
        DrawStr(dc, row.size, ui.cellR.Get(), D2D1::RectF(c.nameR + 12, y, c.sizeR, y + kRowH), ui.br.Get(), th.textDim);
    if (c.dateR > c.dateL)
        DrawStr(dc, row.date, ui.note.Get(), D2D1::RectF(c.dateL, y, c.dateR, y + kRowH), ui.br.Get(), th.textDim);
}

bool CopyText(HWND owner, const std::wstring& text) {
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, bytes);
    bool ok = false;
    if (g) {
        if (void* p = GlobalLock(g)) {
            memcpy(p, text.c_str(), bytes);
            GlobalUnlock(g);
            ok = SetClipboardData(CF_UNICODETEXT, g) != nullptr;
        }
        if (!ok) GlobalFree(g);
    }
    CloseClipboard();
    Log(L"files: copied %zu chars to the clipboard%s", text.size(), ok ? L"" : L" (FAILED)");
    return ok;
}

bool DryRun(const std::wstring& what) {
    wchar_t v[8] = {};
    if (GetEnvironmentVariableW(L"PLUTO_FILES_DRYRUN", v, 8) && v[0] == L'1') {
        Out(L"files: would %s", what.c_str());
        return true;
    }
    Log(L"files: %s", what.c_str());
    return false;
}

void RevealInExplorer(const std::wstring& path) {
    if (DryRun(L"reveal in Explorer: " + path)) return;
    PIDLIST_ABSOLUTE pidl = ILCreateFromPathW(path.c_str());
    if (pidl) {
        SHOpenFolderAndSelectItems(pidl, 0, nullptr, 0);
        ILFree(pidl);
    }
}

void DumpInfoForTest(Previewer& p) {
    wchar_t v[4] = {};
    if (!GetEnvironmentVariableW(L"PLUTO_TEST_DUMP_INFO", v, 4) || v[0] != L'1') return;
    std::vector<InfoSection> secs;
    p.BuildInfo(secs);
    for (auto& s : secs) {
        Out(L"info [%s]", s.title.c_str());
        for (auto& r : s.rows) Out(L"info   %s = %s%s", r.key.c_str(), r.value.c_str(), r.link.empty() ? L"" : L"  (link)");
    }
}

float DrawPageHeader(ID2D1DeviceContext* dc, Ui& ui, const Theme& th, IHost& host, float m, float right, float y,
                     ID2D1Bitmap* icon, wchar_t glyph, const std::wstring& title, const std::wstring& subtitle,
                     const std::vector<Chip>& chips) {
    namespace Tok = ui::Tok;
    constexpr float kTile = 48, kChipH = Tok::BadgeH;
    ui::Painter p(dc, th, host.DWrite());
    D2D1_RECT_F tile = D2D1::RectF(m, y, m + kTile, y + kTile);
    if (icon) {
        D2D1_SIZE_F s = icon->GetSize();
        float k = std::min(kTile / s.width, kTile / s.height);
        float w = s.width * k, h = s.height * k;
        dc->DrawBitmap(icon, D2D1::RectF(m + (kTile - w) / 2, y + (kTile - h) / 2, m + (kTile + w) / 2, y + (kTile + h) / 2), 1.f,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else if (glyph) {
        p.FillRound(tile, Tok::Radius, th.selection);
        p.Glyph(glyph, tile, Tok::IconLg + 4, th.accent);
    }
    float tx = m + kTile + Tok::S3;
    DrawStr(dc, title, ui.title.Get(), D2D1::RectF(tx, y - 2, right, y + 26), ui.br.Get(), th.text);
    DrawStr(dc, subtitle, ui.cell.Get(), D2D1::RectF(tx, y + 26, right, y + 48), ui.br.Get(), th.textDim);
    y += kTile + Tok::S4;
    if (chips.empty()) return y - Tok::S4 + Tok::S5;
    float cx = m;
    for (auto& c : chips) {
        float w = p.BadgeWidth(c.text);
        if (cx + w > right && cx > m) { cx = m; y += kChipH + Tok::S2; }
        p.Badge(D2D1::Point2F(cx, y + kChipH / 2), c.text, c.bad ? ui::BadgeKind::Critical : ui::BadgeKind::Neutral);
        cx += w + Tok::S2;
    }
    return y + kChipH + Tok::S5;
}

bool DrawButtonRow(ID2D1DeviceContext* dc, const Theme& th, IHost& host, ui::Button* btns, const wchar_t* const* labels,
                   int n, float cx, float y) {
    ui::Painter p(dc, th, host.DWrite());
    ui::Row row(D2D1::RectF(cx - 2000, y, cx + 2000, y + ui::Tok::Btn));   // wide: the center group is what matters
    int slots[8] = {};
    n = std::min(n, 8);
    for (int i = 0; i < n; ++i)
        slots[i] = row.Center(std::max(112.f, p.MeasureText(labels[i], ui::Tok::Text) + 2 * ui::Tok::S4) + ui::Tok::S1);
    row.Layout();
    bool anim = false;
    for (int i = 0; i < n; ++i) {
        // Filled text buttons need more air than icon buttons: BtnGap + S1 inset = S2 between them.
        btns[i].rect = row.Rect(slots[i]);
        btns[i].rect.left += ui::Tok::S1 / 2;
        btns[i].rect.right -= ui::Tok::S1 / 2;
        p.TextButton(btns[i], labels[i], i == 0 && btns[i].enabled);   // a disabled button is never accent-coloured
        anim |= btns[i].hoverAnim.Running();
    }
    return anim;
}

RECT ScreenRect(IHost& host, const D2D1_RECT_F& r) {
    RECT c{};
    GetWindowRect(host.ContentWindow(), &c);
    float s = host.Scale();
    return RECT{c.left + LONG(r.left * s), c.top + LONG(r.top * s), c.left + LONG(r.right * s), c.top + LONG(r.bottom * s)};
}

std::wstring BaseName(const std::wstring& p) {
    std::wstring s = p;
    while (!s.empty() && (s.back() == L'/' || s.back() == L'\\')) s.pop_back();
    size_t k = s.find_last_of(L"/\\");
    return k == std::wstring::npos ? s : s.substr(k + 1);
}

namespace {
void DeleteTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            std::wstring n = fd.cFileName;
            if (n == L"." || n == L"..") continue;
            std::wstring p = dir + L"\\" + n;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                DeleteTree(p);
            } else {
                SetFileAttributesW(p.c_str(), FILE_ATTRIBUTE_NORMAL);
                DeleteFileW(p.c_str());   // fails harmlessly while a preview still has it open
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}
} // namespace

std::wstring NewPreviewTempDir() {
    wchar_t tmp[MAX_PATH + 1] = {};
    GetTempPathW(MAX_PATH, tmp);
    std::wstring base = std::wstring(tmp) + L"Pluto";
    CreateDirectoryW(base.c_str(), nullptr);
    base += L"\\preview";
    CreateDirectoryW(base.c_str(), nullptr);
    filedrag::SweepDragTemp();
    // Sweep leftovers of earlier previews (older than an hour). Best effort: files in use stay.
    FILETIME nowFt;
    GetSystemTimeAsFileTime(&nowFt);
    uint64_t now = (uint64_t(nowFt.dwHighDateTime) << 32) | nowFt.dwLowDateTime;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((base + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
            uint64_t t = (uint64_t(fd.ftCreationTime.dwHighDateTime) << 32) | fd.ftCreationTime.dwLowDateTime;
            if (now > t && now - t > 36000000000ull) DeleteTree(base + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    for (unsigned i = 0; i < 16; ++i) {
        unsigned r = unsigned(q.QuadPart) * 2654435761u ^ (GetCurrentThreadId() << 12) ^ (i * 7919u);
        std::wstring d = base + Format(L"\\%08x", r);
        if (CreateDirectoryW(d.c_str(), nullptr)) return d;
    }
    return {};
}

std::wstring PickFolder(HWND owner, const wchar_t* title) {
    wchar_t env[MAX_PATH + 1] = {};
    if (GetEnvironmentVariableW(L"PLUTO_TEST_PICK_FOLDER", env, MAX_PATH) && env[0]) {
        CreateDirectoryW(env, nullptr);
        return env;
    }
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return {};
    DWORD opts = 0;
    dlg->GetOptions(&opts);
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    if (title) dlg->SetTitle(title);
    if (FAILED(dlg->Show(owner))) return {};
    ComPtr<IShellItem> item;
    PWSTR p = nullptr;
    std::wstring r;
    if (SUCCEEDED(dlg->GetResult(&item)) && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &p)) && p) {
        r = p;
        CoTaskMemFree(p);
    }
    return r;
}

} // namespace fil
} // namespace glimpse
