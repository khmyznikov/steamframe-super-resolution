/* Cached Hexagon v75 HMX + HVX uint8 s2d4 2x VR super-resolution kernel (VRS2).
 *
 * Entered via packaged teacher_link_loader.fjob (opcode 110, params[0] = 1) at
 * cached I-cache VA 0x88ff0000 while sealed at 0xf1ff4f80.
 *
 * Architecture per 4x4 input macro-pixel (48 RGB uint8 -> 64 ch, 2 blocks -> 192 RGB uint8 = 8x8):
 *   1. Stem:   uint8 -> FP16 + HMX 1x1 (48 -> 64) + Bias + Clip(0, 6) -> A_plane
 *   2. Block1: HVX qf16 3x3 DW (64 ch) + Bias + Clip(0, 6) -> HMX 1x1 signed (64 -> 64) + Bias + Res(A) + Clip(0, 6)
 *   3. Block2: HVX qf16 3x3 DW (64 ch) + Bias + Clip(0, 6) -> HMX 1x1 signed (64 -> 64) + Bias + Res(A1) + Clip(0, 6)
 *   4. Head:   HMX 1x1 (64 -> 192) + Bias + Clamp(0, 255/128) -> uint8 -> DDR
 *
 * DDR layout (per 32-macro-pixel horizontal block):
 *   - Input block  (1,536 B = 12 HVX vectors): vector q (0..11) holds pair 2*q in
 *     bytes 0..63 and pair 2*q+1 in bytes 64..127; byte 2*col+j is channel 2*p+j.
 *   - Output block (6,144 B = 48 HVX vectors): 6 groups of 8 HVX vectors (o=0..5),
 *     same pair-interleaved uint8 layout for the 192 CRD (3 x 8 x 8) channels.
 */
#include "framenpu.h"
#include <hexagon_types.h>
#include <hexagon_protos.h>

#define VR_MAGIC   0x56525332u /* "VRS2" */
#define VR_OPCODE  110u
#define VR_DDR     0xf0000000u
#define VR_WIN_LO  0x01a40000u
#define VR_WIN_HI  0x01ff0000u

#define VR_MAX_MW  256u
#define VR_MAX_MH  256u
#define VR_MAX_BPR 8u    /* ceil(256 / 32) */
#define VR_BH      24u   /* output macro-rows per VTCM band (exact 2-row halo per side) */
#define VR_WGT_VEC 1216u /* 155,648 bytes of pre-expanded FP16 weights/biases */

#define LV(i) ((volatile HVX_Vector *)(0x31000000u + 128u * (i)))
#define FR(i) ((volatile HVX_Vector *)(0x31002000u + 128u * (i)))

/* VTCM allocation inside borrowed span FR(4 .. 15295), all HMX tiles 16-vec (2 KiB) aligned:
 *   FR(16   .. 1231): 1216 vecs — W_stem(64), B_stem(32),
 *                                 W_dw1(288), B_dw1(32), W_pw1(64), B_pw1(32),
 *                                 W_dw2(288), B_dw2(32), W_pw2(64), B_pw2(32),
 *                                 W_head(192), B_head(96)
 *   FR(1232 .. 1263):   32 vecs — bt_in  (2 x 32x32 FP16 input tiles,  2 KiB aligned)
 *   FR(1264 .. 1359):   96 vecs — ot_buf (6 x 32x32 FP16 output tiles, 2 KiB aligned)
 *   FR(1360 .. 8527): 7168 vecs — A_plane [32][28][8]
 *   FR(8528 ..15183): 6656 vecs — D_plane [32][26][8]
 */
#define V_W_STEM 16u
#define V_B_STEM 80u
#define V_W_DW1  112u
#define V_B_DW1  400u
#define V_W_PW1  432u
#define V_B_PW1  496u
#define V_W_DW2  528u
#define V_B_DW2  816u
#define V_W_PW2  848u
#define V_B_PW2  912u
#define V_W_HEAD 944u
#define V_B_HEAD 1136u

