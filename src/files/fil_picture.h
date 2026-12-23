// Pluto - pictures stored inside other files: bounded reads and decoding, shared by thumbnails and "saved preview" views.
#pragma once
#include "core/thumbs.h"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace glimpse::fil {

using Bytes = std::vector<uint8_t>;
constexpr size_t kMaxPicture = 32u << 20;

class File {
public:
    explicit File(const std::wstring& path) {
        h_ = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        LARGE_INTEGER n{};
        if (h_ != INVALID_HANDLE_VALUE && GetFileSizeEx(h_, &n)) size = uint64_t(n.QuadPart);
    }
    ~File() { if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    bool Read(uint64_t at, void* to, size_t n) const {
        if (at > size || n > size - at) return false;
        for (size_t done = 0; done < n;) {
            OVERLAPPED o{};
            o.Offset = DWORD(at + done);
            o.OffsetHigh = DWORD((at + done) >> 32);
            DWORD got = 0;
            if (!ReadFile(h_, static_cast<uint8_t*>(to) + done, DWORD(std::min<size_t>(n - done, 1u << 20)), &got, &o) || !got) return false;
            done += got;
        }
        return true;
    }
    bool Read(uint64_t at, size_t n, Bytes& out) const {
        if (at > size || n > size - at) return false;
        out.resize(n);
        return Read(at, out.data(), n);
    }
    uint64_t size = 0;

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
};

inline uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint32_t Be24(const uint8_t* p) { return uint32_t(p[0]) << 16 | uint32_t(p[1]) << 8 | p[2]; }
inline uint32_t Le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }
inline uint32_t Le16(const uint8_t* p) { return uint32_t(p[1]) << 8 | p[0]; }

// Through Windows' codecs, at most px on the long side (never enlarged). w0 / h0: the picture's own size.
bool Decode(IWICImagingFactory* wic, const uint8_t* data, size_t n, int px, thumbs::Pixels& out, UINT* w0 = nullptr, UINT* h0 = nullptr, size_t cap = kMaxPicture);
bool DrawMetafile(const std::string& data, bool emf, int px, thumbs::Pixels& out);

bool ClipPicture(const File& f, const std::function<bool()>& stop, Bytes& out);   // fil_clip.cpp: Clip Studio Paint, as a PNG

// fil_saved.cpp: the picture a design file keeps of itself.
bool IsSaved(const std::wstring& ext);         // design, CAD and project files
bool IsSavedOffice(const std::wstring& ext);   // documents without a reader of their own
const wchar_t* SavedName(const std::wstring& ext);
// px <= 256 takes the smallest picture that fills it, else the largest there is.
bool SavedPicture(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& stop, thumbs::Pixels& out);

} // namespace glimpse::fil
