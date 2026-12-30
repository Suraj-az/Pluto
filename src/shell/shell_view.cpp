// Pluto - reading / changing the Explorer selection on a shell STA thread.
//
// All calls into Explorer are cross-process COM calls, and Explorer can hang when the PC is under load.
// So the work runs on a worker STA thread watched by a small supervisor thread: a job that takes longer
// than kJobTimeoutMs is answered with ok=false, its thread is abandoned (CoCancelCall, never joined) and
// later requests get a fresh STA thread. Requests are latest-wins.
//
// Selection is answered in two phases: phase 1 is the focused/selected item (a handful of calls),
// phase 2 the navigation list. Phase 2 fetches child PIDLs in large batches (one call per batch) and
// turns them into paths locally, binding the folder in our own process - so a 50 000-item folder is
// a dozen cross-process calls, not 50 000.
#include "shell/shell_internal.h"
#include "shell/shell_view_identity.h"
#include "shell/shell_dialog_proto.h"
#include "core/util.h"
#include <exdisp.h>
#include <shlguid.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::shell {
namespace detail {

namespace {

constexpr double kJobTimeoutMs = 1500;   // a job running longer than this = Explorer is hung
constexpr double kPhase2BudgetMs = 1000; // stop building the list after this and send what we have
constexpr double kPollMs = 300;
constexpr int kMaxAbandoned = 6;         // hung threads still alive before we stop creating new ones
constexpr ULONG kBatch = 16384;          // PIDLs per IEnumIDList::Next call
constexpr int kCacheMinItems = 5000;     // cache the navigation list of views at least this big...
constexpr double kCacheMaxAgeMs = 15000; // ...for this long (arrowing in Explorer re-requests it per key)

enum class JobKind { None, Selection, Select, Poll };

struct Job {
    JobKind kind = JobKind::None;
    HWND explorer = nullptr;
    UINT id = 0;
    std::wstring path;
    bool follow = false;   // selection request caused by arrow keys while the preview shows
    UINT replaced = 0;     // older requests coalesced before this one reached the STA
};

struct Worker {
    HANDLE thread = nullptr;
    DWORD tid = 0;
    HANDLE wake = nullptr;
    // guarded by State::m
    bool stop = false;
    bool abandoned = false;
    JobKind busyKind = JobKind::None;
    HWND busyExplorer = nullptr;
    UINT busyId = 0;
    double busySince = 0;
    ~Worker() {
        if (wake) CloseHandle(wake);
        if (thread) CloseHandle(thread);
    }
};

struct State {
    std::mutex m;
    std::shared_ptr<Worker> worker;
    Job pendingSel, pendingSelect, pendingPoll;
    HANDLE superThread = nullptr;
    HANDLE superWake = nullptr;
    bool running = false, stopping = false;
    // Poll baseline: the focused item we last saw/reported, so the poller only hints on real changes.
    HWND baseExplorer = nullptr;
    const void* baseView = nullptr;
    int baseFocus = -1, baseSel = 0;
    bool baseValid = false;
    double nextPoll = 0;
    DWORD jobDelay = 0;
    bool dropCache = false;   // preview hidden: free the cached navigation list
    StaStats stats;
};

// Heap-allocated and never freed: abandoned threads may still touch it during process exit.
State& S() {
    static State* s = new State;
    return *s;
}

// Owns a child PIDL returned by Explorer (CoTaskMem).
class ChildPidl {
public:
    ChildPidl() = default;
    ChildPidl(const ChildPidl&) = delete;
    ChildPidl& operator=(const ChildPidl&) = delete;
    ~ChildPidl() { CoTaskMemFree(p_); }
    void reset(PITEMID_CHILD p) { CoTaskMemFree(p_); p_ = p; }
    PITEMID_CHILD get() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
private:
    PITEMID_CHILD p_ = nullptr;
};

// Pump while waiting: an STA thread must keep dispatching messages.
void PumpWait(HANDLE h, DWORD ms) {
    double end = NowMs() + ms;
    for (;;) {
        DWORD left = ms == INFINITE ? INFINITE : (DWORD)std::max(0.0, end - NowMs());
        DWORD r = MsgWaitForMultipleObjectsEx(h ? 1 : 0, h ? &h : nullptr, left, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if ((h && r == WAIT_OBJECT_0) || r == WAIT_TIMEOUT || r == WAIT_FAILED) return;
        if (ms != INFINITE && NowMs() >= end) return;
    }
}

bool IsFsPath(const wchar_t* p) {
    if (!p || !p[0]) return false;
    if (((p[0] >= L'A' && p[0] <= L'Z') || (p[0] >= L'a' && p[0] <= L'z')) && p[1] == L':' && p[2] == L'\\') return true;
    return p[0] == L'\\' && p[1] == L'\\' && p[2] && p[2] != L'?' && p[2] != L'.';
}

// ---------------------------------------------------------------- finding the view of an Explorer window
enum Strategy { kNone = 0, kLocal = 1, kRemote = 2, kNoFs = 3 };

struct ViewInfo {
    HWND top = nullptr, tab = nullptr;
    ComPtr<IShellBrowser> browser;
    ComPtr<IShellView> view;
    ComPtr<IFolderView2> fv;
    PIDLIST_ABSOLUTE folder = nullptr;   // the view's folder, absolute (copied into our process)
    int strategy = kNone;
    ComPtr<IShellFolder> local;          // folder bound in OUR process (strategy kLocal)
    ComPtr<IShellFolder> remote;         // Explorer's folder object (proxy; strategy kRemote)
    std::wstring folderPath;             // kLocal, not the desktop: items are folderPath + '\' + name
    // Navigation list of a big view (all items, view order), reused while count + sort are unchanged.
    struct ListCache {
        bool valid = false;
        int count = 0;
        std::vector<SORTCOLUMN> sort;
        PROPERTYKEY group{};
        BOOL groupAsc = FALSE;
        double time = 0;
        std::vector<std::wstring> items;
    } list;

    void ResetView() {
        list = {};
        folderPath.clear();
        local.Reset(); remote.Reset(); fv.Reset(); view.Reset();
        if (folder) { CoTaskMemFree(folder); folder = nullptr; }
        strategy = kNone;
    }
    void ResetAll() { ResetView(); browser.Reset(); top = tab = nullptr; }
    ~ViewInfo() { ResetView(); }
};

// An inactive Windows 11 tab can precede the live tab in child-window order.
// This runs on the shell worker, never in the keyboard hook.
bool ActiveTab(HWND explorer, HWND& result) {
    HWND first = FindWindowExW(explorer, nullptr, L"ShellTabWindowClass", nullptr);
    result = first;
    if (!first || !FindWindowExW(explorer, first, L"ShellTabWindowClass", nullptr)) return true;
    GUITHREADINFO info{sizeof info};
    const DWORD tid = GetWindowThreadProcessId(explorer, nullptr);
    HWND focus = tid && GetGUIThreadInfo(tid, &info) ? info.hwndFocus : nullptr;
    TabChoice choice;
    for (HWND tab = first; tab; tab = FindWindowExW(explorer, tab, L"ShellTabWindowClass", nullptr)) {
        choice.Add(tab, IsWindowVisible(tab) != FALSE, focus && (focus == tab || IsChild(tab, focus)));
    }
    result = choice.Pick();
    return result != nullptr;
}

bool StillCurrent(const ViewInfo& v) {
    HWND current = nullptr;
    if (!IsWindow(v.top)) return false;
    const auto kind = TopLevelKind(v.top);
    if (kind == ViewKind::None) return false;
    return kind != ViewKind::Explorer || (ActiveTab(v.top, current) && current == v.tab);
}

class ViewFinder {
public:
    // The current view of explorer (refreshed if the user navigated); nullptr if it can't be reached.
    ViewInfo* Get(HWND explorer, double* lookupMs) {
        *lookupMs = 0;
        ViewKind kind = TopLevelKind(explorer);
        if (kind == ViewKind::None || !IsWindow(explorer)) return nullptr;
        HWND tab = nullptr;
        if (kind == ViewKind::Explorer && !ActiveTab(explorer, tab)) return nullptr;
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool cached = v_.browser && v_.top == explorer && v_.tab == tab;
            if (!cached) {
                v_.ResetAll();
                double t = NowMs();
                ComPtr<IShellBrowser> b = FindBrowser(explorer, kind, tab);
                *lookupMs += NowMs() - t;
                if (!b) return nullptr;
                v_.browser = b;
                v_.top = explorer;
                v_.tab = tab;
            }
            ComPtr<IShellView> view;
            if (FAILED(v_.browser->QueryActiveShellView(&view)) || !view) {
                v_.ResetAll();
                if (!cached) return nullptr;
                continue;   // stale cache (tab closed, Explorer restarted): look it up again
            }
            if (view.Get() == v_.view.Get()) return &v_;
            v_.ResetView();
            if (SetupView(view.Get())) return &v_;
            v_.ResetAll();
            if (!cached) return nullptr;
        }
        return nullptr;
    }

    void Clear() { v_.ResetAll(); }
    void DropListCache() { v_.list = {}; }

    // Relative parsing names are an optimisation. A redirected folder, drive root or
    // another profile's library can return an absolute path or refuse a local bind.
    // In that case ask Explorer for its actual filesystem item, never the display label.
    bool SelectionPath(ViewInfo& v, int focus, int& selected, std::wstring& path) {
        if (v.strategy == kNoFs) return false; // e.g. a folder inside a ZIP
        ComPtr<IShellItemArray> items;
        ComPtr<IShellItem> item;
        DWORD count = 0;
        if (SUCCEEDED(v.fv->GetSelection(FALSE, &items)) && items &&
            SUCCEEDED(items->GetCount(&count)) && count) {
            selected = int(count);
            items->GetItemAt(0, &item);
        } else if (!selected && focus >= 0) {
            v.fv->GetItem(focus, IID_PPV_ARGS(&item));
        }
        if (!item) return false;
        PWSTR raw = nullptr;
        if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &raw))) return false;
        const bool ok = IsFsPath(raw);
        if (ok) path = raw;
        CoTaskMemFree(raw);
        return ok;
    }

    // Full path of a child item of the view's folder; false for non-filesystem items.
    bool ChildPath(ViewInfo& v, PCUITEMID_CHILD child, std::wstring& out) {
        IShellFolder* f = v.strategy == kLocal ? v.local.Get() : v.strategy == kRemote ? v.remote.Get() : nullptr;
        if (!f || !child) return false;
        STRRET sr{};
        if (!v.folderPath.empty()) {
            // Plain folder: just the item's file name, joined locally (cheaper than a full parse name).
            if (FAILED(f->GetDisplayNameOf(child, SHGDN_INFOLDER | SHGDN_FORPARSING, &sr))) return false;
            if (FAILED(StrRetToBufW(&sr, child, buf_.data(), (UINT)buf_.size()))) return false;
            if (IsFsPath(buf_.data())) { out = buf_.data(); return true; }
            if (!buf_[0] || wcspbrk(buf_.data(), L"\\/:") || !wcscmp(buf_.data(), L".") || !wcscmp(buf_.data(), L"..")) return false;
            out.assign(v.folderPath);
            if (out.back() != L'\\') out.push_back(L'\\');
            out.append(buf_.data());
            return true;
        }
        if (FAILED(f->GetDisplayNameOf(child, SHGDN_FORPARSING, &sr))) return false;
        if (FAILED(StrRetToBufW(&sr, child, buf_.data(), (UINT)buf_.size()))) return false;
        if (!IsFsPath(buf_.data())) return false;   // "::{CLSID}" items (This PC, Recycle Bin...) etc.
        out.assign(buf_.data());
        return true;
    }

