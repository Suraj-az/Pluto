// Inside TextEditor. Only the explicit Loop cue command creates an audio core.
// The selected path is local to this editor and never goes into the subtitle.
    std::unique_ptr<av::Player> cuePlayer_;
    std::wstring cueMedia_, cueError_;
    int64_t cueLength_ = 0, loopFrom_ = 0, loopTo_ = 0;
    bool loopQueued_ = false;
    unsigned cueRestarts_ = 0;

    void StopCue(bool forget = false) {
        if (cuePlayer_) {
            cuePlayer_->SetMute(true);
            cuePlayer_->SetPause(true);
            cuePlayer_.reset();
        }
        loopQueued_ = false;
        cueRestarts_ = 0;
        loopFrom_ = loopTo_ = 0;
        if (forget) { cueMedia_.clear(); cueError_.clear(); cueLength_ = 0; }
    }
    void ChooseCueMedia(std::wstring path = {}) {
        if (!cueView_ || ForegroundJob()) return;
        StopCue();
        RebuildPanel();
        if (path.empty()) {
            if (TestMode()) return;
            ComPtr<IFileOpenDialog> dlg;
            if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
                Note(L"Could not open the file picker.", true); return;
            }
            DWORD flags = 0;
            dlg->GetOptions(&flags);
            dlg->SetOptions(flags | FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_DONTADDTORECENT);
            dlg->SetTitle(L"Choose audio or video for timing");
            COMDLG_FILTERSPEC filter{L"Local audio and video",
                L"*.mp3;*.wav;*.flac;*.aiff;*.aac;*.m4a;*.ogg;*.opus;*.wma;*.mp4;*.m4v;*.mkv;*.mov;*.avi;*.webm;*.wmv"};
            dlg->SetFileTypes(1, &filter);
            ComPtr<IShellItem> item;
            PWSTR selected = nullptr;
            if (FAILED(dlg->Show(Hwnd())) || FAILED(dlg->GetResult(&item)) ||
                FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &selected))) return;
            path = selected;
            CoTaskMemFree(selected);
        }
        StopCue(true);
        auto media = std::make_shared<av::Source>();
        media->path = path;
        RunJob(L"Checking local media", [media](Job& job, std::wstring& err) {
            const auto& path = media->path;
            err = L"Choose an available local audio or video file.";
            if (path.size() < 4 || path[1] != L':' || path[2] != L'\\' || path.find(L':', 2) != path.npos) return false;
            UINT drive = GetDriveTypeW(path.substr(0, 3).c_str());
            if (drive != DRIVE_FIXED && drive != DRIVE_REMOVABLE && drive != DRIVE_RAMDISK) return false;
            std::wstring formats = L" mp3 wav flac aiff aac m4a ogg opus wma mp4 m4v mkv mov avi webm wmv ";
            if (formats.find(L" " + ToLower(ExtOf(path)) + L" ") == formats.npos) return false;
            DWORD attr = GetFileAttributesW(path.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES || attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE |
                    FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS)) return false;
            err.clear();
            if (!av::ProbeSource(*media, err, [&] { return job.Cancelled(); })) return false;
            if (!media->hasAudio || !(media->duration > 0 && media->duration < 1e10)) {
                err = L"Choose media with a playable audio track and a known duration."; return false;
            }
            return true;
        }, [this, media](bool ok, bool cancelled, const std::wstring& err) {
            if (!cueView_ || cancelled) return;
            if (ok) { cueMedia_ = media->path; cueLength_ = std::llround(media->duration * 1000); }
            else cueError_ = err.empty() ? L"Could not read this media file." : err;
            RebuildPanel(); Invalidate();
        });
    }
    bool CanLoopCue() const {
        if (!cueView_ || cueView_->shift || cueView_->pending || cueMedia_.empty()) return false;
        auto& c = cueView_->Current();
        return c.parsed && c.a.ms >= 0 && c.b.ms > c.a.ms && c.a.ms < cueLength_;
    }
    void UpdateCueLoop() {
        if (!cuePlayer_) return;
        auto& state = cuePlayer_->St();
        if (!state.error.empty()) {
            // Never destroy the player within its own event callback.
            if (cueError_.empty()) {
                cueError_ = L"Could not play this file. Check the media and playback engine.";
                Post([this] {
                    if (cuePlayer_ && !cuePlayer_->St().error.empty()) {
                        StopCue(); RebuildPanel(); Invalidate();
                    }
                });
            }
        } else if (state.loaded && loopQueued_) {
            loopQueued_ = false;
            cuePlayer_->LoopCue(loopFrom_ / 1000., loopTo_ / 1000.);
            RebuildPanel();
        }
    }
    void PlayCue() {
        if (!CanLoopCue()) { StopCue(); return; }
        auto& c = cueView_->Current();
        cueError_.clear();
        loopFrom_ = std::max<int64_t>(0, c.a.ms - 250);
        loopTo_ = std::min<int64_t>(cueLength_, c.b.ms);
        loopQueued_ = true;
        cueRestarts_ = 0;
        if (!cuePlayer_) {
            cuePlayer_ = std::make_unique<av::Player>();
            cuePlayer_->post = [this](auto f) { Post(std::move(f)); };
            cuePlayer_->onChange = [this] { UpdateCueLoop(); };
            cuePlayer_->onRestart = [this] { ++cueRestarts_; };
            if (!cuePlayer_->StartCue(WideToUtf8(cueMedia_), TestMode(), cueError_)) StopCue();
        } else UpdateCueLoop();
        RebuildPanel(); Invalidate();
    }
    void CueAudioPanel(Panel& p) {
        bool chosen = !cueMedia_.empty();
        p.Buttons({{ui::Icon::Music, chosen ? L"Change media…" : L"Choose media…", [this] { ChooseCueMedia(); }},
                   {ui::Icon::Play, cuePlayer_ ? L"Stop loop" : L"Loop cue", [this] {
                        if (cuePlayer_) { StopCue(); RebuildPanel(); } else PlayCue();
                    }, chosen, CanLoopCue() || bool(cuePlayer_)}});
        if (!cueError_.empty()) p.Label(cueError_, false);
        if (chosen) {
            p.Label(NameOf(cueMedia_) + L" · Audio only");
            if (cuePlayer_) p.Label(loopQueued_ ? L"Loading audio…" :
                L"Looping " + cues::Seconds(loopFrom_) + L" – " + cues::Seconds(loopTo_) + L" s");
            else if (CanLoopCue()) p.Label(L"Includes up to 0.25 s before the cue. Stops at the media end.");
            else p.Label(cueView_->pending ? L"Apply or discard changes before listening." :
                                             L"Choose a valid cue within the media.");
        }
    }
    std::wstring CueAudioState() const {
        return Format(L"media=%d engine=%d loop=%lld..%lld time=%.3f restarts=%u error=%d",
            int(!cueMedia_.empty()), int(bool(cuePlayer_)), loopFrom_, loopTo_,
            cuePlayer_ ? cuePlayer_->St().time : -1., cueRestarts_, int(!cueError_.empty()));
    }
