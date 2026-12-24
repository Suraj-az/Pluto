// The preview supervisor creates an ephemeral AppContainer SID, a private read-only view
// of one document, and a job that cannot outlive the broker. Never add ACEs
// to originals or their directories. No upward IPC, inherited handles,
// network capabilities, parent environment, or fallback on sandbox failure.
#include "app/app_protected.h"
#include "app/app.h"
#include "core/config.h"
#include "app/app_edit_gesture.h"
#include "core/isolated_edit.h"
#include "core/keymap.h"
#include "core/places.h"
#include "core/quick_actions.h"
#include "core/host.h"
#include "core/sequence.h"
#include "core/registry.h"
#include "core/util.h"
#include <sddl.h>
#include <userenv.h>
#include <algorithm>
#include <vector>
#pragma comment(lib, "userenv.lib")

namespace glimpse::app::protected_view {
namespace {
struct Handle {
    HANDLE h;
    explicit Handle(HANDLE value = nullptr) : h(value) {}
    Handle(const Handle&) = delete;
    ~Handle() { if (valid()) CloseHandle(h); }
    bool valid() const { return h && h != INVALID_HANDLE_VALUE; }
};
struct Staging {
    PSID sid{};
    PSECURITY_DESCRIPTOR sd{};
    std::wstring dir, input, profile, ownerAcl, inputAcl, engineDir;
    std::vector<std::wstring> created;
    ~Staging() {
        for (auto it = created.rbegin(); it != created.rend(); ++it) DeleteFileW(it->c_str());
        if (!dir.empty()) {
            RemoveDirectoryW((dir + L"\\input").c_str());
            RemoveDirectoryW(dir.c_str());
        }
        if (sd) LocalFree(sd);
        if (sid) FreeSid(sid);
        if (!profile.empty()) DeleteAppContainerProfile(profile.c_str());
    }
    bool Init() {
        GUID g{};
        wchar_t id[48]{}, tmp[MAX_PATH + 1]{};
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        if (!n || n >= MAX_PATH || FAILED(CoCreateGuid(&g)) || !StringFromGUID2(g, id, 48)) return false;
        std::wstring name = L"Pluto.View." + std::wstring(id + 1, 36);
        if (FAILED(CreateAppContainerProfile(name.c_str(), L"Pluto", L"One protected preview", nullptr, 0, &sid))) return false;
        profile = name;
        LPWSTR package = nullptr, user = nullptr;
        alignas(TOKEN_USER) BYTE token[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
        if (!GetTokenInformation(GetCurrentProcessToken(), TokenUser, token, sizeof token, &n) ||
            !ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(token)->User.Sid, &user)) return false;
        if (!ConvertSidToStringSidW(sid, &package)) { LocalFree(user); return false; }
        std::wstring acl = std::wstring(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;") + user +
            L")(A;OICI;GRGX;;;" + package + L")";
        ownerAcl = std::wstring(L"D:P(A;;FA;;;") + user + L")";
        inputAcl = ownerAcl + L"(A;;GR;;;" + package + L")";
        LocalFree(user);
        LocalFree(package);
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &sd, nullptr)) return false;
        SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
        auto path = tmp + name;
        if (!CreateDirectoryW(path.c_str(), &sa)) return false;
        dir = path;
        return CreateDirectoryW((dir + L"\\input").c_str(), &sa) != FALSE;
    }
    bool MakePrivateProbe() {
        // Deliberately absent from the package ACL. Only the creator can read it.
        PSECURITY_DESCRIPTOR userOnly = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            ownerAcl.c_str(), SDDL_REVISION_1, &userOnly, nullptr)) return false;
        SECURITY_ATTRIBUTES sa{sizeof sa, userOnly, FALSE};
        auto probe = dir + L"\\private.txt";
        Handle file(CreateFileW(probe.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, 0, nullptr));
        LocalFree(userOnly);
        if (!file.valid()) return false;
        created.push_back(probe);
        return true;
    }
    // Copy just the default data stream. Do not inherit a document's DACL,
    // secondary streams, directory contents or links into the isolated view.
    LONGLONG remaining = 1ll << 30;
    DWORD Copy(HANDLE source, const std::wstring& dest, const Active& r, bool document = true) {
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(source, &sz)) return GetLastError();
        if (sz.QuadPart < 0 || sz.QuadPart > (1ll << 30)) return ERROR_FILE_TOO_LARGE;
        PSECURITY_DESCRIPTOR doc = nullptr;
        if (document) {
            if (sz.QuadPart > remaining) return ERROR_FILE_TOO_LARGE;
            remaining -= sz.QuadPart;
        }
        if (document && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            inputAcl.c_str(), SDDL_REVISION_1, &doc, nullptr)) return ERROR_ACCESS_DENIED;
        SECURITY_ATTRIBUTES sa{sizeof sa, doc, FALSE};
        Handle out(CreateFileW(dest.c_str(), GENERIC_WRITE, 0, doc ? &sa : nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr));
        if (doc) LocalFree(doc);
        if (!out.valid()) return GetLastError();
        created.push_back(dest);
        // Tiny documents and individual sequence frames need only a small buffer.
        // Larger sequential transfers amortize system calls without buffering the file.
        std::vector<BYTE> data(size_t(std::min<LONGLONG>(sz.QuadPart, document ? 256 * 1024 : 1024 * 1024)));
        for (auto left = sz.QuadPart; left > 0;) {
            if (r->cancelled.load()) return ERROR_CANCELLED;
            DWORD got = 0, done = 0;
            if (!ReadFile(source, data.data(), DWORD(std::min<LONGLONG>(left, data.size())), &got, nullptr)) return GetLastError();
            if (!got) return ERROR_HANDLE_EOF;
            if (!WriteFile(out.h, data.data(), got, &done, nullptr)) return GetLastError();
            if (done != got) return ERROR_WRITE_FAULT;
            left -= got;
        }
        return ERROR_SUCCESS;
    }
};

