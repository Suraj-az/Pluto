#pragma once

#include <windows.h>
#include <array>
#include <string>
#include <vector>

namespace glimpse::edit {

// A missing or unverifiable destination is distinct from a verified file revision.
struct EditFileRevision {
    DWORD error = ERROR_INVALID_DATA;
    ULONGLONG volume = 0;
    std::array<BYTE, 16> id{};
    LONGLONG written = 0, changed = 0, size = 0;

    bool Valid() const { return error == ERROR_SUCCESS; }
    bool Missing() const { return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND; }
    bool SameFile(const EditFileRevision& other) const;
    bool Matches(const EditFileRevision& other) const;
};

EditFileRevision ReadEditFileRevision(const std::wstring& path);

// Windows moves the old file aside and then the new one into its place. If Pluto ends between the two, the name is empty for good.
// Every save leaves a note while it runs (EditsDir()\saves, held open by its process), and this finishes or tidies what a dead
// process left: at the start of an editor and of the preview process. Returns the number of files that got their name back.
int FinishInterruptedSaves();

class Job;
class EditSaveStage {
public:
    EditSaveStage() = default;
    ~EditSaveStage();
    EditSaveStage(const EditSaveStage&) = delete;
    EditSaveStage& operator=(const EditSaveStage&) = delete;

    DWORD Create(const std::wstring& destination);
    void Attach(Job& job);
    const std::wstring& CompanionError() const { return companionError_; }
    const std::wstring& File() const { return file_; }

    // Missing means a new name only. An existing target requires an approved revision.
    DWORD Publish(const std::wstring& destination, const EditFileRevision& expected, Job& job,
                  EditFileRevision& published);
    std::wstring Recovery() const;
    // Private project snapshots should not survive a failed commit. A displaced
    // original (if any) still belongs to the user and must be retained.
    void DiscardUnpublished() {
        if (file_.empty()) return;
        DeleteFileW(file_.c_str());
        // Only remove an empty staging directory. Leave any backup visible.
        if (keep_ && RemoveDirectoryW(dir_.c_str())) dir_.clear();
    }

private:
    friend class Job;
    struct Companion {
        std::wstring staged, path;
        HANDLE handle = INVALID_HANDLE_VALUE;
        bool visible = false;
    };
    Job* job_ = nullptr;
    std::vector<Companion> companions_;
    std::wstring companionError_;
    DWORD PublishMain(const std::wstring& destination, const EditFileRevision& expected, Job& job,
                      EditFileRevision& published);
    std::wstring dir_, file_, backup_;
    HANDLE note_ = INVALID_HANDLE_VALUE;
    bool keep_ = false;
};

} // namespace glimpse::edit
