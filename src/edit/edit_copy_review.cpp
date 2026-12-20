// On-demand file-copy review shared by Explorer, the preview menu and Quick Edit.
#include "edit/edit_copy_review.h"
#include "edit/edit_quick.h"
#include "edit/edit_image.h"
#include "edit/edit_outputs.h"
#include <set>
#include <cmath>
#include "edit/edit_save.h"
#include "core/quick_actions.h"
#include "core/thumbs.h"
#include <shobjidl.h>
#include <algorithm>

namespace glimpse::edit {
namespace {
constexpr size_t kMaxPictures = 128;

std::wstring ShareExtension(const std::wstring& path, int format) {
    if (format == 1) return L"jpg";
    if (format == 2) return L"png";
    if (format == 3) return L"webp";
    // A JPEG source is opaque. PNG preserves possible alpha on every other input,
    // including formats that need the editor's ffmpeg fallback.
    auto ext = ExtOf(path);
    return qa::InList(L"jpg jpeg jpe jfif", ext.c_str(), ext.size()) ? L"jpg" : L"png";
}

std::wstring CopyName(const std::wstring& path, bool pack, int format) {
    std::wstring name = NameOf(path);
    const auto dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos) name.resize(dot);
    return name + (pack ? L" (pack).pdf" : L" (share)." + ShareExtension(path, format));
}

bool PublishCopy(const std::wstring& staged, const std::wstring& input, const wchar_t* suffix,
                 const std::wstring& ext, Job& job, std::wstring& result) {
    for (int attempt = 0; attempt < 8; ++attempt) {
        auto path = QuickOutputPath(input, suffix, ext);
        if (job.Cancelled()) { result = L"Cancelled"; return false; }
        if (MoveFileExW(staged.c_str(), path.c_str(), MOVEFILE_WRITE_THROUGH)) {
            auto revision = ReadEditFileRevision(path);
            result = path;
            if (revision.Valid()) result += L" · " + FormatSize(revision.size);
            return true;
        }
        DWORD e = GetLastError();
        if (e != ERROR_ALREADY_EXISTS && e != ERROR_FILE_EXISTS) { result = SysErrorText(e); return false; }
    }
    result = L"Another writer is using the output names. Try again.";
    return false;
}

class CopyReview final : public EditorWindow {
public:
    CopyReview(bool pack, const EditFileRevision* expected) : pack_(pack) {
        if (expected) expected_ = *expected;
    }

private:
    bool pack_;
    EditFileRevision expected_;
    int selected_ = 0, format_ = 0, size_ = 1;
    bool writing_ = false, fetching_ = false;
    std::vector<PackMember> files_;
    std::vector<std::wstring> results_;
    std::wstring summary_, thumbPath_, sourceSize_;
    ComPtr<IWICBitmap> thumb_;
    ComPtr<ID2D1Bitmap> bitmap_;

    D2D1_RECT_F sourceRows_{};
    int firstRow_ = 0;
    size_t InputLimit() const { return pack_ ? 64 : kMaxPictures; }
#include "edit/edit_image_batch.h"
    const wchar_t* CopyCommand() const override {
        return pack_ ? L"Create PDF" : retry_ ? L"Retry unfinished" : results_.empty() ? L"Create copies" : L"New batch";
    }
    std::wstring PanelTitle() override { return pack_ ? L"Ordered PDF pack" : L"Share-ready copies"; }
    bool SaveInPlace() const override { return true; }  // one command-bar action; RunCopyCommand publishes copies
    bool CanRename() const override { return false; }
    int FormatForExt(const std::wstring&) override { return -1; }
    std::vector<SaveFormat> SaveFormats() override { return {}; }
    SaveWork PrepareSave(const SaveRequest&, std::wstring&) override { return {}; }

