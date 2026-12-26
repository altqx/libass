/*
 * Copyright (C) 2015 Vabishchevich Nikolay <vabnick@gmail.com>
 *
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include "config.h"
#include "ass_compat.h"

#include <math.h>
#include <stdbool.h>
#include <stdlib.h>
#if defined(__wasm_simd128__)
#include <wasm_simd128.h>
#endif

#include "ass_utils.h"
#include "ass_bitmap.h"


/*
 * Cascade Blur Algorithm
 *
 * The main idea is simple: to approximate a gaussian blur with large radius,
 * you can scale down, apply a filter with a relatively small pattern, then scale back up.
 *
 * To achieve the desired precision, scaling should be done with sufficiently smooth kernel.
 * Experiments show that downscaling of factor 2 with kernel [1, 5, 10, 10, 5, 1] and
 * corresponding upscaling are enough for 8-bit precision.
 *
 * Here we use generic filters with 5 different kernel widths (9 to 17-tap).
 * Kernel coefficients of that filter are obtained from the solution of the least-squares problem
 * for the Fourier transform of the resulting kernel.
 */

static void calc_gauss(double *res, int n, double r2)
{
    double alpha = 0.5 / r2;
    double mul = exp(-alpha), mul2 = mul * mul;
    double cur = sqrt(alpha / ASS_PI);

    res[0] = cur;
    cur *= mul;
    res[1] = cur;
    for (int i = 2; i < n; i++) {
        mul *= mul2;
        cur *= mul;
        res[i] = cur;
    }
}

static void coeff_filter(double *coeff, int n, const double kernel[4])
{
    double prev1 = coeff[1], prev2 = coeff[2], prev3 = coeff[3];
    for (int i = 0; i < n; i++) {
        double res = coeff[i + 0]  * kernel[0] +
            (prev1 + coeff[i + 1]) * kernel[1] +
            (prev2 + coeff[i + 2]) * kernel[2] +
            (prev3 + coeff[i + 3]) * kernel[3];
        prev3 = prev2;
        prev2 = prev1;
        prev1 = coeff[i];
        coeff[i] = res;
    }
}

static void calc_matrix(double mat[][8], const double *mat_freq, int n)
{
    for (int i = 0; i < n; i++) {
        mat[i][i] = mat_freq[2 * i + 2] + 3 * mat_freq[0] - 4 * mat_freq[i + 1];
        for (int j = i + 1; j < n; j++)
            mat[i][j] = mat[j][i] = mat_freq[i + j + 2] + mat_freq[j - i] +
                2 * (mat_freq[0] - mat_freq[i + 1] - mat_freq[j + 1]);
    }

    // invert transpose
    for (int k = 0; k < n; k++) {
        double z = 1 / mat[k][k];
        mat[k][k] = 1;
        for (int i = 0; i < n; i++) {
            if (i == k)
                continue;

            double mul = mat[i][k] * z;
            mat[i][k] = 0;
            for (int j = 0; j < n; j++)
                mat[i][j] -= mat[k][j] * mul;
        }
        for (int j = 0; j < n; j++)
            mat[k][j] *= z;
    }
}

/**
 * \brief Solve least squares problem for kernel of the main filter
 * \param mu out: output coefficients
 * \param n in: filter kernel radius
 * \param r2 in: desired standard deviation squared
 * \param mul in: scale multiplier
 */
static void calc_coeff(double mu[], int n, double r2, double mul)
{
    assert(n > 0 && n <= 8);

    const double w = 12096;
    double kernel[] = {
        ((( + 3280 / w) * mul + 1092 / w) * mul + 2520 / w) * mul + 5204 / w,
        ((( - 2460 / w) * mul -  273 / w) * mul -  210 / w) * mul + 2943 / w,
        ((( +  984 / w) * mul -  546 / w) * mul -  924 / w) * mul +  486 / w,
        ((( -  164 / w) * mul +  273 / w) * mul -  126 / w) * mul +   17 / w,
    };

    double mat_freq[17] = { kernel[0], kernel[1], kernel[2], kernel[3] };
    coeff_filter(mat_freq, 7, kernel);

    double vec_freq[12];
    calc_gauss(vec_freq, n + 4, r2 * mul);
    coeff_filter(vec_freq, n + 1, kernel);

    double mat[8][8];
    calc_matrix(mat, mat_freq, n);

    double vec[8];
    for (int i = 0; i < n; i++)
        vec[i] = mat_freq[0] - mat_freq[i + 1] - vec_freq[0] + vec_freq[i + 1];

    for (int i = 0; i < n; i++) {
        double res = 0;
        for (int j = 0; j < n; j++)
            res += mat[i][j] * vec[j];
        mu[i] = FFMAX(0, res);
    }
}