private:
    ComPtr<IShellBrowser> BrowserFromDispatch(IDispatch* d) {
        ComPtr<IServiceProvider> sp;
        ComPtr<IShellBrowser> b;
        if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&sp))))
            sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&b));
        return b;
    }

    ComPtr<IShellBrowser> FindBrowser(HWND explorer, ViewKind kind, HWND tab) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool hadSw = sw_ != nullptr;
            if (!sw_ && FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&sw_)))) return nullptr;
            ComPtr<IShellBrowser> b = FindBrowserIn(explorer, kind, tab);
            if (b) return b;
            sw_.Reset();            // maybe Explorer restarted: retry once with a fresh IShellWindows
            if (!hadSw) break;
        }
        return nullptr;
    }

    ComPtr<IShellBrowser> FindBrowserIn(HWND explorer, ViewKind kind, HWND tab) {
        if (kind == ViewKind::Desktop) {
            VARIANT loc; VariantInit(&loc);
            loc.vt = VT_I4;
            loc.lVal = CSIDL_DESKTOP;
            VARIANT empty; VariantInit(&empty);
            long h = 0;
            ComPtr<IDispatch> disp;
            if (sw_->FindWindowSW(&loc, &empty, SWC_DESKTOP, &h, SWFO_NEEDDISPATCH, &disp) != S_OK || !disp) return nullptr;
            return BrowserFromDispatch(disp.Get());
        }
        long count = 0;
        if (FAILED(sw_->get_Count(&count))) return nullptr;
        ComPtr<IShellBrowser> first;
        for (long i = 0; i < count; ++i) {
            VARIANT vi; VariantInit(&vi);
            vi.vt = VT_I4;
            vi.lVal = i;
            ComPtr<IDispatch> d;
            if (FAILED(sw_->Item(vi, &d)) || !d) continue;
            ComPtr<IWebBrowserApp> app;
            SHANDLE_PTR h = 0;
            if (FAILED(d.As(&app)) || FAILED(app->get_HWND(&h)) || (HWND)h != explorer) continue;
            ComPtr<IShellBrowser> b = BrowserFromDispatch(d.Get());
            if (!b) continue;
            if (!tab) return b;
            // Never bind a different tab just because its top-level HWND matches.
            HWND bw = nullptr;
            if (SUCCEEDED(b->GetWindow(&bw)) && bw) {
                if (bw == tab || IsChild(tab, bw)) return b;
                wchar_t cls[64]{};
                if (GetClassNameW(bw, cls, _countof(cls)) && !wcscmp(cls, L"ShellTabWindowClass")) continue;
            }
            // Some shell versions expose only the shared top-level window.
            ComPtr<IShellView> view;
            HWND viewWindow = nullptr;
            if (SUCCEEDED(b->QueryActiveShellView(&view)) && view &&
                SUCCEEDED(view->GetWindow(&viewWindow)) && viewWindow) {
                if (IsChild(tab, viewWindow)) return b;
                if (!IsWindowVisible(viewWindow)) continue;
                // A different visible tab is never the shared-window fallback.
                HWND parent = viewWindow;
                while (parent && parent != explorer) {
                    wchar_t cls[48]{};
                    if (GetClassNameW(parent, cls, _countof(cls)) && !wcscmp(cls, L"ShellTabWindowClass")) break;
                    parent = GetAncestor(parent, GA_PARENT);
                }
                if (parent != explorer) continue;
            }
            if (!first) first = b;
        }
        return first;
    }

    bool SetupView(IShellView* view) {
        v_.view = view;
        if (FAILED(v_.view.As(&v_.fv))) return false;
        ComPtr<IPersistFolder2> pf;
        v_.fv->GetFolder(IID_PPV_ARGS(&v_.remote));
        if (FAILED(v_.fv->GetFolder(IID_PPV_ARGS(&pf))) || !pf || FAILED(pf->GetCurFolder(&v_.folder)) || !v_.folder) {
            v_.strategy = kRemote; // GetSelection can still supply an absolute path
            return true;
        }
        // Plain file-system folders (and the desktop) are bound in our process so item paths are computed
        // locally. Zip/cab folders are files too, but their items aren't real files -> no paths.
        // Libraries, search results, This PC: ask Explorer per item (rarely big).
        bool fs = SHGetPathFromIDListEx(v_.folder, buf_.data(), (DWORD)buf_.size(), GPFIDL_DEFAULT) != FALSE;
        bool stream = false;
        if (fs) {
            ComPtr<IShellItem> it;
            SFGAOF a = 0;
            if (SUCCEEDED(SHCreateItemFromIDList(v_.folder, IID_PPV_ARGS(&it))) && SUCCEEDED(it->GetAttributes(SFGAO_STREAM, &a)))
                stream = (a & SFGAO_STREAM) != 0;
        }
        if (stream) v_.strategy = kNoFs;
        else if (fs && SUCCEEDED(SHBindToObject(nullptr, v_.folder, nullptr, IID_PPV_ARGS(&v_.local)))) {
            v_.strategy = kLocal;
            // The desktop merges the user's and the public desktop: keep full parse names there.
            if (!ILIsEmpty(v_.folder) && IsFsPath(buf_.data())) v_.folderPath = buf_.data();
        }
        else v_.strategy = kRemote; // the selection can still provide IShellItem without a folder proxy
        return true;
    }

    ComPtr<IShellWindows> sw_;
    ViewInfo v_;
    std::vector<wchar_t> buf_ = std::vector<wchar_t>(32768);
};

