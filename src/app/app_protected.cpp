// The preview supervisor creates an ephemeral AppContainer SID, a private read-only view
// of one document, and a job that cannot outlive the broker. Never add ACEs
// to originals or their directories. No upward IPC, inherited handles,
// network capabilities, parent environment, or fallback on sandbox failure.
#include "app/app_protected.h"
#include "app/app.h"
#include "core/config.h"
#include "core/quick_actions.h"
#include "core/host.h"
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
    std::wstring dir, input, profile, ownerAcl, inputAcl;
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
    DWORD Copy(HANDLE source, const std::wstring& dest, const Active& r) {
        LARGE_INTEGER sz{};
        if (!GetFileSizeEx(source, &sz)) return GetLastError();
        if (sz.QuadPart < 0 || sz.QuadPart > (1ll << 30)) return ERROR_FILE_TOO_LARGE;
        PSECURITY_DESCRIPTOR doc = nullptr;
        if (dest == input && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
            inputAcl.c_str(), SDDL_REVISION_1, &doc, nullptr)) return ERROR_ACCESS_DENIED;
        SECURITY_ATTRIBUTES sa{sizeof sa, doc, FALSE};
        Handle out(CreateFileW(dest.c_str(), GENERIC_WRITE, 0, doc ? &sa : nullptr, CREATE_NEW,
                               FILE_ATTRIBUTE_TEMPORARY | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED, nullptr));
        if (doc) LocalFree(doc);
        if (!out.valid()) return GetLastError();
        created.push_back(dest);
        std::vector<BYTE> data(256 * 1024);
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
    if (r->cancelled) return ERROR_CANCELLED;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                        env.data(), stage.dir.c_str(), &si.StartupInfo, &pi)) return GetLastError();
    CloseHandle(pi.hThread);
    Handle process(pi.hProcess);
    if (r->receiver) PostMessageW(r->receiver, kOpened, r->generation, pi.dwProcessId);
    auto start = GetTickCount64();
    for (;;) {
        DWORD status = WaitForSingleObject(process.h, 75);
        if (status == WAIT_OBJECT_0) {
            DWORD exit = 1;
            return GetExitCodeProcess(process.h, &exit) ? exit : GetLastError();
        }
        if (status != WAIT_TIMEOUT || r->cancelled || (r->test && GetTickCount64() - start > 45000)) {
            TerminateJobObject(job.h, ERROR_CANCELLED);
            WaitForSingleObject(process.h, 3000);
            return r->cancelled ? ERROR_CANCELLED : ERROR_TIMEOUT;
        }
    }
}

} // namespace

bool Required(const std::wstring& path) {
    if (CfgStr(L"preview.protection", L"downloads") == L"all") return true;
    if (path.starts_with(L"\\\\")) return true;
    Handle mark(CreateFileW((path + L":Zone.Identifier").c_str(), GENERIC_READ,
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
    if (!local || GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_REMOTE) return ERROR_NOT_SUPPORTED;
    Handle source(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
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
    stage.input = stage.dir + L"\\input\\" + name;
    DWORD err = stage.Copy(source.h, stage.input, r);
    if (err) return err;
    const auto kind = qa::KindOfName(name.c_str());
    const auto ext = ToLower(name.substr(name.find_last_of(L'.') + 1));
    const wchar_t* lib = kind == qa::kPdf ? L"pdfium.dll" :
        kind == qa::kAudio || kind == qa::kVideo || ext == L"exr" || ext == L"dpx" || ext == L"hdr"
        ? L"libmpv-2.dll" : nullptr;
    if (lib) {
        Handle file(CreateFileW((ExeDir() + L"\\" + lib).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        if (!file.valid()) return GetLastError();
        err = stage.Copy(file.h, stage.dir + L"\\" + lib, r);
        if (err) return err;
    }
    const auto exe = ExeDir() + L"\\Pluto.exe";
    return Launch(stage, r, exe);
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
    SetIsolatedEngineDir(dir);
    if (FAILED(OleInitialize(nullptr))) return 44;
    RegisterAllPreviewers();
    static PreviewHost host;
    host.readOnlyPreview = true;
    if (!host.Create(inst, test)) return 45;
    host.onVisibility = [](bool shown) { if (!shown) PostQuitMessage(0); };
    if (test) host.onReady = [] {
        const auto& name = host.CurrentPreviewerName();
        PostQuitMessage(name.empty() || name == L"core.info" || name == L"files.info" ? 46 : 0);
    };
    host.Show({input}, 0, nullptr, !passive && !test);
    int code = RunLoop();
    host.Destroy();
    OleUninitialize();
    ExitProcess(code);
}
} // namespace glimpse::app::protected_view