// Result must stay a pure function of r2: it's memoized in get_blur_method()
static void find_best_method(BlurMethod *blur, double r2)
{
    double mu[8];
    if (r2 < 0.5) {
        blur->level = 0;
        blur->radius = 4;
        mu[1] = 0.085 * r2 * r2 * r2;
        mu[0] = 0.5 * r2 - 4 * mu[1];
        mu[2] = mu[3] = 0;
    } else {
        double frac = frexp(sqrt(0.11569 * r2 + 0.20591047), &blur->level);
        double mul = pow(0.25, blur->level);
        blur->radius = 8 - (int) ((10.1525 + 0.8335 * mul) * (1 - frac));
        blur->radius = FFMAX(blur->radius, 4);
        calc_coeff(mu, blur->radius, r2, mul);
    }
    for (int i = 0; i < blur->radius; i++)
        blur->coeff[i] = (int) (0x10000 * mu[i] + 0.5);
}

static void get_blur_method(BlurContext *ctx, BlurMethod *blur, double r2)
{
    // Polynomial branch is cheap, skipping it also keeps key 0 (r2 == 0) free
    if (!(r2 >= 0.5)) {
        find_best_method(blur, r2);
        return;
    }

    uint64_t key;
    memcpy(&key, &r2, sizeof(key));
    uint32_t hash = (uint32_t) (key ^ (key >> 32)) * 0x9E3779B1u;
    unsigned index = hash >> (32 - BLUR_METHOD_CACHE_ORDER);
    if (ctx->method_key[index] == key) {
        *blur = ctx->method[index];
        return;
    }
    find_best_method(blur, r2);
    ctx->method_key[index] = key;
    ctx->method[index] = *blur;
}

// Don't keep larger scratch buffers around, allocate them per call instead
#define BLUR_TMP_MAX_RETAINED (4 << 20)

void ass_blur_context_done(BlurContext *ctx)
{
    ass_aligned_free(ctx->tmp);
    ctx->tmp = NULL;
    ctx->tmp_size = 0;
}

/**
 * \brief Get uninitialized scratch memory, release with ass_blur_free_tmp()
 * \param engine in: must be the same for every call with this ctx
 * \param ctx in/out: blur context owning the retained buffer
 * \param size in: required size in bytes
 * \return buffer aligned to 1 << engine->align_order or NULL on failure
 */
void *ass_blur_alloc_tmp(const BitmapEngine *engine, BlurContext *ctx, size_t size)
{
    size_t align = (size_t) 1 << engine->align_order;
    if (size > BLUR_TMP_MAX_RETAINED) {
        // don't hold both, a huge buffer dominates memory usage anyway
        ass_blur_context_done(ctx);
        return ass_aligned_alloc(align, size, false);
    }

    assert(!((uintptr_t) ctx->tmp & (align - 1)));
    if (!ctx->tmp || size > ctx->tmp_size) {
        size = FFMAX(size, FFMIN(2 * ctx->tmp_size, BLUR_TMP_MAX_RETAINED));
        // free first to lower peak memory usage, old contents aren't needed
        ass_blur_context_done(ctx);
        ctx->tmp = ass_aligned_alloc(align, size, false);
        if (ctx->tmp)
            ctx->tmp_size = size;
    }
    return ctx->tmp;
}

void ass_blur_free_tmp(BlurContext *ctx, void *tmp)
{
    if (tmp != ctx->tmp)
        ass_aligned_free(tmp);
}

