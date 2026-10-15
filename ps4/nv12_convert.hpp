#pragma once
// NV12 -> BGRA conversion shared by the PS4 pipeline and the host-side tests.
//
// The scalar function is the reference: BT.709 limited-range video
// (Y 16..235, chroma 128-centered) with the exact integer math
//   base = 298 * max(0, y - 16)
//   r = clamp((base + 459 * v' + 128) >> 8)
//   g = clamp((base -  55 * u' - 136 * v' + 128) >> 8)
//   b = clamp((base + 541 * u' + 128) >> 8)
// The host logs "Capture colorspace set to BT.709 limited range" for every
// Steam desktop stream, so this is the matrix the PS4 must use.
//
// The SSE2 kernel keeps every intermediate in 16-bit lanes without overflow
// by splitting the two large coefficients:
//   459 = 512 -  53  ->  (459 v' + 128) >> 8 == 2 v' + ((128 -  53 v') >> 8)
//   541 = 512 +  29  ->  (541 u' + 128) >> 8 == 2 u' + (( 29 u' + 128) >> 8)
//   298 = 256 +  42  ->  (298 cy + 128) >> 8 == cy + (( 42 cy + 128) >> 8)
// Each identity is exact (arithmetic shift = floor for negatives); combining
// the three terms after the shift can round differently from the single
// combined division in the scalar path, so every channel stays within 1 LSB
// of the reference. tests/nv12_convert_tests.cpp proves that bound.

#include <cstddef>
#include <cstdint>

#if defined(__x86_64__) || defined(_M_X64) || defined(__SSE2__)
#define STEAMLINK_NV12_SSE2 1
#include <emmintrin.h>
#endif

namespace steamlink_convert {

inline int clamp_u8(int value) {
    return value < 0 ? 0 : value > 255 ? 255 : value;
}

// Reference BT.709 limited-range pixel (BGRA packed as 0xAARRGGBB).
inline std::uint32_t nv12_pixel_bgra(int y, int u, int v) {
    const int cy = y - 16;
    const int base = cy < 0 ? 0 : 298 * cy;
    const int uu = u - 128;
    const int vv = v - 128;
    const int r = clamp_u8((base + 459 * vv + 128) >> 8);
    const int g = clamp_u8((base - 55 * uu - 136 * vv + 128) >> 8);
    const int b = clamp_u8((base + 541 * uu + 128) >> 8);
    return 0xff000000u | (std::uint32_t(r) << 16) | (std::uint32_t(g) << 8) |
        std::uint32_t(b);
}

#if defined(STEAMLINK_NV12_SSE2)
namespace detail {
// 8 pixels (16-bit lanes) -> r/g/b in 16-bit lanes.
struct Rgb16 {
    __m128i r;
    __m128i g;
    __m128i b;
};
inline Rgb16 nv12_half_rgb(const __m128i y16, const __m128i u16, const __m128i v16) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i c128 = _mm_set1_epi16(128);
    const __m128i cy = _mm_subs_epu16(y16, _mm_set1_epi16(16));
    // luma = cy + ((42*cy + 128) >> 8)   (== (298*cy + 128) >> 8)
    const __m128i luma = _mm_add_epi16(cy,
        _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(cy, _mm_set1_epi16(42)), c128), 8));
    const __m128i up = _mm_sub_epi16(u16, c128);
    const __m128i vp = _mm_sub_epi16(v16, c128);
    // rv = 2*v' + ((128 - 53*v') >> 8)   (== (459*v' + 128) >> 8)
    const __m128i rv = _mm_add_epi16(_mm_add_epi16(vp, vp),
        _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(vp, _mm_set1_epi16(-53)), c128), 8));
    // bu = 2*u' + ((29*u' + 128) >> 8)   (== (541*u' + 128) >> 8)
    const __m128i bu = _mm_add_epi16(_mm_add_epi16(up, up),
        _mm_srai_epi16(_mm_add_epi16(_mm_mullo_epi16(up, _mm_set1_epi16(29)), c128), 8));
    const __m128i guv = _mm_srai_epi16(_mm_add_epi16(
        _mm_add_epi16(_mm_mullo_epi16(up, _mm_set1_epi16(55)),
                      _mm_mullo_epi16(vp, _mm_set1_epi16(136))), c128), 8);
    (void)zero;
    Rgb16 out;
    out.r = _mm_add_epi16(luma, rv);
    out.g = _mm_sub_epi16(luma, guv);
    out.b = _mm_add_epi16(luma, bu);
    return out;
}
} // namespace detail

