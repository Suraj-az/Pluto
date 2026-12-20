// Inside RenameEditor. Opening a folder with an interrupted rename only
// inspects it. Refresh and restore each read a fresh snapshot from disk.
    std::shared_ptr<RenameRecovery> recovery_;
    size_t reviewRow_ = 0, resultRow_ = 0;
    float reviewScroll_ = 0, reviewHeight_ = 0;
    static constexpr float kReviewTop = 62.f;

    static bool Recover(const std::wstring& base, const RenameRecovery& previous, Job& job, std::wstring& error) {
        RenameRecovery current;
        RenameRecovery::Locks locks;
        if (!current.Inspect(base, locks, job, error, true)) return false;
        if (!previous.Same(current)) {
            error = L"The folder or report changed. Check the list again.";
            return false;
        }
        // Use only the original report's unique staging names. If interrupted
        // again the plan is still valid and a fresh identity scan can resume.
        size_t count = current.rows.size();
        for (int phase = 2; phase >= 1; --phase) {
            for (size_t i = 0; i < count; ++i) {
                if (job.Cancelled()) return false;
                auto& r = current.rows[i];
                if (r.position != phase) continue;
                const auto& destination = r.Name(phase - 1);
                if (!RenameHandle(locks.files[i], base + destination)) {
                    DWORD e = GetLastError();
                    error = L"Stopped at " + destination + L". " + SysErrorText(e) + L" The report was kept.";
                    return false;
                }
                --r.position;
                if (i % 32 == 0) job.Progress((float(2 - phase) + float(i) / count) / 2,
                    phase == 2 ? L"Preparing original names" : L"Restoring original names");
            }
        }
        FILE_DISPOSITION_INFO disposition{TRUE};
        if (!SetFileInformationByHandle(locks.journal, FileDispositionInfo, &disposition, sizeof disposition)) {
            error = L"Original names restored. Could not remove the report.";
            return false;
        }
        return true;
    }
    void RestoreReviewed() {
        auto scan = recovery_;
        if (!scan || scan->blocked || JobRunning()) return;
        auto count = scan->staged + scan->finalized;
        std::wstring message = count ? Format(L"Return %zu items to their original names in %s?", count, FileName().c_str())
                                     : L"All original names are in place. Remove the completed rename report?";
        if (scan->legacy) message += L"\nThis older report lacks original sizes and modification times. Verify the files first.";
        message += L"\nPluto will recheck each file and remove the report after success. Existing files cannot be replaced.";
        if (Ask(count ? L"Restore original names?" : L"Finish recovery?", message,
                {count ? L"&Restore names" : L"&Remove report"}, L"", nullptr, -1) != 0) return;
        auto base = Path();
        if (base.back() != L'\\') base += L'\\';
        RunJob(L"Restoring names", [scan, base](Job& job, std::wstring& err) {
            return Recover(base, *scan, job, err);
        }, [this](bool ok, bool cancelled, const std::wstring& e) {
            if (ok) { last_.clear(); Note(L"Original names verified. Recovery complete."); }
            else Note(cancelled ? L"Recovery stopped. Checking the remaining items." : e, true);
            Load(false);
        });
    }

    void ClampReview() {
        reviewScroll_ = std::clamp(reviewScroll_, 0.f,
            std::max(0.f, float(recovery_->rows.size()) * kRowH - reviewHeight_));
    }
    void SelectReview(size_t index) {
        if (!recovery_ || index >= recovery_->rows.size()) return;
        reviewRow_ = index;
        if (index * kRowH < reviewScroll_) reviewScroll_ = index * kRowH;
        if ((index + 1) * kRowH > reviewScroll_ + reviewHeight_) reviewScroll_ = (index + 1) * kRowH - reviewHeight_;
        ClampReview(); RebuildPanel(); Invalidate();
    }
    void RecoveryPanel(Panel& p) {
        auto& s = *recovery_;
        p.Section(L"Interrupted rename");
        p.Label(Format(L"%zu original · %zu temporary · %zu renamed", s.originals, s.staged, s.finalized));
        if (s.legacy) p.Label(L"Older report. Original timestamps and sizes are unavailable.", false);
        if (s.blocked) {
            p.Label(Format(L"%zu blocked. Check missing or changed items and close files in use before retrying.", s.blocked), false);
            p.Buttons({{0, L"Next blocked", [this] {
                auto& rows = recovery_->rows;
                for (size_t n = 1; n <= rows.size(); ++n) {
                    size_t i = (reviewRow_ + n) % rows.size();
                    if (!rows[i].problem.empty()) { SelectReview(i); break; }
                }
            }}});
        }
        p.Buttons({{0, L"Check again", [this] { if (!JobRunning()) Load(false); }}});
        p.Buttons({{ui::Icon::Undo, s.staged || s.finalized ? L"Restore original names…" : L"Finish recovery…",
                    [this] { RestoreReviewed(); }, true, !s.blocked}});
        p.Numbers({{L"Item", double(reviewRow_ + 1), 1, double(s.rows.size()), 0, L"",
                    [this](double n) { SelectReview(size_t(n - 1)); }}});
        const auto& r = s.rows[reviewRow_];
        p.Label(r.Status(), false);
        p.Label(L"Original · " + r.original);
        p.Label(L"Temporary · " + r.temporary);
        p.Label(L"Planned · " + r.finalName);
        p.Label(L"File ID · " + r.identity);
        p.Label(L"Keep the report until the names have been verified. No files are overwritten.");
    }
    void DrawRecovery(ID2D1DeviceContext* dc, const D2D1_RECT_F& rc) {
        const auto& th = GetTheme();
        ui::Painter p(dc, th, DWrite());
        p.FillRound(rc, 0, th.bg);
        float mid = rc.right * .37f, end = rc.right * .72f;
        p.Text(L"Original name", {kPad, 14, mid - 8, 48}, ui::Tok::Body, th.textDim);
        p.Text(L"Current name", {mid, 14, end - 8, 48}, ui::Tok::Body, th.textDim);
        p.Text(L"Status", {end, 14, rc.right - kPad, 48}, ui::Tok::Body, th.textDim);
        p.FillRound({kPad, kReviewTop - 5, rc.right - kPad, kReviewTop - 4}, 0, th.border);
        reviewHeight_ = std::max(1.f, rc.bottom - kReviewTop);
        ClampReview();
        float y = kReviewTop - std::fmod(reviewScroll_, kRowH);
        auto& rows = recovery_->rows;
        dc->PushAxisAlignedClip({0, kReviewTop, rc.right, rc.bottom}, D2D1_ANTIALIAS_MODE_ALIASED);
        for (size_t i = size_t(reviewScroll_ / kRowH); i < rows.size() && y < rc.bottom; ++i, y += kRowH) {
            auto& r = rows[i];
            if (i == reviewRow_) p.ListRow({kPad - 6, y, rc.right - kPad + 6, y + kRowH}, true);
            p.Text(r.original, {kPad, y, mid - 8, y + kRowH}, ui::Tok::Body, th.text);
            p.Text(r.position < 0 ? L"Unverified" : r.Name(r.position), {mid, y, end - 8, y + kRowH}, ui::Tok::Body, th.text);
            p.Text(r.Status(), {end, y, rc.right - kPad, y + kRowH}, ui::Tok::Body,
                   !r.problem.empty() ? th.critical : r.position == 0 ? th.textDim : th.accent);
        }
        dc->PopAxisAlignedClip();
    }
    bool ReviewKey(UINT vk) {
        auto last = recovery_->rows.size() - 1;
        switch (vk) {
        case VK_HOME: SelectReview(0); return true;
        case VK_END: SelectReview(last); return true;
        case VK_UP: SelectReview(reviewRow_ ? reviewRow_ - 1 : 0); return true;
        case VK_DOWN: SelectReview(std::min(last, reviewRow_ + 1)); return true;
        }
        return false;
    }
    bool ReviewMouse(UINT msg, D2D1_POINT_2F pt, WPARAM wp) {
        if (msg == WM_MOUSEWHEEL) {
            reviewScroll_ -= GET_WHEEL_DELTA_WPARAM(wp) / 120.f * kRowH * 3;
            ClampReview(); Invalidate(); return true;
        }
        if (msg == WM_LBUTTONDOWN && pt.y >= kReviewTop) {
            SelectReview(size_t((pt.y - kReviewTop + reviewScroll_) / kRowH)); return true;
        }
        return false;
    }
    std::wstring RecoveryState() const {
        if (!recovery_) return L"no recovery " + loadError_;
        auto& s = *recovery_;
        return Format(L"recovery items=%zu originals=%zu staged=%zu final=%zu blocked=%zu legacy=%d row=%zu %s",
                      s.rows.size(), s.originals, s.staged, s.finalized, s.blocked, int(s.legacy),
                      reviewRow_ + 1, s.rows[reviewRow_].Status());
    }
