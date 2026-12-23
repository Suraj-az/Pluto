// The C interface of Pluto's Rust library (rust/pluto_formats/src/lib.rs, keep both in step). Linked statically, only there when
// build.ps1 found Rust (PLUTO_WITH_RUST).
#pragma once
#include <cstddef>
#include <cstdint>

extern "C" {
constexpr uint32_t kPlutoFormatsAbi = 1;
enum : int32_t { kPfOk = 0, kPfBadArgument = 1, kPfNotADrawing = 2, kPfFailed = 3 };
struct PfFontHost {
    void* ctx;
    // families: UTF-8 names separated by line feeds, generic ones as in CSS. style 0 normal, 1 oblique, 2 italic; stretch as DirectWrite
    // counts. ch 0: the face for this font, else a face that has the character. 0 = none. Called on a thread of the library's.
    uint64_t (*select)(void* ctx, const uint8_t* families, size_t len, uint32_t weight, uint32_t style, uint32_t stretch, uint32_t ch);
    int32_t (*load)(void* ctx, uint64_t key, const uint8_t** data, size_t* len, uint32_t* index);   // the bytes stay until the drawing is closed
};
struct PfDrawing;
uint32_t pluto_formats_abi();
int32_t pluto_svg_open(const uint8_t* data, size_t len, const PfFontHost* fonts, PfDrawing** out, float* size);
int32_t pluto_svg_draw(const PfDrawing* d, float scaleX, float scaleY, float dx, float dy, uint32_t w, uint32_t h, uint8_t* bgra, size_t cap);
void pluto_svg_close(PfDrawing* d);
}
