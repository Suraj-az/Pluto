// Pluto - Quick Edit: plain-text editor (text, code, markdown, JSON, SVG source...). The editing component
// is doc::TextArea (edit_doc.cpp); this file is the window around it: loading on a worker, the property panel
// (encoding, line endings, view options, find / replace / go to line, trim), saving with the original
// encoding and line endings preserved (or converted from the panel).
#include "edit/edit_doc.h"
#include "edit/edit_text_review.h"
#include "edit/edit_text_recovery.h"
#include "edit/edit_text_json.h"
#ifdef GLIMPSE_WITH_DOCS
#include "docs/doc_common.h"
#include "edit/edit_markdown_view.h"
#endif
#include "edit/edit_quick.h"
#include "edit/edit_subs_cues.h"
#include "edit/edit_av.h"
#include <shobjidl.h>
#include <algorithm>
#include <unordered_set>
#include <cmath>

namespace glimpse::edit {
namespace {
using namespace doc;

constexpr uint64_t kReadOnlyBytes = 50ull << 20;    // larger files open read-only
constexpr uint64_t kMaxBytes = 256ull << 20;        // larger files don't open at all

struct TextPrefs { bool wrap = false, lineNumbers = true, spaces = false; float font = 13.f; int tab = 4; };
TextPrefs g_prefs;   // sticky for the session

class TextEditor final : public EditorWindow {
public:
    explicit TextEditor(bool markdown) : markdown_(markdown) {}

protected:
    wchar_t Icon() const override { return ui::Icon::Document; }

    bool OnOpen(std::wstring& err) override {
        area_.win = this;
        area_.wrap = markdown_ || Ext() == L"txt" ? true : g_prefs.wrap;   // prose wraps by default
        area_.lineNumbers = g_prefs.lineNumbers;
        area_.fontSize = g_prefs.font;
        area_.tabSize = g_prefs.tab;
        area_.insertSpaces = g_prefs.spaces;
        area_.onChanged = [this] { TextChanged(); };
        area_.onReview = [this](std::wstring q, std::wstring with, bool exact, bool word) {
            StartReview(false, std::move(q), std::move(with), exact, word);
        };
        area_.onViewChanged = [this] { Invalidate(); };
        auto file = std::make_shared<TextFile>();
        auto endings = std::make_shared<std::wstring>();
        std::wstring path = Path();
        auto where = std::make_shared<textrecovery::Location>();
        auto offer = std::make_shared<textrecovery::Offer>();
        double t0 = NowMs();
        RunJob(L"Opening", [file, path, endings, where, offer](Job& job, std::wstring& e) {
                *where = textrecovery::Locate(path);
                if (!ReadTextFile(path, *file, e, kMaxBytes) || job.Cancelled()) return false;
                if (!where->base.empty() && where->opened.Matches(ReadEditFileRevision(path)))
                    *offer = textrecovery::Inspect(*where);
                else *where = {};
                *endings = BreakSummary(file->layout, std::count(file->text.begin(), file->text.end(), L'\n'));
                return true;
            },
            [this, file, t0, endings, where, offer](bool ok, bool, const std::wstring& e) {
                if (!ok) { OpenFailed(e); failed_ = true; area_.readOnly = true; ContentReady(); return; }
                area_.readOnly = file->bytes > kReadOnlyBytes;
                originalBreaks_ = std::move(*endings);
                layout_ = std::make_shared<TextLayout>(std::move(file->layout));
                enc_ = file->enc;
                originalCrlf_ = crlf_ = file->crlf;
                area_.SetText(file->text);
                InitSyntax();
                if (!where->base.empty() && where->opened.Matches(OpenedRevision())) {
                    recovery_ = std::move(*where);
                    offer_ = offer;
                }
                loaded_ = true;
                Log(L"edit.text: %s %s, %s, %zu lines, %.1f ms", FileName().c_str(), EncName(enc_), crlf_ ? L"CRLF" : L"LF", area_.LineCount(), NowMs() - t0);
                if (area_.readOnly) SetHint(L"Read-only: the file is larger than 50 MB");
                RebuildPanel();
                ContentReady();
                Invalidate();
            },
            JobFlags::Quiet);
        return true;
    }

