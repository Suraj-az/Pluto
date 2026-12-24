// Pluto - quick actions without a window (module "edit"): images, PDF, subtitles. The Explorer menu runs them as
// "Pluto.exe --job <action> <files...>"; video / audio quick actions are av::QuickExport (edit_av.h).
//
// Every function here is BLOCKING and safe on any worker thread (COM is initialised for the call when the thread has
// none). Progress and Cancel go through `job` (the editors' Job: job.Progress(0..1, text), job.Cancel()); a cancelled
// call returns false with err = "cancelled". Errors are short plain words for a notification ("this PDF is
// password-protected", "page 12 doesn't exist - the PDF has 9 pages"), never codes alone.
//
// Outputs are NEVER written over an existing file: name them with QuickOutputPath (the same function the video quick
// actions use: "photo (converted).webp", "photo (converted 2).webp" ...). Each output is written to "<out>.part" first and
// renamed when complete, so a cancelled or failed job leaves nothing behind. Functions with several outputs (split,
// pages as PNG) name them themselves in `outDir` (empty = the input's folder) and return the paths in `outs`.
//
// They share the editors' code: images go through the image editor's full-resolution pipeline (SaveFullResolution in
// edit_image_render.cpp), PDFs through the PDF editor's writer (edit_pdf.cpp, PDFium on the docs module's PDF thread),
// subtitles through the same text functions as the text editor's Subtitles panel (edit_subs.cpp).
#pragma once
#include "edit/edit_shell.h"
#include <string>
#include <vector>