// One worker thread services isolated requests serially. Keep at most
// one pinned copy per engine (PDF and media). Never cache a document,
// reuse a profile or change the ACL of anything in the installation.
// The file stays open without write/delete sharing. Only a fresh package
// SID and the owner/SYSTEM can read this copy on the next launch.
// Does the registered previewer `name` list this extension? Types are added there, so the engine to copy follows by itself.
bool Lists(const wchar_t* name, const std::wstring& ext) {
    for (auto& d : AllPreviewers())
        if (!wcscmp(d.name, name)) return d.exts && !ext.empty() && qa::InList(d.exts, ext.c_str(), ext.size());
    return false;
}

struct EngineSlot {
    std::wstring dir, file;
    HANDLE pin = INVALID_HANDLE_VALUE;
    BY_HANDLE_FILE_INFORMATION source{};
    ~EngineSlot() { Clear(); }
    void Clear() {
        if (pin != INVALID_HANDLE_VALUE) CloseHandle(pin);
        pin = INVALID_HANDLE_VALUE;
        if (!file.empty()) DeleteFileW(file.c_str());
        if (!dir.empty()) RemoveDirectoryW(dir.c_str());
        file.clear();
        dir.clear();
    }
    DWORD Prepare(Staging& stage, HANDLE handle, const wchar_t* name, const Active& r) {
        BY_HANDLE_FILE_INFORMATION fi{};
        if (!GetFileInformationByHandle(handle, &fi)) return GetLastError();
        if (pin != INVALID_HANDLE_VALUE && file == dir + L"\\" + name &&
            source.dwVolumeSerialNumber == fi.dwVolumeSerialNumber &&
            source.nFileIndexHigh == fi.nFileIndexHigh && source.nFileIndexLow == fi.nFileIndexLow &&
            source.nFileSizeHigh == fi.nFileSizeHigh && source.nFileSizeLow == fi.nFileSizeLow &&
            CompareFileTime(&source.ftLastWriteTime, &fi.ftLastWriteTime) == 0) {
            constexpr DWORD policy = DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION;
            if (SetFileSecurityW(dir.c_str(), policy, stage.sd) && SetFileSecurityW(file.c_str(), policy, stage.sd)) {
                stage.engineDir = dir;
                return ERROR_SUCCESS;
            }
        }
        Clear();
        auto target = stage.dir + L".engine";
        SECURITY_ATTRIBUTES sa{sizeof sa, stage.sd, FALSE};
        if (!CreateDirectoryW(target.c_str(), &sa)) return GetLastError();
        dir = target;
        auto dest = dir + L"\\" + name;
        const DWORD err = stage.Copy(handle, dest, r, false);
        if (err) return err;
        file = dest;
        stage.created.pop_back();   // the slot owns this temporary file now
        pin = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (pin == INVALID_HANDLE_VALUE) return GetLastError();
        source = fi;
        stage.engineDir = dir;
        return ERROR_SUCCESS;
    }
};