    bool viewButtons_ = false, hasWrap_ = false;
    void SetWrap(bool on) {
        auto& view = ViewArea();
        view.SetWrap(on);
        if (&view == &area_) g_prefs.wrap = on;
        RebuildPanel();
    }
    void UpdateViewButtons() {
        // The status bar groups view controls together even when the inspector is closed.
        const bool show = !cueView_ && mdMode_ != 1;
        const auto caption = ViewArea().wrap ? L"Wrap on" : L"Wrap off";
        if (viewButtons_ && hasWrap_ == show) {
            if (show) SetStatusCaption(0, caption);
            return;
        }
        viewButtons_ = true;
        hasWrap_ = show;
        std::vector<StatusButton> buttons;
        if (show) buttons.push_back({0, L"Wrap long lines to the window without adding line breaks",
            [this] { SetWrap(!ViewArea().wrap); }, caption, true});
        buttons.push_back({ui::Icon::ZoomOut, L"Smaller text", [this] { SetFont(area_.fontSize - 1); }});
        buttons.push_back({ui::Icon::ZoomIn, L"Larger text", [this] { SetFont(area_.fontSize + 1); }});
        SetStatusButtons(std::move(buttons));
    }

    int textPage_ = 0;
    std::wstring PanelTitle() override { return cueView_ ? L"Cue list" : conversion_ ? L"Review conversion" : jsonPreview_ ? L"JSON preview" : review_ ? L"Review changes" : markdown_ ? L"Markdown" : L"Text"; }

