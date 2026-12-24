#include "media_proc.h"
#include <algorithm>

namespace glimpse::media {

namespace {
// One job for every helper process: closing Pluto (or a crash) closes the handle and kills them.
HANDLE Job() {
    static HANDLE job = [] {
        HANDLE j = CreateJobObjectW(nullptr, nullptr);
        if (j) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION li{};
            li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(j, JobObjectExtendedLimitInformation, &li, sizeof li);
        }
        return j;
    }();
    return job;
}
} // namespace

void ChildProc::QuoteArg(std::wstring& cmd, const std::wstring& a) {
    if (!cmd.empty()) cmd += L' ';
    if (!a.empty() && a.find_first_of(L" \t\n\v\"") == std::wstring::npos) { cmd += a; return; }
    cmd += L'"';
    for (size_t i = 0;; ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == L'\\') { ++i; ++bs; }
        if (i == a.size()) { cmd.append(bs * 2, L'\\'); break; }
        if (a[i] == L'"') { cmd.append(bs * 2 + 1, L'\\'); cmd += L'"'; }
        else { cmd.append(bs, L'\\'); cmd += a[i]; }
    }
    cmd += L'"';
}

std::string ConcatPath(const std::wstring& p) {
    std::string u = WideToUtf8(p), o = "'";
    for (char ch : u) {
        if (ch == '\\') o += '/';
        else if (ch == '\'') o += "'\\''";
        else o += ch;
    }
    return o + "'";
}

// FFmpeg tells some lists of other files by their text, whatever the file is called, and opens what they name. Sound, video and pictures never start like one.
static bool NamesOtherFiles(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char b[4096];
    DWORD n = 0, i = 0;
    ReadFile(h, b, sizeof b, &n, nullptr);
    CloseHandle(h);
    if (n >= 3 && !memcmp(b, "\xEF\xBB\xBF", 3)) i = 3;
    while (i < n && strchr(" \t\r\n", b[i]) && b[i]) ++i;
    return i < n ? b[i] == '<' || (n - i >= 8 && !memcmp(b + i, "ffconcat", 8)) : n == sizeof b;
}

bool ChildProc::Start(const std::wstring& exe, const std::vector<std::wstring>& args, bool wantIn, bool wantErr, bool urgent) {
    if (exe.empty()) return false;
    if (std::find(args.begin(), args.end(), L"concat") == args.end())   // Pluto's own list of a sequence's frames
        for (auto& a : args)
            if (a.size() > 2 && (a[1] == L':' || a[1] == L'\\') && NamesOtherFiles(a)) { Log(L"media: %s is a list of other files", a.c_str()); return false; }
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE outR = nullptr, outW = nullptr, inR = nullptr, inW = nullptr, errR = nullptr, errW = nullptr;
    auto closeAll = [&] {
        for (HANDLE* h : {&outR, &outW, &inR, &inW, &errR, &errW})
            if (*h && *h != INVALID_HANDLE_VALUE) { CloseHandle(*h); *h = nullptr; }
    };
    if (!CreatePipe(&outR, &outW, &sa, 1 << 20)) return false;
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    if (wantIn) {
        if (!CreatePipe(&inR, &inW, &sa, 1 << 16)) { closeAll(); CloseHandle(nul); return false; }
        SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    }
    if (wantErr) {
        if (!CreatePipe(&errR, &errW, &sa, 1 << 16)) { closeAll(); CloseHandle(nul); return false; }
        SetHandleInformation(errR, HANDLE_FLAG_INHERIT, 0);
    }
    HANDLE hin = wantIn ? inR : nul, herr = wantErr ? errW : nul;
    HANDLE inherit[3] = {outW, hin, herr};
    int nInherit = 1;
    if (hin && hin != INVALID_HANDLE_VALUE) inherit[nInherit++] = hin;
    if (herr && herr != INVALID_HANDLE_VALUE && herr != hin) inherit[nInherit++] = herr;
    SIZE_T attrSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attrSize);
    std::vector<uint8_t> attrBuf(attrSize);
    auto* attrs = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrBuf.data());
    bool attrOk = InitializeProcThreadAttributeList(attrs, 1, 0, &attrSize) &&
                  UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, nInherit * sizeof(HANDLE), nullptr,
                                            nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = hin != INVALID_HANDLE_VALUE ? hin : nullptr;
    si.StartupInfo.hStdOutput = outW;
    si.StartupInfo.hStdError = herr != INVALID_HANDLE_VALUE ? herr : nullptr;
    si.lpAttributeList = attrOk ? attrs : nullptr;
    std::wstring cmd;
    QuoteArg(cmd, exe);
    for (auto& a : args) QuoteArg(cmd, a);
    PROCESS_INFORMATION pi{};
    DWORD flags = DETACHED_PROCESS | CREATE_SUSPENDED | (urgent ? NORMAL_PRIORITY_CLASS : BELOW_NORMAL_PRIORITY_CLASS) | (attrOk ? EXTENDED_STARTUPINFO_PRESENT : 0);
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, flags, nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD createErr = GetLastError();
    if (attrOk) DeleteProcThreadAttributeList(attrs);
    // The child's ends: ours to close now.
    CloseHandle(outW); outW = nullptr;
    if (inR) { CloseHandle(inR); inR = nullptr; }
    if (errW) { CloseHandle(errW); errW = nullptr; }
    if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
    if (!ok) {
        closeAll();
        Log(L"media: could not start %s (error %lu)", exe.c_str(), createErr);
        return false;
    }
    if (HANDLE j = Job()) AssignProcessToJobObject(j, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    std::lock_guard<std::mutex> lk(killMx_);
    proc_ = pi.hProcess;
    out_ = outR;
    in_ = inW;
    err_ = errR;
    if (killed_) TerminateProcess(proc_, 1);   // Kill() raced with Start()
    return true;
}

