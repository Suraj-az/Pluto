// Pluto - the preview window. Owned by core.
#pragma once
#include "previewer.h"
#include "preview_bench.h"
#include "editor.h"
#include "sequence.h"
#include "util.h"
#include "ui/ui.h"
#include "ui/ui_tree.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>

namespace glimpse {

// Small thread pool. Threads pump messages while idle (needed for STA work).
class TaskQueue {
public:
    void Start(int threads, bool sta, const wchar_t* name, int priority = THREAD_PRIORITY_NORMAL);
    void Push(std::function<void()> fn, bool replaceQueued = false);
    void RequestStop();
    void Stop();
    bool Started() const { return !threads_.empty(); }
    ~TaskQueue() { Stop(); }
private:
    void Run(bool sta);
    std::vector<std::thread> threads_;
    std::deque<std::function<void()>> q_;
    std::mutex mx_;
    HANDLE evt_ = nullptr;   // Manual reset. Queue state and event transitions share mx_.
    bool stop_ = false;
};

struct D2DSurface {
    ComPtr<ID2D1HwndRenderTarget> rt;
    ComPtr<ID2D1DeviceContext> dc;
    ComPtr<ID2D1Bitmap1> shot;   // tests only: what was drawn last, for captures (PrintWindow gives nothing while the display sleeps)
};

class PreviewHost final : public IHost {
public:
    bool Create(HINSTANCE inst, bool testMode, bool prestart = false);
    void Destroy();

    // Open items[index]; shows the window if hidden. explorer may be null.
    void Show(const std::vector<std::wstring>& items, int index, HWND explorer, bool activate = true);
    // Replace the navigation list (complete selection arrived) without reopening the file.
    void UpdateItems(const std::vector<std::wstring>& items, int index);
    // thumbnail grid of items (2+ files selected); index = the cell selected first.
    void ShowGrid(const std::vector<std::wstring>& items, int index, HWND explorer, bool activate = true);
    void Hide();
    void Raise();   // bring the shown window to the front (on_top=0, covered by another window)
    bool IsVisible() const { return visible_ || pendingShow_; }
    std::wstring CurrentPath() const;
    HWND Explorer() const { return explorer_; }
    bool CurrentReady() const { return gridMode_ || (cur_ && cur_->IsReady()); }
    double DrawnMs() const { return drawnMs_; }
    std::function<void()> onFirstDraw;
    double ReadyMs() const { return readyMs_; }      // ms from open to SetReady, -1 if not yet
    const std::wstring& CurrentPreviewerName() const { return curName_; }
    int CurrentPlace() const { return cur_ && cur_->IsReady() ? cur_->Place() : -1; }
    bool CaptureToPng(const std::wstring& file);
    // what the preview shows (the content area, no title bar, info panel or playback bar) as an image on the clipboard.
    bool CopyViewAsImage();
    void SetFollowSelection(bool enabled);
    std::function<void(bool)> onFollowSelection;   // isolated views only request this one preference
    void ReloadSettings();   // theme / render mode changed in pluto.ini
    void IdleTrim(bool dropGpu = false);         // release caches after the preview has been hidden a while
    const std::wstring& Status() const { return status_; }
    bool HandingOff() const { return handingOff_; }   // onVisibility(false) during a hand-off to the editor
    void FileSaved(const std::wstring& path);          // a Quick Edit process saved path: reload if it is showing
    // run a quick action once the current file is shown: "info" (open the full panel), or a previewer
    // action ("model.full_scene": its key is sent to the previewer once it is ready).
    void RunWhenReady(const std::wstring& action);

    // ---- scripted interaction (--script, see script.cpp). One step, returns delay in ms or -1 to poll again.
    int ScriptStep(const std::wstring& step);
    std::function<void(const std::wstring&)> scriptOut;    // where step results are printed