    void BuildPanel(Panel& p) override {
        if (!loaded_) return;
        UpdateViewButtons();
        if (offer_ && (offer_->record.Valid() || offer_->busy)) {
            RecoveryPanel(p);
            if (draftView_) return;
        }
        if (cueView_) { CuePanel(p); return; }
        if (conversion_) { ShowConversion(p); return; }
        if (review_) { ShowReview(p); return; }
        MarkdownPanel(p);
        if (mdMode_ == 1) return;
        if (jsonPreview_) { JsonPanel(p); return; }
        p.Segmented(L"Text tools", {{0,L"Write"}, {0,L"File"}, {0,L"Display"}}, textPage_, [this](int page) {
            textPage_ = page;
            RebuildPanel();
            ShowPanelStart();
        });
        if (textPage_ == 1) {
            p.Section(L"Save format");
            p.Label(area_.readOnly ? L"Complete file · read-only" : L"Editing the complete file");
            p.Label(EncodingSummary(enc_) + L" · " + Opened());
            p.Dropdown(L"Encoding", {L"UTF-8", L"UTF-8 with BOM", L"UTF-16 LE", L"UTF-16 BE", L"ANSI"}, (int)enc_,
                       [this](int i) { PreviewConversion((Enc)i, crlf_, keepEndings_); });
            p.Dropdown(L"Line endings", {std::wstring(L"Original · ") + layout_->Name(), L"Windows (CRLF)", L"Unix (LF)"}, keepEndings_ ? 0 : crlf_ ? 1 : 2, [this](int i) { PreviewConversion(enc_, i == 0 ? originalCrlf_ : i == 1, i == 0); });
            p.Label(keepEndings_ ? L"Original line endings are preserved." : L"Save converts line endings throughout this file.");
            p.Section(L"Clean up text");
            p.Buttons({{0, L"Trim trailing whitespace", [this] { StartReview(true); }, false, !area_.readOnly,
                        L"Review lines ending in spaces or tabs before changing the document"}});
            if (offer_ && !offer_->record.Valid() && !offer_->busy) RecoveryPanel(p);
            return;
        }
        if (textPage_ == 2) {
            p.Section(L"Editor display");
            SyntaxControl(p);
            p.Toggle(L"Word wrap", area_.wrap, [this](bool on) { SetWrap(on); });
            p.Toggle(L"Line numbers", area_.lineNumbers, [this](bool on) { area_.lineNumbers = on; g_prefs.lineNumbers = on; area_.SettingsChanged(); });
            p.Slider(L"Font size", 8, 32, area_.fontSize, [](float v) { return Format(L"%.0f pt", v); },
                     [this](float v, bool) { SetFont(v); }, 1, 13);
            p.Dropdown(L"Tab size", {L"2", L"4", L"8"}, area_.tabSize == 2 ? 0 : area_.tabSize == 8 ? 2 : 1, [this](int i) {
                area_.tabSize = i == 0 ? 2 : i == 2 ? 8 : 4;
                g_prefs.tab = area_.tabSize;
                area_.SettingsChanged();
            });
            p.Toggle(L"Insert spaces for Tab", area_.insertSpaces, [this](bool on) { area_.insertSpaces = on; g_prefs.spaces = on; });
            return;
        }
        p.Section(L"Find in document");
        p.Buttons({{ui::Icon::Search, L"Find", [this] { area_.OpenBar(1); Invalidate(); }, false, true, L"Find (" + keys::First(L"doc.find") + L")"},
                   {0, L"Replace", [this] { area_.OpenBar(2); Invalidate(); }, false, !area_.readOnly, L"Find and replace (Ctrl+H)"}});
        p.Numbers({{L"Go to line", double(area_.Caret().line + 1), 1, double(std::max<size_t>(1, area_.LineCount())), 0, L"",
                    [this](double v) { area_.GoToLine(int(v)); RebuildPanel(); Invalidate(); }},
                   {L"Column", double(area_.Caret().col + 1), 1, 1000000000., 0, L"",
                    [this](double v) { area_.GoToLine(area_.Caret().line + 1, int(v)); RebuildPanel(); Invalidate(); }}});
        if (Ext() == L"json") { JsonPanel(p); if (jsonPreview_) return; }
        if (Subtitles() && !area_.readOnly) {
            p.Section(Ext() == L"vtt" ? L"WebVTT captions" : L"SubRip captions");
            p.Label(L"Use Cue list to change one caption or a range. Shift all previews the entire file.");
            p.Buttons({{0, L"Cue list", [this] { OpenCues(); }}});
            p.Numbers({{L"Shift by", shiftBy_, -36000, 36000, 3, L"s", [this](double v) { shiftBy_ = v; RebuildPanel(); }, 0.1}});
            p.Buttons({{0, L"Shift all timings…", [this] { OpenCues(true); }, false, true,
                        L"Negative = earlier, positive = later (one undo step)"}});
            bool vtt = Ext() == L"vtt";
            p.Section(L"Convert all captions");
            p.Label(vtt ? L"An SRT copy cannot retain WebVTT styling and cue settings." :
                          L"A WebVTT copy converts timestamps for web playback.");
            p.Buttons({{ui::Icon::SaveAs, vtt ? L"Save as SRT…" : L"Save as WebVTT…", [this, vtt] { convertTo_ = vtt ? L"srt" : L"vtt"; SaveAs(); },
                        false, true, vtt ? L"A SubRip (.srt) copy" : L"A WebVTT (.vtt) copy for the web"}});
        }
        if (offer_ && !offer_->record.Valid() && !offer_->busy)
            p.Label(lease_ ? L"Recovery on for this session" : L"Recovery off · Configure in File");
        if (area_.readOnly) p.Label(L"Read-only: files over 50 MB can be viewed and searched, not edited.");
    }

    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) override {
        if (!loaded_) return;
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_) { RenderMarkdown(dc, rc); return; }
#endif
        ViewArea().Render(dc, rc);
        // The list only knows its actual line height after the first layout.
        if (cueView_ && cueView_->positionAfterLayout) {
            cueView_->positionAfterLayout = false;
            if (cueView_->row) GoCue(cueView_->row);
        }
        QueueSyntax();
    }
    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) override {
#ifdef GLIMPSE_WITH_DOCS
        if (loaded_ && mdMode_) return MarkdownMouse(msg, pt, wp);
#endif
        return loaded_ && ViewArea().Mouse(msg, pt, wp);
    }
    HCURSOR CanvasCursor(D2D1_POINT_2F pt) override {
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_ && pt.x >= mdDivider_) return LoadCursorW(nullptr, IDC_ARROW);
#endif
        return loaded_ ? ViewArea().Cursor(pt) : nullptr;
    }
    bool OnKey(UINT vk, bool ctrl, bool shift) override {
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_ == 1) return PreviewKey(vk, ctrl, shift);
#endif
        return loaded_ && ViewArea().Key(vk, ctrl, shift);
    }
    bool OnChar(wchar_t ch) override { return loaded_ && (mdMode_ == 1 || ViewArea().Char(ch)); }
    void OnDeviceLost() override {
        DropInks(); DropMarkdown(); area_.DropDevice();
        if (draftView_) draftView_->DropDevice();
        if (jsonPreview_) jsonPreview_->DropDevice();
        if (cueView_) cueView_->list.DropDevice();
    }
    void OnThemeChanged() override {
        OnDeviceLost();
        area_.SettingsChanged();
        if (draftView_) draftView_->SettingsChanged();
        if (jsonPreview_) jsonPreview_->SettingsChanged();
        if (cueView_) cueView_->list.SettingsChanged();
    }

    std::wstring StatusText() override {
        if (!loaded_) return {};
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_) return MarkdownStatus();
#endif
        if (cueView_) return Format(L"Cue %zu of %zu  ·  %zu with issues  ·  Start → End   Duration   Caption",
                                    cueView_->row + 1, cueView_->index.cues.size(), cueView_->index.problems);
        if (draftView_) return L"Read-only draft · Recover as copy keeps your current file";
        if (jsonPreview_) return L"Read-only JSON preview · Apply to edit";
        TPos c = area_.Caret();
        return Format(L"Ln %d, Col %d  ·  %s line%s  ·  %s  ·  %s", c.line + 1, c.col + 1, Count(area_.LineCount()).c_str(), area_.LineCount() == 1 ? L"" : L"s",
                      EncName(enc_), keepEndings_ ? layout_->Name() : crlf_ ? L"CRLF" : L"LF");
    }

    std::wstring ContentText() override {
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_) return StatusText();
#endif
        if (!loaded_ || cueView_ || draftView_ || jsonPreview_) return StatusText();
        const std::wstring line = area_.LineText(area_.Caret().line);
        return line.empty() ? L"blank" : line;
    }

    // Subtitles: the other subtitle format is the second type (Save as converts on the way out).
    bool Subtitles() const { std::wstring e = ToLower(ExtOf(Path())); return e == L"srt" || e == L"vtt"; }
    std::vector<SaveFormat> SaveFormats() override {
        std::wstring e = Ext().empty() ? L"txt" : Ext();
        std::vector<SaveFormat> v{{L"Same type (." + e + L")", e}};
        if (Subtitles()) v.push_back(e == L"vtt" ? SaveFormat{L"SubRip subtitles (.srt)", L"srt"} : SaveFormat{L"WebVTT subtitles (.vtt)", L"vtt"});
        if (e != L"txt") v.push_back({L"Plain text", L"txt"});
        return v;
    }
    int FormatForExt(const std::wstring& ext) override {
        if (area_.readOnly || failed_) return -1;
        if (Subtitles() && ext != Ext() && (ext == L"srt" || ext == L"vtt")) return 1;
        return 0;
    }
    std::wstring SuggestedSaveName() override {
        if (convertTo_.empty()) return {};
        std::wstring n = FileName();
        size_t d = n.find_last_of(L'.');
        return (d == std::wstring::npos ? n : n.substr(0, d)) + L"." + convertTo_;
    }

    SaveWork PrepareSave(const SaveRequest& r, std::wstring& err) override {
        convertTo_.clear();
        if (!loaded_ || failed_) { err = L"nothing to save"; return {}; }
        if (area_.readOnly) { err = L"the file is open read-only (over 50 MB)"; return {}; }
        converted_.reset();
        retainSource_ = false;
        if (Subtitles() && r.format == 1) return ConvertCopy(r, err);
        if (keepEndings_ && BreaksMoved(*layout_, area_.Lines())) {
            if (!AskOneEnding(crlf_)) { err = L"Not saved. This file needs one line ending."; return {}; }
            keepEndings_ = false;
            RebuildPanel();
        }
        auto text = std::make_shared<std::wstring>(area_.GetText());
        Enc enc = enc_;
        bool crlf = crlf_;
        area_.CloseGroup();
        return [text, enc, crlf, layout = layout_, keep = keepEndings_](const std::wstring& tmp, Job& job, std::wstring& e) {
            std::string bytes;
            if (!EncodeOriginal(*text, enc, crlf, *layout, keep, bytes, e)) return false;
            job.Progress(0.5f);
            return WriteFileBytes(tmp, bytes, e);
        };
    }
    void OnSaved(const SaveRequest&) override {
        RecoverySaved();
        area_.CloseGroup();
#ifdef GLIMPSE_WITH_DOCS
        if (mdMode_ && !CanFormat()) { StopMarkdown(); RebuildPanel(); }
#endif
        if (cueView_ && (converted_ || !Subtitles())) { StopCue(true); cueView_.reset(); RebuildPanel(); }
        if (converted_) {   // now editing the .vtt / .srt copy: show what was written (undo can't go back across formats)
            enc_ = Enc::Utf8;
            originalCrlf_ = crlf_ = Ext() == L"srt";
            layout_ = std::make_shared<TextLayout>();
            layout_->first = crlf_ ? 'W' : 'U';
            originalBreaks_ = layout_->Name();
            keepEndings_ = true;
            ++revision_;
            area_.SetText(*converted_);
            converted_.reset();
            History().Clear();
            RebuildPanel();
            Invalidate();
        }
    }
    void OnHistoryChanged() override {
        if (lease_) ScheduleRecovery(1200);
        if (conversion_) { conversion_.reset(); RebuildPanel(); }
    }
    const wchar_t* SaveBlockedReason() const override {
        if (draftView_) return L"Return to the current file before saving.";
        if (cueView_ && cueView_->shift) return L"Apply or cancel the timing preview before saving.";
        if (cueView_ && cueView_->pending) return L"Apply or discard your cue changes before saving.";
        if (conversion_) return L"Apply or cancel the conversion before saving.";
        return jsonPreview_ ? L"Apply or cancel the JSON preview before saving." : nullptr;
    }
    void OnClose() override { StopCue(true); StopSyntax(); StopMarkdown(); cueView_.reset(); conversion_.reset(); ClearJson(); review_.reset(); area_.SetText(L""); History().Clear(); }

    std::wstring TestCommand(const std::wstring& cmd) override {
#ifdef GLIMPSE_WITH_DOCS
        if (cmd == L"markdown") return MarkdownState();
#endif
        if (cmd == L"syntax_input" && loaded_ && !area_.readOnly) {
            // Exercise the actual input handlers. Report dispatch time separately
            // from worker tokenization, repaint, timers and scripted waits.
            double start = NowMs();
            for (int i = 0; i < 40; ++i)
                CanvasMouse(WM_MOUSEWHEEL, {120, 120}, MAKEWPARAM(0, WORD(i < 20 ? -120 : 120)));
            double mid = NowMs();
            area_.CloseGroup();
            for (int i = 0; i < 20; ++i) OnChar(L'z');
            area_.CloseGroup();
            return Format(L"dispatch wheel=%.3fms type=%.3fms", (mid - start) / 40, (NowMs() - mid) / 20);
        }
        if (cmd.rfind(L"syntax:", 0) == 0) return SyntaxInfo(_wtoi(cmd.c_str() + 7));
        if (cmd == L"recovery") return RecoveryInfo();
        if (cmd == L"conversion") return ConversionInfo();
        if (cmd == L"shift_state") return ShiftState();
        if (cmd == L"subtitle_review") return subtitleReview_;
        if (cmd == L"cue_audio") return CueAudioState();
        if (cmd.starts_with(L"cue_media:") && TestMode()) { ChooseCueMedia(cmd.substr(10)); return L"checking media"; }
        if (cmd == L"cue_state") return CueState();
        if (cmd == L"json_state") return JsonState();
        if (cmd == L"review_state")
            return review_ ? Format(L"review %zu of %zu on %d lines at %zu", review_->selected, review_->hits.size(),
                                    review_->lines, review_->current + 1) : L"review closed";
        if (cmd.rfind(L"find:", 0) == 0) { area_.SetFind(cmd.substr(5), L"", false, false); area_.FindNext(1); return L"ok " + Info(); }
        if (cmd.rfind(L"review_all:", 0) == 0 || cmd.rfind(L"replaceall:", 0) == 0) {
            std::wstring a = cmd.substr(cmd.find(L':') + 1);
            size_t eq = a.find(L'=');
            area_.SetFind(a.substr(0, eq), eq == std::wstring::npos ? L"" : a.substr(eq + 1), false, false);
            if (cmd.rfind(L"review_all:", 0) == 0) { area_.ReviewReplaceAll(); return L"reviewed"; }
            return Format(L"replaced %d", area_.ReplaceAll());
        }
        if (cmd.rfind(L"goto:", 0) == 0) { area_.GoToLine(_wtoi(cmd.c_str() + 5)); return L"ok " + Info(); }
        if (cmd == L"trim") return Format(L"trimmed %d", area_.TrimTrailingWhitespace());
        if (cmd.rfind(L"encoding:", 0) == 0) { SetEncoding((Enc)_wtoi(cmd.c_str() + 9), crlf_); return L"ok"; }
        if (cmd == L"lf") { SetEncoding(enc_, false, false); return L"ok"; }
        if (cmd == L"info") return Info();
        if (cmd.rfind(L"sub_shift=", 0) == 0) return Format(L"shifted %d", ShiftTimings(_wtof(cmd.c_str() + 10)));
        if (cmd.rfind(L"expect:text~", 0) == 0) {
            std::wstring want = cmd.substr(12);
            return area_.GetText().find(want) != std::wstring::npos ? L"PASS contains " + want : L"FAIL missing " + want;
        }
        if (cmd.rfind(L"expect:lines=", 0) == 0) {
            size_t n = (size_t)_wtoi(cmd.c_str() + 13);
            return Format(L"%s lines %zu", area_.LineCount() == n ? L"PASS" : L"FAIL", area_.LineCount());
        }
        return L"unknown command " + cmd;
    }

