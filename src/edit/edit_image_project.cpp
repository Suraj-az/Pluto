// Bounded versioned image project. Only editing data, no source pixels, OCR results,
// undo stack, clipboard, export destination or overwrite instructions.
#include "edit/edit_image_project.h"
#include <bcrypt.h>
#include <shobjidl.h>
#include <algorithm>
#include <cmath>
#include <set>

#pragma comment(lib, "bcrypt.lib")
namespace glimpse::edit::img {
namespace {
constexpr size_t kLimit = 48u << 20;
using Digest = std::array<BYTE, 32>;
struct Handle {
    HANDLE h;
    ~Handle() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
struct Hash {
    BCRYPT_HASH_HANDLE h{};
    ~Hash() { if (h) BCryptDestroyHash(h); }
    bool Start() { return BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &h, nullptr, 0, nullptr, 0, 0) >= 0; }
    bool Add(BYTE* bytes, ULONG n) { return BCryptHashData(h, bytes, n, 0) >= 0; }
    bool End(Digest& d) { return BCryptFinishHash(h, d.data(), ULONG(d.size()), 0) >= 0; }
};
bool SourceHash(const ProjectBinding& binding, Digest& digest, Job& j) {
    auto& path = binding.sourcePath;
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr)};
    Hash hash;
    if (file.h == INVALID_HANDLE_VALUE || !binding.sourceRevision.Matches(ReadEditFileRevision(path)) || !hash.Start()) return false;
    std::vector<BYTE> buf(256u << 10);
    for (;;) {
        DWORD n = 0;
        if (j.Cancelled() || !ReadFile(file.h, buf.data(), DWORD(buf.size()), &n, nullptr)) return false;
        if (!n) return hash.End(digest);
        if (!hash.Add(buf.data(), n)) return false;
    }
}