    std::function<void(bool visible)> onVisibility;                       // shown / hidden
    // Installed once before the worker accepts any selections. The first callback
    // only inspects file origin on the metadata thread. The second runs on the UI.
    std::function<bool(const std::wstring&)> needsIsolation;
    // More > Remember page. The protected viewer gets both when it starts and reports them when it ends (core/places.h).
    struct { bool on = false, seen = false; int at = -1; } book;
    std::function<void()> onSelectionStart;  // invalidate any pending handoff before resolving the new file
    std::function<void(const std::wstring&, bool passive, bool sequence)> onIsolate;
    bool (*selectionInUse)() = nullptr;   // a protected viewer can navigate while the host is hidden
    // The isolated window owns no original paths. Only the coordinator can
    // change selection or authorize opening the original in an editor.
    enum class Intent { Edit, Sequence, Open, OpenWith, Reveal };
    std::function<void(Intent)> onIntent;
    bool readOnlyPreview = false;
    PaintTiming* bench = nullptr;   // Timing workers skip diagnostic GPU readback.
    bool UsesCanvas() const { return cur_ && cur_->DrawsWithD2D(); }
    // Bound an entire burst consistently on both sides of the viewer.
    // The coordinator still owns the list and clamps to its actual ends.
    static constexpr int kMaxStepBatch = 64;
    std::function<void(int)> onStep;   // signed, bounded motion in an isolated viewer
    void ResumeSelection(int delta);
    bool CanMove(int delta) const { const int n = index_ + delta; return subStack_.empty() && delta && n != index_ && n >= 0 && n < int(items_.size()); }
    // Another window (the protected viewer's, or this one for it) shows the preview now and this one takes over: the next file opens at
    // the same place and size and only appears once it can be drawn, so nothing blinks. Until it is shown or hidden.
    struct Stance { bool on = false, full = false, zoomed = false, sized = false; RECT rect{}; HWND window = nullptr; };
    Stance CurrentStance() const;
    void TakeOverFrom(const Stance& s);
    void ShowRefused(PreviewIssue why);   // the current file, which the protected viewer didn't take: what is known without opening it
    void LeaveOnScreen();      // the file is closed, its picture stays until Hide()
    bool UserSized() const { return userSized_; }
    void SetPosition(int index, int count);   // "3 of 12" for a window that only knows its own file
    std::pair<int, int> Position() const { return items_.size() > 1 || places_ < 2 ? std::pair(index_ + 1, int(items_.size())) : std::pair(place_ + 1, places_); }
    static bool StartEditorProcess(const std::wstring& path);
    std::function<void(HWND explorer, const std::wstring& path)> onNavigate; // user moved to another item
    std::function<void()> onReady;                                         // current previewer became ready
    std::function<void()> onSettings;                                      // "settings" shortcut (Ctrl+,)
    std::function<void(const std::wstring&, const std::wstring&)> onNotice;   // NotifyUser: title, text
    std::function<void()> onSettingWritten;                                // the preview wrote pluto.ini (Keep on top)

    // ---- IHost
    ID2D1Factory1* D2DFactory() override { return d2d_.Get(); }
    IDWriteFactory* DWrite() override { return dw_.Get(); }
    IWICImagingFactory* WIC() override { return wic_.Get(); }
    const Theme& GetTheme() override { return theme_; }
    float Scale() override { return scale_; }
    HWND Window() override { return hwnd_; }
    HWND ContentWindow() override;
    RECT ContentRectPx() override;
    void Invalidate() override;
    void Post(std::function<void()> fn) override;
    void Async(std::function<void()> fn) override { workers_.Push(std::move(fn)); }
    void AsyncSta(std::function<void()> fn) override { sta_.Push(std::move(fn)); }
    void SetContentSize(int w, int h) override;
    void SetStatus(const std::wstring& text) override;
    void Fail(const std::wstring& reason) override;
    void Fail(const std::wstring& reason, PreviewIssue issue) override;
    PreviewIssue FallbackIssue() const override { return previewIssue_; }
    void StartTimer(UINT ms) override;
    void StopTimer() override;
    bool HostKey(UINT vk) override;
    bool HostAction(const wchar_t* id) override { return RunAction(id, false); }
    void OnPreviewerReady(Previewer* p) override;
    std::shared_ptr<ui::Overlay> CreateOverlay() override;
    void ShowContextMenu(POINT screenPt) override;
    void PokeOverlays() override;
    void PreviewPath(const std::wstring& path) override;
    void InfoChanged() override { InvalidateInfo(); }
    bool InfoShown() override { return infoOpen_; }
    void InvalidateInfo();     // any thread: re-read BuildInfo soon (debounced)

private:
    static LRESULT CALLBACK MainProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK TitleProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK CanvasProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK ContentProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT OnMain(UINT, WPARAM, LPARAM);
    LRESULT OnTitle(UINT, WPARAM, LPARAM);
    LRESULT OnCanvas(UINT, WPARAM, LPARAM);