#define V_BT_IN   1232u
#define V_OT_BUF  1264u
#define V_A_PLANE 1360u
#define V_D_PLANE 8528u

#define A_VEC(p, ry, bx) FR(V_A_PLANE + ((p) * (VR_BH + 4u) + (ry)) * VR_MAX_BPR + (bx))
#define D_VEC(p, oy, bx) FR(V_D_PLANE + ((p) * (VR_BH + 2u) + (oy)) * VR_MAX_BPR + (bx))

static inline __attribute__((always_inline)) fnpu_u32 vr_ticks(void) {
    unsigned long long t;
    __asm__ volatile("%0 = c31:30" : "=r"(t) :: "memory");
    return (fnpu_u32)t;
}

static inline __attribute__((always_inline)) void vr_hmx_clear(void) {
    __asm__ volatile(".word 0xa6e0c013" ::: "memory");
}

static inline __attribute__((always_inline)) void vr_hmx_load(const fnpu_u16 *w, const fnpu_u16 *a) {
    __asm__ volatile(
        "{ r0 = %0 }\n\t{ r2 = %1 }\n\t{ r1 = #2047 }\n\t"
        ".word 0x920041e2\n\t.word 0x9202e1ef"
        :: "r"(w), "r"(a) : "r0", "r1", "r2", "memory");
}

static inline __attribute__((always_inline)) void vr_hmx_store(fnpu_u16 *out, const void *scale) {
    __asm__ volatile(
        "{ r0 = %1 }\n\t.word 0x9200c3fe\n\t{ r0 = #2 }\n\t.word 0xa6e0da10\n\t"
        "{ r0 = %0 }\n\t{ r1 = #0 }\n\t.word 0xa6e0c118\n\t{ barrier }"
        :: "r"(out), "r"(scale) : "r0", "r1", "memory");
}

static __attribute__((noinline)) void vr_copy(volatile HVX_Vector *dst, const volatile HVX_Vector *src, fnpu_u32 n) {
#pragma clang loop unroll(disable)
    for (fnpu_u32 i = 0; i < n; i++) dst[i] = src[i];
}

static __attribute__((noinline)) void vr_zero(volatile HVX_Vector *dst, fnpu_u32 n) {
    const HVX_Vector z = Q6_V_vzero();
#pragma clang loop unroll(disable)
    for (fnpu_u32 i = 0; i < n; i++) dst[i] = z;
}

static inline __attribute__((always_inline)) HVX_Vector vr_tail_mask(HVX_Vector v, fnpu_u32 valid_cols) {
    if (valid_cols < 32u) {
        const HVX_VectorPred q = Q6_Q_vsetq_R(4u * valid_cols);
        v = Q6_V_vmux_QVV(q, v, Q6_V_vzero());
    }
    return v;
}

/* Unpack 12 uint8 vectors (48 channels x 32 cols) -> 32 FP16 B-tile vectors in [0, 255/128]. */
static __attribute__((noinline)) void vr_unpack_stem(const volatile HVX_Vector *src) {
    const HVX_Vector v_two     = Q6_V_vsplat_R(0x40004000u); /* +2.0 in binary16 */
    const HVX_Vector v_neg_two = Q6_V_vsplat_R(0xc000c000u); /* -2.0 in binary16 */
    volatile HVX_Vector *bt = FR(V_BT_IN);
#pragma clang loop unroll(disable)
    for (fnpu_u32 q = 0; q < 12u; q++) {
        const HVX_Vector raw = src[q];
        const HVX_VectorPair up = Q6_Wuh_vunpack_Vub(raw);
        HVX_Vector lo = Q6_V_vor_VV(Q6_Vh_vasl_VhR(Q6_V_lo_W(up), 2), v_two);
        HVX_Vector hi = Q6_V_vor_VV(Q6_Vh_vasl_VhR(Q6_V_hi_W(up), 2), v_two);
        lo = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(lo, v_neg_two));
        hi = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(hi, v_neg_two));
        bt[2u * q]      = lo;
        bt[2u * q + 1u] = hi;
    }
    vr_zero(bt + 24u, 8u);
}

