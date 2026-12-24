// Pluto media module - helper processes (ffmpeg / ffprobe) with pipes.
//
// Used by the sequence decoder (ffmpeg -> raw BGRA frames on stdout), the metadata probe (ffprobe JSON) and
// the audio analysis (waveform samples + EBU R128 summary). Every child:
//  - inherits ONLY its own pipe handles (PROC_THREAD_ATTRIBUTE_HANDLE_LIST): several decoder threads start
//    processes at the same time, and a child that inherited another child's pipe end would keep that pipe
//    open, so its reader would never see EOF;
//  - runs in a kill-on-close job, so nothing survives Pluto (crash included);
//  - runs at below-normal priority without a console window.
// Kill() may be called from any thread (Close() uses it to stop work instantly); reads then fail.
#pragma once
#include "core/util.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace glimpse::media {

class ChildProc {
public:
    ChildProc() = default;
    ~ChildProc();
    ChildProc(const ChildProc&) = delete;
    ChildProc& operator=(const ChildProc&) = delete;

    // args: already quoted command-line tail. wantIn: stdin is a pipe (else NUL). wantErr: stderr is a pipe
    // (else NUL). False if the process could not be started.
    // urgent: normal priority (the user is waiting for it: sequence frames). Otherwise below normal (metadata,
    // waveform), so background analysis never competes with the apps the user works in.
    bool Start(const std::wstring& exe, const std::vector<std::wstring>& args, bool wantIn, bool wantErr, bool urgent = false);
    bool WriteIn(const void* data, size_t n);
    void CloseIn();
    // Reads exactly n bytes from stdout; false on EOF / error / Kill.
    bool ReadOut(void* buf, size_t n);
    // Reads up to n bytes (at least 1 unless EOF); returns 0 at EOF.
    size_t ReadSome(void* buf, size_t n);
    // Whole stderr (blocking until it closes). Call from a thread of its own when stdout is read too.
    std::string ReadAllErr();
    std::string ReadAllOut();
    // The same, but gives up (and ends the child) as soon as stop() is true: no worker waits for a preview that is gone.
    std::string ReadAllOut(const std::function<bool()>& stop);
    DWORD Wait(DWORD ms = INFINITE);     // exit code, or STILL_ACTIVE on timeout
    void Kill();                         // any thread
    bool Running() const { return proc_ != nullptr; }

    static void QuoteArg(std::wstring& cmd, const std::wstring& a);

private:
    HANDLE proc_ = nullptr, in_ = nullptr, out_ = nullptr, err_ = nullptr;
    std::mutex killMx_;
    std::atomic<bool> killed_{false};
};

// "C:/dir/it'\''s.exr" form for ffmpeg concat lists.
std::string ConcatPath(const std::wstring& p);

// FFmpeg tells some lists of other files by their text, whatever the file is called, and opens what they name. Sound,
// video and pictures never start like one. ChildProc::Start refuses such a file; reads its first bytes.
bool NamesOtherFiles(const std::wstring& path);

} // namespace glimpse::media
