// Pluto - Quick Edit editor shell (module "edit"). The one window frame every editor uses.
//
// WHAT YOU GET
//   A top-level Windows 11 window (DWM caption coloured like the page, rounded corners, per-monitor DPI,
//   remembered size, centred on the cursor's monitor) laid out as:
//
//     +--------------------------------------------------------------------------+
//     | Edit · photo.jpg  · Edited               [Undo][Redo] | [Save as…] [Save] |  command bar
//     +----+---------------------------------------------------------+-----------+
//     |tool|                                                         | property  |
//     |strip                 canvas (yours)                         | panel     |
//     |    |                                                         | (yours)   |
//     +----+---------------------------------------------------------+-----------+
//     | hint / note / error                             right status text   [btns] |  status bar
//     +--------------------------------------------------------------------------+
//
//   Everything is drawn with one Direct2D device context on a flip-model swap chain (vsync, 60 fps).
//   The shell owns: layout, painting of the chrome, keyboard dispatch (keymap "edit.*" actions + your tool
//   keys), the undo stack + dirty state, Save / Save as… (confirmations, IFileSaveDialog with your formats,
//   safe write through a temp file + ReplaceFile), "Save changes?" on close, a progress overlay with Cancel
//   for background jobs, status notes / errors, theme changes, PNG snapshots and the scripted test driver.
//   You own: the canvas (draw + mouse), the tool list, the property panel content, the save encoder.
//
// HOW TO WRITE AN EDITOR (complete minimal example)
//
//   #include "edit/edit_shell.h"
//   namespace glimpse::edit {
//   class NoteEditor final : public EditorWindow {
//       std::wstring text_;
//       float size_ = 24;
//   protected:
//       bool OnOpen(std::wstring& err) override {              // UI thread, before the window shows
//           RunJob(L"Loading", [this](Job&, std::wstring& e) { /* worker: read Path() */ return true; },
//                  [this](bool ok, bool, const std::wstring& e) { if (!ok) Note(e, true); ContentReady(); },
//                  JobFlags::Quiet);                         // no overlay; ContentReady() shows the window
//           return true;                                      // false + err = can't open (window never shows)
//       }
//       std::vector<Tool> Tools() override { return {{1, ui::Icon::Edit, L"Type", L"edit.tool_text"}}; }
//       void BuildPanel(Panel& p) override {
//           p.Section(L"Text");
//           p.Slider(L"Size", 8, 96, size_, [](float v) { return Format(L"%.0f px", v); },
//                    [this](float v, bool final) {
//                        float old = size_; size_ = v; Invalidate();
//                        if (final) PushUndo(L"Text size", [this, old] { size_ = old; }, [this, v] { size_ = v; });
//                    });
//       }
//       void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override { /* draw in DIPs */ }
//       std::vector<SaveFormat> SaveFormats() override { return {{L"Text file", L"txt"}}; }
//       SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
//           std::wstring copy = text_;                          // snapshot on the UI thread
//           return [copy](const std::wstring& tmp, Job& job, std::wstring& e) {
//               /* write `copy` to tmp; job.Progress(0.5f); if (job.Cancelled()) return false; */ return true;
//           };
//       }
//   };
//   } // namespace glimpse::edit
//
//   Register it (edit_register.cpp):
//       RegisterEditor({L"edit.note", L"Text & code", L"txt", L"Type text", match,
//                       [](const EditorContext& c) { return edit::Launch(std::make_unique<NoteEditor>(), c); }});
//
// RULES OF THE ROAD
//   - Everything virtual is called on the UI thread. Only the bodies of JobWork / SaveWork run on a worker.
//   - Changes are applied first, then recorded with PushUndo(label, undo, redo). The shell calls undo/redo,
//     then RebuildPanel() + Invalidate() for you, and tracks "dirty" against the last save point.
//   - Never block: decode/encode/export with RunJob (progress overlay + Cancel) or JobFlags::Quiet.
//   - Free big buffers in OnClose(); the window object is deleted right after.
//   - Canvas coordinates are DIPs with (0,0) = top-left of the canvas; multiply by Scale() for pixels.
//   - Shortcuts are keymap actions (core/keymap.h). OnKey runs BEFORE the shell's own shortcuts, so return
//     true only for keys you really used (Esc to cancel a crop, typing into a text box, ...).
//
// SCRIPTED TESTS (no core switch needed)
//   Set env PLUTO_EDIT_TEST="<file>|<script>|<out dir>" and run any test mode, e.g.
//       $env:PLUTO_EDIT_TEST = 'C:\in\photo.jpg|tool:Crop;drag:0.1,0.1,0.6,0.6;key:Enter;saveas:out.png;snap:a.png|C:\tmp'
//       Start-Process Pluto.exe '--snap C:\in\photo.jpg C:\tmp\host.png --wait 600000 --timeout 600000'
//   RegisterEditors() sees the variable, opens the matching editor right away, runs the steps, writes
//   <out dir>\edit-test.txt and quits. <script> may be "@C:\path\steps.txt" (one step per line, # comments).
//   Steps (';' separated; coordinates u,v are 0..1 fractions of TestArea(), the canvas by default):
//     wait:<ms>  tool:<label>  key:<name>  ckey:<name>  skey:<name>  cskey:<name>  type:<text>
//     move:u,v  click:u,v  sclick:u,v  dblclick:u,v  drag:u1,v1,u2,v2  sdrag:...  mdrag:...  wheel:u,v,<delta>
//     set:<panel label>=<value>   press:<panel button / segment label>
//     undo  redo  save  saveas:<path>  opt:<option index for the next save>  answer:<save|dontsave|cancel|ok|replace+dontask> (next dialog)
//     waitjob  cancel  snap:<png>  theme:<dark|light>  mem:<label>  log:<text>  expect:dirty=0|1  close  quit
//     x:<command>  -> your TestCommand(command) (editor specific, e.g. "x:rotate_right")
//     quick:<action>|<arg>|...  -> a headless quick action (edit_quick.h), "quick:!..." must fail; FAIL counts as a failure
//   In test mode the window never takes focus, dialogs are never shown (answers come from answer:, default
//   Cancel / Don't save) and Save as uses the saveas: path with the format of its extension.
#pragma once
#include "core/editor.h"
#include "core/keymap.h"
#include "core/util.h"
#include "ui/ui.h"
#include "ui/ui_tree.h"
#include <d2d1_3.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace glimpse::edit {

