// PlutoSetup - install engine: embedded payload -> staging folder -> swap with the installed folder.
#include "setup/setup_engine.h"
#include "setup/setup_repair.h"
#include "core/version.h"
#include <compressapi.h>
#include <winioctl.h>
#include <thread>
#include <exdisp.h>
#include <shldisp.h>
#include <shlguid.h>
#include <cstring>

namespace glimpse::setup {

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------- CRC-32 (zip polynomial)
uint32_t Crc32(const uint8_t* d, size_t n, uint32_t crc) {
    static uint32_t table[256];
    static bool init = false;
    if (!init) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        init = true;
    }
    crc = ~crc;
    for (size_t i = 0; i < n; ++i) crc = table[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

// ---------------------------------------------------------------- payload (RCDATA "PAYLOAD", made by installer\build-setup.ps1)
// "PLZ1", the number of files, pieces and blocks; the files (name, size, CRC-32); the pieces in the order they follow
// each other (file, offset, length); the blocks (size, packed size); the packed blocks. A block is up to 64 MB of that
// stream packed with Windows' own LZMS. ffmpeg.exe and ffprobe.exe are almost the same program: their pieces take turns,
// so a block holds both and the second one costs next to nothing.
namespace {

struct PFile { std::wstring name; uint64_t size = 0; uint32_t crc = 0; };
struct PPiece { uint32_t file; uint64_t off; uint32_t len; };
struct PBlock { uint32_t raw, packed; size_t at; };
struct Payload { std::vector<PFile> files; std::vector<PPiece> pieces; std::vector<PBlock> blocks; };

uint16_t U16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
uint32_t U32(const uint8_t* p) { return uint32_t(p[0] | (p[1] << 8) | (p[2] << 16) | (uint32_t(p[3]) << 24)); }

bool PayloadBytes(const uint8_t*& data, size_t& size) {
    HRSRC r = FindResourceW(nullptr, L"PAYLOAD", MAKEINTRESOURCEW(10) /*RT_RCDATA*/);
    if (!r) return false;
    HGLOBAL g = LoadResource(nullptr, r);
    if (!g) return false;
    data = static_cast<const uint8_t*>(LockResource(g));
    size = SizeofResource(nullptr, r);
    return data && size > 22;
}

bool SafeName(const std::wstring& n) {
    return n!=repair::kRecord && InstallPayloadName(n);
}

bool ParsePayload(const uint8_t* d, size_t n, Payload& out, std::wstring& err) {
    size_t p = 0;
    auto need = [&](size_t k) { return n - p >= k; };
    auto u64 = [&](size_t at) { return uint64_t(U32(d + at)) | uint64_t(U32(d + at + 4)) << 32; };
    err = L"The setup's payload is damaged. Download PlutoSetup again.";
    if (n < 16 || memcmp(d, "PLZ1", 4)) return false;
    uint32_t nf = U32(d + 4), np = U32(d + 8), nb = U32(d + 12);
    if (nf > 10000 || np > 100000 || nb > 1000) return false;
    p = 16;
    for (uint32_t i = 0; i < nf; ++i) {
        if (!need(2)) return false;
        size_t nlen = U16(d + p);
        if (!need(2 + nlen + 12)) return false;
        PFile f;
        int wn = MultiByteToWideChar(CP_UTF8, 0, (const char*)d + p + 2, int(nlen), nullptr, 0);
        f.name.resize(wn);
        MultiByteToWideChar(CP_UTF8, 0, (const char*)d + p + 2, int(nlen), f.name.data(), wn);
        p += 2 + nlen;
        f.size = u64(p);
        f.crc = U32(d + p + 8);
        p += 12;
        if (!SafeName(f.name)) { err = L"The setup's payload contains an unsupported entry: " + f.name; return false; }
        out.files.push_back(std::move(f));
    }
    uint64_t stream = 0, packed = 0;
    for (uint32_t i = 0; i < np; ++i, p += 16) {
        if (!need(16)) return false;
        PPiece s{U32(d + p), u64(p + 4), U32(d + p + 12)};
        if (s.file >= nf || s.off + s.len > out.files[s.file].size) return false;
        stream += s.len;
        out.pieces.push_back(s);
    }
    for (uint32_t i = 0; i < nb; ++i, p += 8) {
        if (!need(8)) return false;
        PBlock b{U32(d + p), U32(d + p + 4), 0};
        if (!b.raw || b.raw > (64u << 20)) return false;
        stream -= b.raw;
        out.blocks.push_back(b);
    }
    for (auto& b : out.blocks) { b.at = p + size_t(packed); packed += b.packed; }
    if (stream != 0 || packed != n - p) return false;
    err.clear();
    return true;
}

bool WriteAll(const std::wstring& path, const uint8_t* d, size_t n) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    while (n && ok) {
        DWORD chunk = DWORD(std::min<size_t>(n, 4u << 20)), w = 0;
        ok = WriteFile(h, d, chunk, &w, nullptr) && w == chunk;
        d += chunk; n -= chunk;
    }
    ok = CloseHandle(h) && ok;
    if (!ok) DeleteFileW(path.c_str());
    return ok;
}

std::wstring LastErrorText(DWORD e = GetLastError()) {
    wchar_t* msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, e, 0, (LPWSTR)&msg, 0, nullptr);
    std::wstring s = msg ? msg : L"";
    LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
    return s.empty() ? L"error " + std::to_wstring(e) : s;
}

bool SecurityBlock(DWORD code) {
    return code == ERROR_VIRUS_INFECTED || code == ERROR_VIRUS_DELETED;
}

// Keep the original error through cleanup and rollback. A second attempt
// can report only "file not found" if the first one caused quarantine.
std::wstring FileFailure(InstallResult& result, const wchar_t* action, const std::wstring& file, DWORD code) {
    if (!SecurityBlock(code)) return action + file + L": " + LastErrorText(code);
    result.securityBlock = code;
    result.restart.clear();
    return L"Windows security software blocked " + LeafName(file) + L" (error " + std::to_wstring(code) +
        L"). Check Protection history in Windows Security or your antivirus log. Keep protection on and share the detection name and Pluto version with the developer.";
}

bool MoveRetry(const std::wstring& from, const std::wstring& to, DWORD ms, const InstallOptions* test = nullptr) {
    DWORD t0 = GetTickCount();
    for (;;) {
        if ((!test || !test->test || test->test(L"publish-file")) && MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
        DWORD code = GetLastError();
        if (SecurityBlock(code) || GetTickCount() - t0 >= ms) {
            SetLastError(code);
            return false;
        }
        Sleep(150);
    }
}

// Windows' transparent file compression (what Compact OS uses): the helper programs take a third of the space and start
// just as fast. Only where the drive has it (NTFS); a failure changes nothing.
void PackOnDisk(const std::wstring& path, const LogFn& log) {
    struct { DWORD wofVersion, provider, version, algorithm, flags; } in{1, 2 /*file*/, 1, 1 /*LZX*/, 0};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    DWORD n = 0, t0 = GetTickCount();
    BOOL ok = DeviceIoControl(h, 0x9030C /*FSCTL_SET_EXTERNAL_BACKING*/, &in, sizeof in, nullptr, 0, &n, nullptr);
    DWORD e = ok ? 0 : GetLastError();
    CloseHandle(h);
    DWORD hi = 0, lo = GetCompressedFileSizeW(path.c_str(), &hi);
    if (log) log(L"packed " + LeafName(path) + (ok ? L" to " + std::to_wstring(((uint64_t(hi) << 32 | lo)) >> 20) + L" MB" : L": error " + std::to_wstring(e)) + L" in " +
                 std::to_wstring(GetTickCount() - t0) + L" ms");
}
bool Packable(const std::wstring& n) { return n == L"ffmpeg.exe" || n == L"ffprobe.exe"; }

double g_unpackRate = 100000.0;   // unpacked bytes per ms (refined after each block)

bool ExtractPayload(const std::wstring& stage, uint64_t totalBytes, float f0, float f1, const ProgressFn& progress,
                    const HintFn& hint, const LogFn& log, const std::function<bool()>& stop, std::wstring& err, InstallResult& result) {
    const uint8_t* d = nullptr;
    size_t n = 0;
    if (!PayloadBytes(d, n)) { err = L"This setup has no program files inside (payload missing)."; return false; }
    Payload pl;
    if (!ParsePayload(d, n, pl, err)) return false;
    if (!CreateDirs(stage)) { err = L"Couldn't create " + stage + L": " + LastErrorText(); return false; }
    struct Out { HANDLE h = INVALID_HANDLE_VALUE; uint32_t crc = 0; uint64_t next = 0; };
    std::vector<Out> outs(pl.files.size());
    struct Closer { std::vector<Out>& o; ~Closer() { for (auto& x : o) if (x.h != INVALID_HANDLE_VALUE) CloseHandle(x.h); } } closer{outs};
    DECOMPRESSOR_HANDLE dec = nullptr;
    if (!CreateDecompressor(COMPRESS_ALGORITHM_LZMS, nullptr, &dec)) { err = L"Windows couldn't unpack the program files: " + LastErrorText(); return false; }
    struct DecCloser { DECOMPRESSOR_HANDLE h; ~DecCloser() { CloseDecompressor(h); } } decCloser{dec};
    std::vector<uint8_t> buf;
    uint64_t done = 0;
    auto frac = [&](uint64_t b) { return f0 + (f1 - f0) * float(totalBytes ? double(b) / double(totalBytes) : 1.0); };
    size_t pi = 0;
    uint32_t inPiece = 0;
    for (const PBlock& b : pl.blocks) {
        if (stop()) return false;
        if (progress && pi < pl.pieces.size()) progress(frac(done), L"Unpacking " + LeafName(pl.files[pl.pieces[pi].file].name) + L"\u2026");
        if (hint) hint(ProgressHint{frac(done), frac(done + b.raw), b.raw / g_unpackRate});
        DWORD t0 = GetTickCount();
        if (buf.size() < b.raw) buf.resize(b.raw);
        SIZE_T got = 0;
        if (!Decompress(dec, d + b.at, b.packed, buf.data(), b.raw, &got) || got != b.raw) {
            err = L"The setup file is damaged. Download PlutoSetup again.";
            if (log) log(L"block failed: " + LastErrorText());
            return false;
        }
        for (uint32_t at = 0; at < b.raw && pi < pl.pieces.size();) {
            const PPiece& s = pl.pieces[pi];
            PFile& f = pl.files[s.file];
            Out& o = outs[s.file];
            std::wstring target = stage + L"\\" + f.name;
            if (o.h == INVALID_HANDLE_VALUE) {
                CreateDirs(ParentDir(target));
                o.h = CreateFileW(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (o.h == INVALID_HANDLE_VALUE) { err = FileFailure(result, L"Couldn't write ", target, GetLastError()); return false; }
            }
            uint32_t k = std::min(s.len - inPiece, b.raw - at);
            if (s.off + inPiece != o.next) { err = L"The setup file is damaged. Download PlutoSetup again."; return false; }
            DWORD w = 0;
            if (k && !WriteFile(o.h, buf.data() + at, k, &w, nullptr)) {
                err = FileFailure(result, L"Couldn't write ", target, GetLastError());
                return false;
            }
            if (w != k) {
                err = FileFailure(result, L"Couldn't write ", target, ERROR_WRITE_FAULT);
                return false;
            }
            o.crc = Crc32(buf.data() + at, k, o.crc);
            o.next += k;
            at += k;
            inPiece += k;
            if (inPiece == s.len) { ++pi; inPiece = 0; }
        }
        done += b.raw;
        DWORD dt = GetTickCount() - t0;
        if (dt > 50) g_unpackRate = double(b.raw) / dt;
        if (log) log(L"unpacked " + std::to_wstring(b.raw >> 20) + L" MB in " + std::to_wstring(dt) + L" ms");
    }
    if (stop()) return false;
    std::vector<std::jthread> pack;   // join even if a later file fails to close or verify
    for (size_t i = 0; i < pl.files.size(); ++i) {
        const PFile& f = pl.files[i];
        std::wstring target = stage + L"\\" + f.name;
        if (outs[i].h == INVALID_HANDLE_VALUE && f.size == 0) { CreateDirs(ParentDir(target)); WriteAll(target, nullptr, 0); continue; }
        if (outs[i].next != f.size || outs[i].crc != f.crc) {
            err = L"The setup file is damaged: " + f.name + L" failed its checksum. Download PlutoSetup again.";
            return false;
        }
        BOOL ok = CloseHandle(outs[i].h);
        outs[i].h = INVALID_HANDLE_VALUE;
        if (!ok) { err = FileFailure(result, L"Couldn't write ", target, GetLastError()); return false; }
        if (Packable(f.name)) pack.emplace_back([target, &log] { PackOnDisk(target, log); });
    }
    if (progress) progress(frac(done), L"Saving disk space\u2026");
    for (auto& t : pack) t.join();
    return true;
}

bool IniAutostart(const std::wstring& ini, bool def) {
    if (!FileExists(ini)) return def;
    wchar_t v[32] = {};
    GetPrivateProfileStringW(L"Pluto", L"autostart", L"", v, _countof(v), ini.c_str());
    std::wstring s = v;
    for (auto& c : s) c = towlower(c);
    if (s.empty()) return def;
    return s == L"1" || s == L"true" || s == L"yes" || s == L"on";
}

bool SameFile(const std::wstring& a, const std::wstring& b);

// Publish just the payload paths, leaving everything else in the install directory.
bool ReplaceInPlace(const std::wstring& stage, const std::wstring& backup, const std::wstring& dir,
                    const std::vector<std::wstring>& files, const std::vector<std::wstring>& previous,
                    bool& recovery, std::wstring& err, InstallResult& result, const InstallOptions& options) {
    std::vector<std::pair<std::wstring, std::wstring>> moved;
    std::vector<std::wstring> added;
    InstallDirectoryPins parents;
    auto owned = [&](const std::wstring& file) {
        if (std::any_of(previous.begin(), previous.end(),
                        [&file](const auto& old) { return !_wcsicmp(file.c_str(), old.c_str()); })) return true;
        // This same file, put there by an update that a power cut stopped.
        return PlainOwnedFile(dir + L"\\" + file) && SameFile(dir + L"\\" + file, stage + L"\\" + file);
    };
    for (const auto& f : files) {
        const auto dst = dir + L"\\" + f;
        const auto parent = ParentDir(dst);
        const auto attrs = GetFileAttributesW(dst.c_str());
        if (!PlainInstallPath(parent) ||
            (attrs != INVALID_FILE_ATTRIBUTES ? !owned(f) || !PlainOwnedFile(dst) : !MissingPath(GetLastError()))) {
            err = L"An existing path blocks setup: " + dst;
            return false;
        }
    }
    for (const auto& f : files) {
        auto src = stage + L"\\" + f, dst = dir + L"\\" + f, bak = backup + L"\\" + f;
        if (!PlainInstallPath(ParentDir(dst)) || !CreateDirs(ParentDir(dst)) || !parents.Hold(ParentDir(dst))) {
            err = L"Couldn't create " + ParentDir(dst);
            break;
        }
        if (PlainOwnedFile(dst) && owned(f)) {
            if (!CreateDirs(ParentDir(bak)) || !MoveRetry(dst, bak, 1000)) {
                err = FileFailure(result, L"Couldn't keep the previous file ", dst, GetLastError());
                break;
            }
            moved.push_back({dst, bak});
        }
        if (!MoveRetry(src, dst, 1000, &options)) {
            err = FileFailure(result, L"Couldn't install ", dst, GetLastError());
            break;
        }
        added.push_back(dst);
    }
    if (added.size() != files.size()) {
        for (auto i = added.rbegin(); i != added.rend(); ++i)
            if (!PlainInstallPath(ParentDir(*i)) || !DeleteFileW(i->c_str())) recovery = true;
        for (auto i = moved.rbegin(); i != moved.rend(); ++i)
            if (!PlainInstallPath(ParentDir(i->first)) || !MoveRetry(i->second, i->first, 1000)) recovery = true;
        return false;
    }
    for (auto& m : moved) if (!RemoveOwnedFile(m.second)) recovery = true;
    return true;
}

bool IsElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION el{};
    DWORD n = 0;
    BOOL ok = GetTokenInformation(tok, TokenElevation, &el, sizeof el, &n);
    CloseHandle(tok);
    return ok && el.TokenIsElevated;
}

// Starts a program through Explorer's desktop (runs at Explorer's, i.e. the user's normal, integrity level).
bool ShellExecuteAsUser(const std::wstring& file, const std::wstring& args, const std::wstring& dir) {
    ComPtr<IShellWindows> sw;
    if (FAILED(CoCreateInstance(CLSID_ShellWindows, nullptr, CLSCTX_LOCAL_SERVER, IID_PPV_ARGS(&sw)))) return false;
    VARIANT empty{};
    long hwnd = 0;
    ComPtr<IDispatch> disp;
    if (sw->FindWindowSW(&empty, &empty, SWC_DESKTOP, &hwnd, SWFO_NEEDDISPATCH, &disp) != S_OK || !disp) return false;
    ComPtr<IServiceProvider> sp;
    ComPtr<IShellBrowser> sb;
    ComPtr<IShellView> sv;
    ComPtr<IDispatch> bg;
    ComPtr<IShellFolderViewDual> fv;
    ComPtr<IDispatch> app;
    ComPtr<IShellDispatch2> sd;
    if (FAILED(disp.As(&sp)) || FAILED(sp->QueryService(SID_STopLevelBrowser, IID_PPV_ARGS(&sb))) ||
        FAILED(sb->QueryActiveShellView(&sv)) || FAILED(sv->GetItemObject(SVGIO_BACKGROUND, IID_PPV_ARGS(&bg))) ||
        FAILED(bg.As(&fv)) || FAILED(fv->get_Application(&app)) || FAILED(app.As(&sd)))
        return false;
    BSTR f = SysAllocString(file.c_str());
    VARIANT a{}, d{}, op{}, show{};
    a.vt = VT_BSTR; a.bstrVal = SysAllocString(args.c_str());
    d.vt = VT_BSTR; d.bstrVal = SysAllocString(dir.c_str());
    op.vt = VT_BSTR; op.bstrVal = SysAllocString(L"open");
    show.vt = VT_I4; show.lVal = SW_SHOWNORMAL;
    HRESULT hr = sd->ShellExecute(f, a, d, op, show);
    SysFreeString(f);
    VariantClear(&a); VariantClear(&d); VariantClear(&op);
    return SUCCEEDED(hr);
}

} // namespace

PayloadInfo InspectPayload() {
    PayloadInfo pi;
    const uint8_t* d = nullptr;
    size_t n = 0;
    if (!PayloadBytes(d, n)) { pi.error = L"This setup has no program files inside (payload missing)."; return pi; }
    Payload pl;
    if (!ParsePayload(d, n, pl, pi.error)) return pi;
    bool hasExe = false;
    for (auto& f : pl.files) {
        pi.totalBytes += f.size;
        pi.diskBytes += Packable(f.name) ? f.size * 36 / 100 : f.size;   // what it takes once packed on the disk
        pi.files++;
        if (CompareStringOrdinal(f.name.c_str(), -1, L"Pluto.exe", -1, TRUE) == CSTR_EQUAL) hasExe = true;
    }
    if (!hasExe) { pi.error = L"The setup's payload has no Pluto.exe."; return pi; }
    pi.ok = true;
    return pi;
}

const wchar_t* DestinationProblem(const Paths& p, const std::wstring& from, const std::wstring& dir, uint64_t bytes) {
    if (!from.empty() && SamePath(from, dir)) return nullptr;
    if (auto problem = LocationProblem(dir)) return problem;
    if (!from.empty()) { if (auto problem = MoveProblem(from, dir)) return problem; }
    else {
        std::vector<std::wstring> files;
        if (!EmptyInstallFolder(dir) && !RecognizeInstall(p, dir, files)) return L"This folder already has files in it. Choose an empty folder or another location.";
    }
    if (!MayCreateIn(dir)) return kNoAccess;
    ULARGE_INTEGER space{};
    if (GetDiskFreeSpaceExW(dir.substr(0, 3).c_str(), &space, nullptr, nullptr) && space.QuadPart < bytes)
        return L"There isn’t enough free space on this drive. Free some space or choose another one.";
    return nullptr;
}

namespace {

// Byte for byte the same file (settings are small).
bool SameFile(const std::wstring& a, const std::wstring& b) {
    auto read = [](const std::wstring& path, std::vector<BYTE>& out) {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        LARGE_INTEGER size{};
        if (h == INVALID_HANDLE_VALUE) return false;
        bool ok = GetFileSizeEx(h, &size) && size.QuadPart < 64 << 20;
        out.resize(ok ? size_t(size.QuadPart) : 0);
        DWORD got = 0;
        ok = ok && ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size();
        CloseHandle(h);
        return ok;
    };
    std::vector<BYTE> x, y;
    return read(a, x) && read(b, y) && x == y;
}

// "Start fresh": the settings of a new installation. With a file there, Pluto doesn't look for older ones (Glimpse's).
bool WriteFreshSettings(const std::wstring& file) {
    const char text[] = "[Pluto]\r\nautostart=1\r\n";
    return WriteAll(file, reinterpret_cast<const uint8_t*>(text), sizeof text - 1);
}

} // namespace

InstallResult RunInstall(const Paths& p, const InstallOptions& o, const ProgressFn& progress, const HintFn& hint, const LogFn& log) {
    InstallResult r;
    auto step = [&](float f, const std::wstring& s) { if (progress) progress(f, s); if (log) log(s); };
    auto at = [&](const wchar_t* point) { return !o.test || o.test(point); };
    auto stop = [&] { return o.cancel && o.cancel->load() == 1; };
    std::wstring dir = InstallDestination(o.dir,false);
    const bool moving = !o.from.empty() && !SamePath(o.from, dir);
    const std::wstring from = moving ? FullPathOf(o.from) : dir;   // where Pluto is (or will be) and its settings are
    SetupFileLock lock;
    if (!lock) { r.error = L"Another Pluto setup is already running."; return r; }
    switch (RecoverMove(p, log)) {
    case Recovered::Waiting: r.error = EditorsOpenText(); return r;
    case Recovered::Retry: r.error = kRecoveryRetry; return r;
    case Recovered::Nothing: break;
    default:
        if (!o.from.empty() && !SamePath(ReadInstalled(p).location, o.from)) {
            r.error = L"Setup finished an earlier move first. Pluto is in another folder now. Run setup again.";
            return r;
        }
    }
    CleanLeftovers(p);
    if (auto problem=LocationProblem(dir)) { r.error=problem; return r; }
    MoveRecord move;
    if (moving) {
        if (auto problem = MoveProblem(from, dir)) { r.error = problem; return r; }
        if (!RecognizeInstall(p, from, move.files)) {
            r.error = L"Setup couldn't verify the installation in " + from + L", so it wasn't moved. Repair it there first.";
            return r;
        }
    }
    std::vector<std::wstring> previous;
    bool existing = RecognizeInstall(p, dir, previous);
    if (!existing && !EmptyInstallFolder(dir)) {
        r.error = L"Choose an empty folder or a verified Pluto installation. Setup left this folder alone.";
        return r;
    }
    PayloadInfo pi = InspectPayload();
    if (!pi.ok) { r.error = pi.error; return r; }
    std::wstring parent = ParentDir(dir);
    if (!PlainInstallPath(parent) && parent.size() != 3) { r.error = L"The folder changed before setup could prepare it."; return r; }
    if (!existing && !MayCreateIn(dir)) { r.error = kNoAccess; return r; }
    if (!CreateDirs(parent)) { r.error = L"Couldn't create " + parent + L": " + LastErrorText(); return r; }

    // A folder made here goes again if nothing gets installed. Declared first: the pins below let go of it before this runs.
    struct NewFolder {
        std::wstring dir;
        ~NewFolder() { if (!dir.empty()) RemoveDirectoryW(dir.c_str()); }   // only an empty one
    } made;
    InstallDirectoryPins root;
    if (!root.Hold(parent)) {
        r.error = L"Cannot access the parent folder. Choose a writable folder without links.";
        return r;
    }
    if (!DirExists(dir)) made.dir = dir;
    if (!CreateDirs(dir) || !root.Pin(dir)) {
        r.error = L"Cannot create or open the Pluto folder. Choose another writable location.";
        return r;
    }
    // Everything is unpacked before ffmpeg is packed on the disk, so the peak is the full size.
    ULARGE_INTEGER freeBytes{};
    if ((GetDiskFreeSpaceExW(dir.c_str(),&freeBytes,nullptr,nullptr) && freeBytes.QuadPart<pi.totalBytes) || !at(L"space")) {
        r.error=L"There isn’t enough free space. Free some space or choose another drive.";
        return r;
    }
    previous.clear();
    existing = RecognizeInstall(p, dir, previous);
    if (!existing && !EmptyInstallFolder(dir)) {
        r.error = L"The selected folder changed before setup could prepare it.";
        return r;
    }

    const std::wstring ini = dir + L"\\pluto.ini", oldIni = from + L"\\pluto.ini", keptIni = p.dataDir + L"\\pluto.ini";
    if (GetFileAttributesW(oldIni.c_str()) != INVALID_FILE_ATTRIBUTES && !PlainOwnedFile(oldIni)) {
        r.error = L"The settings path is not a regular file. Setup left it alone.";
        return r;
    }
    const bool hadStartMenu = ShortcutIsOurs(p.startMenuLnk, from);   // a choice that an update and a move keep

    // Asked at the start, while the person is still looking. The running Pluto goes on until the new files are ready.
    step(0.005f, L"Closing Quick Edit windows (save your changes there)…");
    if (!CloseEditors(from, 60000, log)) { r.error = EditorsOpenText(); return r; }

    // Stage beside the target. Never adopt or delete a predictable .new/.old directory.
    struct Work {
        const Paths& p;
        std::wstring dir;
        ~Work() { if (!dir.empty() && DeleteTreeRetry(dir, 1000)) DropCleanup(p, dir); }
    } staging{p, SetupUniqueFolder(parent)};
    const std::wstring work = staging.dir;
    if (work.empty()) { r.error = L"Couldn't reserve a staging folder."; return r; }
    AddCleanup(p, work);   // cut off while unpacking: the next setup removes it
    const auto stage = work + L"\\payload", backup = work + L"\\previous";
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    Payload payload;
    std::wstring err;
    std::vector<std::wstring> files;
    bool recovery = false;
    if (!PayloadBytes(bytes, size) || !ParsePayload(bytes, size, payload, err) ||
        !ExtractPayload(stage, pi.totalBytes, 0.02f, 0.84f, progress, hint, log, stop, err, r) || !at(L"unpacked")) {
        r.cancelled = err.empty() && stop();
        if (!r.cancelled) r.error = err.empty() ? L"Couldn't read the setup payload." : err;
        return r;
    }
    for (const auto& f : payload.files) files.push_back(f.name);
    // The receipt is optional on media that cannot be reread. A failure
    // must not prevent install or make an unchecked package launchable.
    if (repair::Record(stage,SelfExe(),files)) files.emplace_back(repair::kRecord);
    else if (log) log(L"Repair fingerprint unavailable. Use the original installer manually.");
    if (!WriteInstallManifest(stage + L"\\" + kInstallManifest, dir, files)) {
        r.error = L"Couldn't record which files belong to Pluto.";
        return r;
    }
    files.emplace_back(kInstallManifest);
    if (int running = 0; o.cancel && !o.cancel->compare_exchange_strong(running, 2)) { r.cancelled = true; return r; }

    // From here on it can't be called off.
    step(0.85f, L"Closing Pluto…");
    if (!CloseEditors(from, 0, log)) { r.error = EditorsOpenText(); return r; }   // one opened meanwhile
    r.wasRunning = StopProcessesIn(from, 5000, log);
    if (r.wasRunning) r.restart = from;
    // Glimpse is Pluto's name before 1.3: quit it now (it would hold the same keyboard hook) and migrate it once
    // Pluto is in place.
    OldGlimpse glimpse = FindGlimpse(p);
    if (glimpse.Present()) {
        if (log) log(L"found Glimpse " + glimpse.version + L" in " + glimpse.dir + (glimpse.ini.empty() ? L"" : L", settings " + glimpse.ini));
        step(0.87f, L"Closing Glimpse…");
        if (!glimpse.dir.empty() && !ProcessesIn(glimpse.dir).empty()) r.wasRunning++;
        StopGlimpse(glimpse, log);
    }
    if (!at(L"stopped")) { r.error = L"stopped"; return r; }

    // Settings. Pluto has written its last ones by now.
    const std::wstring& current = PlainOwnedFile(oldIni) ? oldIni : keptIni;
    if (o.fresh && PlainOwnedFile(current)) {
        const auto copy = p.dataDir + L"\\" + kResetBackup;
        if (!PlainInstallPath(p.dataDir) || !CreateDirs(p.dataDir) || (FileExists(copy) && !PlainOwnedFile(copy)) ||
            !CopyFileW(current.c_str(), (work + L"\\before.ini").c_str(), TRUE) ||
            !MoveFileExW((work + L"\\before.ini").c_str(), copy.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED | MOVEFILE_WRITE_THROUGH)) {
            r.error = L"Couldn't keep a copy of the current settings, so nothing was reset or installed.";
            return r;
        }
        if (log) log(L"old settings kept as " + copy);
    }
    if (o.fresh && !WriteFreshSettings(work + L"\\fresh.ini")) {
        r.error = L"Couldn't prepare the new settings. The installed files were left alone.";
        return r;
    }
    // Keep a recovery copy alongside the previous payload if rollback ever needs manual repair.
    if (PlainOwnedFile(oldIni) && !CopyFileW(oldIni.c_str(), (work + L"\\pluto.ini").c_str(), TRUE)) {
        r.error = L"Couldn't preserve a copy of the current settings. The installed files were left alone.";
        return r;
    }

    SavedKey key;
    if (moving) {
        step(0.89f, L"Moving to the new folder…");
        const std::wstring source = o.fresh ? work + L"\\fresh.ini" : oldIni;
        if (PlainOwnedFile(source) && (!CopyFileW(source.c_str(), (stage + L"\\pluto.ini").c_str(), TRUE) || !SameFile(source, stage + L"\\pluto.ini"))) {
            r.error = L"Couldn't copy your settings to the new folder. Pluto stays where it is.";
            return r;
        }
        move.from = from; move.to = dir; move.work = work;
        move.startMenu = o.fresh || hadStartMenu;
        move.startup = o.fresh || IniAutostart(current, true);
        key = SaveKey(p.uninstallKey);
        if (!WriteMove(p, move) || !at(L"recorded")) {
            DeleteFileW(MoveFileName(p).c_str());
            r.error = L"Couldn't prepare the move in " + p.dataDir + L". Pluto stays where it is.";
            return r;
        }
        // One rename on the new drive: the folder is either empty or a complete Pluto.
        root.ReleaseLast();
        if (!RemoveDirectoryW(dir.c_str()) || !MoveRetry(stage, dir, 5000) || !at(L"published")) {
            DWORD code = GetLastError();
            err = SecurityBlock(code) ? FileFailure(r, L"", dir, code) : LastErrorText(code);
            UndoMove(p, move, nullptr, log);
            if (made.dir.empty()) CreateDirectoryW(dir.c_str(), nullptr);   // it was the user's own empty folder
            r.error = L"Couldn't create the new installation: " + err + L" Pluto stays where it is.";
            return r;
        }
    } else {
        step(0.9f, L"Finishing up…");
        DropCleanup(p, work);   // from here on it holds the previous files: never removed unseen
        if (!at(L"replace") || !ReplaceInPlace(stage, backup, dir, files, previous, recovery, err, r, o)) {
            if (recovery) { err += L" Recovery files are in " + work; staging.dir.clear(); r.restart.clear(); }
            r.error = err.empty() ? L"replace" : err;
            return r;
        }
        if (recovery) { if (log) log(L"Files still in use were left in " + work); staging.dir.clear(); }
        if (o.fresh && !MoveFileExW((work + L"\\fresh.ini").c_str(), ini.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            r.error = L"Pluto was installed, but its settings couldn't be reset: " + LastErrorText();
            return r;
        }
        r.restart.clear();
    }
    made.dir.clear();

    // Retire the optional Explorer handler only after the new payload commits.
    // Keep recognizing its filename in old manifests for repair and uninstall.
    if (menureg::Retire(p.sandbox?L"Software\\PlutoSandbox\\Classes":L"Software\\Classes",from))
        thumbs::TellExplorer();
    for (const auto& name:previous) {
        if (!_wcsicmp(name.c_str(),menureg::kDll) && !RemoveOwnedFile(dir+L"\\"+name) && log)
            log(L"Old Explorer menu DLL still in use. Registration retired.");
    }

    // 3. Settings kept by an earlier uninstall, else Glimpse's settings.
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES && PlainInstallPath(p.dataDir) && PlainOwnedFile(keptIni)) {
        if (!CopyFileW(keptIni.c_str(), ini.c_str(), TRUE)) {
            if (moving) { UndoMove(p, move, nullptr, log); r.error = L"Couldn't copy your settings. Pluto stays where it is."; return r; }
            r.error = L"Pluto was installed. Kept settings remain in " + keptIni;
            return r;
        }
        if (log) log(L"restored settings from " + keptIni);
    }
    bool canRetireGlimpse = glimpse.ini.empty() || o.fresh;
    if (!o.fresh && glimpse.Present() && !glimpse.ini.empty() && PlainInstallPath(ParentDir(glimpse.ini)) && PlainOwnedFile(glimpse.ini)) {
        step(0.92f, L"Moving your Glimpse settings…");
        canRetireGlimpse = MigrateGlimpseSettings(p, glimpse, ini, log);
    }
    // An update (or a Glimpse install moving over) is someone who knows Pluto: no welcome tour at the next start, whether
    // or not Pluto is started from here. The done page's "Start the welcome tour" still forces it. So does a fresh start.
    if (!o.fresh && (o.action == Action::Update || glimpse.Present())) {
        wchar_t seen[8] = {};
        GetPrivateProfileStringW(L"Pluto", L"onboarded", L"", seen, 8, ini.c_str());
        if (!*seen) {
            WritePrivateProfileStringW(L"Pluto", L"onboarded", L"1", ini.c_str());
            if (log) log(L"update: welcome tour marked as seen");
        }
    }

    const DWORD sizeKB = DWORD(pi.totalBytes / 1024);
    if (moving) {
        // The entry in Apps & features decides which copy counts. If anything from here to the shortcuts fails, the old one stays.
        step(0.94f, L"Registering Pluto…");
        if (!WriteUninstallKey(p, dir, GLIMPSE_VERSION_WSTR, sizeKB) || !at(L"registered") ||
            !PointShortcuts(p, move, dir, log) || !at(L"shortcuts")) {
            UndoMove(p, move, &key, log);
            r.error = L"Couldn't register the new folder with Windows. Pluto stays where it is.";
            return r;
        }
        r.restart.clear();
        PointThumbnails(p, from, dir);
        step(0.97f, L"Removing the old files…");
        r.leftovers = !RetireOld(p, move, log);
        if (o.fresh && PlainInstallPath(p.dataDir) && PlainOwnedFile(keptIni)) DeleteFileW(keptIni.c_str());
        if (at(L"retired")) DeleteFileW(MoveFileName(p).c_str());
        r.moved = true;
        if (log) log(L"moved from " + from + L" to " + dir);
    } else {
        // 4. Shortcuts. Pluto itself keeps the Startup shortcut in sync with autostart= when it starts, so
        // the ini must agree with the choice made here.
        step(0.94f, L"Creating shortcuts…");
        std::wstring exe = dir + L"\\Pluto.exe";
        bool autostart;
        if (o.fresh) {
            autostart = true;
            if (PlainInstallPath(p.dataDir) && PlainOwnedFile(keptIni)) DeleteFileW(keptIni.c_str());
        } else if (o.action == Action::Install) {
            autostart = o.autostart;
            if (FileExists(ini) || !autostart) WritePrivateProfileStringW(L"Pluto", L"autostart", autostart ? L"1" : L"0", ini.c_str());
        } else {
            autostart = IniAutostart(ini, true);
        }
        bool startMenu = o.fresh || (o.action == Action::Update ? hadStartMenu : o.startMenu);   // an update keeps what the user has
        if (startMenu) {
            if (!WriteShortcut(p.startMenuLnk, exe) && log) log(L"couldn't write " + p.startMenuLnk);
            else if (log) log(L"Start menu shortcut " + p.startMenuLnk);
        } else if (ShortcutIsOurs(p.startMenuLnk, dir)) DeleteFileW(p.startMenuLnk.c_str());
        if (autostart) {
            if (!WriteShortcut(p.startupLnk, exe, L"--background") && log) log(L"couldn't write " + p.startupLnk);
            else if (log) log(L"Startup shortcut " + p.startupLnk);
        } else if (ShortcutIsOurs(p.startupLnk, dir)) {
            DeleteFileW(p.startupLnk.c_str());
            if (log) log(L"removed Startup shortcut (autostart off)");
        }

        // 5. Apps & features.
        step(0.97f, L"Registering Pluto…");
        if (!WriteUninstallKey(p, dir, GLIMPSE_VERSION_WSTR, sizeKB)) {
            r.error = L"Couldn't write the Apps & features entry.";
            return r;
        }
    }
    // 6. Glimpse goes away only now, after Pluto is fully in place.
    if (glimpse.Present() && canRetireGlimpse && PlainInstallPath(glimpse.dir) &&
        IsPlutoExecutable(glimpse.dir + L"\\Glimpse.exe", L"Glimpse.exe")) {
        step(0.98f, L"Removing Glimpse…");
        RemoveGlimpse(p, glimpse, log);
        r.migrated = true;
    }
    step(1.f, L"Done");
    r.ok = true;
    return r;
}

bool LaunchPluto(const Paths& p, const std::wstring& dir, const std::wstring& args, const LogFn& log) {
    std::wstring exe = dir + L"\\Pluto.exe";
    if (p.sandbox) {
        // Never start a resident Pluto from the sandbox: record what would have been run.
        std::wstring line = L"\"" + exe + L"\"" + (args.empty() ? L"" : L" " + args) + L"\r\n";
        std::string u8(WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, nullptr, 0, nullptr, nullptr) - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, line.c_str(), -1, u8.data(), int(u8.size() + 1), nullptr, nullptr);
        HANDLE h = CreateFileW((p.sandboxRoot + L"\\launched.txt").c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD w = 0;
        WriteFile(h, u8.data(), DWORD(u8.size()), &w, nullptr);
        CloseHandle(h);
        if (log) log(L"sandbox: would launch " + line.substr(0, line.size() - 2));
        return true;
    }
    if (!FileExists(exe)) return false;
    if (IsElevated() && ShellExecuteAsUser(exe, args, dir)) { if (log) log(L"launched (as user) " + exe + L" " + args); return true; }
    std::wstring cmd = L"\"" + exe + L"\"" + (args.empty() ? L"" : L" " + args);
    std::vector<wchar_t> buf(cmd.begin(), cmd.end());
    buf.push_back(0);
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), buf.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (log) log(L"launched " + cmd);
    return true;
}

} // namespace glimpse::setup
