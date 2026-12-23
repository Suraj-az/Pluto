// Pluto "files" module - rows of a picture, premultiplied BGRA, averaged down to the size asked for while they are read.
#pragma once
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <vector>

namespace glimpse::fil {

class Shrink {
public:
    Shrink(int w, int h, UINT ow, UINT oh) : w_(w), h_(h), ow_(ow), oh_(oh), col_(size_t(w)), n_(ow), acc_(size_t(ow) * 4), px(size_t(ow) * oh * 4) {
        for (int x = 0; x < w; ++x) ++n_[col_[size_t(x)] = std::min(ow - 1, UINT(uint64_t(x) * ow / uint64_t(w)))];
    }
    void Row(int y, const uint8_t* p) {
        const UINT o = std::min(oh_ - 1, UINT(uint64_t(y) * oh_ / uint64_t(h_)));
        if (o != at_) Flush(o);
        ++rows_;
        if (!p) return;
        for (int x = 0; x < w_; ++x, p += 4) { uint32_t* a = &acc_[size_t(col_[size_t(x)]) * 4]; a[0] += p[0]; a[1] += p[1]; a[2] += p[2]; a[3] += p[3]; }
    }
    void Flush(UINT next = 0) {
        for (UINT x = 0; rows_ && x < ow_; ++x) if (const uint32_t n = n_[x] * rows_) for (int k = 0; k < 4; ++k) px[(size_t(at_) * ow_ + x) * 4 + size_t(k)] = uint8_t((acc_[size_t(x) * 4 + size_t(k)] + n / 2) / n);
        std::fill(acc_.begin(), acc_.end(), 0);
        rows_ = 0;
        at_ = next;
    }

private:
    int w_, h_;
    UINT ow_, oh_, at_ = 0, rows_ = 0;
    std::vector<UINT> col_, n_;
    std::vector<uint32_t> acc_;

public:
    std::vector<uint8_t> px;
};

} // namespace glimpse::fil
