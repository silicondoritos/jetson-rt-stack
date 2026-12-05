// =============================================================================
// jrt/bitreader.hpp   RBSP bit reader for H.264 / H.265 parameter sets
// =============================================================================
// Parameter sets are Exp-Golomb coded bit strings wrapped in "emulation
// prevention": the encoder inserts 0x03 after every 00 00 so the payload can
// never contain a start code. unescape() removes those bytes; BitReader then
// reads fixed-width and ue(v)/se(v) fields. Every read past the end sets
// `overrun` and returns 0, so a truncated or hostile SPS yields a parse failure
// the caller checks once, never undefined behaviour.
// =============================================================================
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace jrt {

inline std::vector<uint8_t> unescape_rbsp(const uint8_t* p, size_t n) {
    std::vector<uint8_t> out;
    out.reserve(n);
    int zeros = 0;
    for (size_t i = 0; i < n; ++i) {
        if (zeros >= 2 && p[i] == 0x03) {
            zeros = 0;
            continue;
        }
        zeros = p[i] == 0 ? zeros + 1 : 0;
        out.push_back(p[i]);
    }
    return out;
}

class BitReader {
   public:
    BitReader(const uint8_t* p, size_t n) : p_(p), n_(n) {}

    uint32_t bit() {
        if (pos_ >= n_ * 8) {
            overrun = true;
            return 0;
        }
        const uint32_t b = (p_[pos_ >> 3] >> (7 - (pos_ & 7))) & 1u;
        ++pos_;
        return b;
    }
    uint32_t bits(int k) {  // k <= 32
        uint32_t v = 0;
        for (int i = 0; i < k; ++i) v = (v << 1) | bit();
        return v;
    }
    void skip(size_t k) {
        pos_ += k;
        if (pos_ > n_ * 8) overrun = true;
    }
    uint32_t ue() {
        int lz = 0;
        while (bit() == 0) {
            if (overrun || ++lz > 31) {
                overrun = true;
                return 0;
            }
        }
        if (lz == 0) return 0;
        return ((1u << lz) - 1u) + bits(lz);
    }
    int32_t se() {
        const uint32_t k = ue();
        return (k & 1u) ? int32_t((k + 1) / 2) : -int32_t(k / 2);
    }
    size_t bit_pos() const { return pos_; }

    bool overrun = false;

   private:
    const uint8_t* p_;
    size_t n_;
    size_t pos_ = 0;
};

}  // namespace jrt