    void LoadTheme();
    void ApplyTitleGlass();
    void UpdateTitleAccent();   // Windows' accent title bars: the whole title bar in the accent while active (and DWM's caption + border)   // DWM backdrop behind the title bar only (never the content)
    void CreateTextFormats();
    void Layout();
    bool CanSwitchTextView() const override;
    unsigned Session() override { return session_; }
    unsigned session_ = 1;
    RECT FitRect(bool again = false);   // again: also while the window already has the size the user chose
    void Refit();
    void ShowNow();
    void OpenCurrent();
    void LoadSelection(bool grid);
    void OpenResolved();
    std::wstring testSlowMetadataName_; // scripted preview harness only
    TaskQueue metadata_;
    std::atomic<UINT> selectionGen_{0};
    void StartCandidate();
    // the open preview follows its file (host_live.cpp)
    static constexpr UINT_PTR kTimerLive = 22;
    struct FileStamp {
        uint64_t size = 0;
        FILETIME time{};
        bool operator==(const FileStamp& o) const { return size == o.size && !CompareFileTime(&time, &o.time); }
    };
    struct Live {
        FileStamp seen;                  // at the last look
        int same = 0, tries = 0;         // looks without a change; failed reads of the new content
        double since = 0, retryAt = 0;   // first look that differed; when to read again
        bool asking = false, reloading = false, mine = false, keep = false;
        std::wstring viewer;             // what showed the old content, and its view
        std::vector<double> view;
        ComPtr<ID2D1Bitmap1> old;        // the old picture, until the new content is ready
    } live_;
    void WatchFile();
    void LiveTick();
    void LiveSeen(const FileStamp& now);
    void Reload();
    bool RetryReload();
    void ReloadDone();
    void ForgetReload();
    void CloseCurrent();
    // Moving to another file: the picture (and for a moment the title) on screen stays until the new one can be drawn (host_nav.cpp).
    static constexpr UINT_PTR kTimerHold = 23;
    struct Hold { bool on = false, fit = false; double since = 0; } hold_;
    void HoldPicture();
    void ReleasePicture(bool now = false);   // now: draw at once instead of with the next WM_PAINT
    bool PictureNext() const;                // the file being opened is a picture
    void ReadAhead();                        // the next picture in the direction the user goes
    void ForgetAhead();
    TaskQueue ahead_;
    std::shared_ptr<std::atomic<bool>> aheadStop_;
    std::wstring aheadPath_, cameFrom_;
    int dir_ = 1;
    Stance from_;
    int place_ = 0, places_ = 0;
    int requestedPlace_ = -1;   // relative keys can outrun the next protected file
    void Navigate(int delta, bool repeat);
    void CommitStep(int delta);
    void FinishRepeat();
    int repeatSteps_ = 0;
    UINT repeatKey_ = 0;
    void ToggleFullscreen();
    bool HandleKey(UINT vk, bool ctrl, bool shift, bool repeat);       // host shortcuts, before the previewer
    bool HandleFallbackKey(UINT vk, bool ctrl, bool shift);            // after the previewer ignored the key
    bool RunAction(const wchar_t* id, bool repeat);
    void NotifyUser(const std::wstring& title, const std::wstring& text) override { if (onNotice) onNotice(title, text); }
    void SetStatusNote(const std::wstring& note) override;   // ~2 s, then the status comes back
    bool OpenQuickEdit();      // step 6
    bool PlaySequence();       // step 4
    void DrainPosts();
    bool EnsureSurface(HWND w, D2DSurface& s);
    void PaintTitle();
    void PaintCanvas();
    void DrawPlaceholder(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc);
    void FetchPlaceholder();
    void UpdateContentVisibility();
    int TitleButtonAt(POINT ptPx);
    D2D1_POINT_2F ToDip(LPARAM lp) const;
    RECT ContentScreenRect() const;
    void RepositionOverlays();
    void OverlayTick();
    void HideOverlays();
    void RunHostMenuCommand(UINT id);
    HWND ScriptHitTest(POINT screen, POINT& client);
    bool PopSub();
    std::wstring DisplayName() const;
    float TitleMinWidthDip();   // window width (DIP) needed to show the whole title bar
    POINT ScriptPoint(const std::wstring& spec, bool& ok);