using Microsoft::WRL::ComPtr;
class EditorWindow;
struct EditFileRevision;
class EditSaveStage;

// Open an editor window for ctx (UI thread). Takes ownership; the window deletes the editor when it closes.
bool Launch(std::unique_ptr<EditorWindow> editor, const EditorContext& ctx);
// RegisterEditors() calls this last: runs PLUTO_EDIT_TEST if it is set (see above).
void StartTestFromEnvironment();
bool TestMode();   // PLUTO_EDIT_TEST or PLUTO_TEST_OPEN_EDITOR set: no focus stealing, no real dialogs

// ---------------------------------------------------------------------------------------------- tools
// A tool title or file name is literal text. Only authored menu labels use '&' for mnemonics.
inline std::wstring MenuLiteral(std::wstring label) {
    for (size_t i = 0; (i = label.find(L'&', i)) != std::wstring::npos; i += 2)
        label.insert(i, 1, L'&');
    return label;
}

struct Tool {
    int id = 0;
    wchar_t icon = 0;             // ui::Icon / Segoe Fluent code point
    std::wstring label;           // "Crop & rotate" (tooltip: label + live key binding)
    const wchar_t* action = nullptr;   // keymap action that selects it ("edit.tool_crop"), may be null
    bool separatorBefore = false; // thin line above this tool in the strip
    const wchar_t* railLabel = nullptr; // opt into a labelled, grouped rail
    int group = 0;                     // parent tool id for a secondary choice
};

