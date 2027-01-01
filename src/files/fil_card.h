// Pluto "files" module - the details card: a large icon, the name, facts and buttons in the middle of the window.
#pragma once
#include "fil_common.h"
#include "fil_doc.h"

namespace glimpse::fil::card {

struct Facts {
    std::wstring about;                                          // what the file calls itself
    std::wstring status;                                         // for the title bar
    std::vector<std::pair<std::wstring, std::wstring>> rows;     // shown under the name
    std::vector<InfoSection> info;                               // for the info panel, may say more
    bool verifyProgram = false;
    std::string icon;                                            // an .ico file from inside the file, or empty: the shell's icon
};
// Runs on a worker. false: not such a file, the next previewer gets it.
using Reader = bool (*)(const std::wstring& path, const std::wstring& ext, Facts& out, std::wstring& err, const doc::Stop& stop);

std::wstring OfflineSignature(const FileInfo& file, const doc::Stop& stop);
std::shared_ptr<Previewer> Create(IHost& host, Reader reader);

} // namespace glimpse::fil::card