    HINSTANCE inst_ = nullptr;
    HWND hwnd_ = nullptr, title_ = nullptr, canvas_ = nullptr, content_ = nullptr;
    void KeepShot(D2DSurface& s);   // before EndDraw
    bool testMode_ = false;
    bool shotOnce_ = false;          // CopyViewAsImage: keep the next canvas frame (KeepShot otherwise only runs in tests)
    RECT fileHandleRect_{};
    RECT nameRect_{};               // rendered filename bounds, used by the caption hit-test regression
    bool visible_ = false, pendingShow_ = false, fullscreen_ = false, userSized_ = false;
    RECT preFullscreen_{};
    bool refit_ = false;            // full screen: the window must be fitted again when it comes back
    bool mayStartFull_ = false, startFull_ = false;   // fullscreen_video: only when a preview opens, not while browsing
    float scale_ = 1.0f;

    ComPtr<ID2D1Factory1> d2d_;
    ComPtr<IDWriteFactory> dw_;
    ComPtr<IWICImagingFactory> wic_;
    ComPtr<IDWriteTextFormat> fmtName_, fmtStatus_, fmtButton_, fmtIcon_, fmtLoading_;
    Theme theme_{};
    Theme titleTheme_{};      // the title bar's chrome theme: may be see-through (Subtle / Glass); content keeps theme_
    int glassPx_ = -1;        // height of the see-through band last given to DWM (the title bar), px
    bool active_ = false;     // WM_NCACTIVATE: what DWM draws the frame for
    bool solidCaption_ = false;
    bool barAccent_ = false;  // the title bar is filled with Windows' accent (UpdateTitleAccent)
    D2D1_COLOR_F barColor_{};
    Theme barTheme_{};        // text / controls readable on barColor_
    HBRUSH bgBrush_ = nullptr;
    bool softwareRender_ = false;
    bool lightTarget_ = false;
    D2DSurface titleSurf_, canvasSurf_;

    TaskQueue workers_, sta_;
    std::mutex postMx_;
    std::deque<std::function<void()>> posts_;
    bool postPending_ = false;

    // current file
    std::vector<std::wstring> items_;
    int index_ = 0;
    HWND explorer_ = nullptr;
    bool activateOnShow_ = true;
    FileInfo file_;
    double drawnMs_ = -1;
    std::vector<const PreviewerDesc*> cands_;
    size_t candIdx_ = 0;
    std::shared_ptr<Previewer> cur_;
    std::wstring curName_;
    // Only the current document. Keep a separate reading position in each view.
    struct {
        std::wstring path;
        bool source = false, switching = false;
        std::vector<double> other, restore;
    } textView_;
    UINT serial_ = 0;          // bumps per previewer start; guards Fail
    double openT0_ = 0, readyMs_ = -1;
    SIZE contentSize_{};
    PreviewIssue previewIssue_ = PreviewIssue::None, refused_ = PreviewIssue::None;
    std::wstring status_, openWith_;
    std::wstring note_;        // short confirmation shown instead of the status ("Path copied"), see SetStatusNote
    std::wstring pendingAction_, pendingFor_;   // RunWhenReady: a previewer action waiting for this file's previewer to be ready
    void RunPendingAction();
    void AddQuickActions(Menu& m);   // "Quick actions" submenu of the context menu (host_actions.cpp)
    bool RunQuickAction(UINT id);
    std::vector<std::pair<std::wstring, bool>> QuickItems() const;
    bool SearchQuickActions(const std::wstring* testQuery = nullptr);
    bool contentShown_ = false;

    // placeholder: only a real cached thumbnail, decided ~60 ms after open, never an icon
    std::atomic<UINT> thumbGen_{0};
    ComPtr<IWICBitmap> phWic_;
    ComPtr<ID2D1Bitmap> phBmp_;
    bool phDecided_ = false, phShow_ = false;

