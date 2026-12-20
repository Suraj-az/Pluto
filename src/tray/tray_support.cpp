// All disk access here is on demand, on a Settings worker. Never copy a
// free-form diagnostic line into a default report, even if it looks harmless.
#include "tray_support.h"
#include "tray_window.h"
#include "core/config.h"
#include "tray_components.h"
#include "setup/setup_core.h"
#include "core/util.h"
#include "core/version.h"
#include <algorithm>
#include <string_view>

namespace glimpse::tray::support {
namespace {
struct Stream { const wchar_t* area; const wchar_t* name; };
constexpr Stream streams[] = {
    {L"File preview",L"worker.log"}, {L"Quick Edit",L"edit.log"}, {L"Main app",L"pluto.log"},
    {L"Quick actions",L"job.log"}, {L"Thumbnails",L"thumbs.log"}
};

bool Directory(const std::wstring& dir) {
    DWORD a=GetFileAttributesW(dir.c_str());
    if (a==INVALID_FILE_ATTRIBUTES) return false;
    if ((a&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))==FILE_ATTRIBUTE_DIRECTORY) return true;
    SetLastError(ERROR_ACCESS_DENIED);
    return false;
}

std::wstring Read(const std::wstring& file, bool crash) {
    DWORD cap=crash?16384:128*1024;
    std::string buf(cap,0);
    HANDLE h=CreateFileW(file.c_str(),GENERIC_READ,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                         nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (h==INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER size{}, offset{};
    DWORD n=0;
    bool ok=GetFileSizeEx(h,&size)!=FALSE;
    if (ok && !crash && size.QuadPart>cap) {
        offset.QuadPart=-LONG(cap);
        ok=SetFilePointerEx(h,offset,nullptr,FILE_END)!=FALSE;
    }
    if (ok) ok=ReadFile(h,buf.data(),cap,&n,nullptr)!=FALSE;
    CloseHandle(h);
    if (!ok || !n) return {};
    std::wstring s;
    if (crash) {
        if (n<2 || n%2 || buf[0]!=char(0xff) || buf[1]!=char(0xfe)) return {};
        s.resize(n/2-1);
        memcpy(s.data(),buf.data()+2,n-2);
    } else {
        buf.resize(n);
        size_t pos=0;
        if (offset.QuadPart) {
            pos=buf.find('\n');
            if (pos==buf.npos) return {};
            ++pos;
        }
        s=Utf8ToWide(buf.data()+pos,n-pos);
    }
    std::replace(s.begin(),s.end(),L'\0',L' ');
    while (!s.empty() && (s.back()==L'\r' || s.back()==L'\n')) s.pop_back();
    return s;
}

bool Timestamp(std::wstring_view t) {
    constexpr std::wstring_view mask=L"####-##-## ##:##:##";
    if (t.size()!=mask.size()) return false;
    for (size_t i=0;i<t.size();++i)
        if (mask[i]==L'#' ? t[i]<L'0' || t[i]>L'9' : t[i]!=mask[i]) return false;
    return true;
}
bool Hex(std::wstring_view code) {
    return code.size()==10 && code.starts_with(L"0x") && code.find_first_not_of(L"0123456789abcdefABCDEF",2)==code.npos;
}

// Only fixed process names, numeric fields and a known executable offset are
// shareable. Never pass through arbitrary module names, paths or dump contents.
std::wstring Summary(const std::wstring& text) {
    auto field=[&](const std::wstring& key) {
        size_t i=text.find(L"\n"+key);
        if (i==text.npos) return std::wstring{};
        i+=1+key.size();
        return text.substr(i,text.find_first_of(L"\r\n",i)-i);
    };
    auto role=field(L"Process: "), time=field(L"Time: "), code=field(L"Error: ").substr(0,10);
    std::wstring result=role.starts_with(L"editor (")?L"Quick Edit":role.starts_with(L"worker (")?L"File preview":
                        role.starts_with(L"broker (")?L"Main app":L"Pluto";
    if (Timestamp(time)) result+=L" · "+time;
    if (Hex(code)) result+=L" · "+code;
    auto where=field(L"Where: ");
    for (const wchar_t* file : {L"Pluto.exe",L"pdfium.dll",L"libmpv-2.dll",L"ntdll.dll",L"KERNELBASE.dll"}) {
        std::wstring prefix=std::wstring(file)+L" + ";
        if (where.starts_with(prefix) && Hex(where.substr(prefix.size()))) result+=L"\r\n"+where;
    }
    return result;
}
bool Eligible(const std::wstring& name) {
    if (name.starts_with(L"test-")) return true;
    for (const auto& stream:streams) {
        std::wstring base=stream.name;
        base.resize(base.size()-4);
        for (const auto& suffix:{L".1.log",L".2.log",L".3.log"})
            if (name==base+suffix) return true;
    }
    return false;
}
bool CrashName(const std::wstring& name) {
    // Only the names written by tray_crash.cpp, even in a shared log folder.
    if (name.size()!=25 || name[14]!=L'-') return false;
    for (size_t i=6;i<21;++i)
        if (i!=14 && (name[i]<L'0' || name[i]>L'9')) return false;
    return name.ends_with(L".txt") || name.ends_with(L".dmp");
}
bool Remove(const std::wstring& path) {
    if (detail::AppWindowTestMode()) { detail::TestLog(L"would remove: "+path); return false; }
    HANDLE h=CreateFileW(path.c_str(),DELETE|FILE_READ_ATTRIBUTES,0,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (h==INVALID_HANDLE_VALUE) return false;
    FILE_DISPOSITION_INFO drop{TRUE};
    FILE_ATTRIBUTE_TAG_INFO attr{};
    bool ok=GetFileInformationByHandleEx(h,FileAttributeTagInfo,&attr,sizeof attr) &&
            !(attr.FileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) &&
            SetFileInformationByHandle(h,FileDispositionInfo,&drop,sizeof drop);
    CloseHandle(h);
    return ok;
}
std::wstring System() {
    OSVERSIONINFOW os{sizeof os};
    using GetVersionFn=LONG(WINAPI*)(OSVERSIONINFOW*);
    auto get=reinterpret_cast<GetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlGetVersion"));
    DWORD rev=0, bytes=sizeof rev;
    RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",L"UBR",
                 RRF_RT_REG_DWORD,nullptr,&rev,&bytes);
    std::wstring info=L"Pluto " GLIMPSE_VERSION_WSTR L"  ·  x64";
    if (get && !get(&os)) info+=Format(L"  ·  Windows %s (build %lu.%lu)",os.dwBuildNumber>=22000?L"11":L"10",os.dwBuildNumber,rev);
    MEMORYSTATUSEX mem{sizeof mem};
    if (GlobalMemoryStatusEx(&mem)) info+=Format(L"\r\n%lu logical processors  ·  %s RAM  ·  %s available",
        GetActiveProcessorCount(ALL_PROCESSOR_GROUPS),FormatSize(mem.ullTotalPhys).c_str(),FormatSize(mem.ullAvailPhys).c_str());
    info+=CfgBool(L"software_render",false)?L"\r\nSoftware rendering":L"\r\nGPU rendering requested";
    info+=CfgBool(L"hwdec",true)?L"  ·  Video hardware decoding on":L"  ·  Video hardware decoding off";
    info+=CfgBool(L"edit.separate_process",true)?L"  ·  Separate editor process":L"  ·  In-process editor";
    return info;
}
std::wstring Activity(std::wstring& log) {
    if (log.empty()) return L"No readable entries";
    size_t start=log.size();
    int errors=0, lines=0;
    std::wstring latest;
    while (start && lines<100) {
        size_t i=log.rfind(L'\n',start-1);
        size_t pos=i==log.npos?0:i+1;
        std::wstring_view line(log.data()+pos,start-pos);
        ++lines;
        auto pid=line.find(L"] E ",26);
        if (pid!=line.npos && line.size()>=32 && line.substr(23,2)==L" [" &&
            line.find_first_not_of(L"0123456789",25)==pid && Timestamp(line.substr(0,19))) {
            ++errors;
            if (latest.empty()) latest=line.substr(0,19);
        }
        start=pos;
        if (!start) break;
        --start;
    }
    if (start) log.erase(0,start+1);
    auto result=Format(L"%d %s in %d %s",errors,errors==1?L"error":L"errors",lines,lines==1?L"line":L"lines");
    if (!latest.empty()) result+=L" · Last error "+latest;
    return result;
}
std::wstring Bounded(const std::wstring& s,size_t max) {
    if (s.size()<=max) return s;
    size_t i=s.size()-max;
    if (IS_LOW_SURROGATE(s[i])) ++i;
    return L"[Earlier text omitted]\r\n"+s.substr(i);
}
} // namespace

std::vector<std::wstring> Areas() {
    std::vector<std::wstring> a{L"All features"};
    for (auto& stream:streams) a.push_back(stream.area);
    return a;
}
const wchar_t* Level(int i) {
    return i==0?L"Errors only":i==2?L"Debug":L"Normal";
}

Logs Scan(Cleanup operation) {
    Logs r;
    // An isolated harness must never inspect the user's real log directory.
    r.dir=detail::AppWindowTestMode()?ExeDir()+L"\\diagnostic-fixtures":LogDir();
    FILETIME newest{};
    std::wstring last;
    int removed=0, skipped=0;
    for (bool crash:{false,true}) {
        auto dir=crash?r.dir+L"\\crash":r.dir;
        if (!Directory(dir)) {
            DWORD e=GetLastError();
            if (!setup::MissingPath(e)) r.incomplete=true;
            if (!crash) break;
            continue;
        }
        setup::InstallDirectoryPins pins;
        if (operation!=Cleanup::None && !pins.Hold(dir)) {
            r.incomplete=true;
            break;
        }
        WIN32_FIND_DATAW fd{};
        HANDLE h=FindFirstFileW((dir+(crash?L"\\pluto-*":L"\\*.log")).c_str(),&fd);
        if (h==INVALID_HANDLE_VALUE) { if (GetLastError()!=ERROR_FILE_NOT_FOUND) r.incomplete=true; continue; }
        do {
            if (fd.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            auto name=ToLower(fd.cFileName);
            auto path=dir+L"\\"+fd.cFileName;
            uint64_t bytes=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
            if (crash) {
                if (!CrashName(name)) continue;
                if (name.ends_with(L".dmp")) ++r.dumps;
                else if (name.ends_with(L".txt")) {
                    ++r.reports;
                    if (last.empty() || CompareFileTime(&fd.ftLastWriteTime,&newest)>0) {
                        last=path; newest=fd.ftLastWriteTime;
                    }
                } else continue;
            } else {
                ++r.files; r.bytes+=bytes;
                if (!Eligible(name)) continue;
                ++r.old; r.reclaimable+=bytes;
            }
            if (operation==(crash?Cleanup::Crashes:Cleanup::Logs)) {
                if (Remove(path)) ++removed; else ++skipped;
            }
        } while (FindNextFileW(h,&fd));
        if (GetLastError()!=ERROR_NO_MORE_FILES) r.incomplete=true;
        FindClose(h);
    }
    if (operation!=Cleanup::None) {
        auto after=Scan();
        after.feedback=r.incomplete?L"Some folders couldn’t be checked. ":L"";
        after.feedback+=Format(L"Removed %d %s",removed,removed==1?L"file":L"files");
        if (skipped) after.feedback+=Format(L" · %d in use or unavailable",skipped);
        return after;
    }
    if (!last.empty()) {
        r.original=Read(last,true);
        if (!r.original.empty()) r.summary=Summary(r.original);
    }
    return r;
}

std::wstring Report::CopyText() const {
    std::wstring result;
    for (auto& s:sections) {
        if (!result.empty()) result+=L"\r\n\r\n";
        result+=s.title+L"\r\n"+s.text;
    }
    return result;
}
Report Collect(const Logs& logs,int area,bool raw) {
    Report report;
    report.sensitive=raw;
    size_t budget=16384;
    auto add=[&](const std::wstring& title,std::wstring text) {
        if (budget<=title.size()+40) return;
        budget-=title.size()+4;
        if (text.size()>budget) {
            text.resize(budget-26);
            if (IS_HIGH_SURROGATE(text.back())) text.pop_back();
            text+=L"\r\n[Report truncated]";
        }
        budget-=text.size();
        report.sections.push_back({title,std::move(text)});
    };
    SYSTEMTIME t; GetLocalTime(&t);
    add(L"System",System()+Format(L"\r\nCaptured %04u-%02u-%02u %02u:%02u:%02u local time",t.wYear,t.wMonth,t.wDay,t.wHour,t.wMinute,t.wSecond));
    auto mode=CfgBool(L"log",true)?Level(CfgInt(L"log_level",1)):L"Off";
    std::wstring details=Format(L"Logging %s  ·  %d %s  ·  %s",mode,logs.files,logs.files==1?L"log file":L"log files",FormatSize(logs.bytes).c_str());
    if (logs.incomplete) details+=L"\r\nSome folders could not be read.";
    std::vector<Section> tails;
    for (int k=0;k<int(std::size(streams));++k) {
        if (area && area!=k+1) continue;
        auto& stream=streams[k];
        auto log=Directory(logs.dir)?Read(logs.dir+L"\\"+stream.name,false):std::wstring{};
        details+=L"\r\n"+std::wstring(stream.area)+L" · "+Activity(log);
        if (raw && !log.empty()) tails.push_back({stream.name,Bounded(log,area?8192:1600)});
    }
    add(L"Recent activity · "+Areas().at(area),details);
    auto crash=Format(L"%d %s  ·  %d %s",logs.reports,logs.reports==1?L"text report":L"text reports",
                      logs.dumps,logs.dumps==1?L"memory dump":L"memory dumps");
    if (!logs.summary.empty()) crash+=L"\r\nMost recent · "+logs.summary;
    add(L"Crash history",crash);
    std::wstring found, missing, paths;
    auto componentsFound=components::Inspect(false);
    for (auto& d:componentsFound.items) {
        auto& list=d.ok?found:missing;
        if (!list.empty()) list+=L", ";
        list+=d.name;
        if (raw && !d.path.empty()) paths+=L"\r\n"+std::wstring(d.name)+L" · "+d.path;
    }
    if (found.empty()) found=L"None";
    add(L"Component files",missing.empty()?L"All found · "+found:L"Missing or outside Pluto · "+missing+L"\r\nFound · "+found);
    if (raw) {
        add(L"Private paths",detail::ExePath()+L"\r\n"+ConfigPath()+L"\r\n"+logs.dir+paths);
        for (auto& tail:tails) add(tail.title,std::move(tail.text));
    }
    return report;
}
} // namespace glimpse::tray::support