// ---------------------------------------------------------------- posting results
bool PostSelection(Worker& w, std::unique_ptr<Selection> s) {
    std::unique_lock<std::mutex> lk(S().m);
    if (w.abandoned) return false;      // the supervisor already answered ok=false for this request
    HWND n = g_notify.load();
    if (!n) return false;
    Selection* raw = s.release();
    if (!PostMessageW(n, WM_GLIMPSE_SELECTION, 0, (LPARAM)raw)) {
        const DWORD error = GetLastError();
        lk.unlock();
        LogError(L"shell: selection #%u: result delivery failed (%lu)", raw->requestId, error);
        delete raw;
        return false;
    }
    return true;
}

void PostFailLocked(HWND explorer, UINT id) {
    HWND n = g_notify.load();
    if (!n) return;
    auto* s = new Selection;
    s->explorer = explorer;
    s->requestId = id;
    s->ok = false;
    s->complete = true;
    if (!PostMessageW(n, WM_GLIMPSE_SELECTION, 0, (LPARAM)s)) delete s;
}

bool NewerSelectionPending() {
    std::lock_guard<std::mutex> lk(S().m);
    return S().pendingSel.kind != JobKind::None;
}

// Poll baseline = (window, view, focused index, selection count): all cheap to read, unlike the
// focused item's path (see phase 1).
void SetBaselineLocked(HWND explorer, const void* view, int focus, int nSel) {
    State& st = S();
    st.baseExplorer = explorer;
    st.baseView = view;
    st.baseFocus = focus;
    st.baseSel = nSel;
    st.baseValid = true;
}
void SetBaseline(Worker& w, HWND explorer, const void* view, int focus, int nSel) {
    std::lock_guard<std::mutex> lk(S().m);
    if (!w.abandoned) SetBaselineLocked(explorer, view, focus, nSel);
}