    // preview window stays on top (on_top=1, Ctrl+T toggles live)
    bool onTop_ = true;
    void ApplyOnTop();
    void ToggleOnTop();
    // "Remember window size" (keep_size; window.w / window.h in DIPs, without the info panel). Only a resize by hand counts.
    bool WritesSettings() const;
    bool KeptSize(SIZE* dip) const;
    void SaveSize();
    void KeepSizeChanged(bool on);
    void ToggleKeepSize();
    bool keepSize_ = false;
    SIZE keptDip_{};                // as window.w / window.h, also where tests may not write them
    bool sizing_ = false, wasUserSized_ = false;
    RECT sizeStart_{};

    // where the preview opens. window.pos=center (default: the middle of the Explorer window's / cursor's
    // monitor) or remember (window.x / window.y = the centre where the user left it, clamped to a visible work area).
    // view.center (Ctrl+M) centres the open window; in remember mode that becomes the remembered spot.
    bool RememberPos() const;
    bool RememberedSpot(POINT* centre) const;
    void SaveSpot(bool force = false);   // remember mode: the window's centre now (tests keep it in memory only)
    void CenterNow();
    POINT spot_{};
    bool spotSet_ = false;

    // "Open" split button - every app registered for the type, enumerated on the STA thread, cached per extension
    struct OpenApp { std::wstring name, id; HICON icon = nullptr; bool recommended = false, isDefault = false; };
    std::atomic<unsigned> trimEpoch_{0};
    unsigned assocEpoch_ = 0;
    ULONG assocNotify_ = 0;
    void ResetOpenApps();
    struct OpenAppList { ULONGLONG loaded = 0, used = 0; std::vector<OpenApp> apps; ~OpenAppList(); };
    std::map<std::wstring, std::shared_ptr<OpenAppList>> openApps_;   // UI thread; key = extension
    std::set<std::wstring> openAppsPending_;
    // Own STA thread for the handler list: extracting ~15 app icons can take a second and must not hold up the
    // previewers' AsyncSta work (shell thumbnails) on sta_. Started on first use.
    TaskQueue assoc_;
    TaskQueue& AssocQueue();
    void EnumOpenAppsAsync();
    void ShowOpenWithFlyout();
    void InvokeOpenApp(const std::wstring& ext, int index, const std::wstring& path);
    bool HasOpenDropdown() const;

    // title bar buttons: 0 none, 1 open, 2 fullscreen, 3 close, 4 more (menu), 5 quick edit, 6 sequence pill,
    // 7 open-with dropdown (chevron half of the Open split button), 8 minimize
    static constexpr int kTitleButtons = 9;
    bool minimized_ = false;   // minimized from the title bar: has a taskbar button until restored (also when on top)
    void Minimize();
    int hoverBtn_ = 0, pressBtn_ = 0;
    RECT btnRect_[kTitleButtons]{}, accessibleBounds_[kTitleButtons]{};
    HWND titleControls_[kTitleButtons]{};
    void EnsureTitleControls();
    void SyncTitleControls();
    void InvokeTitleButton(int button);
    ui::Anim btnAnim_[kTitleButtons];
    ui::Anim infoIn_;         // info panel opening: its content slides in from the right and fades in (DESIGN.md "Motion")

    // Quick Edit availability and image-sequence detection for the current file
    const EditorDesc* editor_ = nullptr;
    std::shared_ptr<const SequenceInfo> seq_;
    std::atomic<UINT> seqGen_{0};
    bool handingOff_ = false;  // Hide() for a hand-off to another of our windows (editor): don't refocus Explorer
    void DetectSequenceAsync();
    std::wstring SequenceLabel() const;
    bool canvasTracking_ = false;

    // sub-previews (PreviewPath): the files we came from
    struct SubFrame { std::vector<std::wstring> items; int index; std::wstring name; };
    std::vector<SubFrame> subStack_;