// Both readers and writers traverse exactly the same ordered fields. Encoding is
// little-endian scalar values + length-prefixed UTF-16. Never persist an ABI struct.
struct Invalid {};
void Check(bool ok) { if (!ok) throw Invalid{}; }
struct Codec {
    std::vector<BYTE>& data;
    bool read;
    size_t pos = 0;
    uint32_t version = 2;
    void Bytes(void* bytes, size_t n) {
        if (!n) return;
        Check(n <= kLimit-pos);
        if (read) {
            Check(n <= data.size()-pos);
            memcpy(bytes, data.data()+pos, n);
        } else {
            auto* p = static_cast<BYTE*>(bytes);
            data.insert(data.end(), p, p+n);
        }
        pos += n;
    }
    template<class T> void Number(T& n) {
        static_assert(std::is_arithmetic_v<T> && !std::is_same_v<T, bool>);
        Bytes(&n, sizeof n);
    }
    uint32_t Count(size_t count, uint32_t max) {
        Check(count <= max);
        auto n = uint32_t(count);
        Number(n);
        Check(n <= max);
        return n;
    }
    void Flag(bool& flag) {
        BYTE v = flag ? 1 : 0;
        Number(v);
        Check(v <= 1);
        flag = v != 0;
    }
    template<class T> void Choice(T& val, int max) {
        int n = int(val);
        Number(n);
        Check(n >= 0 && n <= max);
        val = T(n);
    }
    void Real(float& v, float low = -1000000.f, float high = 1000000.f) {
        Number(v);
        Check(std::isfinite(v) && v >= low && v <= high);
    }
    void Color(D2D1_COLOR_F& c) {
        Real(c.r,0,1); Real(c.g,0,1); Real(c.b,0,1); Real(c.a,0,1);
    }
    void String(std::wstring& s, uint32_t limit) {
        auto n = Count(s.size(), limit);
        if (read) s.resize(n);
        Bytes(s.data(), n*sizeof(wchar_t));
        Check(s.find(L'\0') == s.npos);
    }
    void Transform(Geometry& g) {
        Choice(g.quarter, 3); Flag(g.flipH); Flag(g.flipV); Real(g.straighten,-45,45);
        Real(g.crop.left,0,1); Real(g.crop.top,0,1); Real(g.crop.right,0,1); Real(g.crop.bottom,0,1);
        Check(g.crop.left < g.crop.right && g.crop.top < g.crop.bottom);
        Real(g.sx,.000001f,30000); Real(g.sy,.000001f,30000);
        Real(g.pad.aspect,0,100); Check(!g.pad.aspect || g.pad.aspect >= .01f);
        Real(g.pad.margin,0,50); Choice(g.pad.bg,version >= 3 ? 3 : 2); Color(g.pad.color); Real(g.pad.radius,0,100);
    }
    void Adjustments(Adjust& a) {
        Real(a.brightness,-100,100); Real(a.contrast,-100,100); Real(a.saturation,-100,100);
        Real(a.exposure,-3,3); Real(a.hue,-180,180); Real(a.vibrance,-100,100);
        Real(a.sharpen,0,100); Real(a.blur,0,100); Flag(a.bw); Color(a.tint); Real(a.tintAmount,0,100);
        Flag(a.levels);
        for (int i = 0; i != 3; ++i) { Real(a.lo[i],0,1); Real(a.hi[i],0,1); Check(a.lo[i] < a.hi[i]); }
    }
    void Object(Obj& x, size_t& remaining) {
        Number(x.id);
        Check(x.id && x.id < 0x7fffffff);
        Choice(x.kind, version == 1 ? int(Kind::Redact) : int(Kind::Artwork));
        if (version >= 2) { Flag(x.locked); Number(x.step); }
        if (x.kind == Kind::Step) Check(x.step > 0 && x.step <= 9999);
        Color(x.color); Real(x.width,.01f,100000); Real(x.opacity,0,1); Flag(x.filled);
        String(x.text, x.kind == Kind::Text ? 65536 : 256);
        String(x.font,128); Real(x.fontSize,1,100000); Flag(x.bold); Flag(x.textBg); Choice(x.redact,2);
        auto& m = x.toS;
        Real(m._11,-4,4); Real(m._12,-4,4); Real(m._21,-4,4); Real(m._22,-4,4);
        Real(m._31); Real(m._32);
        Check(std::fabs(m._11*m._22 - m._12*m._21) > .01f);
        auto n = Count(x.pts.size(), uint32_t(remaining));
        bool single = x.kind == Kind::Text || x.kind == Kind::Step;
        bool freehand = x.kind == Kind::Pen || x.kind == Kind::Highlight;
        Check(freehand ? n >= 1 : n == (single ? 1u : 2u));
        remaining -= n;
        if (read) x.pts.resize(n);
        for (auto& pt : x.pts) { Real(pt.x); Real(pt.y); }
    }
    void Document(ImageProject& doc, Job& j) {
        uint32_t magic = 0x474d4950; // PIMG
        // Keep writing v2 for images using only the original tools.
        if (!read) {
            const auto& a = doc.state.a;
            const auto& p = doc.state.g.pad;
            if (a.temperature || a.balanceTint || a.highlights || a.shadows || p.Exact() || p.shadow ||
                p.alignX != 1 || p.alignY != 1 || p.bg == PadBg::Gradient ||
                p.endColor.r != Pad{}.endColor.r || p.endColor.g != Pad{}.endColor.g || p.endColor.b != Pad{}.endColor.b)
                version = 3;
        }
        Number(magic); Number(version);
        Check(magic == 0x474d4950 && (version >= 1 && version <= 3));
        uint32_t flags = doc.recovery ? 1 : 0;
        Number(flags);
        Check(flags == unsigned(doc.recovery)); // unknown flags are never ignored
        if (version >= 2) Bytes(doc.parent.data(), doc.parent.size());
        else Check(!doc.recovery);
        String(doc.filename, 512);
        Check(!doc.filename.empty() && doc.filename.find_first_of(L"\\/:*?\"<>|\r\n") == std::wstring::npos);
        Number(doc.length);
        Bytes(doc.digest.data(), doc.digest.size());
        auto& src = doc.source;
        Number(src.rawW); Number(src.rawH); Number(src.orient);
        Check(src.rawW && src.rawH && src.rawW <= 262144 && src.rawH <= 262144 && src.orient >= 1 && src.orient <= 8);
        auto& state = doc.state;
        Transform(state.g); Adjustments(state.a);
        if (version >= 3) {
            auto& a = state.a;
            Real(a.temperature,-100,100); Real(a.balanceTint,-100,100);
            Real(a.shadows,-100,100); Real(a.highlights,-100,100);
            auto& p = state.g.pad;
            Number(p.width); Number(p.height);
            Check((!p.width && !p.height) || (p.Exact() && p.width <= 30000 && p.height <= 30000 &&
                  p.Aspect() >= .01f && p.Aspect() <= 100.f));
            Choice(p.alignX,2); Choice(p.alignY,2); Color(p.endColor); Flag(p.shadow);
        }
        auto ps = PSize(src, state.g);
        Check(state.g.pad.Exact() || (ps.width*state.g.sx <= 262144 && ps.height*state.g.sy <= 262144));
        auto n = Count(state.objs.size(), 4096);
        if (read) state.objs.resize(n);
        size_t points = 1000000, budget = 32u << 20;
        std::set<uint32_t> ids;
        std::vector<std::shared_ptr<const Artwork>> images;
        for (auto& obj : state.objs) {
            Check(!j.Cancelled());
            Object(obj, points);
            Check(ids.insert(obj.id).second);
            if (obj.kind != Kind::Artwork) continue;
            auto index = Count(std::find(images.begin(), images.end(), obj.art)-images.begin(), uint32_t(images.size()));
            if (index == images.size()) {
                auto fresh = read ? std::make_shared<Artwork>() : nullptr;
                const auto* art = read ? fresh.get() : obj.art.get();
                Check(art != nullptr);
                UINT w = art->w, h = art->h;
                Number(w); Number(h);
                Check(w && h && w <= 4096 && h <= 4096 && uint64_t(w)*h <= 4194304);
                size_t bytes = size_t(w)*h*4;
                Check(bytes <= budget);
                budget -= bytes;
                if (read) {
                    fresh->w = w; fresh->h = h; fresh->pixels.resize(bytes);
                    Bytes(fresh->pixels.data(), bytes);
                    obj.art = fresh;
                } else {
                    Check(art->pixels.size() == bytes);
                    Bytes(const_cast<BYTE*>(art->pixels.data()), bytes);
                }
                images.push_back(obj.art);
            } else obj.art = images[index];
        }
        Check(!read || pos == data.size());
    }
};