thread_local Worker* t_worker = nullptr;   // the worker running on this thread

// ---------------------------------------------------------------- Open / Save dialogs (shell_dialog.cpp)
// The view lives inside the dialog's application; one in-process request answers with the whole list.
constexpr DWORD kDialogTimeoutMs = 1200;   // under the supervisor's kJobTimeoutMs

void DoDialogSelection(Worker& w, const Job& job) {
    double t0 = NowMs();
    DialogReply r;
    auto s = std::make_unique<Selection>();
    s->explorer = job.explorer;
    s->requestId = job.id;
    if (!DialogRequest(job.explorer, dlgproto::kSelection, {}, kDialogTimeoutMs, r) || !r.ok || r.items.empty() ||
        r.index < 0 || r.index >= (int)r.items.size()) {
        Log(L"shell: dialog selection #%u: no selection (%.1f ms)", job.id, NowMs() - t0);
        s->ok = false;
        PostSelection(w, std::move(s));
        return;
    }
    SetBaseline(w, job.explorer, nullptr, r.focus, r.nSel);
    s->ok = true;
    s->complete = true;
    s->index = r.index;
    s->selected = r.nSel;
    s->items = std::move(r.items);
    int count = (int)s->items.size();
    PostSelection(w, std::move(s));
    Log(L"shell: dialog selection #%u: %.1f ms, %d items, %d selected", job.id, NowMs() - t0, count, r.nSel);
}

void DoDialogSelect(Worker& w, const Job& job) {
    DialogReply r;
    if (DialogRequest(job.explorer, dlgproto::kSelect, job.path, kDialogTimeoutMs, r) && r.ok)
        SetBaseline(w, job.explorer, nullptr, r.focus, r.nSel);
}

void DoDialogPoll(Worker& w, const Job& job) {
    DialogReply r;
    if (!DialogRequest(job.explorer, dlgproto::kPoll, {}, kDialogTimeoutMs, r) || !r.ok) return;
    std::lock_guard<std::mutex> lk(S().m);
    if (w.abandoned) return;
    State& st = S();
    st.stats.polls++;
    bool changed = !st.baseValid || st.baseExplorer != job.explorer || st.baseView != nullptr ||
                   st.baseFocus != r.focus || st.baseSel != r.nSel;
    SetBaselineLocked(job.explorer, nullptr, r.focus, r.nSel);
    if (changed && (r.focus >= 0 || r.nSel > 0) && g_previewVisible.load()) {
        st.stats.pollHints++;
        PostMessageW(g_notify.load(), WM_GLIMPSE_NAVHINT, (WPARAM)job.explorer, 0);
    }
}

// ---------------------------------------------------------------- other file managers (shell_other.cpp)
void DoOtherSelection(Worker& w, const Job& job) {
    double t0 = NowMs();
    auto s = std::make_unique<Selection>();
    s->explorer = job.explorer;
    s->requestId = job.id;
    s->ok = OtherSelection(job.explorer, job.follow, WorkerWindow(), s->items, s->index) && !s->items.empty() &&
            s->index >= 0 && s->index < (int)s->items.size();
    s->complete = true;
    int count = (int)s->items.size();
    bool ok = s->ok;
    PostSelection(w, std::move(s));
    Log(L"shell: file manager selection #%u%s: ok %d, %.1f ms, %d items", job.id, job.follow ? L" (follow)" : L"", ok, NowMs() - t0, count);
}

