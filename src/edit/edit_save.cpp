#include "edit/edit_save.h"
#include "edit/edit_av.h"
#include "edit/edit_shell.h"
#include "files/fil_extract.h"
#include <algorithm>
#include <cstring>

namespace glimpse::edit {
namespace {

class Handle {
public:
    explicit Handle(HANDLE value) : value_(value) {}
    ~Handle() { if (*this) CloseHandle(value_); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return value_ && value_ != INVALID_HANDLE_VALUE; }
    HANDLE Get() const { return value_; }
private:
    HANDLE value_;
};

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

HANDLE OpenRevision(const std::wstring& path, DWORD access, DWORD sharing) {
    return CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
}

EditFileRevision ReadRevision(HANDLE file) {
    if (file == INVALID_HANDLE_VALUE) return {GetLastError()};

    FILE_ATTRIBUTE_TAG_INFO tag{};
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof tag) ||
        !GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof basic) ||
        !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof standard))
        return {GetLastError()};
    // A final symlink or junction is not a file we can safely replace by name.
    if (standard.Directory || IsReparseTagNameSurrogate(tag.ReparseTag)) return {ERROR_NOT_SUPPORTED};

    EditFileRevision rev;
    FILE_ID_INFO id{};
    if (GetFileInformationByHandleEx(file, FileIdInfo, &id, sizeof id)) {
        rev.volume = id.VolumeSerialNumber;
        std::copy_n(id.FileId.Identifier, rev.id.size(), rev.id.begin());
    } else {
        BY_HANDLE_FILE_INFORMATION old{};
        if (!GetFileInformationByHandle(file, &old)) return {GetLastError()};
        rev.volume = old.dwVolumeSerialNumber;
        const ULONGLONG index = (ULONGLONG(old.nFileIndexHigh) << 32) | old.nFileIndexLow;
        std::memcpy(rev.id.data(), &index, sizeof index);
    }
    if (std::all_of(rev.id.begin(), rev.id.end(), [](BYTE b) { return !b; })) return {ERROR_NOT_SUPPORTED};
    rev.written = basic.LastWriteTime.QuadPart;
    rev.changed = basic.ChangeTime.QuadPart;
    rev.size = standard.EndOfFile.QuadPart;
    rev.error = ERROR_SUCCESS;
    return rev;
}

std::wstring LockName(const EditFileRevision& rev) {
    std::wstring name = L"Local\\PlutoEditSave-" + std::to_wstring(rev.volume) + L"-";
    for (BYTE b : rev.id) {
        constexpr wchar_t hex[] = L"0123456789abcdef";
        name += hex[b >> 4];
        name += hex[b & 15];
    }
    return name;
}

constexpr wchar_t kStage[] = L".pluto-save-";

