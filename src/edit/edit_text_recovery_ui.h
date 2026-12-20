// Included inside TextEditor. All disk access and DPAPI calls run on a worker.
    textrecovery::Location recovery_;
    std::shared_ptr<textrecovery::Offer> offer_;
    std::shared_ptr<textrecovery::Lease> lease_;
    std::unique_ptr<TextArea> draftView_;
    std::wstring recoveryStatus_;

    void EnableRecovery(bool on) {
        if (JobRunning() || recovery_.base.empty()) return;
        if (!on) {
            if (!lease_) return;
            if (Ask(L"Turn off recovery?", L"Delete this temporary draft and stop protecting unsaved text?",
                    {L"&Turn off"}, L"", nullptr, -1)!=0) { RebuildPanel(); return; }
            StopRecovery();
            return;
        }
        auto owner = std::make_shared<textrecovery::Lease>();
        RunJob(L"Starting recovery", [where=recovery_,owner](Job&, std::wstring& err) {
            return textrecovery::Enable(where,*owner,err);
        }, [this,owner](bool ok, bool, const std::wstring& err) {
            if (ok) {
                lease_=owner;
                recoveryStatus_=L"Waiting for changes";
                if (Dirty()) ScheduleRecovery(1200);
            } else recoveryStatus_=err;
            RebuildPanel();
        });
    }

    void StopRecovery() {
        ScheduleRecovery(0);
        RunJob(L"Removing draft", CloseCleanup(), [this](bool ok, bool, const std::wstring& err) {
            if (ok) {
                lease_.reset();
                recoveryStatus_.clear();
                if (Path()!=recovery_.source) recovery_={};
            } else Note(err,true);
            RebuildPanel();
        },JobFlags::NoCancel);
    }

    JobWork CloseCleanup() override {
        if (!lease_) return {};
        return [owner=lease_,where=recovery_](Job&,std::wstring& err) {
            return textrecovery::Remove(where,*owner,err);
        };
    }

    void RecoverySaved() {
        if (recovery_.base.empty()) return;
        if (Path()==recovery_.source) {
            recovery_.opened=OpenedRevision();
            if (offer_ && offer_->valid) offer_->changed=true;
        } else {
            offer_.reset();
            if (!lease_) recovery_={};
        }
        // The shell can close immediately after OnSaved. Its CloseCleanup
        // then owns removal instead of queueing a second overlapping job.
        if (lease_) ScheduleRecovery(1);
        RebuildPanel();
    }

    void OnRecoveryTimer() override {
        if (!lease_) return;
        if (JobRunning()) { ScheduleRecovery(250); return; }
        if (Path()!=recovery_.source) { StopRecovery(); return; }
        bool save = Dirty();
        if (save && (area_.LineCount()>textrecovery::limit || area_.CharCount()>textrecovery::limit)) {
            recoveryStatus_=L"Draft exceeds 1 MiB. Save a copy.";
            RebuildPanel(); return;
        }
        RunJob(L"Protecting text", [where=recovery_,owner=lease_,save,text=save?area_.GetText():std::wstring{}]
                (Job& job,std::wstring& err) {
            return save ? textrecovery::Snapshot(where,*owner,text,job,err) : textrecovery::Remove(where,*owner,err);
        }, [this,save,rev=revision_](bool ok,bool cancelled,const std::wstring& err) {
            if (cancelled || rev!=revision_) return;
            recoveryStatus_=ok ? (save ? L"Encrypted draft saved" : L"Waiting for changes") : err;
            RebuildPanel();
        }, JobFlags::Quiet);
    }

    void InspectDraft() {
        draftView_=std::make_unique<TextArea>();
        auto& v=*draftView_;
        v.win=this; v.readOnly=true; v.wrap=true; v.fontSize=area_.fontSize;
        v.SetText(offer_->text);
        RebuildPanel(); Invalidate();
    }

    void RecoverCopy() {
        if (JobRunning() || !offer_ || !offer_->valid) return;
        auto name=std::make_shared<std::wstring>();
        RunJob(L"Recovering copy", [where=recovery_,draft=offer_,name](Job& job,std::wstring& err) {
            return textrecovery::Copy(where,*draft,job,*name,err);
        },[this,name](bool ok,bool cancelled,const std::wstring& err) {
            recoveryStatus_=ok ? L"Saved "+*name : cancelled ? L"Recovery stopped" : err;
            Note(recoveryStatus_,!ok);
            RebuildPanel();
        });
    }

    void DeleteDrafts(bool all) {
        if (JobRunning() || !offer_) return;
        if (Ask(all?L"Clear inactive text drafts?":L"Discard this draft?",
                all?L"Permanently remove all inactive text drafts for your account. Open editing sessions with recovery on are protected."
                   :L"Permanently delete this draft. The current file and any recovered copies will stay in place.",
                {all?L"&Clear drafts":L"&Discard"},L"",nullptr,-1)!=0) return;
        auto next=std::make_shared<textrecovery::Offer>();
        RunJob(L"Removing drafts", [all,where=recovery_,expected=offer_->record,next](Job& job,std::wstring& err) {
            bool ok=all ? textrecovery::ClearInactive(where,job,err) : textrecovery::Discard(where,expected,err);
            *next=textrecovery::Inspect(where);
            return ok;
        },[this,next](bool ok,bool,const std::wstring& err) {
            draftView_.reset();
            offer_=next;
            recoveryStatus_=ok?L"Inactive draft cleanup complete":err;
            RebuildPanel(); Invalidate();
        },JobFlags::NoCancel);
    }

    void RecoveryPanel(Panel& p) {
        if (!offer_ || Path()!=recovery_.source) return;
        p.Section(L"Text recovery");
        if (offer_->record.Valid()) {
            if (offer_->valid) {
                p.Label(offer_->changed?L"Source changed since this draft.":L"Unsaved text found");
                p.Label(L"Recovery creates a new UTF-8 copy (LF).");
                p.Buttons({{0,draftView_?L"Back to file":L"Inspect draft",[this] {
                    if (draftView_) { draftView_.reset(); RebuildPanel(); Invalidate(); }
                    else InspectDraft();
                }}});
                p.Buttons({{ui::Icon::SaveAs,L"Recover as copy",[this] { RecoverCopy(); },true}});
            } else p.Label(L"Draft unreadable or expired.");
            p.Buttons({{0,L"Discard draft",[this] { DeleteDrafts(false); }}});
        } else if (offer_->busy) {
            p.Label(L"Draft in use by another editor.");
        } else {
            p.Toggle(L"Protect unsaved text",bool(lease_),[this](bool on) { EnableRecovery(on); });
            p.Label(L"This file, this session · encrypted for you");
            p.Label(L"Saving or closing removes your draft.");
            p.Label(L"Up to 1 MiB per draft · 8 MiB total");
        }
        if (!recoveryStatus_.empty()) p.Label(recoveryStatus_);
        p.Label(L"Inactive drafts expire after 7 days.");
        if (!lease_) p.Buttons({{0,L"Clear inactive drafts…",[this] { DeleteDrafts(true); }}});
    }

    std::wstring RecoveryInfo() const {
        return Format(L"eligible=%d active=%d draft=%d valid=%d changed=%d busy=%d inspect=%d %s",
            offer_!=nullptr,lease_!=nullptr,offer_ && offer_->record.Valid(),offer_ && offer_->valid,
            offer_ && offer_->changed,offer_ && offer_->busy,draftView_!=nullptr,recoveryStatus_.c_str());
    }