private:
#include "edit_text_markdown_ui.h"
#include "edit_text_shift_ui.h"
#include "edit_text_cues_ui.h"
#include "edit_text_audio_ui.h"
#include "edit_text_recovery_ui.h"
#include "edit_text_review_ui.h"
#include "edit_text_json_ui.h"
#include "edit_text_encoding_ui.h"
#include "edit_text_syntax_ui.h"

    std::wstring Info() {
        TPos c = area_.Caret();
        return Format(L"lines %zu chars %zu caret %d:%d sel \"%s\" enc %s %s", area_.LineCount(), area_.CharCount(), c.line + 1, c.col + 1,
                      area_.Selected().substr(0, 60).c_str(), EncName(enc_), crlf_ ? L"CRLF" : L"LF");
    }
    static std::wstring Count(size_t n) {
        std::wstring s = std::to_wstring(n), o;
        for (size_t i = 0; i < s.size(); ++i) { if (i && (s.size() - i) % 3 == 0) o += L','; o += s[i]; }
        return o;
    }
    // Legacy test step exercises the same parser, bounds and history as Shift all.
    int ShiftTimings(double s) {
        if (!Subtitles() || !std::isfinite(s) || std::abs(s) > cues::lastMs / 1000.) return 0;
        cues::Index index;
        auto ms = int64_t(std::llround(s * 1000));
        if (!ms || !cues::Scan(area_.Lines(), Ext() == L"vtt", index) || index.cues.empty() || index.invalid) return 0;
        size_t last = index.cues.size() - 1;
        if (cues::CheckRange(index, 0, last).Outside(ms)) return 0;
        return CommitShift(index, 0, last, ms);
    }
    void SetFont(float v) {
        v = std::clamp(std::round(v), 7.f, 48.f);
        if (v == area_.fontSize) return;
        area_.fontSize = v;
        g_prefs.font = v;
        if (cueView_) { cueView_->list.fontSize = v; cueView_->list.SettingsChanged(); }
        if (jsonPreview_) { jsonPreview_->fontSize = v; jsonPreview_->SettingsChanged(); }
        area_.SettingsChanged();
        RebuildPanel();
    }
    void SetEncoding(Enc enc, bool crlf) { SetEncoding(enc, crlf, keepEndings_); }
    void SetEncoding(Enc enc, bool crlf, bool keep) {
        if (enc == enc_ && crlf == crlf_ && keep == keepEndings_) return;
        if (area_.readOnly) { Note(L"This file is open read-only"); RebuildPanel(); return; }
        Enc oe = enc_;
        bool oc = crlf_, oldKeep = keepEndings_;
        keepEndings_ = keep;
        enc_ = enc;
        crlf_ = crlf;
        area_.CloseGroup();
        PushUndo(enc != oe ? L"Encoding" : L"Line endings",
                 [this, oe, oc, oldKeep] { keepEndings_ = oldKeep; enc_ = oe; crlf_ = oc; },
                 [this, enc, crlf, keep] { keepEndings_ = keep; enc_ = enc; crlf_ = crlf; });
        RebuildPanel();
        Invalidate();
    }

    std::shared_ptr<TextLayout> layout_;
    bool keepEndings_ = true, originalCrlf_ = true;
    bool markdown_;
    TextArea area_;
    Enc enc_ = Enc::Utf8;
    bool crlf_ = true, loaded_ = false, failed_ = false;
    double shiftBy_ = 0;
    std::shared_ptr<std::wstring> converted_;
    std::wstring convertTo_;   // "vtt" / "srt": the next Save as suggests that type
};