#if defined(__wasm_simd128__)
static void small_blur2_direct_wasm(uint8_t *restrict dst, ptrdiff_t dst_stride,
                                    const uint8_t *restrict src, ptrdiff_t src_stride,
                                    size_t w, size_t h,
                                    const int16_t cx[2], const int16_t cy[2],
                                    int16_t *restrict hbuf)
{
    size_t ow = w + 4, oh = h + 4;
    size_t hstride = (ow + 7) & ~(size_t)7;
    size_t unp_len = hstride + 8;
    const v128_t one = wasm_i16x8_splat(1);
    const v128_t pvx0 = wasm_i16x8_splat(cx[0]), pvx1 = wasm_i16x8_splat(cx[1]);
    const v128_t ccx = wasm_i32x4_splat(0x10000 - 2 * (cx[0] + cx[1]));
    const v128_t pvy0 = wasm_i16x8_splat(cy[0]), pvy1 = wasm_i16x8_splat(cy[1]);
    const v128_t ccy = wasm_i32x4_splat(0x10000 - 2 * (cy[0] + cy[1]));
    const v128_t half_v = wasm_i32x4_splat(0x8000);

    memset(hbuf, 0, 2 * hstride * sizeof(int16_t));
    memset(hbuf + (h + 2) * hstride, 0, 4 * hstride * sizeof(int16_t));
    int16_t *row_unp = hbuf + (h + 6) * hstride;
    row_unp[0] = row_unp[1] = row_unp[2] = row_unp[3] = 0;

    for (size_t y = 0; y < h; y++) {
        const uint8_t *sp = src + y * src_stride;
        int16_t *up = row_unp + 4;
        size_t x = 0;
        for (; x + 16 <= w; x += 16) {
            v128_t raw = wasm_v128_load(sp + x);
            v128_t s0 = wasm_u16x8_extend_low_u8x16(raw);
            v128_t s1 = wasm_u16x8_extend_high_u8x16(raw);
            wasm_v128_store(up + x, wasm_u16x8_shr(wasm_i16x8_add(wasm_v128_or(wasm_i16x8_shl(s0, 7), wasm_u16x8_shr(s0, 1)), one), 1));
            wasm_v128_store(up + x + 8, wasm_u16x8_shr(wasm_i16x8_add(wasm_v128_or(wasm_i16x8_shl(s1, 7), wasm_u16x8_shr(s1, 1)), one), 1));
        }
        for (; x < w; x++) {
            uint16_t b = sp[x];
            up[x] = (int16_t)((uint16_t)(((b << 7) | (b >> 1)) + 1) >> 1);
        }
        memset(up + w, 0, (unp_len - 4 - w) * sizeof(int16_t));

        int16_t *hp = hbuf + (y + 2) * hstride;
        for (size_t ox = 0; ox < ow; ox += 8) {
            const int16_t *cp = row_unp + ox + 2;
            v128_t c  = wasm_v128_load(cp);
            v128_t s0 = wasm_i16x8_add(wasm_v128_load(cp - 1), wasm_v128_load(cp + 1));
            v128_t s1 = wasm_i16x8_add(wasm_v128_load(cp - 2), wasm_v128_load(cp + 2));
            v128_t lo = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_low_u16x8(c), ccx));
            v128_t hi = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_high_u16x8(c), ccx));
            lo = wasm_i32x4_add(lo, wasm_u32x4_extmul_low_u16x8(s0, pvx0));
            hi = wasm_i32x4_add(hi, wasm_u32x4_extmul_high_u16x8(s0, pvx0));
            lo = wasm_i32x4_add(lo, wasm_u32x4_extmul_low_u16x8(s1, pvx1));
            hi = wasm_i32x4_add(hi, wasm_u32x4_extmul_high_u16x8(s1, pvx1));
            wasm_v128_store(hp + ox, wasm_i16x8_narrow_i32x4(wasm_u32x4_shr(lo, 16), wasm_u32x4_shr(hi, 16)));
        }
    }

    const v128_t dither_even = wasm_i16x8_make(8, 40, 8, 40, 8, 40, 8, 40);
    const v128_t dither_odd  = wasm_i16x8_make(56, 24, 56, 24, 56, 24, 56, 24);
    for (size_t oy = 0; oy < oh; oy++) {
        const int16_t *r_m2 = oy >= 2 ? hbuf + (oy - 2) * hstride : hbuf;
        const int16_t *r_m1 = oy >= 1 ? hbuf + (oy - 1) * hstride : hbuf;
        const int16_t *r_0  = hbuf + oy * hstride;
        const int16_t *r_p1 = hbuf + (oy + 1) * hstride;
        const int16_t *r_p2 = hbuf + (oy + 2) * hstride;
        uint8_t *dp = dst + oy * dst_stride;
        v128_t dither = (oy & 1) ? dither_odd : dither_even;

        size_t ox = 0;
        for (; ox + 16 <= ow; ox += 16) {
            v128_t c0  = wasm_v128_load(r_0 + ox);
            v128_t s0a = wasm_i16x8_add(wasm_v128_load(r_m1 + ox), wasm_v128_load(r_p1 + ox));
            v128_t s1a = wasm_i16x8_add(wasm_v128_load(r_m2 + ox), wasm_v128_load(r_p2 + ox));
            v128_t lo0 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_low_u16x8(c0), ccy));
            v128_t hi0 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_high_u16x8(c0), ccy));
            lo0 = wasm_i32x4_add(lo0, wasm_u32x4_extmul_low_u16x8(s0a, pvy0));
            hi0 = wasm_i32x4_add(hi0, wasm_u32x4_extmul_high_u16x8(s0a, pvy0));
            lo0 = wasm_i32x4_add(lo0, wasm_u32x4_extmul_low_u16x8(s1a, pvy1));
            hi0 = wasm_i32x4_add(hi0, wasm_u32x4_extmul_high_u16x8(s1a, pvy1));
            v128_t v0 = wasm_i16x8_narrow_i32x4(wasm_u32x4_shr(lo0, 16), wasm_u32x4_shr(hi0, 16));
            v0 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(v0, wasm_i16x8_shr(v0, 8)), dither), 6);

            v128_t c1  = wasm_v128_load(r_0 + ox + 8);
            v128_t s0b = wasm_i16x8_add(wasm_v128_load(r_m1 + ox + 8), wasm_v128_load(r_p1 + ox + 8));
            v128_t s1b = wasm_i16x8_add(wasm_v128_load(r_m2 + ox + 8), wasm_v128_load(r_p2 + ox + 8));
            v128_t lo1 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_low_u16x8(c1), ccy));
            v128_t hi1 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_high_u16x8(c1), ccy));
            lo1 = wasm_i32x4_add(lo1, wasm_u32x4_extmul_low_u16x8(s0b, pvy0));
            hi1 = wasm_i32x4_add(hi1, wasm_u32x4_extmul_high_u16x8(s0b, pvy0));
            lo1 = wasm_i32x4_add(lo1, wasm_u32x4_extmul_low_u16x8(s1b, pvy1));
            hi1 = wasm_i32x4_add(hi1, wasm_u32x4_extmul_high_u16x8(s1b, pvy1));
            v128_t v1 = wasm_i16x8_narrow_i32x4(wasm_u32x4_shr(lo1, 16), wasm_u32x4_shr(hi1, 16));
            v1 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(v1, wasm_i16x8_shr(v1, 8)), dither), 6);

            wasm_v128_store(dp + ox, wasm_u8x16_narrow_i16x8(v0, v1));
        }
        for (; ox < ow; ox += 8) {
            v128_t c0  = wasm_v128_load(r_0 + ox);
            v128_t s0a = wasm_i16x8_add(wasm_v128_load(r_m1 + ox), wasm_v128_load(r_p1 + ox));
            v128_t s1a = wasm_i16x8_add(wasm_v128_load(r_m2 + ox), wasm_v128_load(r_p2 + ox));
            v128_t lo0 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_low_u16x8(c0), ccy));
            v128_t hi0 = wasm_i32x4_add(half_v, wasm_i32x4_mul(wasm_u32x4_extend_high_u16x8(c0), ccy));
            lo0 = wasm_i32x4_add(lo0, wasm_u32x4_extmul_low_u16x8(s0a, pvy0));
            hi0 = wasm_i32x4_add(hi0, wasm_u32x4_extmul_high_u16x8(s0a, pvy0));
            lo0 = wasm_i32x4_add(lo0, wasm_u32x4_extmul_low_u16x8(s1a, pvy1));
            hi0 = wasm_i32x4_add(hi0, wasm_u32x4_extmul_high_u16x8(s1a, pvy1));
            v128_t v0 = wasm_i16x8_narrow_i32x4(wasm_u32x4_shr(lo0, 16), wasm_u32x4_shr(hi0, 16));
            v0 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(v0, wasm_i16x8_shr(v0, 8)), dither), 6);
            wasm_v128_store64_lane(dp + ox, wasm_u8x16_narrow_i16x8(v0, v0), 0);
        }
        if ((size_t)dst_stride > ow)
            memset(dp + ow, 0, dst_stride - ow);
    }
}