// ---------------------------------------------------------------------------------------------- saving
struct SaveFormat {
    std::wstring label;           // "JPEG image"
    std::wstring exts;            // "jpg;jpeg;jpe" - the first one is used for new names
    std::wstring optionLabel;     // "Quality" -> a combo box in the Save as dialog (empty = no options)
    std::vector<std::wstring> options;   // "100 (best)", "92", ...
    int defaultOption = 0;
};

enum class CopyReviewAction { None, Share, Pack };
struct SaveRequest {
    std::wstring path;            // final destination (the work writes to a staging directory next to it)
    int format = 0;               // index into SaveFormats()
    int option = -1;              // option index of that format (-1 = format has none / use default)
    bool overwrite = false;       // true when this replaces the file being edited
    CopyReviewAction review = CopyReviewAction::None; // attached only to this Save As attempt
};

// Progress / cancel handle given to worker code. Thread-safe.
class Job {
public:
    // Worker only, while writing an editor Save. A companion is always a new
    // sibling file. Its name is rechecked without replacement at publication.
    std::wstring StageCompanion(const std::wstring& leaf, std::wstring& error);
    bool Cancelled() const { return state_.load() == State::Cancelled; }
    bool CanCancel() const { return state_.load() == State::Running; }
    bool BeginCommit() { State running = State::Running; return state_.compare_exchange_strong(running, State::Committing); }
    void Progress(float fraction, const std::wstring& text = {});   // 0..1, optional detail line
    float Fraction() const { return progress_.load(); }
    std::wstring Text() const { std::lock_guard<std::mutex> l(mx_); return text_; }
    void Cancel() { State running = State::Running; state_.compare_exchange_strong(running, State::Cancelled); }
private:
    friend class EditSaveStage;
    EditSaveStage* stage_ = nullptr;
    enum class State { Running, Cancelled, Committing };
    std::atomic<State> state_{State::Running};
    std::atomic<float> progress_{0.f};
    mutable std::mutex mx_;
    std::wstring text_;
};

// Worker: return true on success; on failure set err (shown in the status bar). Check job.Cancelled().
using JobWork = std::function<bool(Job& job, std::wstring& err)>;
// UI thread, after the work: ok / cancelled / error text.
using JobDone = std::function<void(bool ok, bool cancelled, const std::wstring& err)>;
// Worker: write the result to tmpPath (in a new staging directory beside the destination).
using SaveWork = std::function<bool(const std::wstring& tmpPath, Job& job, std::wstring& err)>;

enum class JobFlags { Overlay = 0, Quiet = 1, NoCancel = 2, DocumentSave = 3 };   // Quiet: no overlay; NoCancel: overlay w/o button

// ---------------------------------------------------------------------------------------------- undo
// Command stack. Push after you applied a change. Undo/redo callbacks must restore the editor state
// completely (capture values / snapshots by value). Merge: a push with the same mergeKey as the top entry
// (within 1.5 s) replaces the top's redo, so slider drags or typing collapse into one step.
class UndoStack {
public:
    struct Entry {
        std::wstring label;
        std::function<void()> undo, redo;
        std::wstring mergeKey;
        double at = 0;
        size_t retainedBytes = 0; // large payloads shared by undo/redo, counted once
    };
    void Push(Entry e);
    bool CanUndo() const { return pos_ > 0; }
    bool CanRedo() const { return pos_ < list_.size(); }
    std::wstring UndoLabel() const { return CanUndo() ? list_[pos_ - 1].label : L""; }
    std::wstring RedoLabel() const { return CanRedo() ? list_[pos_].label : L""; }
    bool Undo();
    bool Redo();
    void Clear() { list_.clear(); pos_ = 0; savedPos_ = 0; savedValid_ = true; }
    void MarkSaved() { savedPos_ = pos_; savedValid_ = true; }
    bool Dirty() const { return !savedValid_ || savedPos_ != pos_; }
    void MarkDirty() { savedValid_ = false; }   // a change that can't be undone (rare)
    size_t Count() const { return list_.size(); }
private:
    std::vector<Entry> list_;
    size_t pos_ = 0, savedPos_ = 0;
    bool savedValid_ = true;
};