// ---------------------------------------------------------------------------------------------- matching
const std::unordered_set<std::wstring>& TextExts() {
    // Same list as the text previewer (docs module) minus CSV / markdown (their own registrations), plus SVG source.
    static const std::unordered_set<std::wstring> s = {
        L"txt", L"text", L"log", L"json", L"jsonc", L"json5", L"xml", L"xaml", L"yaml", L"yml", L"toml", L"ini", L"cfg", L"conf",
        L"env", L"properties", L"c", L"h", L"cpp", L"cc", L"cxx", L"hpp", L"hh", L"hxx", L"inl", L"cs", L"java", L"kt", L"kts",
        L"swift", L"go", L"rs", L"py", L"pyw", L"pyi", L"rb", L"php", L"js", L"mjs", L"cjs", L"ts", L"tsx", L"jsx", L"css",
        L"scss", L"sass", L"less", L"html", L"htm", L"xhtml", L"vue", L"svelte", L"sh", L"bash", L"zsh", L"fish", L"ps1",
        L"psm1", L"psd1", L"bat", L"cmd", L"sql", L"lua", L"pl", L"pm", L"r", L"m", L"mm", L"dart", L"scala", L"groovy",
        L"gradle", L"cmake", L"mk", L"makefile", L"dockerfile", L"gitignore", L"gitattributes", L"editorconfig", L"srt", L"vtt",
        L"ass", L"ssa", L"nfo", L"diz", L"reg", L"inf", L"manifest", L"lock", L"license", L"readme", L"tex", L"bib", L"rst",
        L"adoc", L"proto", L"graphql", L"gql", L"hlsl", L"glsl", L"vert", L"frag", L"fx", L"shader", L"cg", L"csproj",
        L"vcxproj", L"sln", L"props", L"targets", L"nuspec", L"plist", L"jsonl", L"ndjson", L"diff", L"patch", L"asm", L"s",
        L"vb", L"vbs", L"fs", L"fsx", L"ml", L"clj", L"ex", L"exs", L"erl", L"hs", L"elm", L"nim", L"zig", L"v", L"sv",
        L"vhd", L"tcl", L"awk", L"sed", L"hlsli", L"fxh", L"comp", L"geom", L"wgsl", L"c++", L"h++", L"ipp", L"cu", L"cuh",
        L"ino", L"csx", L"mts", L"cts", L"pyx", L"rake", L"gemspec", L"ksh", L"bashrc", L"zshrc", L"profile", L"bash_profile",
        L"psm", L"ps1xml", L"config", L"resx", L"xsd", L"xsl", L"xslt", L"vbproj", L"fsproj", L"filters", L"natvis", L"cnf",
        L"gitconfig", L"gitmodules", L"npmrc", L"vhdl", L"svh", L"sty", L"cls", L"ltx", L"asciidoc", L"fsi", L"mli", L"lhs",
        L"cljs", L"cljc", L"edn", L"el", L"lisp", L"scm", L"rkt", L"hrl", L"nims", L"zon", L"psql", L"pgsql", L"mak",
        L"dockerignore", L"npmignore", L"prettierrc", L"eslintrc", L"babelrc", L"webmanifest", L"geojson", L"out", L"err",
        L"rej", L"astro", L"cshtml", L"razor", L"hbs", L"twig", L"code-workspace", L"clang-format", L"clang-tidy", L"service",
        L"desktop", L"user", L"ruleset", L"storyboard", L"xib", L"wxs", L"fcpxml", L"jsp", L"aspx", L"bas", L"vba", L"frm",
        L"gvy", L"sbt", L"sc", L"rmd", L"luau", L"erb", L"svg",
    };
    return s;
}