static void expand_vert_and_pack16_wasm(uint8_t *restrict dst, ptrdiff_t dst_stride,
                                        const int16_t *restrict src,
                                        size_t src_width, size_t src_height)
{
    const size_t SW = 8;
    const v128_t one = wasm_i16x8_splat(1);
    const v128_t zero = wasm_i16x8_splat(0);
    const v128_t dither_even = wasm_i16x8_make(8, 40, 8, 40, 8, 40, 8, 40);
    const v128_t dither_odd  = wasm_i16x8_make(56, 24, 56, 24, 56, 24, 56, 24);
    size_t step = SW * src_height;
    size_t n_stripes = (src_width + SW - 1) / SW;

    #define EXP_ONE(p1, z0, n1, rp, rn) do { \
        v128_t _r = wasm_u16x8_shr(wasm_i16x8_add(wasm_u16x8_shr(wasm_i16x8_add(p1, n1), 1), z0), 1); \
        rp = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_add(wasm_u16x8_shr(wasm_i16x8_add(_r, p1), 1), z0), one), 1); \
        rn = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_add(wasm_u16x8_shr(wasm_i16x8_add(_r, n1), 1), z0), one), 1); \
        p1 = z0; z0 = n1; \
    } while (0)
    #define PACK_PAIR(a, b, dith, outptr) do { \
        v128_t _va = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(a, wasm_i16x8_shr(a, 8)), dith), 6); \
        v128_t _vb = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(b, wasm_i16x8_shr(b, 8)), dith), 6); \
        wasm_v128_store(outptr, wasm_u8x16_narrow_i16x8(_va, _vb)); \
    } while (0)

    size_t s = 0;
    for (; s + 4 <= n_stripes; s += 4) {
        v128_t p1_0 = zero, z0_0 = zero, p1_1 = zero, z0_1 = zero;
        v128_t p1_2 = zero, z0_2 = zero, p1_3 = zero, z0_3 = zero;
        const int16_t *sp0 = src + (s + 0) * step;
        const int16_t *sp1 = src + (s + 1) * step;
        const int16_t *sp2 = src + (s + 2) * step;
        const int16_t *sp3 = src + (s + 3) * step;
        uint8_t *dp = dst + s * SW;

        for (size_t sy = 0; sy < src_height; sy++) {
            v128_t rp0, rn0, rp1, rn1, rp2, rn2, rp3, rn3;
            EXP_ONE(p1_0, z0_0, wasm_v128_load(sp0), rp0, rn0); sp0 += SW;
            EXP_ONE(p1_1, z0_1, wasm_v128_load(sp1), rp1, rn1); sp1 += SW;
            EXP_ONE(p1_2, z0_2, wasm_v128_load(sp2), rp2, rn2); sp2 += SW;
            EXP_ONE(p1_3, z0_3, wasm_v128_load(sp3), rp3, rn3); sp3 += SW;
            PACK_PAIR(rp0, rp1, dither_even, dp);
            PACK_PAIR(rp2, rp3, dither_even, dp + 16);
            PACK_PAIR(rn0, rn1, dither_odd, dp + dst_stride);
            PACK_PAIR(rn2, rn3, dither_odd, dp + dst_stride + 16);
            dp += 2 * dst_stride;
        }
        for (int t = 0; t < 2; t++) {
            v128_t rp0, rn0, rp1, rn1, rp2, rn2, rp3, rn3;
            EXP_ONE(p1_0, z0_0, zero, rp0, rn0);
            EXP_ONE(p1_1, z0_1, zero, rp1, rn1);
            EXP_ONE(p1_2, z0_2, zero, rp2, rn2);
            EXP_ONE(p1_3, z0_3, zero, rp3, rn3);
            PACK_PAIR(rp0, rp1, dither_even, dp);
            PACK_PAIR(rp2, rp3, dither_even, dp + 16);
            PACK_PAIR(rn0, rn1, dither_odd, dp + dst_stride);
            PACK_PAIR(rn2, rn3, dither_odd, dp + dst_stride + 16);
            dp += 2 * dst_stride;
        }
    }
    for (; s < n_stripes; s++) {
        v128_t p1 = zero, z0 = zero;
        const int16_t *sp = src + s * step;
        uint8_t *dp = dst + s * SW;
        for (size_t sy = 0; sy < src_height + 2; sy++) {
            v128_t n1 = sy < src_height ? wasm_v128_load(sp) : zero;
            sp += SW;
            v128_t rp, rn;
            EXP_ONE(p1, z0, n1, rp, rn);
            v128_t va = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(rp, wasm_i16x8_shr(rp, 8)), dither_even), 6);
            v128_t vb = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(rn, wasm_i16x8_shr(rn, 8)), dither_odd), 6);
            wasm_v128_store64_lane(dp, wasm_u8x16_narrow_i16x8(va, va), 0);
            wasm_v128_store64_lane(dp + dst_stride, wasm_u8x16_narrow_i16x8(vb, vb), 0);
            dp += 2 * dst_stride;
        }
    }
    #undef EXP_ONE
    #undef PACK_PAIR
    size_t written = n_stripes * SW;
    size_t left = (size_t)dst_stride - written;
    if (left) {
        size_t dh = 2 * src_height + 4;
        uint8_t *dp = dst + written;
        for (size_t y = 0; y < dh; y++) {
            memset(dp, 0, left);
            dp += dst_stride;
        }
    }
}
#endif