// ---------------------------------------------------------------------------------------------- panel
// Retained list of widgets for the right-hand property panel. BuildPanel() fills it; call RebuildPanel()
// whenever the values it shows changed (the shell keeps keyboard focus / scroll across rebuilds).
// Labels double as ids for the test driver ("set:Width=800", "press:Rotate left").
struct PanelItem;
class Panel {
public:
    struct Seg { wchar_t icon = 0; std::wstring text; std::wstring tip; };   // icon and/or text
    struct Btn { wchar_t icon = 0; std::wstring text; std::function<void()> onClick; bool accent = false;
                 bool enabled = true; std::wstring tip;
                 // Playback and selection can change without rebuilding a scrolled panel.
                 std::function<const wchar_t*()> unavailable;
                 const wchar_t* action = nullptr;
                 bool Enabled() const { return enabled && (!unavailable || !unavailable()); }
                 std::wstring Help() const {
                     if (auto why = unavailable ? unavailable() : nullptr) return why;
                     auto key = action ? keys::First(action) : L"";
                     return key.empty() ? tip : tip + L" (" + key + L")";
                 } };
    struct Num { std::wstring label; double value = 0, vmin = 0, vmax = 100000; int decimals = 0;
                 std::wstring unit; std::function<void(double)> onCommit; double step = 1;
                 // Text box instead of a number (Panel::TextBox): any characters, onText on Enter / Tab / click outside.
                 bool isText = false; std::wstring text, placeholder; std::function<void(const std::wstring&)> onText; };

    void Section(const std::wstring& title);
    void Readouts(std::vector<std::pair<std::wstring, std::wstring>> values);
    void Label(const std::wstring& text, bool dim = true);   // wrapped paragraph
    // onChange(v, final): live while dragging (final=false), once more with final=true on release / key.
    void Slider(const std::wstring& label, float vmin, float vmax, float value, std::function<std::wstring(float)> fmt,
                std::function<void(float, bool)> onChange, float step = 0, float defaultValue = NAN);
    void Toggle(const std::wstring& label, bool on, std::function<void(bool)> f);
    // Options may carry an icon and a second column: DropdownOption(icon, L"4K UHD", L"3840 × 2160") builds
    // "\x01<glyph>name\thint". Both the closed box and the open list show the glyph, the name on the left and the
    // hint dim and right-aligned. Plain strings work as before (a TAB alone gives name + hint without an icon).
    void Dropdown(const std::wstring& label, std::vector<std::wstring> options, int sel, std::function<void(int)> f);
    void Segmented(const std::wstring& label, std::vector<Seg> segs, int sel, std::function<void(int)> f);
    void Swatches(const std::wstring& label, std::vector<D2D1_COLOR_F> colors, D2D1_COLOR_F current,
                  std::function<void(D2D1_COLOR_F, bool final)> f);   // last circle = custom colour picker
    void Numbers(std::vector<Num> fields);                    // 1-3 number boxes in one row
    // One-line text box (label above it). onCommit runs on Enter / Tab / a click elsewhere; test step "set:<label>=<text>".
    void TextBox(const std::wstring& label, const std::wstring& text, std::function<void(const std::wstring&)> onCommit,
                 const std::wstring& placeholder = {});
    void Buttons(std::vector<Btn> buttons);                   // 1-4 equal buttons in one row
    void Histogram(const std::vector<unsigned>& bins);
    void Gap(float h = 8.f);

    std::vector<std::unique_ptr<PanelItem>> items;
};

// Panel::Dropdown option with an optional leading Segoe Fluent glyph and a right-hand hint (both may be empty).
inline std::wstring DropdownOption(wchar_t icon, const std::wstring& name, const std::wstring& hint = {}) {
    return (icon ? std::wstring(1, L'\x01') + icon : std::wstring()) + name + (hint.empty() ? std::wstring() : L"\t" + hint);
}