bool Restricted() {
    DWORD isolated = 0, size = 0;
    auto token = GetCurrentProcessToken();
    alignas(TOKEN_MANDATORY_LABEL) BYTE label[sizeof(TOKEN_MANDATORY_LABEL) + SECURITY_MAX_SID_SIZE]{};
    if (!GetTokenInformation(token, TokenIsAppContainer, &isolated, sizeof isolated, &size) || !isolated ||
        !GetTokenInformation(token, TokenIntegrityLevel, label, sizeof label, &size)) return false;
    auto sid = reinterpret_cast<TOKEN_MANDATORY_LABEL*>(label)->Label.Sid;
    return *GetSidSubAuthority(sid, *GetSidSubAuthorityCount(sid) - 1) <= SECURITY_MANDATORY_LOW_RID;
}
struct Attributes {
    std::vector<BYTE> bytes;
    LPPROC_THREAD_ATTRIBUTE_LIST list{};
    ~Attributes() { if (list) DeleteProcThreadAttributeList(list); }
    bool Init(DWORD count) {
        SIZE_T n = 0;
        InitializeProcThreadAttributeList(nullptr, count, 0, &n);
        if (!n) return false;
        bytes.resize(n);
        auto p = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(bytes.data());
        if (!InitializeProcThreadAttributeList(p, count, 0, &n)) return false;
        list = p;
        return true;
    }
    template<class T> bool Add(DWORD_PTR key, T& value) {
        return UpdateProcThreadAttribute(list, 0, key, &value, sizeof value, nullptr, nullptr) != FALSE;
    }
};

// Only sample the chosen Edit binding and the primary button, and only
// while the exact isolated preview is active. No hook or renderer IPC.
bool ObserveEdit(DWORD pid, const std::vector<keys::Combo>& bindings, EditGesture& gesture) {
    const HWND view = GetForegroundWindow();
    DWORD owner{};
    wchar_t cls[32]{};
    if (!view || !GetWindowThreadProcessId(view, &owner) || owner != pid ||
        !GetClassNameW(view, cls, _countof(cls)) || wcscmp(cls, L"PlutoHost") ||
        !IsWindowVisible(view) || IsIconic(view)) {
        // The window disappears before process teardown finishes. Keep the
        // short-lived evidence through that gap, never across a focus change
        // to another window while the preview is still visible.
        if (!gesture.Recent(GetTickCount64()) || IsWindowVisible(gesture.Owner()))
            gesture.Observe(nullptr, false, false, false, false, 0);
        return false;
    }
    auto down = [](int vk) { return GetAsyncKeyState(vk) < 0; };
    const bool mouse = down(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON);
    bool key = false, match = false;
    for (const auto& b : bindings) {
        UINT alternate = b.vk >= '0' && b.vk <= '9' ? VK_NUMPAD0 + b.vk - '0' :
            b.vk == VK_OEM_PLUS ? VK_ADD : b.vk == VK_OEM_MINUS ? VK_SUBTRACT : 0;
        if (!down(b.vk) && (!alternate || !down(alternate))) continue;
        key = true;
        match |= keys::Match(b, {b.vk, down(VK_CONTROL), down(VK_SHIFT), down(VK_MENU)});
    }
    bool hit = false;
    if (mouse || gesture.Tracking()) {
        HWND title = FindWindowExW(view, nullptr, L"PlutoTitle", nullptr);
        RECT rect{};
        POINT pt{};
        if (title && GetWindowRect(title, &rect) && GetCursorPos(&pt) &&
            PtInRect(&rect, pt)) {
            HWND hitWindow = WindowFromPoint(pt);
            if (hitWindow != title && !IsChild(title, hitWindow)) {
                gesture.Observe(view, key, match, mouse, false, GetTickCount64());
                return true;
            }
            const float scale = float(GetDpiForWindow(title)) / 96.f;
            hit = IsolatedEditHit(rect, pt, scale);
        }
    }
    gesture.Observe(view, key, match, mouse, hit, GetTickCount64());
    return true;
}