// Rank-1 separable 1D+1D blur for solid axis-aligned rectangles (e.g. BorderStyle=3
// opaque boxes and rectangular \p1 plates). Strictly verifies every row (interior,
// zero, partial AA edge, and corner pixels) before taking the O(W + H) fast path.
static bool try_rank1_rect_blur(const BitmapEngine *engine, Bitmap *bm,
                                const BlurMethod *blur_x, const BlurMethod *blur_y,
                                uint32_t end_w, uint32_t end_h)
{
    uint32_t w = bm->w, h = bm->h;
    if ((uint64_t)w * h < 4096 || w < 4 || h < 4)
        return false;
    // O(1) fast reject on middle row for normal text / non-solid bitmaps.
    const uint8_t *mid = bm->buffer + (h / 2) * bm->stride;
    if (mid[w / 2] != 255 || mid[w / 4] != 255 || mid[(3 * w) / 4] != 255)
        return false;

    // Find non-zero span [x0, x1) and solid-255 interior span [ix0, ix1),
    // allowing up to 2 AA border pixels on each side (quantized fractional edges).
    uint32_t x0 = 0, x1 = w;
    while (x0 < w && mid[x0] == 0) x0++;
    while (x1 > x0 && mid[x1 - 1] == 0) x1--;
    uint32_t ix0 = x0, ix1 = x1;
    while (ix0 < ix1 && mid[ix0] != 255) ix0++;
    while (ix1 > ix0 && mid[ix1 - 1] != 255) ix1--;
    if (ix0 - x0 > 2 || x1 - ix1 > 2 || ix1 - ix0 < 4)
        return false;
    for (uint32_t x = ix0; x < ix1; x++)
        if (mid[x] != 255)
            return false;

    uint8_t *col_prof = malloc(h);
    if (!col_prof)
        return false;
    bool ok = true;
    uint32_t partial_rows = 0;
    uint32_t mid_x = w / 2;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *row = bm->buffer + y * bm->stride;
        uint8_t cy = row[mid_x];
        col_prof[y] = cy;
        if (cy == 255 && memcmp(row, mid, w) == 0)
            continue;
        if (cy == 0) {
            bool all_zero = true;
            for (uint32_t x = 0; x < w; x++) {
                if (row[x]) {
                    all_zero = false;
                    break;
                }
            }
            if (all_zero)
                continue;
        }
        // Boundary AA row (up to 2 top + 2 bottom rows; allow <=4/255 fixed-point tile
        // wobble along quantized edges, strictly rejecting notches/diagonals/holes).
        if (++partial_rows > 4) {
            ok = false;
            break;
        }
        for (uint32_t x = 0; x < x0; x++) {
            if (row[x]) {
                ok = false;
                break;
            }
        }
        for (uint32_t x = x1; x < w && ok; x++) {
            if (row[x]) {
                ok = false;
                break;
            }
        }
        for (uint32_t x = ix0; x < ix1 && ok; x++) {
            if (abs((int)row[x] - (int)cy) > 4) {
                ok = false;
                break;
            }
        }
        for (uint32_t x = x0; x < ix0 && ok; x++) {
            int exp_v = ((int)mid[x] * cy + 127) / 255;
            if (abs((int)row[x] - exp_v) > 4)
                ok = false;
        }
        for (uint32_t x = ix1; x < x1 && ok; x++) {
            int exp_v = ((int)mid[x] * cy + 127) / 255;
            if (abs((int)row[x] - exp_v) > 4)
                ok = false;
        }
        if (!ok)
            break;
    }
    if (!ok) {
        free(col_prof);
        return false;
    }

    const size_t align = (size_t)1 << engine->align_order;
    const size_t sw = (size_t)1 << (engine->align_order - 1);
    size_t x_sz = (((size_t)end_w + sw - 1) & ~(sw - 1)) + sw;
    size_t y_sz = ((size_t)end_h + 16) * sw;
    int16_t *xbuf = ass_aligned_alloc(align, 2 * x_sz * sizeof(int16_t), false);
    int16_t *ybuf = ass_aligned_alloc(align, 2 * y_sz * sizeof(int16_t), false);
    if (!xbuf || !ybuf) {
        ass_aligned_free(xbuf);
        ass_aligned_free(ybuf);
        free(col_prof);
        return false;
    }

    // 1D X blur (w x 1 -> end_w x 1)
    int16_t *xb[2] = {xbuf, xbuf + x_sz};
    int xi = 0;
    uint32_t xw = w;
    for (size_t x = 0; x < x_sz; x++) {
        uint16_t v = x < w ? mid[x] : 0;
        xb[0][x] = (int16_t)((uint16_t)(((v << 7) | (v >> 1)) + 1) >> 1);
    }
    for (int i = 0; i < blur_x->level; i++) {
        ENGINE_CALL(engine, shrink_horz, xb[xi ^ 1], xb[xi], xw, 1);
        xw = (xw + 5) >> 1;
        xi ^= 1;
    }
    engine->blur_horz[blur_x->radius - 4](xb[xi ^ 1], xb[xi], xw, 1, blur_x->coeff);
    xw += 2 * blur_x->radius;
    xi ^= 1;
    for (int i = 0; i < blur_x->level; i++) {
        ENGINE_CALL(engine, expand_horz, xb[xi ^ 1], xb[xi], xw, 1);
        xw = 2 * xw + 4;
        xi ^= 1;
    }

    // 1D Y blur (1 x h -> 1 x end_h, stored in lane 0 of a single stripe)
    int16_t *yb[2] = {ybuf, ybuf + y_sz};
    int yi = 0;
    uint32_t yh = h;
    for (uint32_t y = 0; y < h; y++) {
        uint16_t v = col_prof[y];
        int16_t u = (int16_t)((uint16_t)(((v << 7) | (v >> 1)) + 1) >> 1);
        yb[0][y * sw] = u;
        for (size_t k = 1; k < sw; k++)
            yb[0][y * sw + k] = 0;
    }
    for (int i = 0; i < blur_y->level; i++) {
        ENGINE_CALL(engine, shrink_vert, yb[yi ^ 1], yb[yi], 1, yh);
        yh = (yh + 5) >> 1;
        yi ^= 1;
    }
    engine->blur_vert[blur_y->radius - 4](yb[yi ^ 1], yb[yi], 1, yh, blur_y->coeff);
    yh += 2 * blur_y->radius;
    yi ^= 1;
    for (int i = 0; i < blur_y->level; i++) {
        ENGINE_CALL(engine, expand_vert, yb[yi ^ 1], yb[yi], 1, yh);
        yh = 2 * yh + 4;
        yi ^= 1;
    }
    free(col_prof);
    assert(xw == end_w && yh == end_h);

    if (!ass_realloc_bitmap(engine, bm, end_w, end_h)) {
        ass_aligned_free(xbuf);
        ass_aligned_free(ybuf);
        return false;
    }
    bm->left -= ((blur_x->radius + 4) << blur_x->level) - 4;
    bm->top  -= ((blur_y->radius + 4) << blur_y->level) - 4;

    // Outer product of 1D X & Y profiles with exact Bayer dither
    const int16_t *bx = xb[xi];
    const int16_t *by = yb[yi];
    uint8_t *full_buf = malloc(2 * (size_t)bm->stride);
    uint8_t *full_even = full_buf;
    uint8_t *full_odd  = full_buf ? full_buf + bm->stride : NULL;
    if (full_buf) {
        for (uint32_t x = 0; x < end_w; x++) {
            int16_t v = bx[x];
            int16_t base = v - (v >> 8);
            full_even[x] = (uint8_t)((uint16_t)(base + ((x & 1) ? 40 : 8)) >> 6);
            full_odd[x]  = (uint8_t)((uint16_t)(base + ((x & 1) ? 24 : 56)) >> 6);
        }
        if ((size_t)bm->stride > end_w) {
            memset(full_even + end_w, 0, bm->stride - end_w);
            memset(full_odd  + end_w, 0, bm->stride - end_w);
        }
    }
