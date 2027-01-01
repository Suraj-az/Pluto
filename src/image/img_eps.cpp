// EPS is a program. Read only the optional bitmap, never evaluate the program.
#include "img_eps.h"
#include "files/fil_picture.h"
#include <charconv>
#include <string_view>

namespace glimpse::img {
namespace {
using View = std::string_view;

View Line(View& input) {
    const auto end = input.find_first_of("\r\n");
    const auto line = input.substr(0, end);
    if (end == input.npos) input = {};
    else {
        const bool cr = input[end] == '\r';
        input.remove_prefix(end + 1);
        if (cr && input.starts_with('\n')) input.remove_prefix(1);
    }
    return line;
}

bool Signature(View input) {
    const auto line = Line(input);
    return line.starts_with("%!PS-Adobe-") && line.find(" EPSF-") != line.npos;
}

bool ReadEpsi(const fil::File& f, View head, int box, const std::function<bool()>& stop, thumbs::Pixels& out) {
    constexpr View marker = "%%BeginPreview:";
    View args;
    const auto start = head.size();
    while (!head.empty()) {
        const View line = Line(head);
        if (line.starts_with(marker)) { args = line.substr(marker.size()); break; }
        if (line.starts_with("%%EndProlog") || line.starts_with("%%Page:") || line.starts_with("%%BeginDocument")) return false;
    }
    unsigned w, h, depth, lines;
    for (auto v : {&w, &h, &depth, &lines}) {
        if (args.empty()) return false;
        while (args.starts_with(' ') || args.starts_with('\t')) args.remove_prefix(1);
        const auto result = std::from_chars(args.data(), args.data() + args.size(), *v);
        if (result.ec != std::errc{}) return false;
        args.remove_prefix(size_t(result.ptr - args.data()));
    }
    if (args.find_first_not_of(" \t") != args.npos || !w || !h || w > 16384 || h > 16384 ||
        (depth != 1 && depth != 2 && depth != 4 && depth != 8) || !lines || lines > 262144) return false;
    const size_t stride = (w * depth + 7) / 8, bytes = stride * h;
    const size_t at = start - head.size();
    if (bytes > (8u << 20) || f.size - at < 2 * bytes || stop()) return false;
    fil::Bytes encoded, bits;
    // Permit line prefixes, whitespace and comments without reading the whole drawing.
    if (!f.Read(at, size_t(std::min<uint64_t>(f.size - at, 2 * bytes + 16ull * lines + 1024)), encoded)) return false;
    View data(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    bits.reserve(bytes);
    int high = -1;
    for (unsigned i = 0; i < lines; ++i) {
        View line = Line(data);
        if (!line.starts_with('%') || line.size() > 65536 || (i % 64 == 0 && stop())) return false;
        line.remove_prefix(1);
        for (unsigned char c : line) {
            if (c == ' ' || c == '\t') continue;
            if (bits.size() >= bytes) return false;
            if (c >= '0' && c <= '9') c -= '0';
            else if (c >= 'a' && c <= 'f') c -= 'a' - 10;
            else if (c >= 'A' && c <= 'F') c -= 'A' - 10;
            else return false;
            if (high < 0) high = c;
            else { bits.push_back(uint8_t(high * 16 + c)); high = -1; }
        }
    }
    if (high >= 0 || bits.size() != bytes) return false;
    // ImageMagick inserts an empty line between the last bitmap byte and the DSC end marker.
    const auto end = data.find_first_not_of(" \t\r\n");
    if (end == data.npos || end > 1024) return false;
    data.remove_prefix(end);
    View markerLine = Line(data);
    constexpr View finish = "%%EndPreview";
    if (!markerLine.starts_with(finish) || markerLine.find_first_not_of(" \t", finish.size()) != markerLine.npos) return false;

    const unsigned side = std::max(w, h), size = std::min(unsigned(box), side);
    out.w = int(std::max(1u, (w * size + side / 2) / side));
    out.h = int(std::max(1u, (h * size + side / 2) / side));
    out.bgra.resize(size_t(out.w) * out.h * 4);
    const unsigned mask = (1u << depth) - 1;
    for (int y = 0; y < out.h; ++y) {
        if ((y & 63) == 0 && stop()) return false;
        const auto row = bits.data() + size_t(y * h / out.h) * stride;
        auto p = out.bgra.data() + size_t(y) * out.w * 4;
        for (int x = 0; x < out.w; ++x, p += 4) {
            const unsigned bit = x * w / out.w * depth;
            const unsigned ink = (row[bit / 8] >> (8 - depth - bit % 8)) & mask;
            p[0] = p[1] = p[2] = uint8_t(255 - ink * 255 / mask);
            p[3] = 255;
        }
    }
    return true;
}
} // namespace

bool EmbeddedEps(IWICImagingFactory* wic, const std::wstring& path, int box,
                 const std::function<bool()>& stop, thumbs::Pixels& out) {
    fil::File file(path);
    fil::Bytes data;
    uint8_t h[30];
    if (box <= 0 || !file.Read(0, h, sizeof h) || stop()) return false;
    box = std::min(box, 4096);
    if (fil::Le32(h) != 0xC6D3D0C5) {
        if (!file.Read(0, size_t(std::min<uint64_t>(file.size, 128u << 10)), data)) return false;
        View head(reinterpret_cast<const char*>(data.data()), data.size());
        return Signature(head) && ReadEpsi(file, head, box, stop, out);
    }
    const uint64_t ps = fil::Le32(h + 4), length = fil::Le32(h + 8);
    const uint64_t at = fil::Le32(h + 20), n = fil::Le32(h + 24);
    if (ps < sizeof h || at < sizeof h || length < 16 || n < 8 || n > fil::kMaxPicture ||
        ps + length > file.size || at + n > file.size || (at < ps + length && ps < at + n)) return false;
    if (!file.Read(ps, size_t(std::min<uint64_t>(length, 256)), data) ||
        !Signature(View(reinterpret_cast<const char*>(data.data()), data.size())) || stop()) return false;
    if (!file.Read(at, size_t(n), data) || stop() ||
        (fil::Le32(data.data()) != 0x002A4949 && fil::Be32(data.data()) != 0x4D4D002A)) return false;
    return fil::Decode(wic, data.data(), data.size(), box, out) && !stop();
}
} // namespace glimpse::img