DWORD Launch(const Staging& stage, const Active& r, const std::wstring& exe) {
    // No component needs to launch child processes from protected view.
    Handle job(CreateJobObjectW(nullptr, nullptr));
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = SIZE_T(2) << 30;
    if (!job.valid() || !SetInformationJobObject(job.h, JobObjectExtendedLimitInformation, &limits, sizeof limits)) return GetLastError();
    SECURITY_CAPABILITIES caps{};
    caps.AppContainerSid = stage.sid;
    DWORD child = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    Attributes attr;
    if (!attr.Init(3) || !attr.Add(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, caps) ||
        !attr.Add(PROC_THREAD_ATTRIBUTE_JOB_LIST, job.h) ||
        !attr.Add(PROC_THREAD_ATTRIBUTE_CHILD_PROCESS_POLICY, child)) return GetLastError();
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = attr.list;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = L"\"" + exe + L"\" --protected-worker \"" + stage.input + L"\"";
    if (r->passive) cmd += L" --passive";
    if (r->test) cmd += L" --test";
    // The build and resident environments may contain unrelated secrets.
    std::wstring env;
    for (auto key : {L"APPDATA", L"LOCALAPPDATA", L"ProgramData", L"PUBLIC", L"SystemDrive", L"SystemRoot",
                     L"TEMP", L"TMP", L"USERPROFILE", L"WINDIR"}) {
        wchar_t value[32768];
        DWORD len = GetEnvironmentVariableW(key, value, _countof(value));
        if (len && len < _countof(value)) env += std::wstring(key) + L"=" + value + L'\0';
    }
    // The isolated registry view cannot reliably read HKCU\\...\\DWM.
    // Supply just the current caption colour, never the parent environment.
    if (!CategoryOn(L"Office")) env += std::wstring(L"PLUTO_OFFICE_OFF=1") + L'\0';
    if (!stage.engineDir.empty()) env += L"PLUTO_ENGINE_ROOT=" + stage.engineDir + L'\0';
    auto bindings = keys::Get(L"quick_edit");
    std::wstring shortcut;
    for (const auto& combo : bindings) {
        if (!shortcut.empty()) shortcut += L" / ";
        shortcut += keys::Canonical(combo);
    }
    if (shortcut.empty()) shortcut = L"none";
    if (shortcut.size() >= 2048) { shortcut = L"none"; bindings.clear(); }
    env += L"PLUTO_EDIT_KEYS=" + shortcut + L'\0';
    if (WIN32_FILE_ATTRIBUTE_DATA t{}; GetFileAttributesExW(r->path.c_str(), GetFileExInfoStandard, &t))
        env += Format(L"PLUTO_FILE_TIMES=%llu %llu", (unsigned long long)t.ftCreationTime.dwHighDateTime << 32 | t.ftCreationTime.dwLowDateTime,
                      (unsigned long long)t.ftLastWriteTime.dwHighDateTime << 32 | t.ftLastWriteTime.dwLowDateTime) + L'\0';
    env += Format(L"PLUTO_BOOK=%d %d", int(places::On()), places::Get(r->path)) + L'\0';
    UINT32 accent = 0;
    if (ui::AccentTitleBars(&accent)) env += Format(L"PLUTO_CAPTION_RGB=%06X", accent) + L'\0';
    if (r->cancelled) return ERROR_CANCELLED;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                        env.data(), stage.dir.c_str(), &si.StartupInfo, &pi)) return GetLastError();
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess);
    if (r->receiver) PostMessageW(r->receiver, kOpened, r->generation, pi.dwProcessId);
    auto start = GetTickCount64();
    EditGesture gesture;
    ULONGLONG asked = 0;
    for (;;) {
        bool active = r->receiver && !r->sequence && ObserveEdit(pi.dwProcessId, bindings, gesture);
        DWORD status = WaitForSingleObject(process.h, active ? 12 : 50);
        if (status == WAIT_OBJECT_0) {
            DWORD exit = 1;
            if (!GetExitCodeProcess(process.h, &exit)) return GetLastError();
            r->verifiedEdit = exit == kEdit && gesture.Recent(GetTickCount64());
            return exit == STILL_ACTIVE ? ERROR_PROCESS_ABORTED : exit;
        }
        // Asked to go away while a page is to be remembered: let it close by itself, so that it can say where it was.
        if (status == WAIT_TIMEOUT && r->cancelled && !asked && places::On()) {
            asked = GetTickCount64();
            EnumWindows([](HWND w, LPARAM pid) {
                DWORD owner{};
                wchar_t cls[32]{};
                if (GetWindowThreadProcessId(w, &owner) && owner == DWORD(pid) && GetClassNameW(w, cls, _countof(cls)) && !wcscmp(cls, L"PlutoHost")) PostMessageW(w, WM_CLOSE, 0, 0);
                return TRUE;
            }, LPARAM(pi.dwProcessId));
            continue;
        }
        if (asked && status == WAIT_TIMEOUT && GetTickCount64() - asked < 250) continue;
        if (status != WAIT_TIMEOUT || r->cancelled || (r->test && GetTickCount64() - start > 45000)) {
            TerminateJobObject(job.h, ERROR_CANCELLED);
            WaitForSingleObject(process.h, 3000);
            return r->cancelled ? ERROR_CANCELLED : ERROR_TIMEOUT;
        }
    }
}

} // namespace