bool Decode(const std::wstring& path, const EditFileRevision& rev, ImageProject& doc, Job& j) {
    if (!rev.Valid() || rev.size <= sizeof(Digest) || rev.size > kLimit) return false;
    Handle file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (file.h == INVALID_HANDLE_VALUE || !rev.Matches(ReadEditFileRevision(path))) return false;
    std::vector<BYTE> bytes(size_t(rev.size)-sizeof(Digest));
    DWORD n = 0;
    Digest stored{};
    Hash hash;
    if (!ReadFile(file.h, bytes.data(), DWORD(bytes.size()), &n, nullptr) || n != bytes.size() ||
        !ReadFile(file.h, stored.data(), DWORD(stored.size()), &n, nullptr) || n != stored.size() ||
        !hash.Start() || !hash.Add(bytes.data(), DWORD(bytes.size())) || !hash.End(doc.checksum) ||
        stored != doc.checksum || j.Cancelled()) return false;
    try { Codec{bytes, true}.Document(doc, j); }
    catch (Invalid&) { return false; }
    return true;
}
} // namespace

bool ReadProject(ProjectBinding& b, ImageProject& doc, bool recovery, Job& j, std::wstring& err) {
    if (ExtOf(b.path) != L"plutoimage") { err = L"Choose a .plutoimage file"; return false; }
    doc.recovery = recovery;
    auto path = recovery ? b.Backup() : b.path;
    auto rev = ReadEditFileRevision(path);
    if (!rev.Valid()) { err = L"Project missing or unreadable"; return false; }
    if (recovery && (!rev.Matches(b.recoveryRevision) || !b.projectRevision.Matches(ReadEditFileRevision(b.path)))) {
        err = L"The project or recovery file changed. Reopen the project."; return false;
    }
    if (!Decode(path, rev, doc, j) || (recovery && doc.parent != b.checksum)) {
        err = L"Invalid, incomplete or unsupported image project"; return false;
    }
    if (!b.sourceRevision.Matches(ReadEditFileRevision(b.sourcePath))) {
        err = L"Original missing or changed. Open the original image again."; return false;
    }
    if (doc.length != b.sourceRevision.size || !SourceHash(b, b.sourceHash, j) || doc.digest != b.sourceHash) {
        err = L"Open the unchanged original (" + doc.filename + L") and then open this project."; return false;
    }
    if (!recovery) {
        b.checksum = doc.checksum;
        b.projectRevision = rev;
        b.recoveryRevision = ReadEditFileRevision(b.Backup());
    }
    return true;
}

