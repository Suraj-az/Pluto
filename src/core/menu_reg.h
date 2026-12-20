// Retirement only. The in-app quick actions do not require a shell verb.
#pragma once
#include "core/thumb_reg.h"   // RegStr / SetStr / SameText
#include <utility>
#include <vector>

namespace glimpse::menureg {

constexpr wchar_t kClsid[] = L"{5C3A0E91-7B2D-4F8A-A6E4-2D9B1F07C3A5}";
constexpr wchar_t kDll[] = L"PlutoMenu64.dll";
constexpr wchar_t kVerb[] = L"Pluto";
inline const wchar_t* const* VerbParents() {
    static const wchar_t* const k[] = {L"*", L"Directory", L"Directory\\Background", L"Drive", nullptr};
    return k;
}

// The verb's values besides ExplorerCommandHandler (also used by src/menu/tools/classic_test.cpp).
// SubCommands = "" marks the verb as a cascade whose entries come from the handler (EnumSubCommands). The shell's own
// wrapper opens the cascade without it too (classic_test), but Explorer hosts differ, so the verb says it explicitly.
inline const std::vector<std::pair<const wchar_t*, const wchar_t*>>& VerbValues() {
    static const std::vector<std::pair<const wchar_t*, const wchar_t*>> v = {
        {L"MUIVerb", L"Pluto"},
        {L"SubCommands", L""},
        {L"NeverDefault", L""},          // never what a double-click does
        {L"MultiSelectModel", L"Player"},   // any number of items, one invocation
    };
    return v;
}

inline bool OwnServer(const std::wstring& server,const std::wstring& dir) {
    return server.empty() || thumbs::SameText(server,(dir+L"\\"+kDll).c_str());
}
inline void DeleteEmpty(const std::wstring& key) {
    HKEY h{};
    if (RegOpenKeyExW(HKEY_CURRENT_USER,key.c_str(),0,KEY_QUERY_VALUE,&h)!=ERROR_SUCCESS) return;
    DWORD children=0,values=0;
    auto status=RegQueryInfoKeyW(h,nullptr,nullptr,nullptr,&children,nullptr,nullptr,&values,nullptr,nullptr,nullptr,nullptr);
    RegCloseKey(h);
    if (!status && !children && !values) RegDeleteKeyW(HKEY_CURRENT_USER,key.c_str());
}

// Preserve another installation's class and any unrelated values or subkeys.
inline bool Retire(const std::wstring& classes,const std::wstring& dir) {
    const auto cls=classes+L"\\CLSID\\"+kClsid, dll=cls+L"\\InprocServer32";
    auto server=thumbs::RegStr(HKEY_CURRENT_USER,dll);
    if (!OwnServer(server,dir)) return false;
    bool changed=false;
    auto erase=[&](const std::wstring& key,const wchar_t* name,const wchar_t* expected) {
        if (thumbs::SameText(thumbs::RegStr(HKEY_CURRENT_USER,key,name),expected) &&
            RegDeleteKeyValueW(HKEY_CURRENT_USER,key.c_str(),name)==ERROR_SUCCESS) changed=true;
    };
    for (auto p=VerbParents();*p;++p) {
        auto key=classes+L"\\"+*p+L"\\shell\\"+kVerb;
        if (!thumbs::SameText(thumbs::RegStr(HKEY_CURRENT_USER,key,L"ExplorerCommandHandler"),kClsid)) continue;
        erase(key,L"ExplorerCommandHandler",kClsid);
        for (auto& kv:VerbValues()) erase(key,kv.first,kv.second);
        DeleteEmpty(key);
    }
    if (!server.empty()) {
        erase(dll,nullptr,server.c_str());
        erase(dll,L"ThreadingModel",L"Apartment");
        DeleteEmpty(dll);
        erase(cls,nullptr,L"Pluto right-click menu");
        DeleteEmpty(cls);
    }
    return changed;
}

} // namespace glimpse::menureg