bool ChildProc::WriteIn(const void* data, size_t n) {
    if (!in_) return false;
    const char* p = static_cast<const char*>(data);
    while (n > 0) {
        DWORD w = 0;
        if (!WriteFile(in_, p, (DWORD)std::min<size_t>(n, 1 << 16), &w, nullptr) || w == 0) return false;
        p += w;
        n -= w;
    }
    return true;
}

void ChildProc::CloseIn() {
    if (in_) { CloseHandle(in_); in_ = nullptr; }
}

bool ChildProc::ReadOut(void* buf, size_t n) {
    char* p = static_cast<char*>(buf);
    while (n > 0) {
        if (killed_) return false;
        DWORD r = 0;
        // A zero-byte WriteFile by the child completes our ReadFile with TRUE and 0 bytes: that is not EOF
        // (EOF / a dead child is ERROR_BROKEN_PIPE), so only a failed ReadFile ends the read.
        if (!out_ || !ReadFile(out_, p, (DWORD)std::min<size_t>(n, 1 << 20), &r, nullptr)) return false;
        p += r;
        n -= r;
    }
    return true;
}

size_t ChildProc::ReadSome(void* buf, size_t n) {
    for (;;) {
        if (killed_ || !out_) return 0;
        DWORD r = 0;
        if (!ReadFile(out_, buf, (DWORD)std::min<size_t>(n, 1 << 20), &r, nullptr)) return 0;
        if (r > 0) return r;   // 0 with TRUE = a zero-byte write, keep reading
    }
}

std::string ChildProc::ReadAllErr() {
    std::string s;
    if (!err_) return s;
    char buf[4096];
    DWORD r = 0;
    while (!killed_ && ReadFile(err_, buf, sizeof buf, &r, nullptr) && r > 0) s.append(buf, r);
    return s;
}

std::string ChildProc::ReadAllOut() {
    std::string s;
    char buf[16384];
    size_t r;
    while ((r = ReadSome(buf, sizeof buf)) > 0) s.append(buf, r);
    return s;
}

std::string ChildProc::ReadAllOut(const std::function<bool()>& stop) {
    if (!stop) return ReadAllOut();
    // Never a blocking read of an empty pipe: on a busy PC the child may not get to run for seconds.
    std::string s;
    char buf[65536];
    for (int idle = 0; out_; ) {
        if (stop()) { Kill(); return {}; }
        DWORD ready = 0;
        if (!PeekNamedPipe(out_, nullptr, 0, nullptr, &ready, nullptr)) break;   // ended and read to the end
        if (!ready) {
            if (++idle < 100) SwitchToThread(); else Sleep(2);
            continue;
        }
        idle = 0;
        size_t r = ReadSome(buf, std::min<size_t>(ready, sizeof buf));
        if (!r) break;
        s.append(buf, r);
    }
    return s;
}

DWORD ChildProc::Wait(DWORD ms) {
    if (!proc_) return 1;
    if (WaitForSingleObject(proc_, ms) != WAIT_OBJECT_0) return STILL_ACTIVE;
    DWORD code = 1;
    GetExitCodeProcess(proc_, &code);
    return code;
}

void ChildProc::Kill() {
    std::lock_guard<std::mutex> lk(killMx_);
    killed_ = true;
    if (proc_) TerminateProcess(proc_, 1);
}

ChildProc::~ChildProc() {
    if (proc_) {
        if (WaitForSingleObject(proc_, 0) != WAIT_OBJECT_0) TerminateProcess(proc_, 1);
        CloseHandle(proc_);
    }
    for (HANDLE h : {in_, out_, err_})
        if (h) CloseHandle(h);
}

} // namespace glimpse::media