// ---------------------------------------------------------------- jobs
void DoSelection(Worker& w, ViewFinder& vf, const Job& job) {
    if (TopLevelKind(job.explorer) == ViewKind::Dialog) { DoDialogSelection(w, job); return; }
    if (TopLevelKind(job.explorer) == ViewKind::None && IsFileManager(job.explorer)) { DoOtherSelection(w, job); return; }
    double t0 = NowMs();
    auto fail = [&](int selected = -1) {
        auto s = std::make_unique<Selection>();
        s->selected = selected;
        s->explorer = job.explorer;
        s->requestId = job.id;
        s->ok = false;
        PostSelection(w, std::move(s));
    };
    ViewInfo* v = nullptr;
    IFolderView2* fv = nullptr;
    int focus = -1, nSel = 0;
    double lookupMs = 0, d0 = 0, d1 = 0, d2 = 0, d3 = 0;
    std::wstring path;
    for (int attempt = 0; ; ++attempt) {
        double lookup = 0;
        v = vf.Get(job.explorer, &lookup);
        lookupMs += lookup;
        const wchar_t* reason = L"no shell view";
        if (v) {
            fv = v->fv.Get();
            // ---- phase 1: the focused (if selected) or first selected item
            // Careful with cost: IFolderView::Item(i), GetSelectionState and GetSelectedItem(-1) walk the view
            // inside Explorer (O(i): ~60 ms for item 25 000 of 50 000). Enumerating the selection without
            // SVGIO_FLAG_VIEWORDER is O(1) per item and returns the focused item first when it is selected.
            d0 = NowMs();
            focus = -1;
            if (fv->GetFocusedItem(&focus) != S_OK) focus = -1;
            d1 = NowMs();
            nSel = 0;
            if (FAILED(fv->ItemCount(SVGIO_SELECTION, &nSel))) nSel = 0;
            d2 = NowMs();
            ChildPidl first;
            if (nSel > 0) {
                ComPtr<IEnumIDList> en;
                PITEMID_CHILD p = nullptr;
                ULONG got = 0;
                if (SUCCEEDED(fv->Items(SVGIO_SELECTION, IID_PPV_ARGS(&en))) && en && en->Next(1, &p, &got) == S_OK && got == 1)
                    first.reset(p);
            } else if (focus >= 0) {
                // Nothing selected (Explorer's own Space would select the focused item): the slow lookup is unavoidable.
                PITEMID_CHILD p = nullptr;
                if (SUCCEEDED(fv->Item(focus, &p))) first.reset(p);
            }
            d3 = NowMs();
            path.clear();
            bool resolved = first && vf.ChildPath(*v, first.get(), path);
            if (!resolved && vf.SelectionPath(*v, focus, nSel, path)) {
                Log(L"shell: resolved selection #%u using the Explorer item (strategy %d)", job.id, v->strategy);
                resolved = true;
            }
            if (resolved && StillCurrent(*v)) break;
            reason = resolved ? L"tab changed during selection" : v->strategy == kNoFs ? L"virtual folder" : first ? L"no filesystem path" :
                     nSel ? L"selected item unavailable" : focus >= 0 ? L"focused item unavailable" : L"no selection or focus";
        }
        // After a tab or folder change Explorer can briefly expose an old view or
        // no selection at all. Rebind once on the original press, within the same
        // watchdog budget. Never re-run a passive poll, a virtual folder or stale work.
        const int strategy = v ? v->strategy : kNone;
        const bool retry = !attempt && !job.follow && strategy != kNoFs && NowMs() - t0 < 500 &&
                           ForegroundForShell() == job.explorer && !NewerSelectionPending();
        Log(L"shell: selection #%u: %s (strategy %d, selected %d, focus %d)%s%s", job.id, reason,
            strategy, v ? nSel : -1, v ? focus : -1, job.follow ? L" (follow)" : L"", retry ? L", retrying" : L"");
        const int selected = v ? nSel : -1;
        // Rebinding a passive failure would change the view identity used by
        // the poller and could manufacture another hint for the same selection.
        if (!job.follow) vf.Clear();
        if (retry) {
            PumpWait(nullptr, 35);
            if (ForegroundForShell() == job.explorer && !NewerSelectionPending() &&
                NowMs() - t0 < 500 && FocusedFileView(job.explorer) != ViewKind::None) continue;
            Log(L"shell: selection #%u: retry cancelled after focus or request changed", job.id);
        }
        fail(selected);
        return;
    }
    const double d4 = NowMs();
    SetBaseline(w, job.explorer, v->view.Get(), focus, nSel);
    {
        auto s = std::make_unique<Selection>();
        s->explorer = job.explorer;
        s->requestId = job.id;
        s->ok = true;
        s->complete = false;
        s->selected = nSel;
        s->items.push_back(path);
        s->index = 0;
        if (!PostSelection(w, std::move(s))) return;
    }
    double t1 = NowMs();

    // ---- phase 2: the navigation list in view order
    auto s = std::make_unique<Selection>();
    s->explorer = job.explorer;
    s->requestId = job.id;
    s->ok = true;
    s->complete = true;
    s->selected = nSel;
    double enumMs = 0;
    bool fromCache = false;
    // Big folder, nothing multi-selected: reuse the list if the view still has the same items + order.
    ViewInfo::ListCache key;
    if (nSel < 2 && SUCCEEDED(fv->ItemCount(SVGIO_ALLVIEW, &key.count)) && key.count >= kCacheMinItems) {
        int nCols = 0;
        if (SUCCEEDED(fv->GetSortColumnCount(&nCols)) && nCols > 0 && nCols < 64) {
            key.sort.resize(nCols);
            if (FAILED(fv->GetSortColumns(key.sort.data(), nCols))) key.sort.clear();
        }
        fv->GetGroupBy(&key.group, &key.groupAsc);
        auto& c = v->list;
        bool same = c.valid && c.count == key.count && c.sort.size() == key.sort.size() &&
                    memcmp(&c.group, &key.group, sizeof key.group) == 0 && c.groupAsc == key.groupAsc &&
                    NowMs() - c.time < kCacheMaxAgeMs &&
                    (key.sort.empty() || memcmp(c.sort.data(), key.sort.data(), key.sort.size() * sizeof(SORTCOLUMN)) == 0);
        if (same) {
            auto it = std::find(c.items.begin(), c.items.end(), path);
            if (it != c.items.end()) {
                s->items = c.items;
                s->index = (int)(it - c.items.begin());
                fromCache = true;
            }
        }
        key.valid = true;
    }
    ComPtr<IEnumIDList> en;
    UINT mode = (nSel >= 2 ? SVGIO_SELECTION : SVGIO_ALLVIEW) | SVGIO_FLAG_VIEWORDER;
    bool cut = false;
    if (!fromCache && SUCCEEDED(fv->Items(mode, IID_PPV_ARGS(&en))) && en) {
        std::vector<PITEMID_CHILD> batch(kBatch);
        std::wstring p;
        bool stop = false;
        while (!stop) {
            ULONG got = 0;
            double n0 = NowMs();
            HRESULT hr = en->Next(kBatch, batch.data(), &got);
            enumMs += NowMs() - n0;
            if (FAILED(hr)) got = 0;
            for (ULONG i = 0; i < got; ++i) {
                if (!stop && vf.ChildPath(*v, batch[i], p)) {
                    if (s->index < 0 && p == path) s->index = (int)s->items.size();
                    s->items.push_back(p);
                }
                CoTaskMemFree(batch[i]);
                // Remote strategy is one call per item: don't let a huge library blow the deadline.
                if (!stop && v->strategy == kRemote && (i & 63) == 63 && NowMs() - t0 > kPhase2BudgetMs) stop = true;
            }
            if (hr != S_OK || got == 0) break;
            if (NewerSelectionPending()) {
                Log(L"shell: selection #%u: navigation list superseded after first result", job.id);
                return;
            }
            if (NowMs() - t0 > kPhase2BudgetMs) stop = true;
        }
        cut = stop;
        if (key.valid && !cut && (int)s->items.size() <= key.count) {
            key.items = s->items;
            key.time = NowMs();
            v->list = std::move(key);
        }
    }
    if (s->index < 0) {                                    // not in the list (filtered, or list cut short)
        s->items.insert(s->items.begin(), path);
        s->index = 0;
    }
    if (!StillCurrent(*v)) {
        Log(L"shell: selection #%u: discarded stale tab list", job.id);
        fail(nSel);
        return;
    }
    double t2 = NowMs();
    int count = (int)s->items.size();
    if (!PostSelection(w, std::move(s))) return;
    {
        std::lock_guard<std::mutex> lk(S().m);
        auto& st = S().stats;
        st.lastLookupMs = lookupMs;
        st.lastPhase1Ms = t1 - t0;
        st.lastPhase2Ms = t2 - t0;
        st.lastCount = count;
        st.lastSelected = nSel;
        st.lastStrategy = v->strategy;
        st.dbg[0] = d1 - d0; st.dbg[1] = d2 - d1; st.dbg[2] = d3 - d2; st.dbg[3] = d4 - d3; st.dbg[4] = 0;
        st.dbg[5] = enumMs;
        st.dbg[6] = fromCache ? 1 : 0;
    }
    Log(L"shell: selection #%u: phase1 %.1f ms (lookup %.1f), phase2 %.1f ms, %d items, %d selected%s%s",
        job.id, t1 - t0, lookupMs, t2 - t0, count, nSel, job.follow ? L" (follow)" : L"", cut ? L" (partial list)" : L"");
}