bool TextName(const std::wstring& lowerName) {
    static const std::unordered_set<std::wstring> names = {
        L"makefile", L"gnumakefile", L"dockerfile", L"containerfile", L"license", L"licence", L"readme", L"copying",
        L"authors", L"contributors", L"changelog", L"changes", L"news", L"notice", L"todo", L"install", L"vagrantfile",
        L"gemfile", L"rakefile", L"podfile", L"procfile", L"jenkinsfile", L"cmakelists.txt", L".gitignore",
        L".gitattributes", L".editorconfig", L".bashrc", L".zshrc", L".profile", L".env", L"codeowners", L"build",
        L"workspace", L".npmrc", L".clang-format",
    };
    return names.count(lowerName) || lowerName.rfind(L".env.", 0) == 0 || lowerName.rfind(L"dockerfile.", 0) == 0;
}

std::wstring JoinSorted(const std::unordered_set<std::wstring>& s) {
    std::vector<std::wstring> v(s.begin(), s.end());
    std::sort(v.begin(), v.end());
    std::wstring o;
    for (auto& e : v) { if (!o.empty()) o += L' '; o += e; }
    return o;
}

bool MatchText(const FileInfo& f) {
    if (f.content == FileInfo::Content::Transport) return false;
    if (f.isDir) return false;
    if (!f.ext.empty() && TextExts().count(f.ext)) return true;
    return TextName(ToLower(f.name));
}
bool MatchMarkdown(const FileInfo& f) {
    return !f.isDir && (f.ext == L"md" || f.ext == L"markdown" || f.ext == L"mdown" || f.ext == L"mkd" || f.ext == L"mdx");
}

} // namespace

