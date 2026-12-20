#include "core/storage.h"
#include "core/config.h"
#include "core/util.h"
#include <algorithm>

namespace glimpse::storage {
namespace {
std::wstring Temp() {
    wchar_t path[MAX_PATH+1]{};
    DWORD n=GetTempPathW(MAX_PATH+1,path);
    return n && n<=MAX_PATH ? std::wstring(path)+L"Pluto" : L"";
}

// Measurement never deletes anything. Keep the depth bounded for long trees
// extracted from archives and skip the folders reported in a separate row.
uint64_t Measure(const std::wstring& dir,const wchar_t* skip=nullptr,const wchar_t* also=nullptr,const wchar_t* third=nullptr,int depth=0) {
    if (dir.empty() || depth>64) return 0;
    DWORD attrs=GetFileAttributesW(dir.c_str());
    if (attrs==INVALID_FILE_ATTRIBUTES || (attrs&FILE_ATTRIBUTE_REPARSE_POINT)) return 0;
    WIN32_FIND_DATAW fd{};
    HANDLE h=FindFirstFileExW((dir+L"\\*").c_str(),FindExInfoBasic,&fd,FindExSearchNameMatch,nullptr,FIND_FIRST_EX_LARGE_FETCH);
    if (h==INVALID_HANDLE_VALUE) return 0;
    uint64_t bytes=0;
    do {
        auto n=fd.cFileName;
        if ((fd.dwFileAttributes&FILE_ATTRIBUTE_REPARSE_POINT) || !wcscmp(n,L".") || !wcscmp(n,L"..")) continue;
        if (fd.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY) {
            if ((skip && !_wcsicmp(n,skip)) || (also && !_wcsicmp(n,also)) || (third && !_wcsicmp(n,third))) continue;
            bytes+=Measure(dir+L"\\"+n,nullptr,nullptr,nullptr,depth+1);
        } else bytes+=(uint64_t(fd.nFileSizeHigh)<<32)|fd.nFileSizeLow;
    } while (FindNextFileW(h,&fd));
    FindClose(h);
    return bytes;
}
} // namespace

const std::vector<Item>& Items() {
    static const std::vector<Item> v={
        {L"av",L"Video and audio editing",L"Working renders and audio used by open projects.",0xE714},
        {L"edits",L"Video recovery",L"Saved edits, voice recordings and freeze frames.",0xE7C3},
        {L"text-recovery",L"Text recovery",L"Encrypted drafts. Review or discard them in the text editor.",0xE8A5},
        {L"temp",L"Other working files",L"3D conversions, archive transfers, sequences and editor scratch files.",0xE8B7},
        {L"downloads",L"Downloads",L"Updates of Pluto on their way. They are removed once installed.",0xE896},
        {L"logs",L"Logs",L"Recent activity used for troubleshooting.",0xE9F9},
        {L"crash",L"Crash reports",L"Local reports and memory dumps.",0xE783}
    };
    return v;
}

uint64_t Size(const wchar_t* id,const std::wstring& testFolder) {
    const auto root=testFolder.empty()?DataDir():testFolder;
    const auto temp=testFolder.empty()?Temp():testFolder+L"\\temp";
    if (!wcscmp(id,L"temp")) return Measure(temp,L"deps",L"edit-av",L"update")+Measure(root+L"\\scene-work");
    if (!wcscmp(id,L"av")) return temp.empty()?0:Measure(temp+L"\\edit-av");
    if (!wcscmp(id,L"downloads")) return temp.empty()?0:Measure(temp+L"\\update")+Measure(temp+L"\\deps");
    if (!wcscmp(id,L"logs")) return Measure(root+L"\\logs",L"crash");
    if (!wcscmp(id,L"crash")) return Measure(root+L"\\logs\\crash");
    if (!wcscmp(id,L"text-recovery") || !wcscmp(id,L"edits")) return Measure(root+L"\\"+id);
    return 0;
}

uint64_t Limit() {
    // Preserve larger user choices. A small historical Blender-only limit
    // shouldn't shrink the allowance for all file types on upgrade.
    const int prior=std::max(2048,CfgInt(L"blend_cache_mb",1024));
    return uint64_t(std::clamp(CfgInt(L"cache.limit_mb",prior),256,100000))<<20;
}
CacheStore Caches() {
    return CacheStore(DataDir(),Limit(),[]() -> bool {
        HWND owner=FindWindowW(L"PlutoMsgWindow",nullptr);
        return owner && PostMessageW(owner,kCacheNearLimit,0,0);
    });
}

} // namespace glimpse::storage
