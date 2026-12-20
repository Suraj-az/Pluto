#pragma once
#include "edit/edit_image.h"
#include "edit/edit_save.h"

namespace glimpse::edit::img {
// Image projects are explicitly opened against the user's current image. A reference
// is a display name and digest, never an instruction to open a path from a document.
struct ImageProject {
    State state;
    SourceInfo source;
    std::wstring filename;
    std::array<BYTE, 32> digest{}, parent{}, checksum{};
    uint64_t length = 0;
    bool recovery = false;
};
struct ProjectBinding {
    std::wstring sourcePath, path;
    EditFileRevision sourceRevision, projectRevision, recoveryRevision;
    std::array<BYTE, 32> checksum{}, sourceHash{};
    std::wstring Backup() const { return path + L".recovery"; }
};
bool ReadProject(ProjectBinding& binding, ImageProject& result, bool recovery, Job& j, std::wstring& err);
bool WriteProject(ProjectBinding& binding, ImageProject& doc, bool recovery, Job& j, std::wstring& err);
bool DiscardRecovery(const ProjectBinding& binding, std::wstring& err);
bool PickImageProject(HWND hwnd, bool save, const std::wstring& name, std::wstring& path);
} // namespace glimpse::edit::img