/* Convert 96 FP16 head vectors -> 48 uint8 vectors in DDR with bias + clamp + round-to-nearest. */
static __attribute__((noinline)) void vr_pack_head(volatile HVX_Vector *dst, fnpu_u32 valid_cols) {
    const HVX_Vector v_zero    = Q6_V_vzero();
    const HVX_Vector v_max_u8  = Q6_V_vsplat_R(0x3ff83ff8u); /* 255.0 / 128.0 in binary16 */
    const HVX_Vector v_two     = Q6_V_vsplat_R(0x40004000u); /* +2.0 in binary16 */
    const HVX_Vector v_sub_rnd = Q6_V_vsplat_R(0x3ffe3ffeu); /* 0x4000 - 2 for round-to-nearest */
    const HVX_Vector *ot = (const HVX_Vector *)FR(V_OT_BUF);
    const HVX_Vector *bh = (const HVX_Vector *)FR(V_B_HEAD);

#pragma clang loop unroll(disable)
    for (fnpu_u32 q = 0; q < 48u; q++) {
        HVX_Vector e = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(ot[2u * q],      bh[2u * q]));
        HVX_Vector o = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(ot[2u * q + 1u], bh[2u * q + 1u]));
        __asm__ volatile("" : "+v"(e), "+v"(o));
        e = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(e, v_zero), v_max_u8);
        o = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(o, v_zero), v_max_u8);
        e = vr_tail_mask(e, valid_cols);
        o = vr_tail_mask(o, valid_cols);
        e = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(e, v_two));
        o = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(o, v_two));
        __asm__ volatile("" : "+v"(e), "+v"(o));
        e = Q6_Vuh_vlsr_VuhR(Q6_Vh_vsub_VhVh(e, v_sub_rnd), 2);
        o = Q6_Vuh_vlsr_VuhR(Q6_Vh_vsub_VhVh(o, v_sub_rnd), 2);
        dst[q] = Q6_Vub_vpack_VhVh_sat(o, e);
    }
}

/* 3x3 HVX qf16 Depthwise (64 ch = 32 pairs) over rows 0..out_rows-1 of A_plane -> D_plane */
static __attribute__((noinline)) void vr_dw3x3_64(
    fnpu_u32 out_rows, fnpu_u32 mw, fnpu_u32 bpr, fnpu_u32 v_w_dw, fnpu_u32 v_b_dw
) {
    const HVX_Vector v_zero = Q6_V_vzero();
    const HVX_Vector v_six  = Q6_V_vsplat_R(0x46004600u);
    const HVX_Vector v_zqf  = Q6_Vqf16_vadd_VhfVhf(v_zero, v_zero);

#pragma clang loop unroll(disable)
    for (fnpu_u32 p = 0; p < 32u; p++) {
        const HVX_Vector *wt = (const HVX_Vector *)FR(v_w_dw + p * 9u);
        const HVX_Vector bias = FR(v_b_dw)[p];
#pragma clang loop unroll(disable)
        for (fnpu_u32 oy = 0; oy < out_rows; oy++) {
#pragma clang loop unroll(disable)
            for (fnpu_u32 bx = 0; bx < bpr; bx++) {
                const fnpu_u32 valid_cols = (mw - bx * 32u) < 32u ? (mw - bx * 32u) : 32u;
                HVX_Vector acc = v_zqf;
#pragma clang loop unroll(disable)
                for (fnpu_u32 dy = 0; dy < 3u; dy++) {
                    const HVX_Vector c_vec = *A_VEC(p, oy + dy, bx);
                    const HVX_Vector l_src = bx > 0u         ? *A_VEC(p, oy + dy, bx - 1u) : v_zero;
                    const HVX_Vector r_src = bx + 1u < bpr   ? *A_VEC(p, oy + dy, bx + 1u) : v_zero;
                    const HVX_Vector t0 = Q6_V_valign_VVR(c_vec, l_src, 124);
                    const HVX_Vector t2 = Q6_V_valign_VVR(r_src, c_vec, 4);
                    acc = Q6_Vqf16_vadd_Vqf16Vqf16(acc, Q6_Vqf16_vmpy_VhfVhf(t0,    wt[3u * dy + 0u]));
                    acc = Q6_Vqf16_vadd_Vqf16Vqf16(acc, Q6_Vqf16_vmpy_VhfVhf(c_vec, wt[3u * dy + 1u]));
                    acc = Q6_Vqf16_vadd_Vqf16Vqf16(acc, Q6_Vqf16_vmpy_VhfVhf(t2,    wt[3u * dy + 2u]));
                }
                HVX_Vector v = Q6_Vhf_equals_Vqf16(acc);
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(v, bias));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(v, v_zero), v_six);
                *D_VEC(p, oy, bx) = vr_tail_mask(v, valid_cols);
            }
        }
    }
}

