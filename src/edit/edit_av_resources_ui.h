// Inside AvEditor. The UI dispatches added-source analysis from a short queue.
// One large import must not start a pair of helper processes per file at once.
    std::deque<std::function<void()>> mediaWork_;
    int mediaBusy_ = 0;
    bool tightMemory_ = false;
    int testPressure_ = 0;
    double checkMemoryAt_ = 0;

    void DispatchMediaWork() {
        while (!mediaWork_.empty() && mediaBusy_ < (tightMemory_ ? 1 : 2) && !closed_ && !bgStop_->load()) {
            auto job = std::move(mediaWork_.front());
            mediaWork_.pop_front();
            ++mediaBusy_;
            threads_.emplace_back([this, stop = bgStop_, fn = std::move(job)] {
                SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                fn();
                Post([this, stop] {
                    if (closed_ || stop != bgStop_) return;
                    --mediaBusy_;
                    DispatchMediaWork();
                });
            });
        }
    }
    void QueueMediaWork(std::function<void()> fn, bool priority = false) {
        if (closed_ || bgStop_->load()) return;
        if (priority) mediaWork_.push_front(std::move(fn));
        else mediaWork_.push_back(std::move(fn));
        DispatchMediaWork();
    }

    // A join is safe here only after the OS thread itself has signalled completion.
    bool ReapWorkers() {
        std::erase_if(threads_, [](std::thread& thread) {
            if (!thread.joinable()) return true;
            if (WaitForSingleObject(thread.native_handle(), 0) != WAIT_OBJECT_0) return false;
            thread.join();
            return true;
        });
        return threads_.empty();
    }

    void UpdateResources() {
        const double now = NowMs();
        if (now < checkMemoryAt_) return;
        checkMemoryAt_ = now + 500;
        ReapWorkers();
        auto mem = MemoryNow();
        bool tight = testPressure_ ? testPressure_ == 1 : mem.tight || (tightMemory_ && !mem.roomy);
        if (tightMemory_ != tight) {
            tightMemory_ = tight;
            feeder_.SetTight(tight);
            ovBmp_.clear();
            DispatchMediaWork();
            Layout(CanvasSize());
        }
        if (Multi()) TrimThumbMemory();
    }
    std::wstring ResourceSummary() {
        ReapWorkers();
        DWORD handles = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handles);
        return Format(L"cache overlays=%zu rows=%zu pressure=%d media=%d queued=%zu workers=%zu handles=%lu private=%.1f",
                      feeder_.Bytes(), ovBmp_.size(), int(tightMemory_), mediaBusy_, mediaWork_.size(), threads_.size(), handles, PrivateMB());
    }

    // Keep the hidden window alive while raw-this background jobs leave. Normal
    // close polls from the message pump. Forced HWND destruction still joins in OnClose.
    bool ReadyToDestroy() override {
        if (!closed_.exchange(true)) {
            StopListening();
            bgStop_->store(true);
            mediaWork_.clear();
            StopTracks();
            player_.Shutdown();   // first: it may have a rendered transition open
            joins_.Shutdown();
            if (Hwnd()) {
                KillTimer(Hwnd(), kSaveTimer);
                KillTimer(Hwnd(), kVoTimer);
                BTimers().erase(Hwnd());
                KillTimer(Hwnd(), kReleaseTimer);
                Timers().erase(Hwnd());
            }
        }
        return ReapWorkers() && joins_.Idle();
    }
