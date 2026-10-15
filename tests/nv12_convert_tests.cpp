// Proves the SSE2 NV12 -> BGRA kernel stays within 1 LSB of the scalar
// BT.709 limited-range reference for every Y, U and V value, over whole rows
// (including the scalar tail of non-multiple-of-16 widths).
#include "nv12_convert.hpp"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
struct Rgb {
    int r, g, b;
};
Rgb unpack(std::uint32_t pixel) {
    return Rgb{int((pixel >> 16) & 0xff), int((pixel >> 8) & 0xff), int(pixel & 0xff)};
}
} // namespace

int main() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
    using namespace steamlink_convert;
    // Exhaustive chroma sweep with every luma value in the row.
    constexpr unsigned width = 256;
    std::vector<std::uint8_t> y_row(width), uv_row(width);
    std::vector<std::uint32_t> out(width);
    int max_diff = 0;
    for (int u = 0; u < 256; ++u) {
        for (int v = 0; v < 256; ++v) {
            for (unsigned x = 0; x < width; ++x) {
                y_row[x] = static_cast<std::uint8_t>(x);
                uv_row[x] = static_cast<std::uint8_t>(x % 2 == 0 ? u : v);
            }
            nv12_row_to_bgra_sse2(y_row.data(), uv_row.data(), width, out.data());
            for (unsigned x = 0; x < width; ++x) {
                const auto reference = unpack(nv12_pixel_bgra(y_row[x], u, v));
                const auto simd = unpack(out[x]);
                const int diff = std::max(std::max(std::abs(reference.r - simd.r),
                                                   std::abs(reference.g - simd.g)),
                                          std::abs(reference.b - simd.b));
                if (diff > max_diff) max_diff = diff;
                if (diff > 1) {
                    std::fprintf(stderr,
                        "FAIL: y=%u u=%d v=%d x=%u scalar=(%d,%d,%d) simd=(%d,%d,%d)\n",
                        y_row[x], u, v, x, reference.r, reference.g, reference.b, simd.r,
                        simd.g, simd.b);
                    return 1;
                }
                // Alpha must stay opaque in every branch.
                if ((out[x] >> 24) != 0xff) {
                    std::fprintf(stderr, "FAIL: alpha byte at x=%u\n", x);
                    return 1;
                }
            }
        }
    }
    std::printf("nv12_convert: exhaustive 256x256 chroma sweep max_diff=%d (limit 1)\n", max_diff);
    // Tail widths (SIMD loop handles 16 px, the rest is scalar).
    for (unsigned w = 1; w <= 40; ++w) {
        std::vector<std::uint8_t> y(w), uv(w * 2 + 2);
        std::vector<std::uint32_t> row(w);
        for (unsigned x = 0; x < w; ++x) y[x] = static_cast<std::uint8_t>((x * 7 + 9) & 0xff);
        for (unsigned x = 0; x + 1 < uv.size(); ++x)
            uv[x] = static_cast<std::uint8_t>((x * 13 + 200) & 0xff);
        nv12_row_to_bgra_sse2(y.data(), uv.data(), w, row.data());
        for (unsigned x = 0; x < w; ++x) {
            const auto reference = unpack(nv12_pixel_bgra(y[x], uv[(x / 2) * 2], uv[(x / 2) * 2 + 1]));
            const auto simd = unpack(row[x]);
            const int diff = std::max(std::max(std::abs(reference.r - simd.r),
                                               std::abs(reference.g - simd.g)),
                                      std::abs(reference.b - simd.b));
            if (diff > 1) {
                std::fprintf(stderr, "FAIL: tail width=%u x=%u diff=%d\n", w, x, diff);
                return 1;
            }
        }
    }
    std::printf("nv12_convert: tail widths OK\n");
#else
    std::printf("nv12_convert: SSE2 not available, skipping\n");
#endif
    return 0;
}