// A small icon button on the right of the status bar (zoom out / fit / zoom in ...).
struct StatusButton {
    wchar_t icon = 0;
    std::wstring tip;
    std::function<void()> onClick;
    std::wstring text;
    bool keepField = false; // view changes must not commit partially typed values
    std::function<void(bool)> onHold;
};

// ---------------------------------------------------------------------------------------------- window
class EditorWindow {
public:
    virtual ~EditorWindow();
    EditorWindow(const EditorWindow&) = delete;
    EditorWindow& operator=(const EditorWindow&) = delete;

    // ---- services for subclasses (UI thread unless noted)
    int Ask(const std::wstring& title, const std::wstring& text, const std::vector<std::wstring>& buttons,
            const std::wstring& verify, bool* verified, int testDefault, const std::wstring& fileName = {});
    bool AskOneEnding(bool& crlf);           // a file with mixed line endings whose lines moved; false: cancelled

    HWND Hwnd() const { return hwnd_; }
    const std::wstring& Path() const { return path_; }        // current file (changes after Save as)
    const EditorContext& Context() const { return ctx_; }    // what it was opened with (EditorContext::more ...)
    const EditFileRevision& OpenedRevision() const;
    std::wstring FileName() const;
    std::wstring Ext() const;                                 // lower case, no dot
    float Scale() const { return dpi_ / 96.f; }                    // DPI / 96
    const Theme& GetTheme() const { return theme_; }
    ID2D1Factory1* D2D() const;
    IDWriteFactory* DWrite() const;
    IWICImagingFactory* WIC() const { return wic_.Get(); }    // free-threaded, usable from workers
    ID2D1DeviceContext* DC() const { return dc_.Get(); }      // may be null before the first paint
    D2D1_SIZE_F CanvasSize() const;
    // A video canvas owns the full strip below the two sidebars. The shared
    // shell still draws, clips and routes input for the sidebars above it.
    void UseVideoWorkspace();
    D2D1_RECT_F DockAboveTimeline(float divider);
    void ShowPanelStart();
    float ControlScale() const { return scale_ / Scale(); }                           // DIPs
    D2D1_COLOR_F CanvasBackground() const;