/* 64->64 HMX 1x1 signed projection on FR(V_BT_IN)[0..31] -> FR(V_OT_BUF)[0..31] */
static inline __attribute__((always_inline)) void vr_pw64_hmx(fnpu_u32 v_w_pw, const void *scale_one) {
#pragma clang loop unroll(disable)
    for (fnpu_u32 og = 0; og < 2u; og++) {
        vr_hmx_clear();
        vr_hmx_load((const fnpu_u16 *)FR(v_w_pw + og * 32u),       (const fnpu_u16 *)FR(V_BT_IN));
        vr_hmx_load((const fnpu_u16 *)FR(v_w_pw + og * 32u + 16u), (const fnpu_u16 *)FR(V_BT_IN + 16u));
        vr_hmx_store((fnpu_u16 *)FR(V_OT_BUF + og * 16u), scale_one);
    }
}

static __attribute__((noinline)) void vr_run_band(
    fnpu_u32 mw, fnpu_u32 mh_in, fnpu_u32 y_keep0, fnpu_u32 y0, fnpu_u32 bh, fnpu_u32 bpr,
    fnpu_u32 d_in, fnpu_u32 d_out
) {
    const HVX_Vector v_zero = Q6_V_vzero();
    const HVX_Vector v_six  = Q6_V_vsplat_R(0x46004600u);
    const void *scale_one   = (const void *)LV(56);

    /* Stage 1: Stem (uint8 -> FP16 + HMX 48->64 + Bias + Clip6) -> A_plane[0 .. bh+3] */
#pragma clang loop unroll(disable)
    for (fnpu_u32 ry = 0; ry < bh + 4u; ry++) {
        const int iy = (int)(y_keep0 + y0) - 2 + (int)ry;
        if (iy < 0 || (fnpu_u32)iy >= mh_in) {
#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) {
#pragma clang loop unroll(disable)
                for (fnpu_u32 bx = 0; bx < bpr; bx++) *A_VEC(p, ry, bx) = v_zero;
            }
            continue;
        }
        const volatile HVX_Vector *row_in =
            (const volatile HVX_Vector *)(VR_DDR + d_in + ((fnpu_u32)iy * bpr) * 1536u);
#pragma clang loop unroll(disable)
        for (fnpu_u32 bx = 0; bx < bpr; bx++) {
            const fnpu_u32 valid_cols = (mw - bx * 32u) < 32u ? (mw - bx * 32u) : 32u;
            vr_unpack_stem(row_in + bx * 12u);
            __asm__ volatile("barrier" ::: "memory");
            vr_pw64_hmx(V_W_STEM, scale_one);
#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) {
                HVX_Vector v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(FR(V_OT_BUF)[p], FR(V_B_STEM)[p]));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(v, v_zero), v_six);
                *A_VEC(p, ry, bx) = vr_tail_mask(v, valid_cols);
            }
        }
    }

    /* Stage 2: Block 1 — 3x3 DW1 (bh+2 rows) + signed PW1 + Residual(A[r1+1]) + Clip6 -> A_plane[0 .. bh+1] */
    vr_dw3x3_64(bh + 2u, mw, bpr, V_W_DW1, V_B_DW1);