    // info panel (key I): a right-side child window listing the "File" section + Previewer::BuildInfo
    static LRESULT CALLBACK InfoProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT OnInfo(UINT, WPARAM, LPARAM);
    void ToggleInfo();
    void RebuildInfo();
    void PaintInfo();
    void DescribeInfo(std::vector<ui::Node>& out) const;
    void InfoFocusRow(int hit);                    // picked with the keyboard: shown and read out
    void DescribeCanvas(std::vector<ui::Node>& out) const;
    int InfoHitAt(D2D1_POINT_2F p) const;          // index into infoHits_, -1 = none
    std::wstring InfoRowText(int hit, bool withKey) const;
    std::wstring InfoAllText() const;
    void InfoRowClicked(int hit);
    void InfoContextMenu(POINT screenPt, int hit);
    float InfoWidthDip() const { return infoOpen_ ? 320.f : 0.f; }
    HWND info_ = nullptr;
    D2DSurface infoSurf_;
    ComPtr<IDWriteTextFormat> fmtInfoKey_, fmtInfoVal_, fmtInfoMono_, fmtInfoHead_;
    bool infoOpen_ = false, infoTracking_ = false;
    std::vector<InfoSection> info_s_;        // normal sections first, then the advanced ones (RebuildInfo keeps that order)
    struct InfoHit { D2D1_RECT_F rc; int sec, row; };
    std::vector<InfoHit> infoHits_;
    float infoScroll_ = 0, infoContentH_ = 0;
    int infoHover_ = -1, infoSel_ = -1;      // hit indices
    std::wstring fileTypeName_;              // "JPEG image" (shell, read on the STA)
    std::atomic<UINT> infoGen_{0};
    void CopyText(const std::wstring& text, const wchar_t* done = L"Copied");
    bool isolated_ = false;   // a protected viewer shows this file: nothing about it was read here
    bool Missing() const { return !gridMode_ && !selectionPending_ && !isolated_ && !file_.attrs; }   // the file is gone or unreachable
    bool SaveInnerCopy(std::wstring& path);

    // N11 grid view (host_grid.cpp). The grid session lives in grid_ from ShowGrid until Hide; opening a cell switches
    // to the normal single view over the same items (Backspace / Tab return to the grid).
    struct GridCell {
        std::wstring path, name;
        bool video = false, dir = false;
        int state = 0;                 // 0 not requested, 1 requested, 2 have a bitmap, 3 nothing available
        ComPtr<IWICBitmap> wic;
        ComPtr<ID2D1Bitmap> bmp;
    };
    struct GridMetrics { float pad, cellW, cellH, thumbH, gap, x0; int cols; };
    bool gridMode_ = false;
    std::vector<GridCell> grid_;
    int gridSel_ = 0, gridHover_ = -1;
    float gridScroll_ = 0;
    ULONGLONG gridBudgetCheck_ = 0;
    bool gridTight_ = false, gridTypesPending_ = false, selectionPending_ = false;
    bool gridEnsure_ = false;   // scroll to the selection at the next paint (the window has its real size then)
    std::atomic<UINT> gridGen_{0};
    std::shared_ptr<std::atomic<int>> gridVisLo_ = std::make_shared<std::atomic<int>>(0), gridVisHi_ = std::make_shared<std::atomic<int>>(0);
    TaskQueue gridSta_;               // shell thumbnail cache / extraction for the grid (own STA, started on first use)
    ComPtr<IDWriteTextFormat> fmtGrid_;
    GridMetrics GridLayout(float width) const;
    void EnterGrid(int sel);
    void OpenFromGrid(int i);
    void GridSelect(int i, bool ensureVisible = true);
    void GridEnsureVisible();
    void GridRequest(int i);
    void RenderGrid(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc);
    bool GridKey(UINT vk, bool ctrl, bool shift);
    bool GridMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp);
    int GridHit(D2D1_POINT_2F pt) const;
    void GridRelease();               // drop every thumbnail (hide / idle)

    // overlays
    std::vector<std::weak_ptr<ui::Overlay>> overlays_;
    POINT lastCursor_{-1, -1};
    bool overlayTimer_ = false;

    // Graphics experiments require an explicit test mode and trial.
    enum class GraphicsTrial { None, Trim, Light, Warm, Standby, Staged } trial_ = GraphicsTrial::None;
    bool warming_ = false;
    unsigned deviceCycle_ = 0;
    ULONGLONG lastStandby_ = 0;
    ComPtr<ID2D1Factory1> warmed_;
    void PrepareNextDevice(bool standby = false);
};

} // namespace glimpse