    void Invalidate();                       // repaint on the next vsync (any thread)
    void RequestAnimationFrame();            // call from RenderCanvas to get another frame (animations)
    void Post(std::function<void()> fn);     // any thread -> UI thread (dropped if the window is gone)
    void OpenFailed(const std::wstring& why);   // the file can't be read: says so instead of the content and the panel, and Save stays off
    void ContentReady();                     // first content is drawable: shows the window (else after 150 ms)
    void SetTool(int id);                    // selects (calls OnToolChanged); -1 none
    int CurrentTool() const { return tool_; }
    void RebuildPanel();                     // re-run BuildPanel (deferred while a panel drag is in progress)
    void SetCanvasOnly(bool on);              // optional fullscreen player layout
    void SetStatusButtons(std::vector<StatusButton> b);
    void SetStatusCaption(size_t index, const std::wstring& caption);
    void ToggleInspector();
    bool InspectorHidden() const;
    virtual const wchar_t* InspectorAction() const { return nullptr; }
    virtual void OnViewInterrupted() {}
    void Note(const std::wstring& text, bool error = false);   // status bar message (fades after a while)
    void NoteInfo(const std::wstring& text);                   // the same for what isn't done or found: no tick
    void SetHint(const std::wstring& text);  // persistent dim text on the left of the status bar
    void PushUndo(const std::wstring& label, std::function<void()> undo, std::function<void()> redo,
                  const std::wstring& mergeKey = {}, size_t retainedBytes = 0);
    UndoStack& History() { return undo_; }
    bool Dirty() const { return undo_.Dirty(); }
    void UpdateTitle();
    bool JobRunning() const { return job_ != nullptr; }
    // Background work. Overlay (title + progress + Cancel) appears if it takes longer than ~150 ms.
    void RunJob(const std::wstring& title, JobWork work, JobDone done, JobFlags flags = JobFlags::Overlay);
    void Save();                             // same as the Save button
    void SaveAs(CopyReviewAction review = CopyReviewAction::None);
    void ReviewSavedCopy(CopyReviewAction review);
    void RequestClose();                     // same as the caption X (asks to save when dirty)
    // Files dragged in from Explorer: call AcceptFileDrops() (after the window exists, e.g. from OnOpen's done callback or
    // ContentReady); OnDropFiles then receives the paths and the drop point in canvas DIPs.
    void AcceptFileDrops();
    // Optional preparation starts only past the Windows drag threshold. Resume
    // on the UI thread with the same ticket so a lost press stays cancelled.
    using StartFileDrag = std::function<void(std::vector<std::wstring>)>;
    void ArmPreparedRows(std::function<void(StartFileDrag)> prepare);
    void ArmFileRows(std::vector<std::wstring> paths);
    // Rename (pencil next to the name, F2, double-click on the name): only sets the name used for saving and marks
    // the document changed; the next Save opens Save as pre-filled with it (the file on disk is never touched).
    void BeginRename();
    bool HasPendingName() const;             // a different name is waiting for the next Save
    bool SaveReplaces() const;               // Save writes over the opened file (else it asks for a name or format)
    // Offscreen D2D for workers: a fresh D3D11 + D2D device on the calling thread (hardware, WARP fallback).
    struct OffscreenDevice {
        ComPtr<ID2D1Factory1> factory;
        ComPtr<ID3D11Device> d3d;
        ComPtr<ID2D1Device> device;
        ComPtr<ID2D1DeviceContext> dc;
        UINT maxBitmap = 4096;
        bool Create(bool forceWarp = false);
        ~OffscreenDevice();   // flushes D3D so the memory is returned right away
    };
    // Save the whole window (caption + client) as PNG (tests, also handy for bug reports).
    bool SavePng(const std::wstring& path);

protected:
    EditorWindow();

