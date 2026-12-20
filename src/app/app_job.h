// Pluto - "Pluto.exe --job": the work of the background quick actions. app_job.cpp runs them (progress window, one
// file after the other); app_job_actions.cpp does them. Owned by core. Needs the edit module (headless export, the Job handle).
#pragma once
#ifdef GLIMPSE_WITH_EDIT
#include "edit/edit_shell.h"
#include <string>
#include <vector>

namespace glimpse::app::job {

using Handle = edit::Job;   // progress / cancel, thread-safe (the same handle QuickExport and the image / PDF functions take)

struct Result {
    std::vector<std::wstring> outputs;   // what was made (files or folders), next to the originals
    std::vector<std::wstring> info;      // lines to show instead of files (Show key and BPM)
};

// Worker thread (MTA). One input file; false + err (plain words, no file name: the window adds it) on failure.
bool RunOne(const std::wstring& action, const std::wstring& file, Handle& job, Result& r, std::wstring& err);
// Actions that make ONE result from all the files (Combine into one PDF, Merge PDFs).
bool TakesAll(const std::wstring& action);
bool RunAll(const std::wstring& action, const std::vector<std::wstring>& files, Handle& job, Result& r, std::wstring& err);
// Quick ones that never need the progress window (Open target folder). UI thread.
bool RunsAtOnce(const std::wstring& action);

} // namespace glimpse::app::job
#endif
