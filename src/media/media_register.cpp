// Pluto media module - previewer registration.
#include "media_player.h"
#include "media_seq.h"
#include "core/registry.h"

namespace glimpse {

namespace {


bool MatchVideo(const FileInfo& f) {
    if (f.isDir || f.ext.empty()) return false;
    if (f.content != FileInfo::Content::Unknown) return f.content == FileInfo::Content::Transport;
    if (f.ext == L"ts") {
        // .ts is also TypeScript. MPEG-TS is a sequence of 188-byte packets (192 for M2TS-style);
        // a source file almost never has such a size, and real recordings are big.
        return f.size > 0 && (f.size % 188 == 0 || f.size % 192 == 0 || f.size > (8ull << 20));
    }
    return ExtIn(f.ext, {
        L"mp4", L"m4v", L"mov", L"qt", L"mkv", L"mk3d", L"webm", L"avi", L"wmv", L"asf", L"flv", L"f4v", L"mpg",
        L"mpeg", L"mpe", L"m1v", L"m2v", L"m2ts", L"m2t", L"mts", L"tsv", L"vob", L"3gp", L"3g2", L"mxf", L"ogv",
        L"ogm", L"dv", L"divx", L"xvid", L"rm", L"rmvb", L"y4m", L"nut", L"ivf", L"hevc", L"h264", L"264", L"265",
        L"vc1", L"mod", L"tod", L"mjpeg", L"mjpg", L"mj2", L"av1", L"obu", L"bik", L"3gpp", L"3gp2", L"mp4v", L"wm", L"lrv", L"insv",
        L"flc", L"fli",
    });
}

bool MatchAudio(const FileInfo& f) {
    if (f.isDir || f.ext.empty()) return false;
    if (f.content == FileInfo::Content::Tracker || f.content == FileInfo::Content::Sound) return true;
    return ExtIn(f.ext, {
        L"mp3", L"wav", L"wave", L"flac", L"aac", L"m4a", L"m4b", L"m4r", L"ogg", L"oga", L"opus", L"wma", L"aif",
        L"aiff", L"aifc", L"alac", L"ape", L"wv", L"mka", L"ac3", L"eac3", L"dts", L"caf", L"au", L"snd", L"tta",
        L"dsf", L"dff", L"amr", L"mpc", L"spx", L"mp2", L"mpa", L"weba", L"ra", L"w64", L"rf64", L"thd", L"mlp",
        L"xm", L"it", L"s3m", L"stm", L"mtm", L"669",   // tracker music (.mod: told by its content)
    });
}

bool MatchStill(const FileInfo& f) {
    if (f.isDir || f.ext.empty()) return false;
    return ExtIn(f.ext, {
        L"exr", L"dpx", L"tga", L"icb", L"vda", L"vst", L"psd", L"hdr", L"pic", L"pcx", L"sgi", L"rgb", L"rgba",
        L"bw", L"ras", L"sun", L"im1", L"im8", L"im24", L"im32", L"xwd", L"pbm", L"pgm", L"ppm", L"pnm", L"pam",
        L"pfm", L"phm", L"qoi", L"jp2", L"j2k", L"j2c", L"jpc", L"jpx", L"jpf", L"jph", L"jxl", L"heic", L"heif",
        L"hif", L"avif", L"cin", L"dds", L"xbm", L"xpm", L"fits", L"fit", L"fts", L"pcd", L"wbmp", L"iff", L"lbm", L"ilbm",
        // common formats too, as a fallback when WIC fails (CMYK/16-bit oddities, missing codecs)
        L"png", L"jpg", L"jpeg", L"jpe", L"jfif", L"bmp", L"dib", L"tif", L"tiff", L"webp",
    });
}

std::shared_ptr<Previewer> CreateAv(IHost& h) { return std::make_shared<media::MediaPreviewer>(h, media::Kind::Av); }
bool MatchSequence(const FileInfo& f) { return !f.isDir && f.ext == L"gseq"; }
std::shared_ptr<Previewer> CreateSequence(IHost& h) { return std::make_shared<media::SequencePreviewer>(h); }
std::shared_ptr<Previewer> CreateStill(IHost& h) { return std::make_shared<media::MediaPreviewer>(h, media::Kind::Still); }

} // namespace

void RegisterMediaPreviewers() {
    AddPreviewer({L"media.video", kPrioMedia, MatchVideo, CreateAv, L"Video",
                  L"mp4 m4v mov qt mkv mk3d webm avi wmv asf flv f4v mpg mpeg mpe m1v m2v m2ts m2t mts tsv vob 3gp 3g2 "
                  L"mxf ogv ogm dv divx xvid rm rmvb y4m nut ivf hevc h264 264 265 vc1 mod tod mjpeg mjpg mj2 av1 obu bik 3gpp 3gp2 mp4v wm lrv insv flc fli ts",
                  L"Plays video with libmpv (FFmpeg decoders, hardware decoding with D3D11 when available): H.264, HEVC "
                  L"(incl. iPhone 10-bit HDR), AV1, VP8/VP9, ProRes 422/4444 (with alpha), DNxHD/DNxHR, CineForm, MPEG-1/2/4, "
                  L"VC-1/WMV, Motion JPEG, QuickTime Animation, DV, HAP, FFV1 and more. Native control bar: play/pause, "
                  L"seek with live scrubbing, ±10 s, volume, speed, loop, audio track and subtitle selection (embedded "
                  L"and side-by-side .srt/.ass), copy or save the current frame. Pluto checks TS, MTS and TSV files "
                  L"for video packets so source code and tables open in the right viewer."});
    AddPreviewer({L"media.audio", kPrioMedia, MatchAudio, CreateAv, L"Audio",
                  L"mp3 wav wave flac aac m4a m4b m4r ogg oga opus wma aif aiff aifc alac ape wv mka ac3 eac3 dts caf au "
                  L"snd tta dsf dff amr mpc spx mp2 mpa weba ra w64 rf64 thd mlp mod xm it s3m stm mtm 669",
                  L"Plays audio with libmpv: MP3, AAC/ALAC (M4A), FLAC, WAV/AIFF/CAF (PCM up to 32-bit float), Ogg Vorbis, "
                  L"Opus, WMA, tracker music (MOD, XM, IT, S3M), Monkey's Audio, WavPack, AC-3/E-AC-3, DTS, TrueHD, DSD (DSF/DFF), AMR, Musepack and more. "
                  L"Shows the embedded cover art, or a card with title, artist and album from the tags, with the control bar "
                  L"always visible."});
    AddPreviewer({L"media.sequence", kPrioSpecific, MatchSequence, CreateSequence, L"Video", L"gseq",
                  L"Image-sequence player: numbered frames (shot_0001.exr, render.0001.dpx, frame0001.png ...) play as a "
                  L"smooth clip from RAM - frames are decoded at display size on several threads (Windows Imaging for PNG / "
                  L"JPEG / TIFF / BMP / WebP, FFmpeg for EXR (linear shown as sRGB), DPX, TGA and every other still format), "
                  L"a progress bar shows the first seconds loading, playback never drops a frame (it waits for decoding "
                  L"instead) and the seek bar shows which frames are cached. RAM budget: sequence.ram_mb (automatic: up to "
                  L"2 GB / 40 % of free memory). Opened from the “Sequence · N frames ▶ Play” button that appears when a "
                  L"previewed still belongs to a sequence (Ctrl+Enter). Frame counter with the real frame numbers, frame "
                  L"rate 23.976-60 fps, loop, frame stepping, live scrubbing, copy / save the current frame."});
    AddPreviewer({L"media.still", kPrioMediaAlt, MatchStill, CreateStill, L"Images",
                  L"exr dpx tga icb vda vst psd hdr pic pcx sgi rgb rgba bw ras sun im1 im8 im24 im32 xwd pbm pgm ppm pnm "
                  L"pam pfm phm qoi jp2 j2k j2c jpc jpx jpf jph jxl heic heif hif avif cin dds xbm xpm fits fit fts pcd wbmp iff lbm ilbm "
                  L"png jpg jpeg jpe jfif bmp dib tif tiff webp",
                  L"Pro / VFX and exotic still formats through FFmpeg (libmpv) when Windows Imaging can't decode them: "
                  L"OpenEXR (half/float), DPX, Cineon, TGA, Photoshop PSD (composite), Radiance HDR, JPEG 2000, JPEG XL, "
                  L"HEIF/AVIF without the Store codecs, QOI, DDS, FITS, PCX, SGI, Sun Raster, Netpbm and more. Also the "
                  L"fallback for PNG/JPEG/TIFF/WebP files WIC rejects (CMYK, odd bit depths). Wheel to zoom, drag to pan, "
                  L"zoom pill with fit / 100%."});
}

} // namespace glimpse