void DoSelect(Worker& w, ViewFinder& vf, const Job& job) {
    if (TopLevelKind(job.explorer) == ViewKind::Dialog) { DoDialogSelect(w, job); return; }
    double lookupMs = 0;
    ViewInfo* v = vf.Get(job.explorer, &lookupMs);
    if (!v || v->strategy == kNoFs || !MatchesParent(v->folderPath, job.path) || !StillCurrent(*v)) return;
    // A simple PIDL needs no disk access; the view matches it by name (IShellFolder::CompareIDs).
    PIDLIST_ABSOLUTE abs = SHSimpleIDListFromPath(job.path.c_str());
    if (!abs) return;
    HRESULT hr = v->view->SelectItem(ILFindLastID(abs), SVSI_SELECT | SVSI_DESELECTOTHERS | SVSI_ENSUREVISIBLE | SVSI_FOCUSED);
    ILFree(abs);
    // Our own change is not a reason to hint: re-read the cheap baseline after it.
    int focus = -1, nSel = 0;
    if (SUCCEEDED(hr) && v->fv->GetFocusedItem(&focus) == S_OK && SUCCEEDED(v->fv->ItemCount(SVGIO_SELECTION, &nSel)))
        SetBaseline(w, job.explorer, v->view.Get(), focus, nSel);
}

void DoPoll(Worker& w, ViewFinder& vf, const Job& job) {
    if (TopLevelKind(job.explorer) == ViewKind::Dialog) { DoDialogPoll(w, job); return; }
    double lookupMs = 0;
    ViewInfo* v = vf.Get(job.explorer, &lookupMs);
    if (!v) return;
    // Two cheap calls (O(1) in Explorer even for huge folders): a click moves the focus index.
    int focus = -1, nSel = 0;
    if (v->fv->GetFocusedItem(&focus) != S_OK) focus = -1;
    if (FAILED(v->fv->ItemCount(SVGIO_SELECTION, &nSel))) return;
    std::lock_guard<std::mutex> lk(S().m);
    if (w.abandoned) return;
    State& st = S();
    st.stats.polls++;
    bool changed = !st.baseValid || st.baseExplorer != job.explorer || st.baseView != v->view.Get() ||
                   st.baseFocus != focus || st.baseSel != nSel;
    SetBaselineLocked(job.explorer, v->view.Get(), focus, nSel);
    if (changed && (focus >= 0 || nSel > 0) && g_previewVisible.load()) {
        st.stats.pollHints++;
        PostMessageW(g_notify.load(), WM_GLIMPSE_NAVHINT, (WPARAM)job.explorer, 0);
    }
}

