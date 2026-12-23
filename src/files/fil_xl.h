// Pluto "files" module - what the readers of xlsx, xlsb and xls have in common: Excel's colours, fill patterns and row heights.
#pragma once
#include "fil_opc.h"
#include "fil_sheet.h"

namespace glimpse::fil::sheet {

inline constexpr size_t kCellText = 32767;   // what Excel allows in one cell
inline constexpr uint32_t kIndexed[64] = {
    0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF, 0x000000, 0xFFFFFF, 0xFF0000, 0x00FF00, 0x0000FF, 0xFFFF00, 0xFF00FF, 0x00FFFF,
    0x800000, 0x008000, 0x000080, 0x808000, 0x800080, 0x008080, 0xC0C0C0, 0x808080, 0x9999FF, 0x993366, 0xFFFFCC, 0xCCFFFF, 0x660066, 0xFF8080, 0x0066CC, 0xCCCCFF,
    0x000080, 0xFF00FF, 0xFFFF00, 0x00FFFF, 0x800080, 0x800000, 0x008080, 0x0000FF, 0x00CCFF, 0xCCFFFF, 0xCCFFCC, 0xFFFF99, 0x99CCFF, 0xFF99CC, 0xCC99FF, 0xFFCC99,
    0x3366FF, 0x33CCCC, 0x99CC00, 0xFFCC00, 0xFF9900, 0xFF6600, 0x666699, 0x969696, 0x003366, 0x339966, 0x003300, 0x333300, 0x993300, 0x993366, 0x333399, 0x333333};

struct Theme {
    std::vector<uint32_t> colors{0xFFFFFF, 0x000000, 0xE7E6E6, 0x44546A, 0x4472C4, 0xED7D31, 0xA5A5A5, 0xFFC000, 0x5B9BD5, 0x70AD47, 0x0563C1, 0x954F72};
    std::vector<uint32_t> indexed{kIndexed, kIndexed + 64};
    uint32_t Of(std::string_view attrs) const;
};
void ReadTheme(const std::string& xml, Theme& th);
void Heights(Book& b, const Stop& stop);     // rows without a height of their own grow with their wrapped text

// Fill patterns as the binary files number them: 0 none, 1 solid, 2 to 18 shades and hatches, shown as the mix they make.
inline uint32_t Fill(int pattern, uint32_t fg, uint32_t bg) {
    if (pattern <= 0) return kNone;
    if (pattern == 1) return fg;
    const uint32_t f = fg == kNone ? 0 : fg, g = bg == kNone ? 0xFFFFFF : bg;
    const double k = pattern == 18 ? 0.06 : pattern == 17 ? 0.125 : pattern == 4 ? 0.25 : pattern == 3 ? 0.75 : pattern == 2 ? 0.5 : 0.3;
    auto mix = [&](int s) { return uint32_t((f >> s & 255) * k + (g >> s & 255) * (1 - k)) << s; };
    return mix(16) | mix(8) | mix(0);
}
inline uint8_t LineWidth(int kind) { return uint8_t(kind == 0 ? 0 : kind == 5 || kind == 6 ? 3 : kind == 2 || kind == 8 || kind == 10 || kind == 12 || kind == 13 ? 2 : 1); }
inline uint8_t Horizontal(int h) { return uint8_t(h == 1 || h == 4 || h == 5 ? 1 : h == 2 || h == 6 || h == 7 ? 2 : h == 3 ? 3 : 0); }
inline uint8_t Vertical(int v) { return uint8_t(v == 0 || v == 3 ? 0 : v == 1 || v == 4 ? 1 : 2); }
inline double Rk(uint32_t v) {
    double d;
    if (v & 2) d = int32_t(v) >> 2;
    else { const uint64_t bits = uint64_t(v & ~3u) << 32; memcpy(&d, &bits, 8); }
    return v & 1 ? d / 100 : d;
}
inline const wchar_t* ErrorName(int e) {
    switch (e) {
    case 0x00: return L"#NULL!"; case 0x07: return L"#DIV/0!"; case 0x0F: return L"#VALUE!"; case 0x17: return L"#REF!"; case 0x1D: return L"#NAME?";
    case 0x24: return L"#NUM!"; case 0x2B: return L"#GETTING_DATA"; default: return L"#N/A";
    }
}
inline bool Plain(const Style& y) { return y.fill == kNone && !(y.edgeW[0] | y.edgeW[1] | y.edgeW[2] | y.edgeW[3]); }   // an empty cell with it needn't be kept
inline float Digit(const Book& b) { return std::max(5.f, std::round((b.styles.empty() ? 11.f : b.styles[0].size) * 96 / 72 * 0.507f)); }   // a column width counts these
double Serial(const std::string& iso);         // "2026-12-23T10:20:30" as Excel counts days, NAN = no date
void SheetInfo(Book& b, size_t formulas, size_t hidden);

} // namespace glimpse::fil::sheet
