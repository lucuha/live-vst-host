#pragma once
#include <bit>
#include <cstdint>
#include <limits>
#if defined(__SSE2__) || defined(_M_X64)
#include <emmintrin.h>
#endif

namespace live {
// Inspect exponent bits, not FP magnitudes: infinities and all NaNs must mute
// the failed render, while subnormals and the largest finite value are valid.
static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559);
inline bool allFinite(const float* p, int n) noexcept {
#if defined(__SSE2__) || defined(_M_X64)

    const auto exponent = _mm_set1_epi32(0x7f800000);
    auto bad = _mm_setzero_si128();
    while (n >= 4) {
        const auto v = _mm_castps_si128(_mm_loadu_ps(p));
        bad = _mm_or_si128(bad, _mm_cmpeq_epi32(_mm_and_si128(v, exponent), exponent));
        p += 4;
        n -= 4;
    }
    if (_mm_movemask_ps(_mm_castsi128_ps(bad))) return false;
#endif
    for (int i=0; i<n; ++i) if ((std::bit_cast<std::uint32_t>(p[i]) & 0x7f800000u) == 0x7f800000u) return false;
    return true;
}
}