// Pluto - every file type Pluto can draw a thumbnail for. One table, used by what draws them (thumbs.cpp), the Explorer
// registration (thumb_reg.h: Pluto.exe, Setup, the DLL), Settings and the coverage report (--thumb-plan). Header-only, no Pluto code.
//
// Types that keep their icon on purpose: text, Markdown, CSV and code (a folder view would read every private document), archives of
// anything but pictures (a list of names says nothing at this size), folders (Windows draws those itself), Premiere / After Effects projects (no picture inside).
#pragma once
#include <cstdint>
#include <cwchar>
#include <string>
#include <vector>

namespace glimpse::thumbs {

enum class Draw : uint8_t { None, Image, Raw, Psd, Still, Exr, Range, Svg, Video, Cover, Pdf, Office, Font, Model, Mogrt, Pur, Hip, Unreal, Saved, Pages, Lottie, Cad };

struct Group {
    const wchar_t* key;      // pluto.ini
    const wchar_t* label;
    const wchar_t* about;
    bool everyday;           // Windows usually draws these itself, also through its handler for "any picture / video" (PerceivedType)
    bool overWindows;        // "Fill missing" replaces Windows' own handler (it registers for containers it can't decode)
};
inline const std::vector<Group>& Groups() {
    static const std::vector<Group> g = {
        {L"thumbs_photos", L"Photos and pictures", L"JPEG, PNG, WebP, HEIC, GIF, TIFF, icons and camera RAW", true, false},
        {L"thumbs_clips", L"Everyday video", L"MP4, MKV, WebM, AVI, WMV and others", true, false},
        {L"thumbs_music", L"Music covers", L"The cover stored in MP3, M4A, FLAC, OGG, Opus and others, else the shape of the sound", true, false},
        {L"thumbs_sounds", L"Sound recordings", L"The shape of the sound in WAV and other recordings without a cover", true, false},
        {L"thumbs_office", L"Office documents", L"The picture saved inside Word, Excel, PowerPoint and OpenDocument files", true, false},
        {L"thumbs_fonts", L"Fonts", L"A sample of TrueType, OpenType and web fonts", true, false},
        {L"thumbs_models", L"3D models", L"glTF, GLB, FBX, OBJ, STL, PLY, 3MF, Blender", false, false},
        {L"thumbs_video", L"Pro video", L"MOV (also ProRes), MXF and other containers Windows draws no picture for", false, true},
        {L"thumbs_images", L"Production images", L"EXR, HDR, DPX, PSD, PSB, TGA, SVG, JPEG 2000, QOI and others", false, false},
        {L"thumbs_docs", L"Documents", L"PDF, Illustrator, comic books, Motion Graphics templates, PureRef and Houdini", false, false},
        {L"thumbs_design", L"Design and CAD files", L"The picture saved in Krita, OpenRaster, Sketch, XD, Figma, Procreate, CorelDRAW, AutoCAD, SketchUp and others", false, false},
        {L"thumbs_unreal", L"Unreal Engine", L"Unreal assets and levels (.uasset, .umap)", false, false},
    };
    return g;
}

struct Type {
    const wchar_t* group;    // nullptr: drawn in the grid and the folder pane only (the extension also means something else)
    Draw how;
    const wchar_t* exts;
};
inline const std::vector<Type>& Types() {
    static const std::vector<Type> t = {
        {L"thumbs_photos", Draw::Image, L"jpg jpeg jpe jfif jfi jif pjp pjpeg insp png apng bmp dib gif tif tiff webp heic heif avif ico jxr wdp hdp dds"},
        {L"thumbs_photos", Draw::Raw, L"cr2 cr3 crw nef nrw arw srf sr2 dng orf rw2 raf pef srw x3f 3fr erf kdc mos mef mrw rwl iiq ori dcr"},
        {nullptr, Draw::Raw, L"raw"},
        {nullptr, Draw::Image, L"cur ani hif"},
        {L"thumbs_clips", Draw::Video, L"mp4 m4v mkv webm avi wmv asf mpg mpeg mpe m2v m2ts mts m2t 3gp 3g2 3gpp 3gp2 mp4v wm lrv insv divx ogm"},
        {nullptr, Draw::Video, L"ts tsv xvid rm rmvb nut vc1 mod tod av1 obu bik"},
        {L"thumbs_music", Draw::Cover, L"mp3 m4a m4b flac ogg oga opus wma aif aiff ape wv mka"},
        {L"thumbs_sounds", Draw::Cover, L"wav aifc m4r dsf tta mpc"},
        {nullptr, Draw::Cover, L"alac"},
        {L"thumbs_office", Draw::Office, L"docx docm dotx dotm xlsx xlsm xltx pptx pptm ppsx potx odt ods odp odg vsdx"},
        {L"thumbs_fonts", Draw::Font, L"ttf otf ttc otc woff woff2"},
        {L"thumbs_models", Draw::Model, L"gltf glb fbx obj stl ply off 3ds dae 3mf blend blend1 blend2 gcode gco bgcode nc ngc cnc tap"},
        {L"thumbs_video", Draw::Video, L"mov qt mxf flv f4v ogv dv vob flc fli mk3d m1v y4m ivf hevc h264 264 265 mjpeg mjpg mj2"},
        {L"thumbs_images", Draw::Image, L"jxl"},     // Windows' codec when installed, else FFmpeg
        {L"thumbs_images", Draw::Exr, L"exr"},
        {L"thumbs_images", Draw::Range, L"hdr fits pfm"},
        {nullptr, Draw::Range, L"fit fts pic"},
        {L"thumbs_images", Draw::Psd, L"psd psb"},
        {L"thumbs_images", Draw::Svg, L"svg svgz emf wmf"},
        {L"thumbs_images", Draw::Image, L"icns aseprite"},
        {L"thumbs_images", Draw::Lottie, L"lottie tgs"},
        {L"thumbs_images", Draw::Still, L"dpx cin tga jp2 j2k jpx j2c jpc jpf jph qoi sgi pcx ppm pgm pbm pnm pam iff lbm ilbm"},
        {nullptr, Draw::Still, L"rgb rgba bw sun ras xbm xpm icb vda vst im1 im8 im24 im32 xwd phm pcd wbmp"},
        {L"thumbs_docs", Draw::Pdf, L"pdf ai"},
        {L"thumbs_docs", Draw::Pages, L"cbz cbr cb7 cbt epub fb2 fbz mobi azw azw3 prc"},
        {nullptr, Draw::Pages, L"zip"},       // an archive of nothing but pictures; Windows shows .zip as a folder
        {L"thumbs_docs", Draw::Mogrt, L"mogrt"},
        {L"thumbs_docs", Draw::Pur, L"pur"},
        {L"thumbs_docs", Draw::Hip, L"hip hiplc hipnc"},
        {L"thumbs_design", Draw::Cad, L"dxf"},
        {L"thumbs_design", Draw::Saved, L"kra ora xcf sketch xd fig xmind procreate pages numbers cdr fcstd dwg skp max sldprt sldasm slddrw afdesign afphoto afpub af indd idml clip pdn"},
        {nullptr, Draw::Saved, L"key doc xls ppt pps vsd"},   // .key is also a key file; Windows looks into old Office files itself
        {L"thumbs_unreal", Draw::Unreal, L"uasset umap"},
    };
    return t;
}

inline std::vector<std::wstring> Split(const wchar_t* list) {
    std::vector<std::wstring> v;
    std::wstring cur;
    for (;; ++list) {
        if (*list && *list != L' ') { cur += *list; continue; }
        if (!cur.empty()) v.push_back(cur);
        cur.clear();
        if (!*list) return v;
    }
}
// Every extension of a group ("" = no such group).
inline std::vector<std::wstring> GroupExts(const wchar_t* key) {
    std::vector<std::wstring> v;
    for (auto& t : Types())
        if (t.group && !wcscmp(t.group, key))
            for (auto& e : Split(t.exts)) v.push_back(e);
    return v;
}
// What draws this extension (lower case, no dot).
inline Draw DrawOf(const std::wstring& ext) {
    if (ext.empty() || ext.size() > 12) return Draw::None;
    for (auto& t : Types())
        for (const wchar_t* p = t.exts; *p;) {
            size_t n = wcscspn(p, L" ");
            if (n == ext.size() && !wcsncmp(p, ext.c_str(), n)) return t.how;
            p += n;
            if (*p) ++p;
        }
    return Draw::None;
}
// What the picture is, for the coverage table.
inline const wchar_t* DrawLabel(Draw d) {
    switch (d) {
    case Draw::Image: return L"the picture (Windows codecs, then FFmpeg)";
    case Draw::Raw: return L"the camera's preview inside the file";
    case Draw::Psd: return L"the merged image";
    case Draw::Still: return L"the picture (FFmpeg)";
    case Draw::Exr: return L"the default layer";
    case Draw::Range: return L"the first picture, stretched to be visible";
    case Draw::Svg: return L"the drawing";
    case Draw::Lottie: return L"a frame of the animation";
    case Draw::Cad: return L"the drawing";
    case Draw::Video: return L"a frame";
    case Draw::Cover: return L"the stored cover, else the shape of the sound";
    case Draw::Pages: return L"the first page, or four pictures";
    case Draw::Pdf: return L"page 1";
    case Draw::Office: return L"the picture saved in the file";
    case Draw::Font: return L"a sample";
    case Draw::Model: return L"a render, or Blender's saved picture";
    case Draw::Mogrt: return L"the template's picture";
    case Draw::Pur: return L"the board's pictures";
    case Draw::Hip: return L"the saved picture, else a summary card";
    case Draw::Saved: return L"the picture saved in the file";
    case Draw::Unreal: return L"the texture or the saved picture";
    default: return L"icon";
    }
}

} // namespace glimpse::thumbs
