#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace glimpse::child {

// Non-inheritable. Closing the last handle (including on a crash) ends the entire job.
inline HANDLE CreateJob(SIZE_T memoryLimit = 0) {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (memoryLimit) {
        limits.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
        limits.ProcessMemoryLimit = memoryLimit;
    }
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits)) return job;
    DWORD error = GetLastError();
    CloseHandle(job);
    SetLastError(error);
    return nullptr;
}

// Windows attaches the helper before it can run. Creating it suspended and assigning
// it later strands a suspended process if the editor dies between those two calls.
// Never fall back to inheriting arbitrary handles or running outside the job.
inline bool Start(HANDLE job, const std::wstring& exe, std::wstring& cmd, DWORD flags,
                  STARTUPINFOW startup, PROCESS_INFORMATION& pi, HANDLE* inherit = nullptr, SIZE_T count = 0) {
    if (!job) return false;
    SIZE_T bytes = 0;
    const DWORD slots = count ? 2 : 1;
    InitializeProcThreadAttributeList(nullptr, slots, 0, &bytes);
    if (!bytes) return false;
    std::vector<BYTE> storage(bytes);
    STARTUPINFOEXW si{};
    si.StartupInfo = startup;
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());
    if (!InitializeProcThreadAttributeList(si.lpAttributeList, slots, 0, &bytes)) return false;
    bool ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST,
                                        &job, sizeof job, nullptr, nullptr) &&
              (!count || UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                                    inherit, count * sizeof(HANDLE), nullptr, nullptr)) &&
              CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, count != 0, flags | EXTENDED_STARTUPINFO_PRESENT,
                             nullptr, nullptr, &si.StartupInfo, &pi);
    DWORD error = ok ? ERROR_SUCCESS : GetLastError();
    DeleteProcThreadAttributeList(si.lpAttributeList);
    SetLastError(error);
    return ok;
}

} // namespace glimpse::child