bool Required(const std::wstring& path) {
    // Preserve a stricter policy explicitly selected in 1.0.1 on upgrade.
    if (CfgStr(L"preview.protection", L"downloads") == L"all") return true;
    if (path.starts_with(L"\\\\")) return true;
    Handle mark(CreateFileW((path + L":Zone.Identifier").c_str(), 0,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr));
    if (mark.valid()) return true;
    const auto e = GetLastError();
    return e != ERROR_FILE_NOT_FOUND && e != ERROR_PATH_NOT_FOUND && e != ERROR_INVALID_NAME;
}

DWORD Run(const Active& r) {
    if (r->cancelled) return ERROR_CANCELLED;
    const auto& path = r->path;
    // A private copy is never a directory traversal or a network operation.
    const bool local = path.size() > 3 && path[1] == L':' && path[2] == L'\\' &&
                       path.find(L':', 2) == std::wstring::npos && path.find(L'"') == std::wstring::npos;
    if (path.starts_with(L"\\\\") || (local && GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_REMOTE)) return ERROR_BAD_NETPATH;
    if (!local) return ERROR_NOT_SUPPORTED;
    Handle source(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                              FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!source.valid()) return GetLastError();
    BY_HANDLE_FILE_INFORMATION info{};
    if (GetFileType(source.h) != FILE_TYPE_DISK || !GetFileInformationByHandle(source.h, &info) ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_NOT_SUPPORTED;

    auto name = path.substr(path.find_last_of(L'\\') + 1);
    if (name.empty() || name == L"." || name == L".." || name.find(L'/') != std::wstring::npos) return ERROR_BAD_PATHNAME;
    Staging stage;
    if (!stage.Init()) return ERROR_ACCESS_DENIED;
    if (r->test && !stage.MakePrivateProbe()) return 47;
    // The private folder's path is longer than many originals'. A long name is shortened, its extension stays.
    const auto room = MAX_PATH - 1 - (stage.dir + L"\\input\\").size();
    if (name.size() > room) {
        const auto dot = name.find_last_of(L'.');
        const auto tail = dot == std::wstring::npos || name.size() - dot > 16 ? std::wstring() : name.substr(dot);
        name.resize(room - tail.size() - 1);
        if (IS_HIGH_SURROGATE(name.back())) name.pop_back();
        name += L"…" + tail;
    }
    stage.input = stage.dir + L"\\input\\" + name;
    DWORD err = 0;
    if (r->sequence) {
        // Only a coordinator-confirmed request may include matching frames.
        // Rebuild the manifest here from names in the original directory.
        auto seq = DetectSequence(path, true);
        if (!seq) return ERROR_NOT_FOUND;
        // The isolated player cannot spawn a converter. Avoid copying an
        // entire sequence only to show a fallback file card.
        if (!IsWicSequenceExt(seq->ext)) return ERROR_NOT_CAPABLE;
        if (seq->count > 10000) return ERROR_FILE_TOO_LARGE;
        auto localFiles = std::make_shared<std::vector<std::wstring>>();
        for (const auto& frame : *seq->files) {
            if (r->cancelled) return ERROR_CANCELLED;
            auto leaf = frame.substr(frame.find_last_of(L'\\') + 1);
            if (leaf.empty() || leaf.find_first_of(L":/\r\n") != std::wstring::npos) return ERROR_BAD_PATHNAME;
            Handle in(CreateFileW(frame.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!in.valid()) return GetLastError();
            BY_HANDLE_FILE_INFORMATION fi{};
            if (GetFileType(in.h) != FILE_TYPE_DISK || !GetFileInformationByHandle(in.h, &fi) ||
                (fi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)))
                return ERROR_NOT_SUPPORTED;
            localFiles->push_back(stage.dir + L"\\input\\" + leaf);
            if (auto error = stage.Copy(in.h, localFiles->back(), r)) return error;
        }
        SequenceInfo isolated = *seq;
        isolated.files = localFiles;
        stage.input = stage.dir + L"\\input\\Frames.gseq";
        auto data = EncodeSequenceList(isolated);
        PSECURITY_DESCRIPTOR acl = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(stage.inputAcl.c_str(), SDDL_REVISION_1, &acl, nullptr))
            return ERROR_ACCESS_DENIED;
        SECURITY_ATTRIBUTES sa{sizeof sa, acl, FALSE};
        Handle manifest(CreateFileW(stage.input.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr));
        LocalFree(acl);
        if (!manifest.valid()) return GetLastError();
        stage.created.push_back(stage.input);
        DWORD done = 0;
        if (!WriteFile(manifest.h, data.data(), DWORD(data.size()), &done, nullptr) || done != data.size()) return ERROR_WRITE_FAULT;
    } else err = stage.Copy(source.h, stage.input, r);
    if (err) return err;
    const auto kind = qa::KindOfName(name.c_str());
    const auto ext = ToLower(name.substr(name.find_last_of(L'.') + 1));
    // Pictures need the media engine when Windows' decoder doesn't take them, or may not have the codec.
    const bool pdf = Lists(L"docs.pdf", ext) || kind == qa::kPdf;
    const bool still = Lists(L"media.still", ext) && (!Lists(L"image.wic", ext) || ExtIn(ext, {L"dds", L"heic", L"heif", L"avif", L"jxl"}));
    bool video = kind == qa::kVideo || Lists(L"media.video", ext);
    if (ExtIn(ext, {L"ts", L"mts", L"tsv"})) {
        // The extension alone misclassifies marked source files and recorder
        // streams. Inspect only the immutable snapshot on this worker thread.
        FileInfo file{};
        if (MakeFileInfo(stage.input, file)) {
            ProbeAmbiguousType(file);
            if (file.content != FileInfo::Content::Unknown)
                video = file.content == FileInfo::Content::Transport;
        }
    }
    const wchar_t* lib = pdf ? L"pdfium.dll" :
        kind == qa::kAudio || video || still || Lists(L"media.audio", ext)
        ? L"libmpv-2.dll" : nullptr;
    if (lib && !r->sequence) {
        Handle file(CreateFileW((ExeDir() + L"\\" + lib).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.valid()) return GetLastError();
        if (r->receiver) {
            // Alternating PDFs and movies must not recopy the large media DLL
            // every time. Each slot still validates identity and resets both ACLs.
            static thread_local EngineSlot pages, media;
            err = (pdf ? pages : media).Prepare(stage, file.h, lib, r);
        } else err = stage.Copy(file.h, stage.dir + L"\\" + lib, r, false);
        if (err) return err;
    }
    const auto exe = ExeDir() + L"\\Pluto.exe";
    DWORD result = Launch(stage, r, exe);
    // A book's page and its check box: numbers only, and only about this file. A hostile document could at worst
    // choose its own page or flip the check box.
    places::End end{};
    bool on = false;
    int place = 0;
    if (places::Unpack(result, end, on, place)) {
        if (r->test) Out(L"book page = %d, remembered = %d", place + 1, int(on));
        else {
            if (on != places::On()) places::Turn(on);
            places::Put(path, place);
        }
        result = end == places::End::Next ? kNext : end == places::End::Previous ? kPrevious : ERROR_SUCCESS;
    }
    if ((result == kEdit || result == kOpen || result == kOpenWith) && !r->cancelled) {
        // The original handle is still open, but another program can rename
        // it and put something else at the same path during the preview.
        Handle current(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr));
        BY_HANDLE_FILE_INFORMATION check{};
        if (!current.valid() || !GetFileInformationByHandle(current.h, &check) ||
            check.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT) ||
            check.dwVolumeSerialNumber != info.dwVolumeSerialNumber || check.nFileIndexHigh != info.nFileIndexHigh ||
            check.nFileIndexLow != info.nFileIndexLow || check.nFileSizeHigh != info.nFileSizeHigh ||
            check.nFileSizeLow != info.nFileSizeLow || CompareFileTime(&check.ftLastWriteTime, &info.ftLastWriteTime))
            return ERROR_FILE_INVALID;
    }
    return result;
}