    // ---- override (UI thread)
    virtual wchar_t Icon() const { return ui::Icon::Document; }
    // Start loading Path(). Return false (+ err) if the file can't be edited at all. Call ContentReady() once
    // there is something to show (from a job's done callback, typically).
    virtual bool OnOpen(std::wstring& err) = 0;
    virtual std::vector<Tool> Tools() { return {}; }
    virtual bool CanDragSavedFile() const { return true; }
    virtual void OnToolChanged(int oldTool, int newTool) { (void)oldTool; (void)newTool; }
    virtual void BuildPanel(Panel& p) { (void)p; }   // no items = no panel
    virtual std::wstring PanelTitle() { return {}; } // heading on top of the panel (e.g. the tool name)
    // Canvas: rc = {0, 0, w, h} DIPs, already cleared to CanvasBackground() and clipped.
    virtual void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) = 0;
    // WM_[LMR]BUTTON*, WM_MOUSEMOVE, WM_MOUSEWHEEL (wParam = original), WM_MOUSELEAVE. pt in canvas DIPs.
    // The shell captures the mouse while a button is down on the canvas.
    // Opt-in for video. All other editors retain the existing copy dialog and tool behavior.
    virtual int ExportTool() const { return -1; }
    virtual void ExportNow() {}              // Export copy pressed while its panel is open
    // Custom controls use stable ids 20..99 and canvas DIPs. The shell translates
    // their rectangles once for keyboard traversal, hit testing and UI Automation.
    ui::Node& CanvasNode(std::vector<ui::Node>& out, int id, ui::NodeRole role,
                         const std::wstring& label, D2D1_RECT_F r);
    virtual void DescribeCanvas(std::vector<ui::Node>&) {}
    virtual void CanvasFocus(int id) {}
    virtual bool CanvasEditing() const { return false; }
    virtual void CanvasValue(int id, double number, const std::wstring& text) {}
    void FocusCanvas(int id) { KeyboardAt(id ? id : 10); }
    virtual bool CancelCanvasGesture() { return false; }  // lost capture, opt in to rollback
    virtual bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wParam) { (void)msg; (void)pt; (void)wParam; return false; }
    virtual HCURSOR CanvasCursor(D2D1_POINT_2F pt) { (void)pt; return nullptr; }
    virtual void OnCanvasResize(D2D1_SIZE_F size) { (void)size; }
    virtual bool OnKey(UINT vk, bool ctrl, bool shift) { (void)vk; (void)ctrl; (void)shift; return false; }
    virtual bool OnKeyUp(UINT vk) { (void)vk; return false; }
    virtual bool OnChar(wchar_t ch) { (void)ch; return false; }
    virtual std::wstring StatusText() { return {}; }      // right side of the status bar ("2400 × 1600 · 76%")
    // What a screen reader says for the canvas: the line or cell at the cursor. Default: the status text.
    virtual std::wstring ContentText() { return StatusText(); }
    virtual std::vector<SaveFormat> SaveFormats() = 0;
    // Format index used by Save (overwrite) for an extension, -1 = can't write it (Save turns into Save as).
    virtual int FormatForExt(const std::wstring& ext) = 0;
    virtual std::wstring SuggestedSaveName() { return {}; }  // default "<name> (edited)"
    // Snapshot what the worker needs and return it; empty function + err = refuse (e.g. nothing to save).
    virtual SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) = 0;
    virtual void OnSaved(const SaveRequest& r) { (void)r; }   // after a successful save (path already updated)
    // In-place editors (folder batch rename, ...): the save work applies the changes itself and writes no temp
    // file; Save as behaves like Save. ConfirmSaveText() replaces the "Replace the original?" question.
    // Read-only editors explain why before the file picker is shown.
    virtual const wchar_t* SaveBlockedReason() const { return nullptr; }
    virtual bool NewCopyOnly() const { return false; }
    // Optional conversion preflight. Runs with the destination check, only
    // for unused names. PrepareSave can then show the findings on the UI.
    virtual JobWork InspectNewCopy(const SaveRequest&) { return {}; }
    virtual bool RetainSourceAfterCopy(const SaveRequest&) const { return false; }
    virtual void OnCopied(const SaveRequest&) {}   // such a copy was saved
    // A review window publishes its own named copies through a cancellable job.
    virtual const wchar_t* CopyCommand() const { return nullptr; }
    virtual void RunCopyCommand() {}
    virtual bool SaveInPlace() const { return false; }
    virtual std::wstring ConfirmSaveText() { return {}; }
    // an editor with drafts. The header's second button opens its Save menu, and closing offers to save a draft.
    virtual bool HasDrafts() const { return false; }
    // A linked project owns its save point independently of flattened image copies.
    virtual bool EditsInProject() const { return false; }
    std::wstring SaveName() const;   // what the Save button says now
    virtual bool NeedsRenderedCopy() const { return Dirty(); }
    void ScheduleInspector(UINT delayMs);
    virtual void OnInspectorIdle() {}
    void ScheduleRecovery(UINT delayMs);
    virtual void OnRecoveryTimer() {}
    virtual JobWork CloseCleanup() { return {}; }
    // Text still being typed into the canvas (a cell, a note) becomes an edit, before every save, close and sign-out.
    // False: it can't be accepted. The editor said why, and the save or close stops there.
    virtual bool CommitTyping() { return true; }
    // An editor may start a final job before the unsaved-changes question.
    virtual void PrepareForClose() {}
    virtual void ShowSaveMenu(POINT screen) { (void)screen; }
    virtual void SaveDraft(bool as = false, std::function<void(bool saved)> then = {}) { (void)as; if (then) then(false); }
    // Shows the rename pencil. Default: every editor that writes a file (not in-place editors, not shortcuts).
    virtual bool CanRename() const;
    virtual void OnDropFiles(const std::vector<std::wstring>& files, D2D1_POINT_2F canvasPt) { (void)files; (void)canvasPt; }
    virtual void OnHistoryChanged() {}                        // after undo / redo / push
    virtual void OnDeviceLost() {}                            // drop ID2D1 device resources
    virtual void OnThemeChanged() {}
    virtual bool ReadyToDestroy() { return true; }          // false keeps a hidden editor alive while workers drain
    virtual void OnClose() {}                                 // free everything big; the object dies right after
    // Test driver hooks.
    virtual D2D1_RECT_F TestArea() { auto s = CanvasSize(); return {0, 0, s.width, s.height}; }   // canvas DIPs
    virtual std::wstring TestCommand(const std::wstring& cmd) { return L"unknown command " + cmd; }