// ---------------------------------------------------------------- worker / supervisor threads
Job TakeJobLocked() {
    State& st = S();
    Job j;
    if (st.pendingSel.kind != JobKind::None) { j = std::move(st.pendingSel); st.pendingSel = {}; }
    else if (st.pendingSelect.kind != JobKind::None) { j = std::move(st.pendingSelect); st.pendingSelect = {}; }
    else if (st.pendingPoll.kind != JobKind::None) { j = std::move(st.pendingPoll); st.pendingPoll = {}; }
    return j;
}

DWORD WINAPI WorkerThread(void* arg) {
    std::shared_ptr<Worker> w = std::move(*static_cast<std::shared_ptr<Worker>*>(arg));
    delete static_cast<std::shared_ptr<Worker>*>(arg);
    SetThreadDescription(GetCurrentThread(), L"Pluto shell STA");
    t_worker = w.get();
    {
        ComInit com(COINIT_APARTMENTTHREADED);
        // Lets the supervisor cancel a call stuck in a hung Explorer (CoCancelCall).
        CoEnableCallCancellation(nullptr);
        ViewFinder vf;
        for (;;) {
            Job job;
            DWORD delay = 0;
            bool dropHooks = false;
            {
                std::lock_guard<std::mutex> lk(S().m);
                if (w->stop || w->abandoned) break;
                if (S().dropCache) { S().dropCache = false; vf.DropListCache(); dropHooks = true; }
                if (S().worker == w) job = TakeJobLocked();
                if (job.kind != JobKind::None) {
                    w->busyKind = job.kind;
                    w->busyExplorer = job.explorer;
                    w->busyId = job.id;
                    w->busySince = NowMs();
                    delay = S().jobDelay;
                }
            }
            if (dropHooks) DialogReleaseHooks();   // preview hidden: let dialog processes unload our DLL
            if (job.kind == JobKind::None) { PumpWait(w->wake, INFINITE); continue; }
            if (job.replaced)
                Log(L"shell: queued selections #%u..#%u superseded by #%u", job.id - job.replaced, job.id - 1, job.id);
            if (delay) {
                PumpWait(nullptr, delay);
                std::lock_guard<std::mutex> lk(S().m);
                if (w->abandoned) break;
            }
            switch (job.kind) {
            case JobKind::Selection: DoSelection(*w, vf, job); break;
            case JobKind::Select: DoSelect(*w, vf, job); break;
            case JobKind::Poll: DoPoll(*w, vf, job); break;
            default: break;
            }
            std::lock_guard<std::mutex> lk(S().m);
            if (w->abandoned) break;
            w->busyKind = JobKind::None;
        }
        if (w->abandoned) vf.Clear();   // releasing proxies may block on the hung Explorer: we're detached anyway
        DialogThreadExit();
        OtherThreadExit();
    }
    std::lock_guard<std::mutex> lk(S().m);
    if (w->abandoned) S().stats.abandonedAlive--;
    return 0;
}

std::shared_ptr<Worker> CreateWorkerLocked() {
    auto w = std::make_shared<Worker>();
    w->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    auto* arg = new std::shared_ptr<Worker>(w);
    w->thread = CreateThread(nullptr, 0, WorkerThread, arg, 0, &w->tid);
    if (!w->thread) { delete arg; return nullptr; }
    S().stats.workersCreated++;
    return w;
}

// Make sure a live worker exists and wake it. False if Explorer seems hung (too many abandoned threads).
bool EnsureWorkerLocked() {
    State& st = S();
    if (!st.running || st.stopping) return false;
    if (!st.worker) {
        if (st.stats.abandonedAlive >= kMaxAbandoned) return false;
        st.worker = CreateWorkerLocked();
        if (!st.worker) return false;
    }
    SetEvent(st.worker->wake);
    if (st.superWake) SetEvent(st.superWake);
    return true;
}