std::wstring Notes() { return av::EditsDir() + L"\\saves"; }
void DropByHandle(HANDLE h) {
    FILE_DISPOSITION_INFO gone{TRUE};
    SetFileInformationByHandle(h, FileDispositionInfo, &gone, sizeof gone);
}
// Closed only by this process or by its end: that is how others know whether the save still runs.
HANDLE LeaveNote(const std::wstring& guid, const std::wstring& destination) {
    const std::wstring dir = Notes();
    CreateDirectoryW(dir.c_str(), nullptr);
    HANDLE h = CreateFileW((dir + L"\\" + guid).c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return h;
    DWORD got = 0;
    if (!WriteFile(h, destination.data(), DWORD(destination.size() * sizeof(wchar_t)), &got, nullptr)) { DropByHandle(h); CloseHandle(h); return INVALID_HANDLE_VALUE; }
    return h;
}
bool Exists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

// 1 = the file got its name back, 0 = nothing to do or tidied, -1 = can't tell now (a drive that isn't there): ask again next time
int FinishSave(const std::wstring& guid, const std::wstring& destination) {
    const std::wstring folder = DirOf(destination), dir = folder + L"\\" + kStage + guid;
    if (!Exists(folder)) return -1;
    const DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return 0;
    const std::wstring edited = dir + L"\\edited" + (ExtOf(destination).empty() ? L"" : L"." + ExtOf(destination)), previous = dir + L"\\previous";
    int result = 0;
    if (Exists(previous)) {   // the exchange had begun, so the edited file is complete
        if (ReadEditFileRevision(destination).Missing()) {
            if (!MoveFileExW((Exists(edited) ? edited : previous).c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) return -1;
            Log(L"edit: finished an interrupted save of %s", destination.c_str());
            result = 1;
        } else if (Exists(edited)) {   // something else has the name now: both versions stay, where they can be seen
            SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_NORMAL);
            return 0;
        }
    }
    // What is left is ours: a file that was still being written, or the version that was replaced.
    WIN32_FIND_DATAW found{};
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &found);
    if (find != INVALID_HANDLE_VALUE) {
        do if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) DeleteFileW((dir + L"\\" + found.cFileName).c_str());
        while (FindNextFileW(find, &found));
        FindClose(find);
    }
    // An encoder can still have its output open while Windows tears down its
    // job. Keep the note for the next launch rather than losing track of it.
    if (!RemoveDirectoryW(dir.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) return -1;
    return result;
}

} // namespace