#pragma clang loop unroll(disable)
    for (fnpu_u32 r1 = 0; r1 < bh + 2u; r1++) {
#pragma clang loop unroll(disable)
        for (fnpu_u32 bx = 0; bx < bpr; bx++) {
            const fnpu_u32 valid_cols = (mw - bx * 32u) < 32u ? (mw - bx * 32u) : 32u;
#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) FR(V_BT_IN)[p] = *D_VEC(p, r1, bx);
            __asm__ volatile("barrier" ::: "memory");
            vr_pw64_hmx(V_W_PW1, scale_one);
#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) {
                HVX_Vector v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(FR(V_OT_BUF)[p], FR(V_B_PW1)[p]));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(v, *A_VEC(p, r1 + 1u, bx)));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(v, v_zero), v_six);
                *A_VEC(p, r1, bx) = vr_tail_mask(v, valid_cols);
            }
        }
    }

    /* Stage 3 & 4: Block 2 — 3x3 DW2 (bh rows) + signed PW2 + Residual(A1[oy+1]) + Clip6 -> Head (64->192) -> DDR */
    vr_dw3x3_64(bh, mw, bpr, V_W_DW2, V_B_DW2);
#pragma clang loop unroll(disable)
    for (fnpu_u32 oy = 0; oy < bh; oy++) {
        volatile HVX_Vector *row_out =
            (volatile HVX_Vector *)(VR_DDR + d_out + ((y0 + oy) * bpr) * 6144u);
#pragma clang loop unroll(disable)
        for (fnpu_u32 bx = 0; bx < bpr; bx++) {
            const fnpu_u32 valid_cols = (mw - bx * 32u) < 32u ? (mw - bx * 32u) : 32u;
#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) FR(V_BT_IN)[p] = *D_VEC(p, oy, bx);
            __asm__ volatile("barrier" ::: "memory");
            vr_pw64_hmx(V_W_PW2, scale_one);

#pragma clang loop unroll(disable)
            for (fnpu_u32 p = 0; p < 32u; p++) {
                HVX_Vector v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(FR(V_OT_BUF)[p], FR(V_B_PW2)[p]));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_equals_Vqf16(Q6_Vqf16_vadd_VhfVhf(v, *A_VEC(p, oy + 1u, bx)));
                __asm__ volatile("" : "+v"(v));
                v = Q6_Vhf_vmin_VhfVhf(Q6_Vhf_vmax_VhfVhf(v, v_zero), v_six);
                FR(V_BT_IN)[p] = vr_tail_mask(v, valid_cols);
            }
            __asm__ volatile("barrier" ::: "memory");

#pragma clang loop unroll(disable)
            for (fnpu_u32 o = 0; o < 6u; o++) {
                vr_hmx_clear();
                vr_hmx_load((const fnpu_u16 *)FR(V_W_HEAD + o * 32u),       (const fnpu_u16 *)FR(V_BT_IN));
                vr_hmx_load((const fnpu_u16 *)FR(V_W_HEAD + o * 32u + 16u), (const fnpu_u16 *)FR(V_BT_IN + 16u));
                vr_hmx_store((fnpu_u16 *)FR(V_OT_BUF + o * 16u), scale_one);
            }
            vr_pack_head(row_out + bx * 48u, valid_cols);
        }
    }
}