DWORD WINAPI SupervisorThread(void*) {
    SetThreadDescription(GetCurrentThread(), L"Pluto shell supervisor");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    State& st = S();
    for (;;) {
        DWORD wait = INFINITE;
        double now = NowMs();
        DWORD cancelTid = 0;
        UINT timedOut = 0;
        {
            std::lock_guard<std::mutex> lk(st.m);
            if (st.stopping) break;
            std::shared_ptr<Worker> w = st.worker;
            bool pending = st.pendingSel.kind != JobKind::None || st.pendingSelect.kind != JobKind::None ||
                           st.pendingPoll.kind != JobKind::None;
            if (w && w->busyKind != JobKind::None) {
                if (now - w->busySince > kJobTimeoutMs) {
                    // Explorer didn't answer in time: answer for it and walk away from that thread.
                    w->abandoned = true;
                    if (w->busyKind == JobKind::Selection) {
                        timedOut = w->busyId;
                        PostFailLocked(w->busyExplorer, timedOut);
                    }
                    cancelTid = w->tid;
                    CloseHandle(w->thread);
                    w->thread = nullptr;
                    st.worker.reset();
                    st.stats.workersAbandoned++;
                    st.stats.abandonedAlive++;
                    st.pendingPoll = {};
                    if (st.pendingSel.kind != JobKind::None || st.pendingSelect.kind != JobKind::None) {
                        if (!EnsureWorkerLocked() && st.pendingSel.kind != JobKind::None) {
                            PostFailLocked(st.pendingSel.explorer, st.pendingSel.id);
                            st.pendingSel = {};
                        }
                    }
                    wait = 50;
                } else {
                    wait = 50;
                }
            } else if (pending) {
                wait = 50;
            }
        }
        if (cancelTid) {
            if (timedOut) Log(L"shell: selection #%u: timed out", timedOut);
            CoCancelCall(cancelTid, 0);
            Log(L"shell: Explorer did not answer within %.0f ms; abandoned STA thread %lu", kJobTimeoutMs, cancelTid);
        }

        // Follow the Explorer selection (mouse clicks too) while the preview shows and Explorer is in front.
        if (g_previewVisible.load() && g_follow.load() && g_enabled.load()) {
            HWND fg = ForegroundForShell();
            if (fg && !IsPreviewWindow(fg) && FocusedFileView(fg) != ViewKind::None) {
                std::lock_guard<std::mutex> lk(st.m);
                if (now >= st.nextPoll) {
                    st.nextPoll = now + kPollMs;
                    bool idle = !st.worker || st.worker->busyKind == JobKind::None;
                    if (idle && st.stats.abandonedAlive == 0 && st.pendingSel.kind == JobKind::None &&
                        st.pendingSelect.kind == JobKind::None) {
                        st.pendingPoll = Job{JobKind::Poll, fg, 0, {}};
                        EnsureWorkerLocked();
                    }
                }
                wait = std::min<DWORD>(wait, (DWORD)std::max(10.0, st.nextPoll - now));
            } else {
                wait = std::min<DWORD>(wait, (DWORD)kPollMs);
            }
        }
        WaitForSingleObject(st.superWake, wait);
    }
    return 0;
}

} // namespace

void ExtendCurrentJob(double ms) {
    if (!t_worker) return;
    std::lock_guard<std::mutex> lk(S().m);
    double want = NowMs() + ms - kJobTimeoutMs;   // supervisor: hung when now - busySince > kJobTimeoutMs
    if (t_worker->busyKind != JobKind::None && t_worker->busySince < want) t_worker->busySince = want;
}

// ---------------------------------------------------------------- lifecycle
bool StaStart() {
    State& st = S();
    std::lock_guard<std::mutex> lk(st.m);
    if (st.running) return true;
    if (!st.superWake) st.superWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    st.stopping = false;
    st.superThread = CreateThread(nullptr, 64 * 1024, SupervisorThread, nullptr, 0, nullptr);
    st.running = st.superThread != nullptr;
    return st.running;
}

void StaStop() {
    State& st = S();
    std::shared_ptr<Worker> w;
    HANDLE super = nullptr;
    {
        std::lock_guard<std::mutex> lk(st.m);
        if (!st.running) return;
        st.stopping = true;
        w = st.worker;
        if (w) w->stop = true;
        super = st.superThread;
        st.superThread = nullptr;
        st.pendingSel = st.pendingSelect = st.pendingPoll = {};
    }
    SetEvent(st.superWake);
    if (super) {
        WaitForSingleObject(super, 300);
        CloseHandle(super);
    }
    if (w) {
        SetEvent(w->wake);
        HANDLE th = w->thread;
        if (th && WaitForSingleObject(th, 500) == WAIT_TIMEOUT) {
            CoCancelCall(w->tid, 0);   // stuck in Explorer: detach
            std::lock_guard<std::mutex> lk(st.m);
            if (!w->abandoned) { w->abandoned = true; st.stats.abandonedAlive++; }
        }
    }
    std::lock_guard<std::mutex> lk(st.m);
    st.worker.reset();
    st.running = false;
    st.stopping = false;
    st.baseValid = false;
}

void StaPreviewVisibilityChanged() {
    State& st = S();
    std::lock_guard<std::mutex> lk(st.m);
    if (!g_previewVisible.load()) {
        st.baseValid = false;
        st.pendingPoll = {};
        st.dropCache = true;
        if (st.worker) SetEvent(st.worker->wake);
    }
    st.nextPoll = 0;
    if (st.superWake) SetEvent(st.superWake);
}

StaStats GetStaStats() {
    std::lock_guard<std::mutex> lk(S().m);
    return S().stats;
}

void TestSetJobDelay(DWORD ms) {
    std::lock_guard<std::mutex> lk(S().m);
    S().jobDelay = ms;
}

} // namespace detail

// ---------------------------------------------------------------- public API (STA part)
void RequestSelection(HWND explorer, UINT requestId, bool follow) {
    using namespace detail;
    std::lock_guard<std::mutex> lk(S().m);
    const auto& queued = S().pendingSel;
    const UINT replaced = queued.kind == JobKind::Selection ? queued.replaced + 1 : 0;
    S().pendingSel = Job{JobKind::Selection, explorer, requestId, {}, follow, replaced};   // latest wins
    S().pendingPoll = {};
    if (!EnsureWorkerLocked()) {
        S().pendingSel = {};
        PostFailLocked(explorer, requestId);
    }
}

void SelectInExplorer(HWND explorer, const std::wstring& path) {
    using namespace detail;
    if (!explorer || path.empty()) return;
    std::lock_guard<std::mutex> lk(S().m);
    S().pendingSelect = Job{JobKind::Select, explorer, 0, path};          // latest wins
    // No polls until it's done (the select job then records the new baseline), so the old focus
    // isn't reported back as a change.
    S().pendingPoll = {};
    if (!EnsureWorkerLocked()) S().pendingSelect = {};
}

} // namespace glimpse::shell
