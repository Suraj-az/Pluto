// The preview supervisor creates an ephemeral AppContainer SID, a private read-only copy
// of the document on screen, and a job that cannot outlive the broker. Never add ACEs
// to originals or their directories. No network capabilities, parent environment, or
// fallback on sandbox failure.
// One viewer shows one browsing session: moving on puts the next marked file's copy in its folder
// and takes the last one away. The four inherited handles are all there is between the two sides:
// orders the viewer can only read, a few numbers it can write, and an event each way. The numbers
// say "next", "previous", "drawn" and a book's page. They never name a file or authorize anything.
#include "app/app_protected.h"
#include "app/app.h"
#include "core/config.h"
#include "core/ready.h"
#include "app/app_edit_gesture.h"
#include "core/isolated_edit.h"
#include "core/keymap.h"
#include "core/menu.h"
#include "core/places.h"
#include "core/quick_actions.h"
#include "core/host.h"
#include "core/sequence.h"
#include "core/registry.h"
#include "core/util.h"
#include <sddl.h>
#include <userenv.h>
#include <algorithm>
#include <thread>
#include <vector>
#pragma comment(lib, "userenv.lib")

namespace glimpse::app::protected_view {
namespace {
struct Handle {
    HANDLE h;
    explicit Handle(HANDLE value = nullptr) : h(value) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    ~Handle() { if (valid()) CloseHandle(h); }
    bool valid() const { return h && h != INVALID_HANDLE_VALUE; }
};
struct Staging {
    PSID sid{};
    PSECURITY_DESCRIPTOR sd{};
    std::wstring dir, input, profile, ownerAcl, inputAcl, engineDir;
    std::vector<std::wstring> created;
    struct Document { LONG number; std::wstring dir; std::vector<std::wstring> files; };
    std::vector<Document> documents;   // the last one is on screen
    // A folder of its own for the next document, which the viewer can only read.
    unsigned folderSerial = 0;
    DWORD Next(LONG number) {
        // A cancelled request can reuse its order number while cleanup is
        // still pending. Give each attempt a distinct directory we own.
        ++folderSerial;
        auto folder = dir + L"\\input" + (folderSerial > 1 ? std::to_wstring(folderSerial) : L"");
        SECURITY_ATTRIBUTES sa{sizeof sa, sd, FALSE};
        if (!CreateDirectoryW(folder.c_str(), &sa)) return GetLastError();
        documents.push_back({number, std::move(folder), {}});
        remaining = 1ll << 30;
        return ERROR_SUCCESS;
    }
    static bool Delete(Document& d) {
        while (!d.files.empty()) {
            if (!DeleteFileW(d.files.back().c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return false;   // still being read
            d.files.pop_back();
        }
        return RemoveDirectoryW(d.dir.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
    }
    void DiscardPending(LONG current) {
        // Opening the next source can fail before Next(). Never throw away
        // the current file. Keep busy copies for DropBefore to retry.
        if (!documents.empty() && documents.back().number > current && Delete(documents.back())) documents.pop_back();
    }
    void DropBefore(LONG number) {
        for (size_t i = 0; i < documents.size();)
            if (documents[i].number < number && Delete(documents[i])) documents.erase(documents.begin() + i);
            else ++i;
    }
    ~Staging() {
        // A scanner can still hold a handle just after the child exits. Retry only
        // our tracked files and empty directories, with one budget for the entire
        // stage on the supervisor thread. Never recursively sweep the temp tree.
        for (DWORD delay = 0; !dir.empty() && delay <= 128; delay = delay ? delay * 2 : 8) {
            if (delay) Sleep(delay);
            for (auto& d : documents) if (!d.dir.empty() && Delete(d)) d.dir.clear();
            std::erase_if(created, [](const std::wstring& path) {
                return DeleteFileW(path.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND;
            });
            if (RemoveDirectoryW(dir.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) break;
        }
        if (sd) LocalFree(sd);
        if (sid) FreeSid(sid);
        if (!profile.empty()) DeleteAppContainerProfile(profile.c_str());
    }
    bool NewProfile() {
        GUID g{};
        wchar_t id[48]{};
        if (FAILED(CoCreateGuid(&g)) || !StringFromGUID2(g, id, 48)) return false;
        std::wstring name = L"Pluto.View." + std::wstring(id + 1, 36);
        if (FAILED(CreateAppContainerProfile(name.c_str(), L"Pluto", L"One protected preview", nullptr, 0, &sid))) return false;
        profile = std::move(name);
        return true;
    }
    bool Init() {
        wchar_t tmp[MAX_PATH + 1]{};
        DWORD n = GetTempPathW(MAX_PATH, tmp);
        if (!n || n >= MAX_PATH || (!sid && !NewProfile())) return false;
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
        auto path = tmp + profile;
        if (!CreateDirectoryW(path.c_str(), &sa)) return false;
        dir = path;
        return true;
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
        const DWORD opened = out.valid() ? ERROR_SUCCESS : GetLastError();
        if (doc) LocalFree(doc);
        if (opened) return opened;
        (document ? documents.back().files : created).push_back(dest);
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
// reuse a profile for another session or change the ACL of anything in the installation.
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
        auto target = stage.dir + (wcscmp(name, L"pdfium.dll") ? L".media.engine" : L".pdf.engine");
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
    template<class T> bool Add(DWORD_PTR key, T& value) {   // an array is a list of values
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

// ---- between the two sides (see the top of the file)
struct Order {
    LONG file = 0;                 // counts up. 1 is the file on the command line
    BOOL rest = FALSE;             // no file: close it and hide
    BOOL passive = FALSE, bookOn = FALSE;
    int bookAt = -1, index = 0, count = 0;
    unsigned long long made = 0, saved = 0;
    BOOL over = FALSE, full = FALSE, zoomed = FALSE, sized = FALSE;   // where the preview is on screen already
    RECT rect{};
    BOOL follow = TRUE;
    wchar_t followBinding[256]{};
    wchar_t engine[MAX_PATH]{}, path[MAX_PATH]{};
};
struct Orders { volatile LONG turn; Order order; };   // turn is odd while the order is being written
struct Signs {
    volatile LONG file, ready, shown;     // opened, drawn, on screen
    volatile LONG followFile, followSerial;   // signed file number encodes just on or off
    volatile LONG next, previous;         // how often that was pressed
    volatile LONG sized;                  // the window has a size the user chose
    volatile LONG place, bookOn, placeFile;
};
struct Link {
    Handle orders, signs, call, answer;
    Orders* o = nullptr;
    Signs* s = nullptr;
    ~Link() { if (o) UnmapViewOfFile(o); if (s) UnmapViewOfFile(s); }
    bool Make() {
        orders.h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Orders), nullptr);
        signs.h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(Signs), nullptr);
        call.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        answer.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (orders.h) o = static_cast<Orders*>(MapViewOfFile(orders.h, FILE_MAP_WRITE, 0, 0, 0));
        if (signs.h) s = static_cast<Signs*>(MapViewOfFile(signs.h, FILE_MAP_READ, 0, 0, 0));
        return o && s && call.h && answer.h;
    }
    void Tell(const Order& order) {
        InterlockedIncrement(&o->turn);
        o->order = order;
        InterlockedIncrement(&o->turn);
        SetEvent(call.h);
    }
};

struct Original {   // kept open while its copy is on screen
    Handle file;
    BY_HANDLE_FILE_INFORMATION info{};
    std::wstring path;
};
struct View {
    Staging stage;
    Link link;
    Handle job, process;
    DWORD pid = 0;
    EditGesture gesture;
    std::vector<keys::Combo> bindings;
    std::unique_ptr<Original> original;
    std::vector<std::pair<LONG, std::wstring>> shownFiles;   // for the page a book was left at
    Order order;
    LONG next = 0, previous = 0, shown = 0, placed = 0, followSerial = 0;
    ULONGLONG told = 0;
    bool alone = false;   // this file gets no successor in the same viewer
    ~View() {
        if (!process.valid()) return;
        TerminateJobObject(job.h, ERROR_CANCELLED);
        WaitForSingleObject(process.h, 3000);
    }
    bool Alive() const { return process.valid() && WaitForSingleObject(process.h, 0) == WAIT_TIMEOUT; }
};

void FillFollow(Order& o) {
    o.follow = CfgBool(L"follow_selection", true);
    const auto binding = CfgStr(L"key.view.follow_selection", L"");
    wcscpy_s(o.followBinding, binding.size() < _countof(o.followBinding) ? binding.c_str() : L"none");
}

void Fill(View& v, const Active& r) {
    Order& o = v.order;
    ++o.file;
    o.rest = FALSE;
    FillFollow(o);
    o.passive = r->passive;
    o.bookOn = places::On();
    o.bookAt = places::Get(r->path);
    o.index = r->index;
    o.count = r->count;
    o.made = o.saved = 0;
    if (WIN32_FILE_ATTRIBUTE_DATA t{}; GetFileAttributesExW(r->path.c_str(), GetFileExInfoStandard, &t)) {
        o.made = (unsigned long long)t.ftCreationTime.dwHighDateTime << 32 | t.ftCreationTime.dwLowDateTime;
        o.saved = (unsigned long long)t.ftLastWriteTime.dwHighDateTime << 32 | t.ftLastWriteTime.dwLowDateTime;
    }
    o.over = r->over;
    o.full = r->full;
    o.zoomed = r->zoomed;
    o.sized = r->sized;
    o.rect = r->rect;
    wcscpy_s(o.engine, v.stage.engineDir.c_str());
    wcscpy_s(o.path, v.stage.input.c_str());
    if (v.shownFiles.size() > 8) v.shownFiles.erase(v.shownFiles.begin());
    v.shownFiles.push_back({o.file, r->path});
    v.told = GetTickCount64();
}

// How the user wants previews to look, play and answer to keys. The viewer can't read pluto.ini, and gets nothing else from it.
constexpr const wchar_t* kGiven[] = {L"theme", L"style", L"accent.windows", L"accent", L"animations", L"on_top", L"window.pos", L"window.x", L"window.y",
    L"window.w", L"window.h", L"keep_size", L"fullscreen_video", L"title_details", L"info_panel", L"autoplay", L"volume",
    L"volume.last", L"remember_volume", L"mute", L"loop_short", L"waveform.audio", L"waveform.video", L"spectrogram", L"hwdec", L"software_render",
    L"model.quality", L"json.tree", L"sequence.ram_mb"};

std::wstring GivenSettings() {
    std::wstring all;
    const auto add = [&](const std::wstring& key) {
        const std::wstring v = CfgStr(key.c_str(), L"");
        if (!v.empty() && v.size() < 200 && all.size() < 16000) all += key + L"=" + v + L"\n";
    };
    for (auto* k : kGiven) add(k);
    for (const auto& a : keys::Actions()) if (wcscmp(a.id, L"quick_edit")) add(std::wstring(L"key.") + a.id);   // that one goes by PLUTO_EDIT_KEYS
    return all;
}

void TakeSettings() {
    std::wstring all(32767, L'\0');
    all.resize(GetEnvironmentVariableW(L"PLUTO_SETTINGS", all.data(), DWORD(all.size())));
    for (size_t at = 0, end; (end = all.find(L'\n', at)) != std::wstring::npos; at = end + 1)
        if (const size_t is = all.find(L'=', at); is < end) CfgGiven(all.substr(at, is - at), all.substr(is + 1, end - is - 1));
}

DWORD Launch(View& v, const Active& r) {
    const Staging& stage = v.stage;
    const auto exe = ExeDir() + L"\\Pluto.exe";
    if (!v.link.Make()) return GetLastError();
    // No component needs to launch child processes from protected view.
    v.job.h = CreateJobObjectW(nullptr, nullptr);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
        JOB_OBJECT_LIMIT_ACTIVE_PROCESS | JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    limits.BasicLimitInformation.ActiveProcessLimit = 1;
    limits.ProcessMemoryLimit = SIZE_T(2) << 30;
    if (!v.job.valid() || !SetInformationJobObject(v.job.h, JobObjectExtendedLimitInformation, &limits, sizeof limits)) return GetLastError();
    // Exactly these four, each with only the right it needs.
    Handle given[4];
    const std::pair<HANDLE, DWORD> rights[4] = {{v.link.orders.h, SECTION_MAP_READ}, {v.link.signs.h, SECTION_MAP_READ | SECTION_MAP_WRITE},
                                                {v.link.call.h, SYNCHRONIZE}, {v.link.answer.h, EVENT_MODIFY_STATE}};
    HANDLE list[4]{};
    for (int i = 0; i < 4; ++i) {
        if (!DuplicateHandle(GetCurrentProcess(), rights[i].first, GetCurrentProcess(), &given[i].h, rights[i].second, TRUE, 0)) return GetLastError();
        list[i] = given[i].h;
    }
    SECURITY_CAPABILITIES caps{};
    caps.AppContainerSid = stage.sid;
    DWORD child = PROCESS_CREATION_CHILD_PROCESS_RESTRICTED;
    Attributes attr;
    if (!attr.Init(4) || !attr.Add(PROC_THREAD_ATTRIBUTE_SECURITY_CAPABILITIES, caps) ||
        !attr.Add(PROC_THREAD_ATTRIBUTE_JOB_LIST, v.job.h) ||
        !attr.Add(PROC_THREAD_ATTRIBUTE_HANDLE_LIST, list) ||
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
    if (r->lab && _wgetenv(L"PLUTO_TEST_POSTED_KEYS")) env += std::wstring(L"PLUTO_TEST_POSTED_KEYS=1") + L'\0';
    if (r->test && _wgetenv(L"PLUTO_TEST_ISOLATED_MAIL")) env += std::wstring(L"PLUTO_TEST_ISOLATED_MAIL=1") + L'\0';
    if (r->test && _wgetenv(L"PLUTO_TEST_ISOLATED_WAVE")) env += std::wstring(L"PLUTO_TEST_ISOLATED_WAVE=1") + L'\0';
    if (!CategoryOn(L"Office")) env += std::wstring(L"PLUTO_OFFICE_OFF=1") + L'\0';
    v.bindings = keys::Get(L"quick_edit");
    std::wstring shortcut;
    for (const auto& combo : v.bindings) {
        if (!shortcut.empty()) shortcut += L" / ";
        shortcut += keys::Canonical(combo);
    }
    if (shortcut.empty()) shortcut = L"none";
    if (shortcut.size() >= 2048) { shortcut = L"none"; v.bindings.clear(); }
    env += L"PLUTO_EDIT_KEYS=" + shortcut + L'\0';
    env += Format(L"PLUTO_LINK=%llx %llx %llx %llx", ULONG64(list[0]), ULONG64(list[1]), ULONG64(list[2]), ULONG64(list[3])) + L'\0';
    env += L"PLUTO_SETTINGS=" + GivenSettings() + L'\0';
    // The isolated registry view cannot reliably read HKCU\\...\\DWM.
    // Supply just the current caption colour, never the parent environment.
    UINT32 accent = 0;
    if (ui::AccentTitleBars(&accent)) env += Format(L"PLUTO_CAPTION_RGB=%06X", accent) + L'\0';
    Fill(v, r);
    v.link.Tell(v.order);
    if (r->cancelled) return ERROR_CANCELLED;
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE,
                        CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT,
                        env.data(), stage.dir.c_str(), &si.StartupInfo, &pi)) return GetLastError();
    CloseHandle(pi.hThread);
    v.process.h = pi.hProcess;
    v.pid = pi.dwProcessId;
    if (r->receiver) PostMessageW(r->receiver, kOpened, r->generation, pi.dwProcessId);
    return ERROR_SUCCESS;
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

namespace {
// Copies r's file into the viewer's folder, and the engine it needs.
DWORD Prepare(const Active& r, Staging& stage, LONG number, Original& original) {
    if (r->cancelled) return ERROR_CANCELLED;
    const auto& path = r->path;
    // A private copy is never a directory traversal or a network operation.
    const bool local = path.size() > 3 && path[1] == L':' && path[2] == L'\\' &&
                       path.find(L':', 2) == std::wstring::npos && path.find(L'"') == std::wstring::npos;
    if (path.starts_with(L"\\\\") || (local && GetDriveTypeW(path.substr(0, 3).c_str()) == DRIVE_REMOTE)) return ERROR_BAD_NETPATH;
    if (!local) return ERROR_NOT_SUPPORTED;
    Handle& source = original.file;
    BY_HANDLE_FILE_INFORMATION& info = original.info;
    original.path = path;
    source.h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (!source.valid()) {
        const DWORD error = GetLastError();
        LogError(L"protected viewer: source open failed (%lu)", error);
        return error;
    }
    if (GetFileType(source.h) != FILE_TYPE_DISK || !GetFileInformationByHandle(source.h, &info) ||
        info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) return ERROR_NOT_SUPPORTED;

    auto name = path.substr(path.find_last_of(L'\\') + 1);
    if (name.empty() || name == L"." || name == L".." || name.find(L'/') != std::wstring::npos) return ERROR_BAD_PATHNAME;
    if (DWORD error = stage.Next(number)) return error;
    const auto folder = stage.documents.back().dir + L"\\";
    // The private folder's path is longer than many originals'. A long name is shortened, its extension stays.
    if (folder.size() + 20 >= MAX_PATH) return ERROR_FILENAME_EXCED_RANGE;
    const auto room = MAX_PATH - 1 - folder.size();
    if (name.size() > room) {
        const auto dot = name.find_last_of(L'.');
        const auto tail = dot == std::wstring::npos || name.size() - dot > 16 ? std::wstring() : name.substr(dot);
        name.resize(room - tail.size() - 1);
        if (IS_HIGH_SURROGATE(name.back())) name.pop_back();
        name += L"…" + tail;
    }
    stage.input = folder + name;
    DWORD err = 0;
    if (r->sequence) {
        // Only a coordinator-confirmed request may include matching frames.
        // Rebuild the manifest here from names in the original directory.
        auto seq = DetectSequence(path, true);
        if (!seq) return ERROR_NOT_FOUND;
        // The isolated player cannot spawn a converter. Avoid copying an
        // entire sequence only to show a fallback file card.
        bool native = IsWicSequenceExt(seq->ext);
#if defined(GLIMPSE_WITH_IMAGE) && defined(GLIMPSE_WITH_PROJECT) && defined(GLIMPSE_WITH_MEDIA)
        if (seq->ext == L"exr") {
            // Check only the signature on the already opened handle. All parsing
            // stays in the isolated viewer, which cannot start an external decoder.
            DWORD magic = 0, got = 0;
            native = ReadFile(source.h, &magic, sizeof magic, &got, nullptr) && got == sizeof magic && magic == 20000630;
        }
#endif
        if (!native) return ERROR_NOT_CAPABLE;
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
            localFiles->push_back(folder + leaf);
            if (auto error = stage.Copy(in.h, localFiles->back(), r)) return error;
        }
        SequenceInfo isolated = *seq;
        isolated.files = localFiles;
        stage.input = folder + L"Frames.gseq";
        auto data = EncodeSequenceList(isolated);
        PSECURITY_DESCRIPTOR acl = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(stage.inputAcl.c_str(), SDDL_REVISION_1, &acl, nullptr))
            return ERROR_ACCESS_DENIED;
        SECURITY_ATTRIBUTES sa{sizeof sa, acl, FALSE};
        Handle manifest(CreateFileW(stage.input.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr));
        LocalFree(acl);
        if (!manifest.valid()) return GetLastError();
        stage.documents.back().files.push_back(stage.input);
        DWORD done = 0;
        if (!WriteFile(manifest.h, data.data(), DWORD(data.size()), &done, nullptr) || done != data.size()) return ERROR_WRITE_FAULT;
    } else err = stage.Copy(source.h, stage.input, r);
    if (err) return err;
    const auto kind = qa::KindOfName(name.c_str());
    const auto ext = ToLower(name.substr(name.find_last_of(L'.') + 1));
    // The mail reader can open a PDF in memory. Give the isolated child
    // the same read-only engine as a standalone PDF, without parsing any
    // message in this supervisor or loading the DLL until a part is opened.
    const bool mail = ExtIn(ext, {L"eml", L"msg"}) && Lists(L"docs.pdf", L"pdf");
    const bool pdf = mail || Lists(L"docs.pdf", ext) || kind == qa::kPdf;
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
        // A missing optional engine must not prevent reading the message.
        if (!file.valid()) return mail ? ERROR_SUCCESS : GetLastError();
        if (r->receiver) {
            // Alternating PDFs and movies must not recopy the large media DLL
            // every time. Each slot still validates identity and resets both ACLs.
            static thread_local EngineSlot pages, media;
            err = (pdf ? pages : media).Prepare(stage, file.h, lib, r);
        } else err = stage.Copy(file.h, stage.dir + L"\\" + lib, r, false);
        if (err) return err;
    }
    return ERROR_SUCCESS;
}

// The page a book was left at and its check box: numbers only, and only about a file this viewer was given. A hostile
// document could at worst choose its own page or flip the check box.
void KeepPlace(const std::wstring& path, bool on, int place) {
    if (place < 0 || place > int(places::kMost)) return;
    if (on != places::On()) places::Turn(on);
    places::Put(path, place);
}

// The viewer asked for another file. Only while it is in front and the user is at the keyboard or mouse, as that is how it is asked.
bool Asked(const View& v) {
    DWORD owner{};
    LASTINPUTINFO last{sizeof last};
    return GetWindowThreadProcessId(GetForegroundWindow(), &owner) && owner == v.pid && GetLastInputInfo(&last) && GetTickCount() - last.dwTime < 2000;
}

DWORD Ended(View& v, const Active& r, DWORD result) {
    r->verifiedEdit = result == kEdit && v.gesture.Recent(GetTickCount64());
    if (result == STILL_ACTIVE) return ERROR_PROCESS_ABORTED;
    places::End end{};
    bool on = false;
    int place = 0;
    if (places::Unpack(result, end, on, place)) {
        if (r->test) Out(L"book page = %d, remembered = %d", place + 1, int(on));
        else KeepPlace(r->path, on, place);
        result = ERROR_SUCCESS;
    }
    if ((result == kEdit || result == kOpen || result == kOpenWith) && !r->cancelled) {
        // The original handle is still open, but another program can rename
        // it and put something else at the same path during the preview.
        const auto& info = v.original->info;
        Handle current(CreateFileW(r->path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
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

bool Known(DWORD code) {
    places::End end{};
    bool on = false;
    int place = 0;
    return !code || (code >= kEdit && code <= kReveal) || places::Unpack(code, end, on, place);
}
} // namespace

// The preview queue can create an empty identity between sessions. It has never
// had a process, file, engine directory or handles. A used identity never comes back.
static std::unique_ptr<View> nextViewer;

void Session::PrepareNext() {
    if (nextViewer || !KeepReady() || !MemoryNow().roomy || OnConstrainedPower()) return;
    auto spare = std::make_unique<View>();
    if (spare->stage.NewProfile()) nextViewer = std::move(spare);
}
void Session::ReleaseNext() { nextViewer.reset(); }

struct Session::Work {
    Session& s;
    std::unique_ptr<View> view, leaving;   // leaving: the last viewer, on screen until the new one is
    Active cur;
    ULONGLONG left = 0, resting = 0, began = GetTickCount64();
    bool again = false;

    void Finish(DWORD code) {
        if (!cur) return;
        cur->result = code;
        if (!cur->cancelled && cur->receiver) PostMessageW(cur->receiver, kFinished, cur->generation, 0);
        cur.reset();
    }
    DWORD Open(const Active& r) {
        if (r->cancelled) return ERROR_CANCELLED;
        const double start = NowMs();
        // Someone who asked for a viewer for every file (1.0.1) keeps one per file.
        const bool alone = r->sequence || r->test || CfgStr(L"preview.protection", L"downloads") == L"all";
        auto original = std::make_unique<Original>();
        if (view && !alone && !view->alone && view->Alive()) {
            if (const DWORD err = Prepare(r, view->stage, view->order.file + 1, *original)) {
                view->stage.DiscardPending(view->order.file);
                return err;
            }
            if (r->cancelled) { view->stage.DiscardPending(view->order.file); return ERROR_CANCELLED; }
            view->original = std::move(original);
            view->gesture = {};
            Fill(*view, r);
            view->link.Tell(view->order);
            LogDebug(L"protected viewer: reuse, stage %.1f ms", NowMs() - start);
            return ERROR_SUCCESS;
        }
        const bool prepared = s.id && nextViewer != nullptr;
        auto fresh = prepared ? std::move(nextViewer) : std::make_unique<View>();
        fresh->alone = alone;
        if (!fresh->stage.Init()) return ERROR_ACCESS_DENIED;
        const double initialized = NowMs();
        if (r->cancelled) return ERROR_CANCELLED;
        if (r->test && !fresh->stage.MakePrivateProbe()) return 47;
        if (const DWORD err = Prepare(r, fresh->stage, 1, *original)) return err;
        fresh->original = std::move(original);
        if (r->cancelled) return ERROR_CANCELLED;
        const double staged = NowMs();
        if (const DWORD err = Launch(*fresh, r)) return err;
        LogDebug(L"protected viewer: prepared=%d init=%.1f stage=%.1f launch=%.1f ms",
                 int(prepared), initialized - start, staged - initialized, NowMs() - staged);
        if (view) { leaving = std::move(view); left = GetTickCount64(); }
        view = std::move(fresh);
        return ERROR_SUCCESS;
    }
    void Listen() {
        View& v = *view;
        const Signs& n = *v.link.s;
        const LONG next = n.next, previous = n.previous, shown = n.shown;
        constexpr int limit = PreviewHost::kMaxStepBatch;
        const LONG by = LONG(std::clamp<int64_t>((int64_t(next) - v.next) - (int64_t(previous) - v.previous), -limit, limit));
        v.next = next;
        v.previous = previous;
        if (by && cur && cur->receiver && (cur->lab || Asked(v))) PostMessageW(cur->receiver, kMove, cur->generation, by);
        if (const LONG serial = n.followSerial; serial != v.followSerial) {
            v.followSerial = serial;
            const LONG file = n.followFile;
            // A renderer cannot send an arbitrary setting. Only accept this
            // choice from the visible, current file after foreground input.
            if (cur && cur->receiver && !cur->cancelled && shown == v.order.file &&
                (file == shown || file == -shown) && (cur->lab || Asked(v)))
                PostMessageW(cur->receiver, kFollow, cur->generation, file > 0);
            else
                s.SyncFollow();   // restore the authoritative value
        }
        s.sized = n.sized != 0;
        if (shown != v.shown) {
            v.shown = shown;
            if (shown == v.order.file) {
                leaving.reset();
                if (cur && cur->receiver) PostMessageW(cur->receiver, kShown, cur->generation, 0);
            }
        }
        if (const LONG file = n.placeFile; file != v.placed) {
            v.placed = file;
            for (auto& f : v.shownFiles) if (f.first == file) KeepPlace(f.second, n.bookOn != 0, n.place);
        }
        v.stage.DropBefore(std::min<LONG>(LONG(n.file), v.order.file));
    }
    // Asked to go away while a page is to be remembered: let it close by itself, so that it can say where it was.
    void Goodbye() {
        if (!view || !cur || !places::On() || !view->Alive()) return;
        EnumWindows([](HWND w, LPARAM pid) {
            DWORD owner{};
            wchar_t cls[32]{};
            if (GetWindowThreadProcessId(w, &owner) && owner == DWORD(pid) && GetClassNameW(w, cls, _countof(cls)) && !wcscmp(cls, L"PlutoHost")) PostMessageW(w, WM_CLOSE, 0, 0);
            return TRUE;
        }, LPARAM(view->pid));
        DWORD code = 0;
        if (WaitForSingleObject(view->process.h, 250) == WAIT_OBJECT_0 && GetExitCodeProcess(view->process.h, &code)) Ended(*view, cur, code);
    }
    void Loop() {
        for (;;) {
            if (s.Closed()) { Goodbye(); s.End(true); return; }
            const auto now = GetTickCount64();
            // A superseded frame gets at most one display interval to finish.
            // Don't make a held arrow wait 100 ms per outdated request.
            const bool busy = view && cur && view->link.s->ready != view->order.file &&
                              now - view->told < (cur->cancelled ? 16u : 100u) && view->Alive();
            Active r;
            bool rest = false;
            int index = 0, count = 0;
            const bool placed = s.Take(!busy, r, rest, index, count);
            if (r) {
                cur = r;
                again = false;
                resting = 0;
                const DWORD err = Open(r);
                if (err == ERROR_CANCELLED) cur.reset();   // the user moved on, or closed the preview
                else if (err) Finish(err);   // what is on screen stays until the coordinator says why there is no preview
                continue;
            }
            if (!view) { if (s.End(false)) return; continue; }
            const bool syncFollow = s.followChanged_.exchange(false);
            if (rest && !resting) {
                resting = now;
                cur.reset();
                ++view->order.file;
                view->order.rest = TRUE;
                view->link.Tell(view->order);
            } else if ((placed || syncFollow) && cur) {
                if (syncFollow) FillFollow(view->order);
                if (placed) {
                    view->order.index = index;
                    view->order.count = count;
                }
                view->link.Tell(view->order);
            }
            constexpr ULONGLONG restLimit = 120000;
            if (resting && now - resting >= restLimit) { view.reset(); continue; }
            if (leaving && now - left > 3000) leaving.reset();
            const bool active = cur && cur->receiver && !cur->sequence && ObserveEdit(view->pid, view->bindings, view->gesture);
            HANDLE wait[] = {view->process.h, view->link.answer.h, s.wake};
            // A parked viewer has no gesture to observe. New requests, close
            // and process exit all signal a handle. Avoid 20 idle wakes/sec.
            const DWORD timeout = resting && !leaving ? DWORD(restLimit - (now - resting)) :
                                  busy ? 5 : active ? 12 : 50;
            WaitForMultipleObjects(3, wait, FALSE, timeout);
            Listen();
            if (!view->Alive()) {
                DWORD code = 1;
                if (!GetExitCodeProcess(view->process.h, &code)) code = GetLastError();
                if (cur && !Known(code) && view->order.file > 1 && !again) {   // it may be what an earlier file left behind: once more on its own
                    again = true;
                    view.reset();
                    if (const DWORD err = Open(cur)) Finish(err);
                    continue;
                }
                if (cur) Finish(Ended(*view, cur, code));
                view.reset();
            } else if (cur && cur->test && GetTickCount64() - began > 45000) {
                view.reset();
                Finish(ERROR_TIMEOUT);
            }
        }
    }
};

void Session::Serve() { Work{*this}.Loop(); }

DWORD Run(const Active& r) {
    Session s(0);
    s.Offer(r);
    s.Serve();
    return r->result;
}

// ---- the viewer's side
namespace {
struct Told {
    const Orders* orders = nullptr;
    Signs* signs = nullptr;
    HANDLE call = nullptr, answer = nullptr;
    LONG file = 1;
    bool resting = false;
    bool Open() {
        wchar_t text[80]{};
        unsigned long long h[4]{};
        if (!GetEnvironmentVariableW(L"PLUTO_LINK", text, _countof(text)) || swscanf_s(text, L"%llx %llx %llx %llx", &h[0], &h[1], &h[2], &h[3]) != 4) return false;
        orders = static_cast<const Orders*>(MapViewOfFile(HANDLE(h[0]), FILE_MAP_READ, 0, 0, 0));
        signs = static_cast<Signs*>(MapViewOfFile(HANDLE(h[1]), FILE_MAP_WRITE, 0, 0, 0));
        call = HANDLE(h[2]);
        answer = HANDLE(h[3]);
        return orders && signs;
    }
    Order Read() const {
        for (;;) {
            const LONG a = orders->turn;
            MemoryBarrier();
            Order o = orders->order;
            MemoryBarrier();
            if (!(a & 1) && a == orders->turn) return o;
            Sleep(0);
        }
    }
    void Say(volatile LONG& what, LONG value) { InterlockedExchange(&what, value); SetEvent(answer); }
} told;

void Apply(PreviewHost& host, const Order& o) {   // what comes with a file, before it is opened
    if (o.made || o.saved) SetEnvironmentVariableW(L"PLUTO_FILE_TIMES", Format(L"%llu %llu", o.made, o.saved).c_str());
    else SetEnvironmentVariableW(L"PLUTO_FILE_TIMES", nullptr);
    if (*o.engine) SetIsolatedEngineDir(o.engine);
    host.SetPosition(o.index, o.count);
    PreviewHost::Stance at;
    at.on = o.over;
    at.full = o.full;
    at.zoomed = o.zoomed;
    at.sized = o.sized;
    at.rect = o.rect;
    host.TakeOverFrom(at);
}

void TakeFollow(const Order& o) {
    CfgGiven(L"follow_selection", o.follow ? L"1" : L"0");
    CfgGiven(L"key.view.follow_selection", o.followBinding);
}

void Obey(PreviewHost& host, const Order& o) {
    TakeFollow(o);
    if (o.file <= told.file) { host.SetPosition(o.index, o.count); return; }
    if (const int at = host.CurrentPlace(); at >= 0) {
        InterlockedExchange(&told.signs->place, at);
        InterlockedExchange(&told.signs->bookOn, host.book.on);
        told.Say(told.signs->placeFile, told.file);
    }
    told.file = o.file;
    told.resting = o.rest != FALSE;
    if (o.rest) host.Hide();
    else {
        Apply(host, o);
        host.Show({o.path}, 0, nullptr, !o.passive);
        host.book.on = o.bookOn != FALSE;
        host.book.seen = false;
        host.book.at = o.bookAt;
    }
    told.Say(told.signs->file, o.file);
}
} // namespace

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
    if (!told.Open()) return ERROR_INVALID_PARAMETER;
    const Order first = told.Read();
    // The read-only engine lives outside the document directory. Only this
    // isolated process ever changes its library root.
    wchar_t dir[32768];
    DWORD length = GetCurrentDirectoryW(_countof(dir), dir);
    if (!length || length >= _countof(dir)) return ERROR_BAD_PATHNAME;
    SetIsolatedEngineDir(dir);
    wchar_t binding[2048]{};
    DWORD count = GetEnvironmentVariableW(L"PLUTO_EDIT_KEYS", binding, _countof(binding));
    if (count && count < _countof(binding)) keys::SetIsolatedEditKeys(binding);
    RestrictPreviewCategories(!GetEnvironmentVariableW(L"PLUTO_OFFICE_OFF", nullptr, 0));
    TakeSettings();
    TakeFollow(first);
    if (FAILED(OleInitialize(nullptr))) return 44;
    RegisterAllPreviewers();
    static PreviewHost host;
    host.readOnlyPreview = true;
    host.book.on = first.bookOn != FALSE;
    host.book.at = first.bookAt;
    static const auto leave = [](places::End end, DWORD plain) {
        const int at = host.book.seen ? host.book.at : host.CurrentPlace();
        PostQuitMessage(int(at < 0 ? plain : places::Pack(end, host.book.on, at)));
    };
    using Intent = PreviewHost::Intent;
    host.onFollowSelection = [](bool enabled) {
        InterlockedExchange(&told.signs->followFile, enabled ? told.file : -told.file);
        InterlockedIncrement(&told.signs->followSerial);
        SetEvent(told.answer);
    };
    host.onStep = [](int delta) {
        volatile LONG& n = delta > 0 ? told.signs->next : told.signs->previous;
        AllowSetForegroundWindow(ASFW_ANY);
        told.Say(n, LONG(ULONG(n) + ULONG(std::abs(delta))));
    };
    host.onIntent = [](Intent request) {
        switch (request) {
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
    host.onVisibility = [](bool shown) {
        if (shown) told.Say(told.signs->shown, told.file);
        else if (!told.resting) leave(places::End::Closed, 0);
    };
    host.onReady = [] {
        InterlockedExchange(&told.signs->sized, host.UserSized());
        InterlockedExchange(&told.signs->ready, told.file);
        told.Say(told.signs->shown, told.file);
    };
    if (test && _wgetenv(L"PLUTO_TEST_ISOLATED_WAVE")) {
        CfgSetInt(L"mute", 1);
        CfgSetInt(L"waveform.audio", 1);
        CfgSetInt(L"waveform.video", 1);
    }
    if (test) host.onReady = [] {
        const auto& name = host.CurrentPreviewerName();
        if (name.empty() || name == L"core.info" || name == L"files.info") PostQuitMessage(46);
        else if (_wgetenv(L"PLUTO_TEST_ISOLATED_MAIL")) {
            // Exercise the actual restricted reader with the two-page fixture.
            // No script, path or user input crosses the process boundary.
            if (name != L"files.message") { PostQuitMessage(50); return; }
            SetMenuTestMode(true);
            if (!SetTimer(nullptr, 0, 50, [](HWND, UINT, UINT_PTR timer, DWORD) {
                static int step = 0, ticks = 0;
                const auto& status = host.Status();
                if (++ticks > 160) { KillTimer(nullptr, timer); PostQuitMessage(51); return; }
                if (!step || (step == 1 && status.find(L"Page 1 of 2") != status.npos)) {
                    SetMenuTestChoice(step++ ? L"Next page" : L"4. pages.pdf");
                    host.ShowContextMenu({150, 160});
                } else if (step == 2 && status.find(L"Page 2 of 2") != status.npos) {
                    KillTimer(nullptr, timer);
                    PostQuitMessage(0);
                }
            })) PostQuitMessage(49);
        } else if (_wgetenv(L"PLUTO_TEST_ISOLATED_WAVE")) {
            // A ready player does not mean it has decoded a waveform.
            // The parent owns the hard timeout for this opt-in check.
            if (!SetTimer(nullptr, 0, 50, [](HWND, UINT, UINT_PTR timer, DWORD) {
                const bool failed = host.ScriptStep(L"waitfor:waveform-failed") == 0;
                if (!failed && host.ScriptStep(L"waitfor:waveform-drawn") != 0) return;
                KillTimer(nullptr, timer);
                PostQuitMessage(failed ? 48 : 0);
            })) PostQuitMessage(49);
        } else leave(places::End::Closed, 0);
    };
    Apply(host, first);
    host.Show({input}, 0, nullptr, !passive && !test);
    std::thread([] {
        while (WaitForSingleObject(told.call, INFINITE) == WAIT_OBJECT_0) host.Post([o = told.Read()] { Obey(host, o); });
    }).detach();
    int code = RunLoop();
    host.Destroy();
    OleUninitialize();
    ExitProcess(code);
}
} // namespace glimpse::app::protected_view