// Converts one NV12 row into BGRA. width is the visible width; uv_row holds
// width/2 interleaved U/V pairs (the caller picks the chroma row).
inline void nv12_row_to_bgra_sse2(const std::uint8_t* y_row, const std::uint8_t* uv_row,
                                  unsigned width, std::uint32_t* out_row) {
    const __m128i zero = _mm_setzero_si128();
    const __m128i m00ff = _mm_set1_epi16(0x00ff);
    const __m128i alpha = _mm_set1_epi8(static_cast<char>(0xff));
    unsigned x = 0;
    for (; x + 16 <= width; x += 16) {
        const __m128i y8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(y_row + x));
        const __m128i uv8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(uv_row + x));
        const __m128i u8 = _mm_and_si128(uv8, m00ff);
        const __m128i v8 = _mm_srli_epi16(uv8, 8);
        // Pixel pairs share one U/V sample: duplicate before widening.
        const __m128i u_lo = _mm_unpacklo_epi16(u8, u8);
        const __m128i u_hi = _mm_unpackhi_epi16(u8, u8);
        const __m128i v_lo = _mm_unpacklo_epi16(v8, v8);
        const __m128i v_hi = _mm_unpackhi_epi16(v8, v8);
        const auto lo = detail::nv12_half_rgb(_mm_unpacklo_epi8(y8, zero), u_lo, v_lo);
        const auto hi = detail::nv12_half_rgb(_mm_unpackhi_epi8(y8, zero), u_hi, v_hi);
        const __m128i r = _mm_packus_epi16(lo.r, hi.r);
        const __m128i g = _mm_packus_epi16(lo.g, hi.g);
        const __m128i b = _mm_packus_epi16(lo.b, hi.b);
        const __m128i bg_lo = _mm_unpacklo_epi8(b, g);
        const __m128i bg_hi = _mm_unpackhi_epi8(b, g);
        const __m128i ra_lo = _mm_unpacklo_epi8(r, alpha);
        const __m128i ra_hi = _mm_unpackhi_epi8(r, alpha);
        auto* out = reinterpret_cast<__m128i*>(out_row + x);
        _mm_storeu_si128(out + 0, _mm_unpacklo_epi16(bg_lo, ra_lo));
        _mm_storeu_si128(out + 1, _mm_unpackhi_epi16(bg_lo, ra_lo));
        _mm_storeu_si128(out + 2, _mm_unpacklo_epi16(bg_hi, ra_hi));
        _mm_storeu_si128(out + 3, _mm_unpackhi_epi16(bg_hi, ra_hi));
    }
    for (; x < width; ++x) {
        const int u = int(uv_row[(x / 2) * 2]);
        const int v = int(uv_row[(x / 2) * 2 + 1]);
        out_row[x] = nv12_pixel_bgra(int(y_row[x]), u, v);
    }
}
#endif

// Generic scalar path for resolutions that need an explicit scale map
// (stream and display resolution differ). dst_width/dst_height are the
// display dimensions; scale_x/scale_y map destination to source pixels.
inline void nv12_scaled_to_bgra(const std::uint8_t* luma, std::size_t stride,
                                std::size_t chroma_offset, const std::uint16_t* scale_x,
                                const std::uint16_t* scale_y, unsigned dst_width,
                                unsigned dst_height, std::uint32_t* destination) {
    const auto* uv_plane = luma + chroma_offset;
    for (unsigned dy = 0; dy < dst_height; ++dy) {
        const unsigned sy = scale_y[dy];
        const auto y_row = std::size_t(sy) * stride;
        const auto uv_row = std::size_t(sy / 2) * stride;
        auto* row = destination + std::size_t(dy) * dst_width;
        for (unsigned dx = 0; dx < dst_width; ++dx) {
            const unsigned sx = scale_x[dx];
            const auto uv = uv_row + (sx & ~1u);
            row[dx] = nv12_pixel_bgra(int(luma[y_row + sx]), int(uv_plane[uv]),
                                      int(uv_plane[uv + 1]));
        }
    }
}

} // namespace steamlink_convert