bool WriteProject(ProjectBinding& b, ImageProject& doc, bool recovery, Job& j, std::wstring& err) {
    auto path = recovery ? b.Backup() : b.path;
    if (ExtOf(b.path) != L"plutoimage") { err = L"Choose a .plutoimage file"; return false; }
    if (recovery) {
        wchar_t volume[MAX_PATH]{};
        if (!GetVolumePathNameW(b.path.c_str(), volume, MAX_PATH) || GetDriveTypeW(volume) != DRIVE_FIXED) {
            err = L"Recovery needs a project on a local fixed drive. Use Save as to choose a private folder.";
            return false;
        }
    }
    auto& expected = recovery ? b.recoveryRevision : b.projectRevision;
    if (!expected.Valid()) {
        expected = ReadEditFileRevision(path);
        if (!expected.Missing()) { err = L"Choose a new project name. The existing file was kept."; return false; }
    }
    if (recovery && !b.projectRevision.Matches(ReadEditFileRevision(b.path))) {
        err = L"The project changed. Save a new project."; return false;
    }
    if (!b.sourceRevision.Matches(ReadEditFileRevision(b.sourcePath)) ||
        (!recovery && !SourceHash(b, b.sourceHash, j))) {
        err = L"Original missing or changed. Project was not saved."; return false;
    }
    doc.filename = NameOf(b.sourcePath);
    doc.length = b.sourceRevision.size;
    doc.digest = b.sourceHash;
    doc.recovery = recovery;
    if (recovery) doc.parent = b.checksum;
    std::vector<BYTE> bytes;
    err = L"Image project exceeds a supported limit. Save an image copy instead.";
    try { Codec{bytes, false}.Document(doc, j); }
    catch (Invalid&) { return false; }
    if (bytes.size() > kLimit - sizeof(Digest) || j.Cancelled()) return false;
    Hash hash;
    err = L"Could not save the image project";
    if (!hash.Start() || !hash.Add(bytes.data(), DWORD(bytes.size())) || !hash.End(doc.checksum)) return false;
    EditSaveStage stage;
    if (stage.Create(path)) return false;
    {
        Handle file{CreateFileW(stage.File().c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr)};
        DWORD n = 0;
        if (file.h == INVALID_HANDLE_VALUE || !WriteFile(file.h, bytes.data(), DWORD(bytes.size()), &n, nullptr) ||
            n != bytes.size() || !WriteFile(file.h, doc.checksum.data(), DWORD(doc.checksum.size()), &n, nullptr) ||
            n != doc.checksum.size() || !FlushFileBuffers(file.h)) return false;
    }
    if (TestMode() && GetEnvironmentVariableW(L"PLUTO_TEST_PROJECT_INTERRUPT", nullptr, 0)) {
        err = L"Interrupted before project publication"; return false;
    }
    if (j.Cancelled() || !b.sourceRevision.Matches(ReadEditFileRevision(b.sourcePath))) return false;
    EditFileRevision published;
    if (stage.Publish(path, expected, j, published) || !published.Valid()) {
        err = L"Project not published. Check for another writer and save under a new name.";
        stage.DiscardUnpublished();
        return false;
    }
    expected = published;
    if (!recovery) {
        b.checksum = doc.checksum;
        if (!b.recoveryRevision.Valid()) b.recoveryRevision = ReadEditFileRevision(b.Backup());
    }
    return true;
}

bool DiscardRecovery(const ProjectBinding& b, std::wstring& err) {
    if (!b.recoveryRevision.Valid()) return true;
    auto path = b.Backup();
    // Deny writes and renames while checking identity, then delete that same handle.
    // A foreign file substituted at the recovery name is never ours to remove.
    Handle file{CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    err = L"Recovery changed or is busy. Check the file beside your project.";
    if (file.h == INVALID_HANDLE_VALUE) {
        if (GetLastError() != ERROR_FILE_NOT_FOUND) return false;
        err.clear(); return true;
    }
    if (!b.recoveryRevision.Matches(ReadEditFileRevision(path))) return false;
    FILE_DISPOSITION_INFO info{TRUE};
    if (!SetFileInformationByHandle(file.h, FileDispositionInfo, &info, sizeof info)) return false;
    err.clear();
    return true;
}

bool PickImageProject(HWND hwnd, bool save, const std::wstring& name, std::wstring& path) {
    if (TestMode()) return false;
    ComPtr<IFileDialog> dlg;
    if (FAILED(CoCreateInstance(save ? CLSID_FileSaveDialog : CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) return false;
    COMDLG_FILTERSPEC filter{L"Pluto image project", L"*.plutoimage"};
    dlg->SetFileTypes(1, &filter);
    dlg->SetDefaultExtension(L"plutoimage");
    dlg->SetTitle(save ? L"Save editable project under a new name" : L"Open project for this original");
    if (save) dlg->SetFileName((name + L".plutoimage").c_str());
    dlg->SetOptions(FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST | FOS_DONTADDTORECENT | (save ? 0 : FOS_FILEMUSTEXIST));
    ComPtr<IShellItem> item;
    PWSTR value = nullptr;
    if (FAILED(dlg->Show(hwnd)) || FAILED(dlg->GetResult(&item)) || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &value))) return false;
    path = value;
    CoTaskMemFree(value);
    return true;
}
} // namespace glimpse::edit::img
