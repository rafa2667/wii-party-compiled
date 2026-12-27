#include "wp/cpu.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define WP_X86 1
#endif

namespace wp {

namespace {

void ps_madd_portable(Cpu& c, int d, int a, int f, int b, double product_sign, double addend_sign) {
    ps_set(c, d, product_sign * madd_single_portable(c.f[a], c.f[f], c.f[b] * addend_sign * product_sign),
           product_sign * madd_single_portable(c.ps1[a], c.ps1[f], c.ps1[b] * addend_sign * product_sign));
}

void ps_madds0_portable(Cpu& c, int d, int a, int f, int b) {
    ps_set(c, d, madd_single_portable(c.f[a], c.f[f], c.f[b]), madd_single_portable(c.ps1[a], c.f[f], c.ps1[b]));
}

void ps_madds1_portable(Cpu& c, int d, int a, int f, int b) {
    ps_set(c, d, madd_single_portable(c.f[a], c.ps1[f], c.f[b]), madd_single_portable(c.ps1[a], c.ps1[f], c.ps1[b]));
}

constexpr FusedOperations kPortable = {madd_single_portable, ps_madd_portable, ps_madds0_portable, ps_madds1_portable};

#ifdef WP_X86

#define WP_FMA __attribute__((target("fma")))

inline __m128d pair_of(double first, double second) {
    return _mm_set_pd(second, first);
}

// Both halves of a paired single instruction at once. The rare operands that need more than one rounding step
// (a denormal factor, or a result halfway between two singles) take the portable way.
WP_FMA inline bool fused_pair(__m128d a, __m128d factor, __m128d b, __m128d& result) {
    const __m128i bits = _mm_castpd_si128(factor);
    const __m128i high = _mm_shuffle_epi32(bits, _MM_SHUFFLE(3, 3, 1, 1));
    const __m128i denormal = _mm_cmpeq_epi32(_mm_and_si128(high, _mm_set1_epi32(0x7FF00000)), _mm_setzero_si128());
    if (_mm_movemask_pd(_mm_and_pd(_mm_castsi128_pd(denormal), _mm_cmpneq_pd(factor, _mm_setzero_pd()))) != 0) {
        return false;
    }
    const __m128i keep = _mm_set1_epi64x(static_cast<long long>(0xFFFFFFFFF8000000ull));
    const __m128i half = _mm_set1_epi64x(0x8000000);
    const __m128d rounded = _mm_castsi128_pd(_mm_add_epi64(_mm_and_si128(bits, keep), _mm_and_si128(bits, half)));
    result = _mm_fmadd_pd(a, rounded, b);
    const __m128i tail = _mm_and_si128(_mm_castpd_si128(result), _mm_set1_epi64x(0x1FFFFFFF));
    const __m128i halfway = _mm_shuffle_epi32(_mm_cmpeq_epi32(tail, _mm_set1_epi64x(0x10000000)), _MM_SHUFFLE(2, 2, 0, 0));
    return _mm_movemask_pd(_mm_castsi128_pd(halfway)) == 0;
}

WP_FMA inline void set_pair(Cpu& c, int d, __m128d value) {
    value = _mm_cvtps_pd(_mm_cvtpd_ps(value));
    _mm_storel_pd(&c.f[d], value);
    _mm_storeh_pd(&c.ps1[d], value);
}

WP_FMA void ps_madd_fma(Cpu& c, int d, int a, int f, int b, double product_sign, double addend_sign) {
    const __m128d sign = _mm_set1_pd(product_sign);
    __m128d addend = _mm_mul_pd(_mm_mul_pd(pair_of(c.f[b], c.ps1[b]), _mm_set1_pd(addend_sign)), sign);
    __m128d result;
    if (!fused_pair(pair_of(c.f[a], c.ps1[a]), pair_of(c.f[f], c.ps1[f]), addend, result)) {
        ps_madd_portable(c, d, a, f, b, product_sign, addend_sign);
        return;
    }
    set_pair(c, d, _mm_mul_pd(sign, result));
}

WP_FMA void ps_madds0_fma(Cpu& c, int d, int a, int f, int b) {
    __m128d result;
    if (!fused_pair(pair_of(c.f[a], c.ps1[a]), _mm_set1_pd(c.f[f]), pair_of(c.f[b], c.ps1[b]), result)) {
        ps_madds0_portable(c, d, a, f, b);
        return;
    }
    set_pair(c, d, result);
}

WP_FMA void ps_madds1_fma(Cpu& c, int d, int a, int f, int b) {
    __m128d result;
    if (!fused_pair(pair_of(c.f[a], c.ps1[a]), _mm_set1_pd(c.ps1[f]), pair_of(c.f[b], c.ps1[b]), result)) {
        ps_madds1_portable(c, d, a, f, b);
        return;
    }
    set_pair(c, d, result);
}

WP_FMA double madd_single_fma(double a, double c, double b) {
    const uint64_t factor = fpr_bits(c);
    if ((factor & 0x7FF0000000000000ull) == 0) {
        return madd_single_portable(a, c, b);
    }
    const double result = __builtin_fma(a, fpr_from_bits((factor & 0xFFFFFFFFF8000000ull) + (factor & 0x8000000)), b);
    if ((fpr_bits(result) & 0x1FFFFFFFull) == 0x10000000ull) {
        return madd_single_portable(a, c, b);
    }
    return result;
}

constexpr FusedOperations kWithFma = {madd_single_fma, ps_madd_fma, ps_madds0_fma, ps_madds1_fma};

#endif

}

#ifdef WP_X86

bool g_hardware_fma = __builtin_cpu_supports("fma");
FusedOperations g_fused = g_hardware_fma ? kWithFma : kPortable;

__attribute__((target("fma"))) double hardware_fma(double a, double b, double c) {
    return __builtin_fma(a, b, c);
}

#else

bool g_hardware_fma = true;
FusedOperations g_fused = kPortable;

double hardware_fma(double a, double b, double c) {
    return __builtin_fma(a, b, c);
}

#endif

}