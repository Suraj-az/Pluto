#include "image/img_compare.h"
#include "core/config.h"
#include "core/keymap.h"
#include "core/quick_actions.h"
#include "core/util.h"
#include "ui/ui_native_dialog.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <shobjidl.h>
#include <memory>
#include <mutex>
#include <thread>

namespace glimpse::img {
namespace {
constexpr UINT kLoaded = WM_APP + 31;
constexpr int kA = 101, kB = 102, kLink = 103, kOut = 104, kIn = 105, kFit = 106, kCanvas = 107, kStatus = 108;
struct Surface {
    UINT w = 0, h = 0;
    std::vector<BYTE> pixels;
    bool finished = false;
};
struct Loading {
    std::atomic<bool> cancelled{false};
    std::atomic<unsigned> generation{0};
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<std::wstring> paths;
    std::array<Surface,2> pending;
};
struct Compare {
    ui::NativeDialogLook look;
    std::vector<std::wstring> files;
    std::shared_ptr<Loading> load = std::make_shared<Loading>();
    std::array<Surface,2> surfaces;
    int active = 0;
    int zoom[2]{1,1};
    void Update(HWND h) const {
        const Surface& s = surfaces[active];
        std::wstring status = active ? L"B  " : L"A  ";
        status += files[active];
        if (!s.finished) status += L"  -  Loading...";
        else if (s.pixels.empty()) status += L"  -  Cannot compare this file. Choose a local, single-frame image up to 64 MP.";
        else status += L"  -  " + std::to_wstring(zoom[active]) + L"x fit";
        SetDlgItemTextW(h,kStatus,status.c_str());
        EnableWindow(GetDlgItem(h,kOut),zoom[active] > 1);
        EnableWindow(GetDlgItem(h,kIn),zoom[active] < 4);
        InvalidateRect(GetDlgItem(h,kCanvas),nullptr,FALSE);
    }
    void Zoom(HWND h, int value) {
        zoom[active] = std::clamp(value,1,4);
        if (IsDlgButtonChecked(h,kLink) == BST_CHECKED) zoom[1-active] = zoom[active];
        Update(h);
    }
    void ChangePair(HWND h) {
        ComPtr<IFileOpenDialog> picker;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog,nullptr,CLSCTX_INPROC_SERVER,IID_PPV_ARGS(&picker)))) return;
        DWORD flags = 0;
        picker->GetOptions(&flags);
        picker->SetOptions(flags | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        COMDLG_FILTERSPEC types[] = {{L"Still images", L"*.jpg;*.jpeg;*.jpe;*.jfif;*.png;*.bmp;*.tif;*.tiff"}};
        picker->SetFileTypes(1,types);
        picker->SetTitle(L"Choose two local images");
        if (picker->Show(h) != S_OK) return;
        ComPtr<IShellItemArray> items;
        DWORD count = 0;
        std::vector<std::wstring> pair;
        if (SUCCEEDED(picker->GetResults(&items)) && SUCCEEDED(items->GetCount(&count)) && count == 2) {
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IShellItem> item;
                PWSTR path = nullptr;
                if (FAILED(items->GetItemAt(i,&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH,&path))) break;
                if (qa::ComparisonName(path)) pair.emplace_back(path);
                CoTaskMemFree(path);
            }
        }
        if (pair.size() != 2) { SetDlgItemTextW(h,kStatus,L"Choose exactly two local JPEG, PNG, BMP or TIFF files."); return; }
        files = std::move(pair);
        active = 0; zoom[0] = zoom[1] = 1;
        surfaces = {};
        {
            std::lock_guard lock(load->mutex);
            load->paths = files;
            load->pending = {};
            ++load->generation;
        }
        load->changed.notify_one();
        Update(h);
    }
    void Start(HWND h) {
        RECT r{};
        GetClientRect(GetDlgItem(h,kCanvas),&r);
        UINT w = std::clamp<LONG>(r.right,1,1920), height = std::clamp<LONG>(r.bottom,1,1080);
        // The two retained surfaces are at most 1920 x 1080 each. Only one decoder runs at once.
        load->paths = files;
        load->generation = 1;
        std::thread([h, state=load, w, height] {
            ComInit com(COINIT_MULTITHREADED);
            SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
            unsigned generation = 0;
            while (!state->cancelled) {
                std::vector<std::wstring> files;
                {
                    std::unique_lock lock(state->mutex);
                    state->changed.wait(lock,[&] { return state->cancelled || generation != state->generation; });
                    if (state->cancelled) return;
                    files = state->paths;
                    generation = state->generation;
                }
                auto cancelled = [&] { return state->cancelled || generation != state->generation; };
                for (int i=0; i<2 && !cancelled(); ++i) {
                    Surface s;
                    try {
                        ComPtr<IWICBitmap> bitmap;
                        if (SUCCEEDED(DecodeComparisonStill(files[i],w,height,cancelled,&bitmap)) && bitmap && !cancelled() &&
                            SUCCEEDED(bitmap->GetSize(&s.w,&s.h)) && s.w && s.h && s.w <= w && s.h <= height) {
                            s.pixels.resize(size_t(s.w)*s.h*4);
                            if (FAILED(bitmap->CopyPixels(nullptr,s.w*4,UINT(s.pixels.size()),s.pixels.data()))) s.pixels.clear();
                        }
                    } catch (...) { s.pixels.clear(); }
                    s.finished = true;
                    {
                        std::lock_guard lock(state->mutex);
                        if (cancelled()) break;
                        state->pending[i] = std::move(s);
                    }
                    PostMessageW(h,kLoaded,i,generation);
                }
            }
        }).detach();
    }
    void Paint(const DRAWITEMSTRUCT& d) const {
        RECT r = d.rcItem;
        FillRect(d.hDC,&r,(HBRUSH)GetStockObject(BLACK_BRUSH));
        const Surface& s = surfaces[active];
        if (s.pixels.empty()) return;
        // Center crop at the selected magnification. Both files use the same relative zoom.
        int cw = std::max(1,int(s.w)/zoom[active]), ch = std::max(1,int(s.h)/zoom[active]);
        double fit = std::min(double(r.right-r.left)/s.w,double(r.bottom-r.top)/s.h);
        int dw = std::max(1,int(s.w*fit)), dh = std::max(1,int(s.h*fit));
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = s.w; bi.bmiHeader.biHeight = -LONG(s.h);
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        SetStretchBltMode(d.hDC,HALFTONE);
        SetBrushOrgEx(d.hDC,0,0,nullptr);
        StretchDIBits(d.hDC,(r.left+r.right-dw)/2,(r.top+r.bottom-dh)/2,dw,dh,
                      (s.w-cw)/2,(s.h-ch)/2,cw,ch,s.pixels.data(),&bi,DIB_RGB_COLORS,SRCCOPY);
    }
};
INT_PTR CALLBACK CompareProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    auto c = reinterpret_cast<Compare*>(GetWindowLongPtrW(h,DWLP_USER));
    if (msg == WM_INITDIALOG) {
        c = reinterpret_cast<Compare*>(l);
        SetWindowLongPtrW(h,DWLP_USER,l);
        c->look.Apply(h);
        CheckDlgButton(h,kLink,BST_CHECKED);
        c->Update(h);
        try { c->Start(h); } catch (...) {
            for (auto& s : c->surfaces) s.finished = true;
            c->Update(h);
        }
        return TRUE;
    }
    if (!c) return FALSE;
    if (auto brush = c->look.Colors(msg,w)) return brush;
    if (ui::IsLookChange(msg,w,l)) { c->look.Apply(h); return FALSE; }
    if (msg == kLoaded && w < 2 && unsigned(l) == c->load->generation) {
        {
            std::lock_guard lock(c->load->mutex);
            c->surfaces[w] = std::move(c->load->pending[w]);
        }
        c->Update(h);
        return TRUE;
    }
    if (msg == WM_DRAWITEM && w == kCanvas) { c->Paint(*reinterpret_cast<DRAWITEMSTRUCT*>(l)); return TRUE; }
    if (msg == WM_CLOSE || (msg == WM_COMMAND && LOWORD(w) == IDCANCEL)) {
        c->load->cancelled = true;
        DestroyWindow(h);
        return TRUE;
    }
    if (msg == WM_DESTROY) {
        c->load->cancelled = true;
        c->load->changed.notify_one();
        PostQuitMessage(0);
        return TRUE;
    }
    if (msg != WM_COMMAND) return FALSE;
    switch (LOWORD(w)) {
    case kA: case kB: c->active = LOWORD(w) == kB; c->Update(h); break;
    case kOut: c->Zoom(h,c->zoom[c->active]/2); break;
    case kIn: c->Zoom(h,c->zoom[c->active]*2); break;
    case kFit: c->Zoom(h,1); break;
    case kLink: c->Zoom(h,c->zoom[c->active]); break;
    case 109: c->ChangePair(h); break;
    default: return FALSE;
    }
    return TRUE;
}
}
int RunComparison(const std::vector<std::wstring>& paths) {
    if (paths.size() != 2 || !qa::ComparisonName(paths[0].c_str()) || !qa::ComparisonName(paths[1].c_str())) return 2;
    Compare c;
    c.files = paths;
    HWND h = CreateDialogParamW(GetModuleHandleW(nullptr),MAKEINTRESOURCEW(7101),nullptr,CompareProc,LPARAM(&c));
    if (!h) return 3;
    ShowWindow(h,SW_SHOW);
    MSG msg{};
    while (IsWindow(h) && GetMessageW(&msg,nullptr,0,0) > 0) {
        if (msg.message == WM_KEYDOWN) {
            auto k = keys::Pressed(UINT(msg.wParam),GetKeyState(VK_CONTROL)<0,GetKeyState(VK_SHIFT)<0);
            if (keys::Is(L"next",k) || keys::Is(L"prev",k)) { c.active ^= 1; c.Update(h); continue; }
            if (keys::Is(L"zoom_in",k)) { c.Zoom(h,c.zoom[c.active]*2); continue; }
            if (keys::Is(L"zoom_out",k)) { c.Zoom(h,c.zoom[c.active]/2); continue; }
            if (keys::Is(L"zoom_fit",k)) { c.Zoom(h,1); continue; }
            if (keys::Is(L"close",k)) { SendMessageW(h,WM_CLOSE,0,0); continue; }
        }
        if (!IsDialogMessageW(h,&msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    c.load->cancelled = true;
    return 0;
}
}
