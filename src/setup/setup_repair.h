#pragma once
// A small, version-bound receipt travels through Setup's existing staging,
// rollback and uninstall paths. No installer copy or original path is stored.
// File equality is a repair check, not proof of publisher identity.
#include "setup/setup_core.h"
#include "core/version.h"
#include <bcrypt.h>
#include <map>
#pragma comment(lib,"bcrypt.lib")

namespace glimpse::setup::repair {
constexpr wchar_t kRecord[]=L".pluto-repair";
constexpr wchar_t kHeader[]=L"Pluto repair 1 " GLIMPSE_VERSION_WSTR;
struct Handle {
    HANDLE value=INVALID_HANDLE_VALUE;
    Handle()=default;
    Handle(const Handle&)=delete;
    ~Handle() { if (value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
};
inline std::wstring Digest(const std::wstring& path,Handle& file) {
    file.value=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
    FILE_ATTRIBUTE_TAG_INFO flags{};
    if (file.value==INVALID_HANDLE_VALUE ||
        !GetFileInformationByHandleEx(file.value,FileAttributeTagInfo,&flags,sizeof flags) ||
        flags.FileAttributes&(FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_OFFLINE)) return {};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.value,&size) || size.QuadPart<=0 || size.QuadPart>2ll*1024*1024*1024) return {};
    std::vector<BYTE> buffer(128*1024);
    BCRYPT_ALG_HANDLE alg=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    if (BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)<0) return {};
    bool ok=BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0)>=0;
    while (ok) {
        DWORD got=0;
        ok=ReadFile(file.value,buffer.data(),DWORD(buffer.size()),&got,nullptr)!=FALSE;
        if (!ok || !got) break;
        ok=BCryptHashData(hash,buffer.data(),got,0)>=0;
    }
    BYTE digest[32]{};
    if (ok) ok=BCryptFinishHash(hash,digest,sizeof digest,0)>=0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg,0);
    if (!ok) return {};
    std::wstring result;
    constexpr auto hex=L"0123456789abcdef";
    for (BYTE b:digest) { result+=hex[b>>4]; result+=hex[b&15]; }
    return result;
}
struct Receipt {
    std::wstring package;
    std::map<std::wstring,std::wstring> files;
};
inline bool Record(const std::wstring& dir,const std::wstring& package,const std::vector<std::wstring>& files) {
    Handle exe;
    auto digest=Digest(package,exe);
    if (digest.empty()) return false;
    std::wstring text=std::wstring(kHeader)+L"\n"+digest+L"\n";
    for (const auto& name:files) {
        if (!LegacyPayloadName(name) || name==L"THIRD-PARTY.txt") continue;
        Handle f;
        auto id=Digest(dir+L"\\"+name,f);
        if (id.empty()) return false;
        text+=name+L" "+id+L"\n";
    }
    Handle h;
    h.value=CreateFileW((dir+L"\\"+kRecord).c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    DWORD n=0, bytes=DWORD(text.size()*sizeof(wchar_t));
    return h.value!=INVALID_HANDLE_VALUE && WriteFile(h.value,text.data(),bytes,&n,nullptr) && n==bytes && FlushFileBuffers(h.value);
}
inline bool Load(const std::wstring& dir,Receipt& result) {
    Handle file;
    file.value=CreateFileW((dir+L"\\"+kRecord).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if (file.value==INVALID_HANDLE_VALUE) return false;
    FILE_ATTRIBUTE_TAG_INFO info{};
    if (!GetFileInformationByHandleEx(file.value,FileAttributeTagInfo,&info,sizeof info) ||
        (info.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT|FILE_ATTRIBUTE_DIRECTORY))) return false;
    std::wstring text(4096,0);
    DWORD n=0;
    if (!ReadFile(file.value,text.data(),8192,&n,nullptr) || n>=8192 || n%2) return false;
    text.resize(n/2);
    if (text.empty() || text.back()!=L'\n' || text.find(L'\0')!=text.npos) return false;
    size_t index=0;
    auto line=[&]() {
        auto end=text.find(L'\n',index);
        if (end==text.npos) return std::wstring{};
        auto value=text.substr(index,end-index);
        index=end+1; return value;
    };
    auto valid=[](const std::wstring& s){ return s.size()==64 && s.find_first_not_of(L"0123456789abcdef")==s.npos; };
    Receipt r;
    if (line()!=kHeader || !valid(r.package=line())) return false;
    while (index<text.size()) {
        auto row=line();
        auto split=row.find(L' ');
        if (split==row.npos) return false;
        auto name=row.substr(0,split), id=row.substr(split+1);
        if (!LegacyPayloadName(name) || !valid(id) || !r.files.emplace(name,id).second) return false;
    }
    if (!r.files.count(L"Pluto.exe")) return false;
    result=std::move(r);
    return true;
}
} // namespace glimpse::setup::repair
