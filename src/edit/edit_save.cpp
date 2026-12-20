#include "edit/edit_save.h"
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

} // namespace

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
    std::wstring dir = DirOf(destination) + L"\\.pluto-save-" + name;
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
    if (dir_.empty()) return;
    for (auto& part : companions_) {
        if (part.handle != INVALID_HANDLE_VALUE) CloseHandle(part.handle);
        if (!keep_ && !part.visible) DeleteFileW(part.staged.c_str());
    }
    // A kept stage is the recovery copy the user is pointed to: make it visible.
    if (keep_) { SetFileAttributesW(dir_.c_str(), FILE_ATTRIBUTE_NORMAL); return; }
    DeleteFileW(file_.c_str());
    DeleteFileW(backup_.c_str());
    RemoveDirectoryW(dir_.c_str());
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