namespace glimpse::edit {

// "<dir>\<stem> (<what>).<ext>" that doesn't exist yet ("photo (converted).webp", "(converted 2)" ...).
std::wstring QuickOutputPath(const std::wstring& inPath, const std::wstring& what, const std::wstring& ext);

// ================================================================================================ images
struct QuickImageOptions {
    std::wstring format;          // output extension: jpg png webp avif tif bmp heic ...; empty = the input's own format
                                  // (JPEG for formats Pluto can't write, PNG when the picture has transparency)
    int quality = 0;              // 1..100 for JPEG / WebP / AVIF / HEIC; 0 = the original JPEG's quality (60..100) or 92
    uint64_t fitBytes = 0;        // > 0: the best quality up to `quality` that stays under this many bytes (lossy formats)
    float scale = 0;              // > 0: resize by this factor (0.5 = 50 %)
    int longSide = 0;             // > 0: the longer side becomes this many pixels (never enlarges)
    int rotate = 0;               // clockwise quarter turns: 1 = right, 3 = left
    bool strip = false;           // remove location (GPS) and camera make / model / serial / lens (and XMP / IPTC)
    std::wstring author, copyright;   // non-empty: written into the file (JPEG / PNG / TIFF)
    uint64_t maxPixels = 0;       // optional decoded-pixel limit for batch copies
};
// Converts / resizes / compresses / strips / rotates one picture into `out` (see the rules above). Rotating a JPEG
// (nothing else changed, same format) is lossless: only the EXIF orientation changes; everything else is re-encoded
// once at full resolution (metadata kept unless strip). info (optional) receives one line for the notification
// ("quality 74 · 482 KB", "rotated without re-encoding", "1080 × 720").
bool QuickImage(const std::wstring& in, const QuickImageOptions& o, const std::wstring& out, Job& job, std::wstring& err,
                std::wstring* info = nullptr);
// Frames or pages in the file: QuickImage writes the first one only, so the caller says so.
unsigned QuickImageFrames(const std::wstring& in);
// The extension QuickImage writes for this input and these options ("jpg", "png" ...).
std::wstring QuickImageExtension(const std::wstring& in, const QuickImageOptions& o);

// Several pictures -> one PDF, one page per picture in the given order. JPEGs are embedded as they are (no
// re-encoding); other formats are decoded and stored losslessly. Pages: A4 (portrait or landscape to suit each
// picture), the picture fitted inside a 10 mm margin - or, with a4 = false, a page of the picture's own size (its DPI,
// 96 when the file has none).
struct ImagesToPdfOptions { bool a4 = true; float marginMm = 10; uint64_t maxPixels = 0; };
bool ImagesToPdf(const std::vector<std::wstring>& in, const std::wstring& out, const ImagesToPdfOptions& o, Job& job,
                 std::wstring& err);

// ================================================================================================ PDF
// The written PDFs are rebuilt by the PDF editor's writer: pages, their content and annotations are kept; bookmarks,
// form fields and the document's XMP packet are not (as in the editor). Title / author / subject / keywords / creator
// are carried over (merge: from the first file) unless the function removes them.
struct PackMember {
    std::wstring path, range;  // empty range = all pages
    int rotation = 0;          // extra clockwise quarter turns
};
// Destination belongs to the caller's exclusive save stage.
bool WritePdfPack(const std::vector<PackMember>& members, const std::wstring& out, Job& job, std::wstring& err);
bool PdfMerge(const std::vector<std::wstring>& in, const std::wstring& out, Job& job, std::wstring& err);
// Split: every `every` pages (1 = single pages), or by `ranges` ("1-3, 5, 8-"; 8- = to the end) when it isn't empty.
// Outputs: "<stem> (page 5).pdf" / "<stem> (pages 1-3).pdf" in outDir.
struct PdfSplitSpec { int every = 1; std::wstring ranges; };
bool PdfSplit(const std::wstring& in, const PdfSplitSpec& spec, const std::wstring& outDir, std::vector<std::wstring>& outs,
              Job& job, std::wstring& err);
// Rotates every page by `quarter` clockwise quarter turns (1 right, 3 left, 2 upside down).
bool PdfRotate(const std::wstring& in, int quarter, const std::wstring& out, Job& job, std::wstring& err);
// Removes the document information (title, author, subject, keywords, creator, producer, dates) and the XMP packet.
bool PdfRemoveMetadata(const std::wstring& in, const std::wstring& out, Job& job, std::wstring& err);
// Every page as a PNG at `dpi` (36..600; default 150): "<stem> (page 1).png" ... in outDir.
bool PdfToPng(const std::wstring& in, int dpi, const std::wstring& outDir, std::vector<std::wstring>& outs, Job& job,
              std::wstring& err);
// "1-3, 5, 8-" -> 1-based inclusive ranges, checked against `pages`; false + err ("page 12 doesn't exist - ...").
bool ParsePageRanges(const std::wstring& text, int pages, std::vector<std::pair<int, int>>& out, std::wstring& err);

// ================================================================================================ subtitles (.srt / .vtt)
// Shift every timing by `seconds` (negative = earlier; reject shifts past zero). The file keeps its format, encoding and line endings.
bool SubtitlesShift(const std::wstring& in, double seconds, const std::wstring& out, Job& job, std::wstring& err);
// SRT <-> WebVTT; the direction comes from out's extension (.vtt or .srt). UTF-8 output.
bool SubtitlesConvert(const std::wstring& in, const std::wstring& out, Job& job, std::wstring& err);
// The text functions behind both (also the text editor's Subtitles panel). '\n' line breaks.
bool IsWebVtt(const std::wstring& text);
std::wstring ShiftSubtitleText(const std::wstring& text, double seconds, int* cues = nullptr);
std::wstring ConvertSubtitleText(const std::wstring& text, bool toVtt, int* cues = nullptr);
// One timing line shifted ("00:00:01,000 --> 00:00:02,500 ..."): false when the line is not a timing line.
bool ShiftTimingLine(const std::wstring& line, double seconds, std::wstring& out);

// ================================================================================================ tests
// Editor test step "quick:<action> <args>" (see edit_quick.cpp) - runs a quick action on a worker and reports the result.
std::wstring QuickTestCommand(const std::wstring& cmd);

} // namespace glimpse::edit
