#include "proj_doc.h"
#include "core/util.h"
#include <cmath>
#include <unordered_map>

namespace glimpse::proj {

std::wstring Group(uint64_t n) {
    std::wstring d = std::to_wstring(n), out;
    int k = 0;
    for (size_t i = d.size(); i-- > 0;) {
        out.insert(out.begin(), d[i]);
        if (++k % 3 == 0 && i > 0) out.insert(out.begin(), L'\u202F');
    }
    return out;
}

std::wstring Plural(uint64_t n, const wchar_t* one, const wchar_t* many) {
    return Group(n) + L" " + (n == 1 ? one : many);
}

std::wstring FpsText(double fps) {
    if (!(fps > 0) || fps > 100000) return {};
    double r = std::round(fps);
    if (std::fabs(fps - r) < 0.0005) return Format(L"%.0f fps", r);
    std::wstring s = Format(L"%.3f", fps);
    while (!s.empty() && s.back() == L'0') s.pop_back();   // 29.970 -> 29.97
    return s + L" fps";
}

std::wstring DurationText(double sec, double fps, bool dropFrame) {
    if (!(sec >= 0) || sec > 1e7) return {};
    if (fps > 0 && fps < 1000) {
        // Timecode like the apps show it: h:mm:ss:ff, drop-frame h:mm:ss;ff (29.97 / 59.94 only)
        double nominal = std::round(fps);
        uint64_t frames = uint64_t(std::llround(sec * fps));
        dropFrame = dropFrame && (std::fabs(fps - 30000.0 / 1001) < 0.01 || std::fabs(fps - 60000.0 / 1001) < 0.01);
        if (dropFrame) {   // 2 (4) frame numbers are skipped every minute except each tenth
            uint64_t d = nominal > 40 ? 4 : 2, per10 = uint64_t(nominal) * 600 - 9 * d, per1 = uint64_t(nominal) * 60 - d;
            uint64_t tens = frames / per10, rest = frames % per10;
            frames += 9 * d * tens + (rest > d ? d * ((rest - d) / per1) : 0);
        }
        uint64_t f = frames % uint64_t(nominal), s = frames / uint64_t(nominal);
        if (dropFrame) return Format(L"%llu:%02llu:%02llu;%02llu", s / 3600, (s / 60) % 60, s % 60, f);
        return Format(L"%llu:%02llu:%02llu:%02llu", s / 3600, (s / 60) % 60, s % 60, f);
    }
    uint64_t t = uint64_t(sec);
    if (t >= 3600) return Format(L"%llu:%02llu:%02llu", t / 3600, (t / 60) % 60, t % 60);
    return Format(L"%llu:%04.1f", t / 60, sec - double(t / 60 * 60));
}

std::wstring BaseNameOf(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? p : p.substr(k + 1);
}

std::wstring DirOf(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? std::wstring() : p.substr(0, k);
}

std::wstring AdobeYear(int major, bool ae) {
    if (major >= 22) return Format(L"%d", 2000 + major);
    if (ae) {
        if (major == 18) return L"2021";
        if (major == 17) return L"2020";
        if (major == 16) return L"CC 2019";
        if (major == 15) return L"CC 2018";
        if (major == 14) return L"CC 2017";
        if (major == 13) return L"CC 2015";
    } else {
        if (major == 15) return L"2021";
        if (major == 14) return L"2020";
        if (major == 13) return L"CC 2019";
        if (major == 12) return L"CC 2018";
        if (major == 11) return L"CC 2017";
    }
    return {};
}

std::wstring RootOf(const std::wstring& p) {
    if (p.size() >= 3 && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/')) return p.substr(0, 3);
    if (p.rfind(L"\\\\", 0) == 0) {
        size_t a = p.find(L'\\', 2);
        if (a == std::wstring::npos) return {};
        size_t b = p.find(L'\\', a + 1);
        return b == std::wstring::npos ? p + L"\\" : p.substr(0, b + 1);
    }
    return {};
}

bool OnLocalDrive(const std::wstring& p) {
    std::wstring root = RootOf(p);
    return root.size() == 3 && root[1] == L':' && GetDriveTypeW(root.c_str()) == DRIVE_FIXED;
}

namespace {
MediaRef::State Probe(const std::wstring& p) {
    WIN32_FILE_ATTRIBUTE_DATA a;
    std::wstring q = p;
    for (auto& c : q) if (c == L'/') c = L'\\';
    if (q.size() >= MAX_PATH && q.rfind(L"\\\\?\\", 0) != 0)
        q = q.rfind(L"\\\\", 0) == 0 ? L"\\\\?\\UNC\\" + q.substr(2) : L"\\\\?\\" + q;
    if (GetFileAttributesExW(q.c_str(), GetFileExInfoStandard, &a)) return MediaRef::Found;
    DWORD error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND ? MediaRef::Missing : MediaRef::Unknown;
}
} // namespace

void CheckMedia(std::vector<MediaRef>& media, const Cancelled& cancelled, double budgetMs) {
    double t0 = NowMs();
    std::unordered_map<std::wstring, bool> localRoots;
    size_t attempts = 0;
    auto check = [&](const std::wstring& path) {
        if (path.empty() || attempts >= 2000 || NowMs() - t0 >= budgetMs || (cancelled && cancelled())) return MediaRef::Unknown;
        std::wstring root = ToLower(RootOf(path));
        if (root.size() != 3 || root[1] != L':') return MediaRef::Unknown;
        auto [it, added] = localRoots.emplace(root, false);
        if (added) it->second = OnLocalDrive(root);
        if (!it->second) return MediaRef::Unknown;
        ++attempts;
        return Probe(path);
    };
    for (auto& m : media) {
        if (attempts >= 2000 || NowMs() - t0 >= budgetMs || (cancelled && cancelled())) break;
        auto primary = check(m.path);
        if (primary == MediaRef::Found) { m.state = primary; m.foundAt = m.path; continue; }
        auto alt = check(m.alt);
        if (alt == MediaRef::Found) { m.state = alt; m.foundAt = m.alt; }
        else if ((primary == MediaRef::Missing || m.path.empty()) &&
                 (alt == MediaRef::Missing || m.alt.empty()) && (!m.path.empty() || !m.alt.empty())) m.state = MediaRef::Missing;
    }
}

} // namespace glimpse::proj