int Child(HINSTANCE inst, const std::wstring& input, bool passive, bool test) {
    if (!Restricted() || !SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_APPLICATION_DIR))
        return ERROR_ACCESS_DENIED;
    if (test) {
        Handle read(CreateFileW(input.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (!read.valid()) return 41;
        Handle write(CreateFileW(input.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (write.valid() || GetLastError() != ERROR_ACCESS_DENIED) return 42;
        Handle other(CreateFileW(L"private.txt", GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr));
        if (other.valid() || GetLastError() != ERROR_ACCESS_DENIED) return 43;
    }
    // The read-only engine lives outside the document directory. Only this
    // isolated process ever changes its library root, before starting threads.
    wchar_t dir[32768];
    DWORD length = GetCurrentDirectoryW(_countof(dir), dir);
    if (!length || length >= _countof(dir)) return ERROR_BAD_PATHNAME;
    wchar_t engine[32768];
    DWORD count = GetEnvironmentVariableW(L"PLUTO_ENGINE_ROOT", engine, _countof(engine));
    if (count >= _countof(engine)) return ERROR_BAD_PATHNAME;
    SetIsolatedEngineDir(count ? engine : dir);
    wchar_t binding[2048]{};
    count = GetEnvironmentVariableW(L"PLUTO_EDIT_KEYS", binding, _countof(binding));
    if (count && count < _countof(binding)) keys::SetIsolatedEditKeys(binding);
    RestrictPreviewCategories(!GetEnvironmentVariableW(L"PLUTO_OFFICE_OFF", nullptr, 0));
    if (FAILED(OleInitialize(nullptr))) return 44;
    RegisterAllPreviewers();
    static PreviewHost host;
    host.readOnlyPreview = true;
    wchar_t book[32]{};
    int on = 0;
    if (GetEnvironmentVariableW(L"PLUTO_BOOK", book, _countof(book)) && swscanf_s(book, L"%d %d", &on, &host.book.at) == 2) host.book.on = on == 1;
    static const auto leave = [](places::End end, DWORD plain) {
        const int at = host.book.seen ? host.book.at : host.CurrentPlace();
        PostQuitMessage(int(at < 0 ? plain : places::Pack(end, host.book.on, at)));
    };
    using Intent = PreviewHost::Intent;
    host.onIntent = [](Intent request) {
        switch (request) {
        case Intent::Previous: leave(places::End::Previous, kPrevious); break;
        case Intent::Next: leave(places::End::Next, kNext); break;
        case Intent::Edit: {
            // Let the coordinator finish observing a release before this
            // top-level window vanishes. Do not block dispatch or teardown.
            static UINT_PTR pending{};
            if (!pending) {
                pending = SetTimer(nullptr, 0, 60, [](HWND, UINT, UINT_PTR timer, DWORD) {
                    KillTimer(nullptr, timer);
                    PostQuitMessage(kEdit);
                });
                if (!pending) PostQuitMessage(kEdit);
            }
            break;
        }
        case Intent::Sequence: PostQuitMessage(kSequence); break;
        case Intent::Open: PostQuitMessage(kOpen); break;
        case Intent::OpenWith: PostQuitMessage(kOpenWith); break;
        case Intent::Reveal: PostQuitMessage(kReveal); break;
        }
    };
    if (!host.Create(inst, test)) return 45;
    host.onVisibility = [](bool shown) { if (!shown) leave(places::End::Closed, 0); };
    if (test) host.onReady = [] {
        const auto& name = host.CurrentPreviewerName();
        if (name.empty() || name == L"core.info" || name == L"files.info") PostQuitMessage(46);
        else leave(places::End::Closed, 0);
    };
    host.Show({input}, 0, nullptr, !passive && !test);
    int code = RunLoop();
    host.Destroy();
    OleUninitialize();
    ExitProcess(code);
}
} // namespace glimpse::app::protected_view