#if defined(__wasm_simd128__)
    const v128_t dither_even = wasm_i16x8_make(8, 40, 8, 40, 8, 40, 8, 40);
    const v128_t dither_odd  = wasm_i16x8_make(56, 24, 56, 24, 56, 24, 56, 24);
    const v128_t rnd14 = wasm_i32x4_splat(0x2000);
#endif

    for (uint32_t y = 0; y < end_h; y++) {
        int16_t vy = by[y * sw];
        uint8_t *dp = bm->buffer + y * bm->stride;
        if (vy == 0) {
            memset(dp, 0, bm->stride);
            continue;
        }
        if (vy == 0x4000 && full_buf) {
            memcpy(dp, (y & 1) ? full_odd : full_even, bm->stride);
            continue;
        }
        uint32_t x = 0;
#if defined(__wasm_simd128__)
        v128_t dither = (y & 1) ? dither_odd : dither_even;
        v128_t vyv = wasm_i16x8_splat(vy);
        for (; x + 16 <= end_w; x += 16) {
            v128_t a = wasm_v128_load(bx + x);
            v128_t lo0 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_low_u16x8(a, vyv), rnd14), 14);
            v128_t hi0 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_high_u16x8(a, vyv), rnd14), 14);
            v128_t v0 = wasm_i16x8_narrow_i32x4(lo0, hi0);
            v0 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(v0, wasm_i16x8_shr(v0, 8)), dither), 6);

            v128_t b = wasm_v128_load(bx + x + 8);
            v128_t lo1 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_low_u16x8(b, vyv), rnd14), 14);
            v128_t hi1 = wasm_u32x4_shr(wasm_i32x4_add(wasm_u32x4_extmul_high_u16x8(b, vyv), rnd14), 14);
            v128_t v1 = wasm_i16x8_narrow_i32x4(lo1, hi1);
            v1 = wasm_u16x8_shr(wasm_i16x8_add(wasm_i16x8_sub(v1, wasm_i16x8_shr(v1, 8)), dither), 6);

            wasm_v128_store(dp + x, wasm_u8x16_narrow_i16x8(v0, v1));
        }