private:
    friend bool Launch(std::unique_ptr<EditorWindow>, const EditorContext&);
    friend class TestDriver;
    struct Impl;
    std::unique_ptr<Impl> m_;

    bool Create(const EditorContext& ctx);
    void OpenContent();
    void ShowNow();
    static LRESULT CALLBACK WndProcStatic(HWND, UINT, WPARAM, LPARAM);
    LRESULT WndProc(UINT, WPARAM, LPARAM);
    void Layout();
    void LayoutTools();
    void ShowTools();
    void Paint();
    bool Draw(ID2D1Image* target, bool present);
    void DrawChrome(ui::Painter& p);
    void EnsurePanelLayout();
    void DrawPanel(ui::Painter& p);
    void DrawOverlay(ui::Painter& p);
    bool EnsureDevice();
    void ReleaseDevice();
    bool EnsureSwapChain();
    void LoadTheme();
    void ApplyCaption();
    void Mouse(UINT msg, D2D1_POINT_2F pt, WPARAM w);
    bool Key(UINT vk, bool ctrl, bool shift, bool scriptedHistory = false);
    // Controls from the keyboard and for screen readers (edit_shell_keys.h)
    void Describe(std::vector<ui::Node>& out);
    void ActOn(int id, ui::NodeAct act, double number, const std::wstring& text);
    void ShowInPanel(int id);
    void RestorePanelKey(const Panel& next);
    void KeyboardAt(int id);
    void PressAt(int id);
    bool CommitTyped();                // the panel field, the new name and CommitTyping()
    bool HoldsWindows();
    void SaveKept(const std::wstring& why, const std::wstring& folder);
    const wchar_t* Blocked() const;          // why Save is off               // Windows wants to sign out or restart: true while that would lose work
    void LeaveField();                 // what was typed counts; a value only looked at stays exactly as it is
    bool ControlKey(UINT vk, bool ctrl, bool shift);
    void DrawKeyboardFocus(ui::Painter& p);
    void Kick();
    void FinishJob();
    void StartSave(const SaveRequest& r, const EditFileRevision& expected);
    void DoClose();
    bool PickSavePath(SaveRequest& r);
    std::wstring DisplayName() const;        // pending name or the file name
    void CommitRename(bool accept);
    bool RenameKey(UINT vk, bool ctrl, bool shift);
    void RenameChar(wchar_t ch);

    HWND hwnd_ = nullptr;
    std::wstring path_;
    EditorContext ctx_;
    // Chrome coordinates are scaled independently. Document/canvas units stay at monitor DPI.
    float scale_ = 1.f;
    float requestedText_ = 1.f;
    D2D1_POINT_2F CanvasPoint(D2D1_POINT_2F pt) const;
    UINT dpi_ = 96;
    Theme theme_{};
    ComPtr<IWICImagingFactory> wic_;
    ComPtr<ID2D1DeviceContext> dc_;
    int tool_ = -1;
    UndoStack undo_;
    std::shared_ptr<Job> job_;
};

// Small helpers shared by editors.
D2D1_COLOR_F Rgb(uint32_t rgb, float a = 1.f);
uint32_t ToRgb(const D2D1_COLOR_F& c);
std::wstring ExtOf(const std::wstring& path);   // lower case, no dot
std::wstring NameOf(const std::wstring& path);
std::wstring DirOf(const std::wstring& path);
std::wstring SysErrorText(DWORD e);           // "Access is denied." etc.
double PrivateMB();

} // namespace glimpse::edit