    bool OnOpen(std::wstring& err) override {
        std::vector<std::wstring> paths{Path()};
        paths.insert(paths.end(), Context().more.begin(), Context().more.end());
        if (!Add(paths, err)) return false;
        AcceptFileDrops();
        ContentReady();
        RefreshThumb();
        return true;
    }
    bool Add(const std::vector<std::wstring>& paths, std::wstring& err) {
        if (paths.size() > InputLimit() - files_.size()) { err = Format(L"Choose up to %zu files.", InputLimit()); return false; }
        for (const auto& path : paths) {
            auto kind = qa::KindOfName(path.c_str());
            if (kind != qa::kImage && !(pack_ && kind == qa::kPdf)) {
                err = NameOf(path) + L" cannot be added to this selection."; return false;
            }
        }
        for (const auto& path : paths) files_.push_back({path});
        ClearResults();
        return true;
    }
    void ClearResults() {
        ++planId_; rows_.clear(); retry_ = false; results_.clear(); summary_.clear();
        PlanBatch(); RebuildPanel(); Invalidate();
    }
    void OnDropFiles(const std::vector<std::wstring>& paths, D2D1_POINT_2F) override {
        if (writing_) return;
        std::wstring err;
        if (!Add(paths, err)) Note(err, true);
        RefreshThumb();
    }
    void Pick() {
        if (TestMode() || writing_) return;
        ComPtr<IFileOpenDialog> d;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&d)))) return;
        DWORD flags = 0;
        d->GetOptions(&flags);
        d->SetOptions(flags | FOS_ALLOWMULTISELECT | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST);
        if (d->Show(Hwnd()) != S_OK) return;
        ComPtr<IShellItemArray> items;
        DWORD n = 0;
        if (FAILED(d->GetResults(&items)) || FAILED(items->GetCount(&n))) return;
        if (n > InputLimit() - files_.size()) { Note(Format(L"Choose up to %zu files.", InputLimit()), true); return; }
        std::vector<std::wstring> paths;
        for (DWORD i = 0; i < n; ++i) {
            ComPtr<IShellItem> item;
            PWSTR p = nullptr;
            if (FAILED(items->GetItemAt(i, &item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &p))) {
                Note(L"Cannot read the selected file names.", true); return;
            }
            paths.emplace_back(p); CoTaskMemFree(p);
        }
        OnDropFiles(paths, {});
    }
    void RefreshThumb() {
        const auto path = files_[selected_].path;
        if (thumbPath_ == path) return;
        thumb_.Reset(); bitmap_.Reset(); sourceSize_.clear(); Invalidate();
        if (fetching_ || writing_) return;
        thumbPath_ = path; fetching_ = true;
        auto image = std::make_shared<ComPtr<IWICBitmap>>();
        auto size = std::make_shared<std::wstring>();
        auto wic = WIC();
        RunJob(L"Reading preview", [path, image, wic, size, original = Path(), expected = expected_](Job& job, std::wstring&) {
            auto file = ReadEditFileRevision(path);
            if (expected.Valid() && path == original && !expected.Matches(file)) {
                *size = L"File changed. Reopen it before sharing.";
                return false;
            }
            if (file.Valid()) *size = FormatSize(file.size);
            thumbs::Pixels px;
            auto ext = ExtOf(path);
            if (thumbs::MakeThumb(wic, path, ext, 224, true, [&] { return job.Cancelled(); }, px))
                *image = thumbs::ToBitmap(wic, px);
            else if (!job.Cancelled())
                GetShellImage(path, 224, SIIGBF_THUMBNAILONLY, image->GetAddressOf());
            return true;
        }, [this, path, image, size](bool, bool, const std::wstring&) {
            fetching_ = false;
            if (files_[selected_].path == path) { thumb_ = *image; sourceSize_ = *size; RebuildPanel(); }
            else RefreshThumb();
            Invalidate();
        }, JobFlags::Quiet);
    }
    void Move(int delta) {
        int next = selected_ + delta;
        if (next < 0 || next >= int(files_.size())) return;
        std::swap(files_[selected_], files_[next]); selected_ = next;
        ClearResults();
    }
    void BuildPanel(Panel& p) override {
        if (files_.empty()) return;
        std::vector<std::wstring> names;
        for (const auto& f : files_) names.push_back(std::to_wstring(names.size() + 1) + L". " + NameOf(f.path));
        p.Dropdown(pack_ ? L"Input order" : L"Inputs", std::move(names), selected_, [this](int i) {
            selected_ = i; RebuildPanel(); RefreshThumb(); Invalidate();
        });
        p.Buttons({{ui::Icon::Add, L"Add files…", [this] { Pick(); }},
                   {ui::Icon::Delete, L"Remove", [this] {
                       files_.erase(files_.begin() + selected_); selected_ = std::min(selected_, int(files_.size()) - 1);
                       ClearResults(); RefreshThumb();
                   }, false, files_.size() > 1}});
        if (pack_) {
            p.Buttons({{ui::Icon::Up, L"Move up", [this] { Move(-1); }, false, selected_ > 0},
                       {ui::Icon::Down, L"Move down", [this] { Move(1); }, false, selected_ + 1 < int(files_.size())}});
            auto& f = files_[selected_];
            if (ExtOf(f.path) == L"pdf")
                p.TextBox(L"Pages", f.range, [this](const std::wstring& v) { files_[selected_].range = v; ClearResults(); }, L"All pages, or 1-3, 5");
            p.Dropdown(L"Rotate selected input", {L"Original", L"90° clockwise", L"180°", L"90° counterclockwise"}, f.rotation,
                [this](int i) { files_[selected_].rotation = i; ClearResults(); });
            p.Label(L"Images fit on A4 pages. The pack uses saved files. Bookmarks, forms and digital signatures are not preserved.");
            p.Label(L"Output beside the first input: " + CopyName(files_.front().path, true, 0));
        } else {
            BatchPanel(p);
        }
        p.Label(files_[selected_].path + (sourceSize_.empty() ? std::wstring{} : L" · " + sourceSize_));
        if (pack_ && !summary_.empty()) p.Label(summary_, false);
    }
    void RenderCanvas(ID2D1DeviceContext* dc, const D2D1_RECT_F& r) override {
        if (files_.empty()) return;
        ui::Painter p(dc, GetTheme(), DWrite());
        float y = r.top + 16;
        if (thumb_ && !bitmap_) dc->CreateBitmapFromWicBitmap(thumb_.Get(), nullptr, &bitmap_);
        if (bitmap_) {
            p.Text(pack_ ? L"Source thumbnail" : Format(L"Preview · %d of %zu", selected_ + 1, files_.size()), {16, y, r.right - 12, y + 22}, ui::Tok::Caption, GetTheme().textDim);
            y += 24;
            auto s = bitmap_->GetSize();
            float scale = std::min({1.f, (r.right - r.left - 32) / std::max(1.f, s.width), (r.bottom - r.top) * .35f / std::max(1.f, s.height)});
            if (scale > 0) {
                auto dest = D2D1::RectF(16, y, 16 + s.width * scale, y + s.height * scale);
                if (!pack_ && format_ == 1) {
                    ComPtr<ID2D1SolidColorBrush> paper;
                    if (SUCCEEDED(dc->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &paper)))
                        dc->FillRectangle(dest, paper.Get());
                }
                dc->DrawBitmap(bitmap_.Get(), dest);
                y += s.height * scale + 12;
            }
        }
        int visible = std::max(1, int((r.bottom - y) / 29));
        int start = std::max(0, selected_ - visible + 1);
        firstRow_ = start;
        sourceRows_ = {16, y, r.right - 12, std::min(r.bottom, y + 29.f * std::min(visible, int(files_.size()) - start))};
        for (int i = start; i < int(files_.size()) && i < start + visible; ++i) {
            const auto& f = files_[i];
            auto line = std::to_wstring(i + 1) + L". " + NameOf(f.path);
            if (pack_) line += (f.range.empty() ? L" · All pages" : L" · " + f.range) + Format(L" · %d°", f.rotation * 90);
            else if (rows_.size() == files_.size()) {
                auto& row = rows_[i];
                if (row.destination.empty()) line += L" · " + row.reason;
                else line += L" → " + NameOf(row.destination) + L"   " + Dimensions(row);
                if (results_.size() == files_.size()) line += L"   " + results_[i];
            }
            p.Text(line, {16, y, r.right - 12, y + 27}, ui::Tok::Body, i == selected_ ? GetTheme().accent : GetTheme().text);
            y += 29;
        }
    }
    bool CanvasMouse(UINT msg, D2D1_POINT_2F pt, WPARAM w) override {
        if (msg == WM_MOUSEWHEEL && !writing_ && !files_.empty()) {
            const int row = std::clamp(selected_ + (GET_WHEEL_DELTA_WPARAM(w) > 0 ? -1 : 1), 0, int(files_.size()) - 1);
            if (row != selected_) { selected_ = row; RebuildPanel(); RefreshThumb(); Invalidate(); }
            return true;
        }
        if (msg != WM_LBUTTONDOWN || writing_ || !ui::InRect(sourceRows_, pt)) return false;
        int row = firstRow_ + int((pt.y - sourceRows_.top) / 29);
        if (row < 0 || row >= int(files_.size())) return false;
        ArmFileRows({files_[row].path});
        if (row != selected_) { selected_ = row; RebuildPanel(); RefreshThumb(); Invalidate(); }
        return true;
    }
    std::wstring TestCommand(const std::wstring& command) override {
        if (command.starts_with(L"add=")) {
            std::wstring error;
            if (!Add({command.substr(4)}, error)) return error;
            return L"Added input";
        }
        if (command == L"batch_plan") return Format(L"planned %zu", rows_.size());
        if (command == L"result") return summary_ + (results_.empty() ? L"" : L" " + results_[selected_]);
        return EditorWindow::TestCommand(command);
    }
    void OnDeviceLost() override { bitmap_.Reset(); }

    void RunCopyCommand() override {
        if (writing_ || files_.empty()) return;
        if (!pack_) { RunBatch(); return; }
        writing_ = true;
        RunJob(CopyCommand(), [files = files_, original = Path(), expected = expected_](Job& job, std::wstring& err) {
            const bool check = expected.Valid() && std::any_of(files.begin(), files.end(),
                [&](const auto& f) { return f.path == original; });
            auto changed = [&] { return check && !expected.Matches(ReadEditFileRevision(original)); };
            if (changed()) { err = L"The saved file changed. Reopen it before sharing."; return false; }
            auto& input = files.front().path;
            EditSaveStage stage;
            if (DWORD e = stage.Create(QuickOutputPath(input, L"pack", L"pdf"))) { err = SysErrorText(e); return false; }
            if (!WritePdfPack(files, stage.File(), job, err)) return false;
            if (changed()) { err = L"The saved file changed. Reopen it before sharing."; return false; }
            if (!job.BeginCommit()) return false;
            return PublishCopy(stage.File(), input, L"pack", L"pdf", job, err);
        }, [this](bool, bool cancelled, const std::wstring& msg) {
            writing_ = false;
            summary_ = cancelled ? L"Cancelled." : msg;
            RebuildPanel(); Invalidate();
        });
    }
};
} // namespace

bool OpenCopyReview(const EditorContext& ctx, bool pdfPack, const EditFileRevision* expected) {
    return Launch(std::make_unique<CopyReview>(pdfPack, expected), ctx);
}
} // namespace glimpse::edit
