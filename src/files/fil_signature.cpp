// Offline Authenticode for the program card. Only the Windows system provider
// is loaded. Run after first paint, in the same worker as the file reader.
#include "fil_card.h"
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>
#include <mscat.h>
#include <mutex>

namespace glimpse::fil::card {
namespace {

struct Trust {
    HMODULE lib = LoadLibraryExW(L"wintrust.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#define ENTRY(name) decltype(&::name) name = lib ? reinterpret_cast<decltype(&::name)>(GetProcAddress(lib, #name)) : nullptr
    ENTRY(WinVerifyTrust);
    ENTRY(WTHelperProvDataFromStateData);
    ENTRY(WTHelperGetProvSignerFromChain);
    ENTRY(CryptCATAdminAcquireContext2);
    ENTRY(CryptCATAdminCalcHashFromFileHandle2);
    ENTRY(CryptCATAdminEnumCatalogFromHash);
    ENTRY(CryptCATCatalogInfoFromContext);
    ENTRY(CryptCATAdminReleaseCatalogContext);
    ENTRY(CryptCATAdminReleaseContext);
#undef ENTRY
    bool Catalogs() const {
        return CryptCATAdminAcquireContext2 && CryptCATAdminCalcHashFromFileHandle2 &&
            CryptCATAdminEnumCatalogFromHash && CryptCATCatalogInfoFromContext &&
            CryptCATAdminReleaseCatalogContext && CryptCATAdminReleaseContext;
    }
    LONG Check(WINTRUST_FILE_INFO* file, WINTRUST_CATALOG_INFO* catalog, wchar_t (&publisher)[256]) const {
        GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        WINTRUST_DATA data{sizeof data};
        data.dwUIChoice = WTD_UI_NONE;
        data.fdwRevocationChecks = WTD_REVOKE_NONE;
        data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL | WTD_REVOCATION_CHECK_NONE | WTD_DISABLE_MD2_MD4;
        data.dwUnionChoice = catalog ? WTD_CHOICE_CATALOG : WTD_CHOICE_FILE;
        if (catalog) data.pCatalog = catalog;
        else data.pFile = file;
        data.dwStateAction = WTD_STATEACTION_VERIFY;
        LONG result = WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
        // Only identify a signer from the verified provider state. The PE
        // version resource and the first embedded certificate are untrusted.
        if (result == ERROR_SUCCESS && data.hWVTStateData && WTHelperProvDataFromStateData && WTHelperGetProvSignerFromChain) {
            auto* provider = WTHelperProvDataFromStateData(data.hWVTStateData);
            auto* chain = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
            if (chain && chain->csCertChain && chain->pasCertChain && chain->pasCertChain[0].pCert) {
                auto* leaf = chain->pasCertChain[0].pCert;
                if (CertGetNameStringW(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, nullptr, 0) <= _countof(publisher))
                    CertGetNameStringW(leaf, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0, nullptr, publisher, _countof(publisher));
            }
        }
        data.dwStateAction = WTD_STATEACTION_CLOSE;
        WinVerifyTrust(static_cast<HWND>(INVALID_HANDLE_VALUE), &action, &data);
        return result;
    }
};

std::wstring Explain(LONG result, bool catalog, const wchar_t* publisher) {
    if (result == ERROR_SUCCESS && *publisher)
        return std::wstring(catalog ? L"Verified offline · Windows catalog · " : L"Verified offline · embedded · ") + publisher;
    if (result == ERROR_SUCCESS) return catalog ? L"Verified offline · Windows catalog" : L"Verified offline · embedded";
    if (result == TRUST_E_BAD_DIGEST) return L"Signature mismatch · file contents changed";
    if (result == CERT_E_REVOKED || result == TRUST_E_EXPLICIT_DISTRUST) return L"Rejected by Windows";
    if (result == CERT_E_EXPIRED) return L"Certificate expired or not yet valid";
    if (result == TRUST_E_NOSIGNATURE && !catalog) return L"No signature found locally";
    if (result == CERT_E_CHAINING || result == CERT_E_UNTRUSTEDROOT) return L"Inconclusive · certificate chain not trusted locally";
    return L"Inconclusive · Windows could not verify offline";
}
} // namespace

std::wstring OfflineSignature(const FileInfo& file, const doc::Stop& stop) {
    // Bound the extra I/O. Never initiate a remote lookup, retry on a new
    // process, or ask the broker for broader access on behalf of a preview.
    constexpr uint64_t limit = 256ull << 20;
    if (file.size > limit) return L"Not checked · file exceeds 256 MiB";
    if (file.path.size() < 3 || file.path[1] != L':' || (file.attrs & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_REPARSE_POINT)) ||
        GetDriveTypeW(file.path.substr(0, 3).c_str()) != DRIVE_FIXED) return L"Not checked · local files only";
    static std::timed_mutex lane;
    const ULONGLONG deadline = GetTickCount64() + 5000;
    std::unique_lock<std::timed_mutex> lock(lane, std::defer_lock);
    while (!lock.try_lock_for(std::chrono::milliseconds(25))) {
        if (stop()) return {};
        if (GetTickCount64() >= deadline) return L"Unavailable · Windows is busy";
    }
    if (stop()) return {};
    static const Trust api;
    if (!api.WinVerifyTrust) return L"Unavailable · Windows trust provider";
    struct File {
        HANDLE h;
        ~File() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
    } input{CreateFileW(file.path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    BY_HANDLE_FILE_INFORMATION info{};
    if (input.h == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(input.h, &info) ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
        info.nFileSizeHigh || info.nFileSizeLow != file.size || CompareFileTime(&file.modified, &info.ftLastWriteTime))
        return L"Unavailable · file busy or changed";
    wchar_t resolved[1024]{};
    const DWORD n = GetFinalPathNameByHandleW(input.h, resolved, _countof(resolved), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (n < 7 || n >= _countof(resolved) || resolved[5] != L':' || GetDriveTypeW(std::wstring(resolved + 4, 3).c_str()) != DRIVE_FIXED)
        return L"Unavailable · local path required";
    WINTRUST_FILE_INFO target{sizeof target, file.path.c_str(), input.h};
    wchar_t publisher[256]{};
    const LONG embedded = api.Check(&target, nullptr, publisher);
    if (embedded != TRUST_E_NOSIGNATURE) return Explain(embedded, false, publisher);
    if (stop()) return {};
    if (!api.Catalogs()) return L"Inconclusive · catalogs unavailable";
    bool complete = true;
    for (const auto algorithm : {L"SHA256", L"SHA1"}) {
        if (stop()) return {};
        if (GetTickCount64() >= deadline) return L"Inconclusive · offline check timed out";
        struct Catalog {
            const Trust& api;
            HCATADMIN admin{};
            HCATINFO entry{};
            ~Catalog() {
                if (entry) api.CryptCATAdminReleaseCatalogContext(admin, entry, 0);
                if (admin) api.CryptCATAdminReleaseContext(admin, 0);
            }
        } cat{api};
        BYTE hash[64]{};
        DWORD size = sizeof hash;
        if (!api.CryptCATAdminAcquireContext2(&cat.admin, nullptr, algorithm, nullptr, 0) ||
            !SetFilePointerEx(input.h, {}, nullptr, FILE_BEGIN) ||
            !api.CryptCATAdminCalcHashFromFileHandle2(cat.admin, input.h, &size, hash, 0) || !size || size > sizeof hash) {
            complete = false;
            continue;
        }
        if (stop()) return {};
        SetLastError(ERROR_SUCCESS);
        cat.entry = api.CryptCATAdminEnumCatalogFromHash(cat.admin, hash, size, 0, nullptr);
        if (!cat.entry) {
            const DWORD error = GetLastError();
            if (error != ERROR_NOT_FOUND && error != ERROR_SUCCESS) complete = false;
            continue;
        }
        CATALOG_INFO found{sizeof found};
        if (!api.CryptCATCatalogInfoFromContext(cat.entry, &found, 0)) { complete = false; continue; }
        std::wstring tag;
        for (DWORD i = 0; i < size; ++i) tag += Format(L"%02X", unsigned(hash[i]));
        WINTRUST_CATALOG_INFO member{sizeof member};
        member.pcwszCatalogFilePath = found.wszCatalogFile;
        member.pcwszMemberTag = tag.c_str();
        member.pcwszMemberFilePath = file.path.c_str();
        member.hMemberFile = input.h;
        member.pbCalculatedFileHash = hash;
        member.cbCalculatedFileHash = size;
        member.hCatAdmin = cat.admin;
        return Explain(api.Check(nullptr, &member, publisher), true, publisher);
    }
    return complete ? Explain(embedded, false, publisher) : L"Inconclusive · catalogs unavailable";
}
} // namespace glimpse::fil::card
