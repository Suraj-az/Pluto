// Pluto - still pictures of files Windows has no thumbnails for: the grid view and "Pluto.exe --thumbs" (Explorer).
#pragma once
#include "util.h"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace glimpse::thumbs {

struct Pixels {
    int w = 0, h = 0;
    bool alpha = false;
    std::vector<uint8_t> bgra;   // premultiplied, top row first
    bool noCover = false;        // Office ZIP directory read successfully, no embedded picture
};

// A type MakeThumb can draw.
bool Supported(const std::wstring& ext);
// The picture, at most px on its long side. Worker thread (MTA). ownDevice: 3D models render with a device of their own,
// because the UI thread of this process draws with the shared one.
bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, bool ownDevice,
               const std::function<bool()>& cancelled, Pixels& out);
ComPtr<IWICBitmap> ToBitmap(IWICImagingFactory* wic, const Pixels& p);
bool FromBitmap(IWICBitmapSource* src, int px, IWICImagingFactory* wic, Pixels& out);   // scales down to px, converts

// Synchronize thumbnails and retire our old shell verbs. Dev builds do nothing.
// chosen: the group the user just changed in Settings (L"" = all), nullptr at start.
void SyncRegistration(const wchar_t* chosen = nullptr);
enum class Mode;
Mode GroupMode(const wchar_t* group);   // pluto.ini: thumbs (all on/off), <group>, <group>.always

// Settings > "Check a file": reads the registration, then draws the file once in a process of its own (10 s at most). Worker thread.
struct WhyReport;
WhyReport WhyNoPicture(const std::wstring& path);

// "Pluto.exe --thumbs": answers PlutoThumbs64.dll, leaves after 20 idle seconds.
int RunServer();
bool CpuBusy();   // another program uses nearly all of the processor

} // namespace glimpse::thumbs

namespace glimpse::model {
bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, bool ownDevice,
               const std::function<bool()>& cancelled, thumbs::Pixels& out);
}
namespace glimpse::docs {
bool PdfAttachment(std::shared_ptr<const std::string> data, int page, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out, int& count);
bool PdfThumb(const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
}
namespace glimpse::img {
bool PictureThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px,
                  const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool PsdThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool SvgThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out);
bool LottieThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, thumbs::Pixels& out);
bool CadThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool SvgPicture(IWICImagingFactory* wic, const std::string& data, int px, thumbs::Pixels& out);   // one inside another file
}
namespace glimpse::fil {   // fil_thumbs.cpp, fil_saved.cpp, fil_font.cpp
bool CoverThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out, bool& known);
// The cover inside a video (MP4 tag, Matroska attachment). The first pages of a comic book, or the pictures of an archive of pictures.
bool PosterThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool PagesThumb(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool OfficeThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool SavedPicture(IWICImagingFactory* wic, const std::wstring& path, const std::wstring& ext, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool FontThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out);
}
namespace glimpse::proj {
bool PurThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool HipThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
bool MogrtThumb(IWICImagingFactory* wic, const std::wstring& path, int px, thumbs::Pixels& out);
}
namespace glimpse::unr {   // .uasset / .umap: the texture itself, else the thumbnail the editor saved in the file
bool MakeThumb(IWICImagingFactory* wic, const std::wstring& path, int px, const std::function<bool()>& cancelled, thumbs::Pixels& out);
}