__attribute__((section(".text.rg_entry"))) fnpu_u32 tl_entry(const fnpu_context *c) {
    if (c->magic != FNPU_MAGIC || c->abi != FNPU_ABI || c->opcode != VR_OPCODE ||
        c->params[0] != 1u || !(c->flags & FNPU_FLAG_HMX) ||
        c->input_bytes != 128u || c->output_bytes != 256u ||
        c->arena_bytes > FNPU_ARENA_SIZE ||
        c->input_offset > c->arena_bytes - 128u ||
        c->output_offset > c->arena_bytes - 256u)
        return FNPU_BAD_ARGUMENT;

    const volatile fnpu_u32 *in = (const volatile fnpu_u32 *)fnpu_input(c);
    volatile fnpu_u32 *meta = (volatile fnpu_u32 *)fnpu_output(c);

    const fnpu_u32 magic   = in[0];
    const fnpu_u32 mw      = in[1];
    const fnpu_u32 mh_in   = in[2];
    const fnpu_u32 y_keep0 = in[3];
    const fnpu_u32 mh_out  = in[4];
    const fnpu_u32 d_wgt   = in[5];
    const fnpu_u32 d_in    = in[6];
    const fnpu_u32 d_out   = in[7];

    if (magic != VR_MAGIC || !mw || mw > VR_MAX_MW || !mh_in || mh_in > VR_MAX_MH ||
        !mh_out || y_keep0 >= mh_in || mh_out > mh_in - y_keep0 ||
        ((d_wgt | d_in | d_out) & 127u))
        return FNPU_BAD_ARGUMENT;

    const fnpu_u32 bpr = (mw + 31u) >> 5;
    const fnpu_u32 wgt_bytes = VR_WGT_VEC * 128u;
    const fnpu_u32 in_bytes  = mh_in * bpr * 1536u;
    const fnpu_u32 out_bytes = mh_out * bpr * 6144u;

    if (d_wgt < VR_WIN_LO || d_wgt > VR_WIN_HI - wgt_bytes ||
        d_in  < VR_WIN_LO || d_in  > VR_WIN_HI - in_bytes  ||
        d_out < VR_WIN_LO || d_out > VR_WIN_HI - out_bytes)
        return FNPU_BAD_ARGUMENT;

    const fnpu_u32 t0 = vr_ticks();
    vr_zero((volatile HVX_Vector *)meta, 2u);
    LV(56)[0] = Q6_V_vsplat_R(0x3c00u); /* HMX FP16 output scale = 1.0 */
    LV(57)[0] = Q6_V_vzero();           /* HMX second scale/offset vector MUST be 0 */
    vr_copy(FR(V_W_STEM), (const volatile HVX_Vector *)(VR_DDR + d_wgt), VR_WGT_VEC);
    __asm__ volatile("barrier" ::: "memory");

    fnpu_u32 bands = 0u;
#pragma clang loop unroll(disable)
    for (fnpu_u32 y0 = 0; y0 < mh_out; y0 += VR_BH) {
        const fnpu_u32 bh = (mh_out - y0) < VR_BH ? (mh_out - y0) : VR_BH;
        vr_run_band(mw, mh_in, y_keep0, y0, bh, bpr, d_in, d_out);
        bands++;
        /* Cooperative 25 ms tick guard within the 40 ms host completion window */
        if (vr_ticks() - t0 > 480000u && y0 + bh < mh_out) return FNPU_UNSUPPORTED;
    }

    __asm__ volatile("barrier" ::: "memory");
    const fnpu_u32 elapsed = vr_ticks() - t0;
    fnpu_u32 pc;
    __asm__ volatile("%0 = pc" : "=r"(pc) :: "memory");
    meta[0] = VR_MAGIC;
    meta[1] = pc;
    meta[2] = mh_out;
    meta[3] = bands;
    meta[4] = elapsed;
    __asm__ volatile("barrier" ::: "memory");
    return FNPU_OK;
}