#endif
        for (; x < end_w; x++) {
            int16_t v = (int16_t)(((int32_t)bx[x] * vy + 0x2000) >> 14);
            int16_t d = (y & 1) ? ((x & 1) ? 24 : 56) : ((x & 1) ? 40 : 8);
            dp[x] = (uint8_t)((uint16_t)(v - (v >> 8) + d) >> 6);
        }
        if ((size_t)bm->stride > end_w)
            memset(dp + end_w, 0, bm->stride - end_w);
    }

    free(full_buf);
    ass_aligned_free(xbuf);
    ass_aligned_free(ybuf);
    return true;
}

/**
 * \brief Perform approximate gaussian blur
 * \param r2x in: desired standard deviation along X axis squared
 * \param r2y in: desired standard deviation along Y axis squared
 */
bool ass_gaussian_blur(const BitmapEngine *engine, BlurContext *ctx, Bitmap *bm,
                       double r2x, double r2y)
{
    BlurMethod blur_x, blur_y;
    get_blur_method(ctx, &blur_x, r2x);
    if (r2y == r2x)
        memcpy(&blur_y, &blur_x, sizeof(blur_y));
    else get_blur_method(ctx, &blur_y, r2y);

    uint32_t w = bm->w, h = bm->h;
    int offset_x = ((2 * blur_x.radius + 9) << blur_x.level) - 5;
    int offset_y = ((2 * blur_y.radius + 9) << blur_y.level) - 5;
    uint32_t end_w = ((w + offset_x) & ~((1 << blur_x.level) - 1)) - 4;
    uint32_t end_h = ((h + offset_y) & ~((1 << blur_y.level) - 1)) - 4;

    const int stripe_width = 1 << (engine->align_order - 1);
    uint64_t size = (((uint64_t) end_w + stripe_width - 1) & ~(stripe_width - 1)) * end_h;
    if (size > INT_MAX / 4)
        return false;

#if defined(__wasm_simd128__)
    // Fast path 1: Direct 5-tap row-major blur for tiny blur (r2 < 0.5 -> level=0, coeff[2]==coeff[3]==0)
    if (blur_x.level == 0 && blur_y.level == 0 &&
        blur_x.radius == 4 && blur_y.radius == 4 &&
        blur_x.coeff[2] == 0 && blur_x.coeff[3] == 0 &&
        blur_y.coeff[2] == 0 && blur_y.coeff[3] == 0 &&
        engine->align_order == 4) {
        size_t ow = w + 4, oh = h + 4;
        size_t hstride = (ow + 7) & ~(size_t)7;
        size_t tmp_bytes = (((size_t)h + 6) * hstride + hstride + 8) * sizeof(int16_t);
        int16_t *hbuf = ass_blur_alloc_tmp(engine, ctx, tmp_bytes);
        if (hbuf) {
            Bitmap out = {0};
            if (ass_alloc_bitmap(engine, &out, ow, oh, false)) {
                small_blur2_direct_wasm(out.buffer, out.stride, bm->buffer, bm->stride,
                                        w, h, blur_x.coeff, blur_y.coeff, hbuf);
                out.left = bm->left - 2;
                out.top  = bm->top  - 2;
                ass_free_bitmap(bm);
                *bm = out;
                ass_blur_free_tmp(ctx, hbuf);
                return true;
            }
            ass_blur_free_tmp(ctx, hbuf);
        }
    }
#endif

    // Fast path 2: Rank-1 separable 1D+1D blur for solid axis-aligned rectangles
    if (try_rank1_rect_blur(engine, bm, &blur_x, &blur_y, end_w, end_h))
        return true;

    int16_t *tmp = ass_blur_alloc_tmp(engine, ctx, 4 * size);
    if (!tmp)
        return false;

    ENGINE_CALL(engine, stripe_unpack, tmp, bm->buffer, bm->stride, w, h);
    int16_t *buf[2] = {tmp, tmp + size};
    int index = 0;

    for (int i = 0; i < blur_y.level; i++) {
        ENGINE_CALL(engine, shrink_vert, buf[index ^ 1], buf[index], w, h);
        h = (h + 5) >> 1;
        index ^= 1;
    }
    for (int i = 0; i < blur_x.level; i++) {
        ENGINE_CALL(engine, shrink_horz, buf[index ^ 1], buf[index], w, h);
        w = (w + 5) >> 1;
        index ^= 1;
    }
    assert(blur_x.radius >= 4 && blur_x.radius <= 8);
    engine->blur_horz[blur_x.radius - 4](buf[index ^ 1], buf[index], w, h, blur_x.coeff);
    w += 2 * blur_x.radius;
    index ^= 1;
    assert(blur_y.radius >= 4 && blur_y.radius <= 8);
    engine->blur_vert[blur_y.radius - 4](buf[index ^ 1], buf[index], w, h, blur_y.coeff);
    h += 2 * blur_y.radius;
    index ^= 1;
    for (int i = 0; i < blur_x.level; i++) {
        ENGINE_CALL(engine, expand_horz, buf[index ^ 1], buf[index], w, h);
        w = 2 * w + 4;
        index ^= 1;
    }
#if defined(__wasm_simd128__)
    if (blur_y.level > 0 && engine->align_order == 4) {
        for (int i = 0; i < blur_y.level - 1; i++) {
            ENGINE_CALL(engine, expand_vert, buf[index ^ 1], buf[index], w, h);
            h = 2 * h + 4;
            index ^= 1;
        }
        uint32_t final_h = 2 * h + 4;
        assert(w == end_w && final_h == end_h);
        if (!ass_realloc_bitmap(engine, bm, w, final_h)) {
            ass_blur_free_tmp(ctx, tmp);
            return false;
        }
        bm->left -= ((blur_x.radius + 4) << blur_x.level) - 4;
        bm->top  -= ((blur_y.radius + 4) << blur_y.level) - 4;
        expand_vert_and_pack16_wasm(bm->buffer, bm->stride, buf[index], w, h);
        ass_blur_free_tmp(ctx, tmp);
        return true;
    }
#endif
    for (int i = 0; i < blur_y.level; i++) {
        ENGINE_CALL(engine, expand_vert, buf[index ^ 1], buf[index], w, h);
        h = 2 * h + 4;
        index ^= 1;
    }
    assert(w == end_w && h == end_h);

    if (!ass_realloc_bitmap(engine, bm, w, h)) {
        ass_blur_free_tmp(ctx, tmp);
        return false;
    }
    bm->left -= ((blur_x.radius + 4) << blur_x.level) - 4;
    bm->top  -= ((blur_y.radius + 4) << blur_y.level) - 4;

    ENGINE_CALL(engine, stripe_pack, bm->buffer, bm->stride, buf[index], w, h);
    ass_blur_free_tmp(ctx, tmp);
    return true;
}