// Called from RegisterDocEditors (edit_doc_register in edit_csv.cpp keeps the order: csv, markdown, text, pdf).
void RegisterTextEditors() {
    static const std::wstring exts = JoinSorted(TextExts());
    static const wchar_t* features =
        L"Plain-text editing with undo / redo, find & replace (match case, whole word, review individual replacements), go to line, word wrap, "
        L"font size, line numbers, tab size, trim trailing whitespace; keeps the encoding (UTF-8 with / without BOM, UTF-16 "
        L"LE / BE, ANSI) and line endings (CRLF / LF) or converts them. Subtitles (.srt / .vtt): shift every timing, save as the other format. Files over 50 MB open read-only.";
    RegisterEditor({L"edit.markdown", L"Markdown & CSV", L"md markdown mdown mkd mdx",
#ifdef GLIMPSE_WITH_DOCS
                    L"Write, preview or split Markdown with heading navigation. Links stay inactive. Edit MDX as source.",
#else
                    features,
#endif
                    MatchMarkdown,
                    [](const EditorContext& c) { return Launch(std::make_unique<TextEditor>(true), c); }});
    RegisterEditor({L"edit.text", L"Text & code", exts.c_str(), features, MatchText,
                    [](const EditorContext& c) { return Launch(std::make_unique<TextEditor>(false), c); }});
}

} // namespace glimpse::edit