int FinishInterruptedSaves() {
    int restored = 0;
    WIN32_FIND_DATAW found{};
    const std::wstring notes = Notes();
    HANDLE find = FindFirstFileW((notes + L"\\{*}").c_str(), &found);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        const std::wstring guid = found.cFileName;
        if (guid.size() != 38 || guid.find_first_not_of(L"0123456789ABCDEFabcdef-", 1) != 37) continue;
        Handle note(CreateFileW((notes + L"\\" + guid).c_str(), GENERIC_READ | DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!note) continue;   // that save is still running
        std::wstring to(32768, L'\0');
        DWORD got = 0;
        if (!ReadFile(note.Get(), to.data(), DWORD(to.size() * sizeof(wchar_t)), &got, nullptr)) continue;
        to.resize(got / sizeof(wchar_t));
        const bool path = to.size() > 3 && to.find(L'\0') == std::wstring::npos && (to[1] == L':' || to.rfind(L"\\\\", 0) == 0) && !NameOf(to).empty();
        const int done = path ? FinishSave(guid, to) : 0;
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        auto ticks = [](const FILETIME& t) { return (ULONGLONG(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
        const bool old = ticks(now) > ticks(found.ftLastWriteTime) + 60ull * 24 * 3600 * 10000000;   // that drive isn't coming back
        if (done >= 0 || old) DropByHandle(note.Get());
        restored += done > 0;
    } while (FindNextFileW(find, &found));
    FindClose(find);
    return restored;
}

bool EditFileRevision::SameFile(const EditFileRevision& other) const {
    return Valid() && other.Valid() && volume == other.volume && id == other.id;
}

bool EditFileRevision::Matches(const EditFileRevision& other) const {
    return SameFile(other) && written == other.written && changed == other.changed && size == other.size;
}

EditFileRevision ReadEditFileRevision(const std::wstring& path) {
    Handle file(OpenRevision(path, FILE_READ_ATTRIBUTES, kShareAll));
    return ReadRevision(file.Get());
}

DWORD EditSaveStage::Create(const std::wstring& destination) {
    GUID guid{};
    wchar_t name[40]{};
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, name, _countof(name))) return ERROR_GEN_FAILURE;
    std::wstring dir = DirOf(destination) + L"\\" + kStage + name;
    if (note_ != INVALID_HANDLE_VALUE) { DropByHandle(note_); CloseHandle(note_); }
    note_ = LeaveNote(name, destination);   // first, so no folder is without one. No note (a full disk): the save still goes on
    if (!CreateDirectoryW(dir.c_str(), nullptr)) return GetLastError();
    // Hidden: it lives beside the user's file for the length of a save (or as the recovery copy after a failure).
    // The edited file inside keeps normal attributes when it is moved out.
    SetFileAttributesW(dir.c_str(), FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED);
    dir_ = std::move(dir);
    file_ = dir_ + L"\\edited" + (ExtOf(destination).empty() ? L"" : L"." + ExtOf(destination));
    backup_ = dir_ + L"\\previous";
    return ERROR_SUCCESS;
}

void EditSaveStage::Attach(Job& job) {
    job_ = &job;
    job.stage_ = this;
}

std::wstring Job::StageCompanion(const std::wstring& leaf, std::wstring& error) {
    if (!stage_ || !extract::SafeComponent(leaf) || stage_->companions_.size() >= 1024) {
        error = L"Cannot safely stage this many files or this companion name."; return {};
    }
    auto path = DirOf(stage_->dir_) + L"\\" + leaf;
    if (!ReadEditFileRevision(path).Missing()) {
        error = L"Cannot create " + leaf + L". Choose a fresh name or folder."; return {};
    }
    auto staged = stage_->dir_ + L"\\" + leaf;
    if (!_wcsicmp(staged.c_str(), stage_->file_.c_str()) || !_wcsicmp(staged.c_str(), stage_->backup_.c_str())) {
        error = L"The companion name conflicts with the staged model."; return {};
    }
    stage_->companions_.push_back({staged, path});
    return staged;
}

EditSaveStage::~EditSaveStage() {
    if (job_) job_->stage_ = nullptr;
    struct Done {
        HANDLE h;
        bool retry = false;
        ~Done() {
            if (h == INVALID_HANDLE_VALUE) return;
            if (!retry) DropByHandle(h);
            CloseHandle(h);
        }
    } done{note_};   // Release the note last. Never retry a user-visible recovery copy.
    if (dir_.empty()) return;
    for (auto& part : companions_) {
        if (part.handle != INVALID_HANDLE_VALUE) CloseHandle(part.handle);
        if (!keep_ && !part.visible) DeleteFileW(part.staged.c_str());
    }
    // A kept stage is the recovery copy the user is pointed to: make it visible.
    if (keep_) { SetFileAttributesW(dir_.c_str(), FILE_ATTRIBUTE_NORMAL); return; }
    DeleteFileW(file_.c_str());
    DeleteFileW(backup_.c_str());
    if (!RemoveDirectoryW(dir_.c_str()) && GetLastError() != ERROR_FILE_NOT_FOUND) done.retry = true;
}

std::wstring EditSaveStage::Recovery() const {
    return keep_ ? dir_ : std::wstring{};
}

DWORD EditSaveStage::Publish(const std::wstring& destination, const EditFileRevision& expected, Job& job,
                             EditFileRevision& published) {
    if (companions_.empty()) return PublishMain(destination, expected, job, published);
    // No name-based deletes. Pin each new companion against writes and swaps
    // through main publication, and move precisely those files back on failure.
    auto move = [](HANDLE handle, const std::wstring& path) -> DWORD {
        DWORD bytes = DWORD(path.size() * sizeof(wchar_t));
        std::vector<BYTE> buffer(sizeof(FILE_RENAME_INFO) + bytes);
        auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
        info->FileNameLength = bytes;
        std::memcpy(info->FileName, path.data(), bytes);
        if (!SetFileInformationByHandle(handle, FileRenameInfo, info, DWORD(buffer.size()))) return GetLastError();
        return ERROR_SUCCESS;
    };
    DWORD result = ERROR_SUCCESS;
    for (auto& part : companions_) {
        if (job.Cancelled()) { result = ERROR_CANCELLED; break; }
        part.handle = OpenRevision(part.staged, DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ);
        auto rev = ReadRevision(part.handle);
        if (!rev.Valid()) result = rev.error;
        else result = move(part.handle, part.path);
        if (result != ERROR_SUCCESS) { companionError_ = L"Could not publish " + NameOf(part.path) + L"."; break; }
        part.visible = true;
        if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_STOP_AFTER_COMPANION", nullptr, 0)) {
            result = ERROR_WRITE_FAULT; break;
        }
    }
    if (result == ERROR_SUCCESS) result = PublishMain(destination, expected, job, published);
    if (result != ERROR_SUCCESS && result != ERROR_RETRY) {
        for (auto it = companions_.rbegin(); it != companions_.rend(); ++it) if (it->visible) {
            if (move(it->handle, it->staged) == ERROR_SUCCESS) it->visible = false;
            else {
                keep_ = true;
                companionError_ += L" Kept " + it->path + L".";
            }
        }
    }
    return result;
}

DWORD EditSaveStage::PublishMain(const std::wstring& destination, const EditFileRevision& expected, Job& job,
                                 EditFileRevision& published) {
    // On the disk before it takes the original's place: a power cut can't leave an empty file under the name.
    if (Handle staged(CreateFileW(file_.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr)); staged) FlushFileBuffers(staged.Get());
    const auto encoded = ReadEditFileRevision(file_);
    if (!encoded.Valid()) return encoded.error;
    keep_ = true;    // An encoded copy can be recovered if the destination cannot be committed.
    if (expected.Missing()) {
        if (!job.BeginCommit()) { keep_ = false; return ERROR_CANCELLED; }
        job.Progress(1.f, L"Finishing save");
        if (!MoveFileExW(file_.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) return GetLastError();
        keep_ = false;
        published = ReadEditFileRevision(destination);
        if (!published.SameFile(encoded)) published = {};
        return ERROR_SUCCESS;
    }
    if (!expected.Valid()) return expected.error;

    // Serialize commits from separate Quick Edit processes with the same expected file identity.
    Handle mutex(CreateMutexW(nullptr, FALSE, LockName(expected).c_str()));
    if (!mutex) return GetLastError();
    const auto until = GetTickCount64() + 10000;
    for (;;) {
        if (job.Cancelled()) { keep_ = false; return ERROR_CANCELLED; }
        DWORD wait = WaitForSingleObject(mutex.Get(), 40);
        if (wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED) break;
        if (wait != WAIT_TIMEOUT) return GetLastError();
        if (GetTickCount64() >= until) return ERROR_SHARING_VIOLATION;
    }
    struct Unlock { HANDLE h; ~Unlock() { ReleaseMutex(h); } } unlock{mutex.Get()};

    // Deny in-place writes through commit. ReplaceFile itself needs delete sharing.
    Handle target(OpenRevision(destination, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE));
    const auto current = ReadRevision(target.Get());
    if (!current.Valid()) return current.Missing() ? ERROR_REVISION_MISMATCH : current.error;
    if (!current.Matches(expected)) return ERROR_REVISION_MISMATCH;
    if (!job.BeginCommit()) { keep_ = false; return ERROR_CANCELLED; }
    job.Progress(1.f, L"Finishing save");
    if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_DIE_IN_SAVE", nullptr, 0)) {   // the moment between ReplaceFile's two moves
        MoveFileExW(destination.c_str(), backup_.c_str(), 0);
        TerminateProcess(GetCurrentProcess(), 3);
    }
    if (!ReplaceFileW(destination.c_str(), file_.c_str(), backup_.c_str(), 0, nullptr, nullptr)) {
        const DWORD error = GetLastError();
        // Win32 can move the previous file before reporting a failure. Only restore into a free name.
        if (error == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2)
            MoveFileExW(backup_.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH);
        return error;
    }
    const auto backup = ReadEditFileRevision(backup_);
    // A separate program can rename a path that shares delete access. Keep its bytes if it
    // won that race. Comparing ChangeTime here would include ReplaceFile's own rename.
    if (!backup.SameFile(expected) || backup.written != expected.written || backup.size != expected.size)
        return ERROR_RETRY;
    keep_ = false;
    published = ReadEditFileRevision(destination);
    if (!published.SameFile(encoded)) published = {};
    return ERROR_SUCCESS;
}

} // namespace glimpse::edit
